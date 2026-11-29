#include "aqua/runtime/client_runtime.h"
#include "aqua/runtime/timeline_jump.h"
#include "aqua/audio/audio_format.h"
#include "aqua/audio/playback/playout/playout_config.h"
#include "aqua/audio/playback/playout/playout_policy.h"

#include "aqua/config/diagnostics_config.h"
#include "aqua/logger/logger.h"
#include "aqua/session/stream_profile.h"
#include "aqua/net/address/address_utils.h"
#include "aqua/net/address/ip_family.h"
#include "aqua/config/control_config.h"
#include "aqua/net/net_error.h"
#include "aqua/config/network_config.h"
#include "aqua/net/udp/packet_duration.h"
#include "aqua/util/steady_time.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>
#include <format>
#include <future>
#include <limits>
#include <system_error>
#include <utility>

// 控制面（push strand / 控制线程）日志开关：默认关闭。开启后本编译单元的
// 决策与判定日志会同步打 spdlog；仅开发期使用。
// 边界：运行在 push strand / 控制线程上的决策与判定；RT 音频回调与播放窗口
// pull() 的日志归 AQUA_CLIENT_RT_DEBUG_LOG。点位全表见
// doc/diagnostics.md §8。
#ifndef AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
#define AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG 0
#endif

namespace aqua::runtime {

namespace {

// 两路传输（UDP 接收 strand / TCP 接收线程）共用的"帧 → 播放窗口"路径。
// 只依赖传入的指针与 span，不碰 ClientRuntime 成员：调用方按值捕获这些依赖，
// 保证回调生命周期内不产生悬空访问。marker / 解码 / 几何校验只有这一份。
// 确定性丢弃判据：splitmix32 把序号打散，无锁、无状态，同一 F 与比例两次运行
// 丢的包完全相同（便于对账）。返回 true 表示"这一包被测试注入丢弃"。
bool should_inject_drop(std::uint64_t sequence, std::uint32_t basis_points) noexcept
{
    std::uint32_t x = static_cast<std::uint32_t>(sequence) + 0x9E3779B9u;
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return (x % 10000u) < basis_points;
}

void push_received_frame(std::uint64_t sequence, std::uint64_t media_frame,
    std::uint32_t timestamp, std::uint32_t ssrc, std::span<const std::byte> payload,
    audio::PlayoutController* playout_controller, std::uint8_t payload_type,
    std::uint32_t drop_basis_points,
    const std::shared_ptr<std::atomic<std::uint64_t>>& injected_drops) noexcept
{
    // --test-drop-audio-percent（测试专用）：先判零，关闭时零开销。
    // **注入点故意放在这里**（arrival observer 之后）：estimator 已经看见这个包，
    // 自适应 target 不会因为注入而抬高。目的只是隔离"播放侧对缺口的反应"，
    // 不等价于真实丢包（真实丢包对 estimator 是可见的）。
    if (drop_basis_points != 0) {
        if (!payload.empty() && should_inject_drop(sequence, drop_basis_points)) {
            if (injected_drops != nullptr) {
                injected_drops->fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
    }
    if (playout_controller != nullptr && !payload.empty()) {
        // u64 直通（不再截 u16）；media_frame 只存不用（采样级播放头消费）。
        (void)playout_controller->push(sequence, media_frame, timestamp, ssrc,
            payload_type, payload, util::steady_now_ns());
    }
}

} // namespace

namespace {

// 服务端结构化拒绝 → UI 一行短文案。detail/server_can 只进日志，不塞主页。
std::string rejection_summary(const net::ControlClient::RejectionInfo& rejection)
{
    switch (rejection.reason) {
    case net::StreamReject::CodecUnsupported:
        return "服务器不支持所选编码";
    case net::StreamReject::RateUnsupported:
        return "服务器不支持该采样率";
    case net::StreamReject::ChannelsUnsupported:
        return "服务器不支持该声道数";
    case net::StreamReject::PacketDurationUnsupported:
        return "服务器不支持该打包时长";
    case net::StreamReject::BitrateUnsupported:
        return "服务器不支持该码率";
    case net::StreamReject::FrameTooLarge:
        return "服务器拒绝：音频帧过大";
    case net::StreamReject::StreamLimitReached:
        return "服务器连接数已满";
    case net::StreamReject::None:
        return "服务器拒绝连接参数";
    }
    return "服务器拒绝连接参数";
}

// reanchor 应用事件的节流状态：每次重锚定都意味着扔掉
    // 一批已缓存音频（可闻断裂），值得一行 warn；风暴期按秒汇总次数，
    // 不逐次刷屏。同样只在 arrival observer 内读写。
    struct ReanchorLogState {
        std::uint64_t count = 0;
        std::int64_t last_log_ns = 0;
        bool logged = false;
    };

    // push strand 事件节流周期（reject 门内日志与 reanchor 无门日志共用）。
    constexpr std::int64_t kRejectLogIntervalNs
        = static_cast<std::int64_t>(config::LOG_REJECT_INTERVAL_MS * 1'000'000.0);

} // namespace

ClientRuntime::ClientRuntime(asio::io_context& ioc, const ClientRuntimeConfig& config)
    : config_(config)
    , control_()
    , udp_(ioc)
    , callback_gate_(std::make_shared<CallbackGate>(this))
    , rate_control_active_(config.playout_rate_control)
{
    log_debug("event=client.created");
}

ClientRuntime::~ClientRuntime()
{
    stop();
    if (callback_gate_) {
        callback_gate_->detach();
    }
}

const char* ClientRuntime::last_terminal_error() const noexcept
{
    switch (terminal_reason_.load(std::memory_order_acquire)) {
    case TerminalReason::ControlSessionGone:
        return "服务器已停止或会话失效";
    case TerminalReason::ControlTransportDead:
        return "与服务器连接已断开";
    case TerminalReason::HeartbeatFailed:
        return "服务器无响应（Heartbeat 失败）";
    case TerminalReason::PlaybackFatal:
        return "播放设备异常";
    case TerminalReason::None:
        return "";
    }
    return "";
}

bool ClientRuntime::enter_starting() noexcept
{
    RuntimeState expected = RuntimeState::Created;
    const bool entered = state_.compare_exchange_strong(expected, RuntimeState::Starting,
        std::memory_order_acq_rel, std::memory_order_acquire);
    if (entered) {
        log_debug("event=client.state from=created to=starting");
    }
    return entered;
}

bool ClientRuntime::enter_stopping() noexcept
{
    auto state = state_.load(std::memory_order_acquire);
    for (;;) {
        if (state == RuntimeState::Stopping || state == RuntimeState::Stopped) {
            return false;
        }
        if (state_.compare_exchange_weak(state, RuntimeState::Stopping,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            log_debug("event=client.state to=stopping");
            return true;
        }
    }
}

void ClientRuntime::enter_stopped() noexcept
{
    state_.store(RuntimeState::Stopped, std::memory_order_release);
    log_debug("event=client.state to=stopped");
}

// 见 client_runtime.h 的说明：server_ip 既是控制面目标，也是 sentinel 回落时数据面的
// 拨号目标，因此必须是**具体**的 IP 字面量（INV-8）。C API / JNI 也走这里。
std::optional<std::string> validate_client_endpoint(const ClientRuntimeConfig& config)
{
    if (config.server_port == 0) {
        return std::string { "server_port must be > 0" };
    }
    asio::ip::address address { };
    try {
        address = ::aqua::net::parse_ip_address(config.server_ip);
    } catch (const std::exception& e) {
        return std::format("server_ip '{}' is not a valid IP literal - {}", config.server_ip,
            format_exception_message(e));
    }
    if (address.is_unspecified()) {
        return std::format("server_ip '{}' must be a concrete reachable IP, not a wildcard: it is both "
                           "the control-plane target and the data-plane dial target when the server "
                           "sends a wildcard sentinel",
            config.server_ip);
    }
    if (!::aqua::net::is_native_family(address, ::aqua::net::effective_family(address))) {
        return std::format("server_ip '{}' is a v4-mapped IPv6 literal; write it as a plain IPv4 address",
            config.server_ip);
    }
    // link-local 必须带 zone：缺了它连控制面都拨不通（内核对无 scope 的 link-local 一律 EINVAL），
    // 更没有 zone 可以借给数据面。这条与 ServerRuntime 的数据面 bind 校验对称，
    // 也兑现 doc/network.md §1 的"两端都缺 zone 就报明确错误"。
    if (const auto scoped = ::aqua::net::apply_link_local_scope(config.server_ip, config.server_ip);
        scoped.error.has_value()) {
        return scoped.error;
    }
    return std::nullopt;
}

// 见 client_runtime.h 的说明：client_name 会被写进服务端日志，也决定日志里的
// "哪个客户端"这一列，但它同时是一条**协议约束**（服务端 Connect 硬拒 >128 字节）。
// 不在 Core 守的后果：任何非 CLI 入口（C API / JNI / 未来 embedder）都能塞进一个
// 必然被服务端拒绝的名字，而调用方只能看到含糊的 "control-plane connection failed"。
std::optional<std::string> validate_client_identity(const ClientRuntimeConfig& config)
{
    if (config.client_name.empty()) {
        return std::string { "client_name must not be empty" };
    }
    if (config.client_name.size() > config::CONTROL_MAX_CLIENT_NAME_BYTES) {
        return std::format("client_name must be at most {} bytes, got {}", config::CONTROL_MAX_CLIENT_NAME_BYTES,
            config.client_name.size());
    }
    return std::nullopt;
}

// 见 client.config.h：start()/connect 之前把当前暴露的 playout 数值旋钮
// 一次验完。CLI parser 只覆盖命令行入口，C API / JNI / GUI 不经过它——所以这些
// 不变量必须归 Core。非有限值在这里显式拒绝；合法哨兵（0 / 负值）原样通过。
std::optional<std::string> validate_client_playout_config(const ClientRuntimeConfig& config)
{
    // StreamResampler 单拍最多处理 8192 帧。必须在设备/解码器/播放窗口/scratch
    // 任何分配之前拒绝越界配置；运行时静默钳制会把 callback 尾部永久留成零。
    if (config.playback.frames_per_buffer > audio::StreamResampler::kMaxFramesPerProcess) {
        return std::format("playback.frames_per_buffer must be <= {} (got {})",
            audio::StreamResampler::kMaxFramesPerProcess, config.playback.frames_per_buffer);
    }
    const auto require_finite = [](const char* field, double value) -> std::optional<std::string> {
        if (!std::isfinite(value)) {
            return std::format("{} must be a finite number", field);
        }
        return std::nullopt;
    };

    if (const auto error = require_finite("playout_capacity_ms", config.playout_capacity_ms)) {
        return error;
    }
    if (!(config.playout_capacity_ms > 0.0)) {
        return std::string { "playout_capacity_ms must be > 0" };
    }
    if (const auto error = require_finite(
            "playout_startup_target_ms", config.playout_startup_target_ms)) {
        return error;
    }
    if (config.playout_startup_target_ms < 0.0) {
        return std::string { "playout_startup_target_ms must be >= 0 (0 = geometry floor only)" };
    }
    // floor target 已有单一实现（有限 / >=0 / 严格 < T_max）：复用，不复制规则。
    if (const auto floor_error = validate_playout_floor_target(config)) {
        return floor_error;
    }
    // 固定 target 同一套 T_max 口径（有限 / >=0 / 严格 < T_max）。
    if (const auto fixed_error = validate_playout_fixed_target(config)) {
        return fixed_error;
    }
    // 固定 target 与手工下限互斥：固定模式完全跳过自适应评估（周期/事件/涨跌/
    // reserve/漂移地板都不跑），floor 永远不会被评估。静默忽略一个显式配置比拒绝
    // 更糟——用户会以为它在生效。
    if (resolve_playout_target_mode(config).fixed && config.playout_floor_target_ms > 0.0) {
        return std::string {
            "playout_floor_target_ms must be 0 when the fixed target is active "
            "(--fixed-target-ms > 0 or a frontend fixed target): the fixed target "
            "skips every adaptive evaluation, so the floor would never be evaluated"
        };
    }
    if (const auto error = require_finite(
            "playout_stall_peak_cap_ms", config.playout_stall_peak_cap_ms)) {
        return error;
    }
    if (const auto error = require_finite(
            "playout_stall_peak_cap_slots", config.playout_stall_peak_cap_slots)) {
        return error;
    }
    if (const auto error = require_finite(
            "estimator_stall_peak_decay_ms_per_sec", config.estimator_stall_peak_decay_ms_per_sec)) {
        return error;
    }
    if (const auto error = require_finite(
            "estimator_stall_threshold_ms", config.estimator_stall_threshold_ms)) {
        return error;
    }
    if (const auto error = require_finite(
            "estimator_stall_threshold_packets", config.estimator_stall_threshold_packets)) {
        return error;
    }
    if (const auto error = require_finite(
            "event_eval_stall_peak_ms", config.event_eval_stall_peak_ms)) {
        return error;
    }
    if (config.event_eval_stall_peak_ms < 0.0) {
        return std::string {
            "event_eval_stall_peak_ms must be >= 0 (0 disables event evaluation)"
        };
    }
    if (const auto error = require_finite(
            "playout_event_eval_min_interval_ms", config.playout_event_eval_min_interval_ms)) {
        return error;
    }
    if (config.event_eval_stall_peak_ms > 0.0
        && !(config.playout_event_eval_min_interval_ms > 0.0)) {
        return std::string {
            "playout_event_eval_min_interval_ms must be > 0 when event evaluation is enabled"
        };
    }
    if (const auto error = require_finite("drop_audio_percent", config.drop_audio_percent)) {
        return error;
    }
    if (config.drop_audio_percent < 0.0 || config.drop_audio_percent > 100.0) {
        return std::string { "drop_audio_percent must be within 0..100" };
    }
    // 握手 ptime 偏好：0 = 不表态；其余必须是 Core/CLI 共用的合法毫秒区间。
    // 微秒只到 ControlClient 的 wire 边界才出现，这里不换算。
    if (const auto error = require_finite("request_packet_ms", config.request_packet_ms)) {
        return error;
    }
    if (config.request_packet_ms != 0.0
        && !net::is_valid_packet_duration_ms(config.request_packet_ms)) {
        return std::format("request_packet_ms must be 0 (no preference) or within (0, {:g}]",
            config::UDP_AUDIO_MAX_PACKET_MS);
    }
    if (config.request_opus_bitrate_kbps != 0
        && (config.request_opus_bitrate_kbps < config::OPUS_MIN_BITRATE_KBPS
            || config.request_opus_bitrate_kbps > config::OPUS_MAX_BITRATE_KBPS)) {
        return std::format(
            "request_opus_bitrate_kbps must be 0 (server default) or within {}..{}",
            config::OPUS_MIN_BITRATE_KBPS, config::OPUS_MAX_BITRATE_KBPS);
    }
    return std::nullopt;
}

// 见 client.config.h：stall 门毫秒口径是权威，旧包周期字段只为
// C ABI/GUI 兼容保留。auto/旧口径的 15ms 地板只在这里合成一次；JitterEstimator
// 只收最终毫秒门，不在组件内部重新推导。
namespace {

double auto_estimator_stall_threshold_ms(double packet_ms) noexcept
{
    return std::max(config::ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS * packet_ms,
        config::ESTIMATOR_STALL_FLOOR_MS);
}

} // namespace

aqua::audio::EstimatorStallGateSource resolve_estimator_stall_gate_source(
    const ClientRuntimeConfig& config) noexcept
{
    // 显式毫秒字段（CLI 唯一写入的口径）优先：0 = 关，>0 = 精确门。
    if (config.estimator_stall_threshold_ms >= 0.0) {
        return config.estimator_stall_threshold_ms > 0.0
            ? aqua::audio::EstimatorStallGateSource::Exact
            : aqua::audio::EstimatorStallGateSource::Disabled;
    }
    // auto 哨兵：旧包周期字段显式配置时保留其原语义（>0 = 周期门，0 = 关）。
    // 旧字段默认 5.0 与 auto 公式等价，因此未配置前端仍走 auto。
    const double legacy_packets = config.estimator_stall_threshold_packets;
    if (legacy_packets == config::ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS) {
        return aqua::audio::EstimatorStallGateSource::Auto;
    }
    if (legacy_packets > 0.0) {
        return aqua::audio::EstimatorStallGateSource::LegacyPackets;
    }
    if (legacy_packets == 0.0) {
        return aqua::audio::EstimatorStallGateSource::Disabled;
    }
    return aqua::audio::EstimatorStallGateSource::Auto;
}

EstimatorStallGate resolve_estimator_stall_gate(
    const ClientRuntimeConfig& config, double packet_ms) noexcept
{
    EstimatorStallGate gate;
    gate.source = resolve_estimator_stall_gate_source(config);
    switch (gate.source) {
    case aqua::audio::EstimatorStallGateSource::Exact:
        gate.threshold_ms = config.estimator_stall_threshold_ms;
        gate.below_floor = gate.threshold_ms < config::ESTIMATOR_STALL_FLOOR_MS;
        break;
    case aqua::audio::EstimatorStallGateSource::LegacyPackets:
        gate.threshold_ms = std::max(
            config.estimator_stall_threshold_packets * packet_ms,
            config::ESTIMATOR_STALL_FLOOR_MS);
        break;
    case aqua::audio::EstimatorStallGateSource::Disabled:
        gate.threshold_ms = 0.0;
        break;
    case aqua::audio::EstimatorStallGateSource::Auto:
        gate.threshold_ms = auto_estimator_stall_threshold_ms(packet_ms);
        break;
    }
    return gate;
}

double resolve_estimator_stall_threshold_ms(
    const ClientRuntimeConfig& config, double packet_ms) noexcept
{
    return resolve_estimator_stall_gate(config, packet_ms).threshold_ms;
}

// 见 client.config.h：毫秒字段是权威口径（CLI 写它），槽字段只为
// C ABI/GUI 的兼容路径保留。策略默认值从 PlayoutPolicyConfig 自身取（44ms），
// 不在 runtime 再写一份字面量。
double resolve_playout_stall_cap_ms(const ClientRuntimeConfig& config, double packet_ms) noexcept
{
    if (config.playout_stall_peak_cap_ms >= 0.0) {
        return config.playout_stall_peak_cap_ms;
    }
    if (config.playout_stall_peak_cap_slots > 0.0) {
        return config.playout_stall_peak_cap_slots * packet_ms;
    }
    if (config.playout_stall_peak_cap_slots == 0.0) {
        return 0.0;
    }
    return audio::PlayoutPolicyConfig { }.stall_cap_ms;
}

// 见 client.config.h：手工 target 硬下限与固定 target 的合法性由 Core 守，
// CLI 只转译。T_max 与 PlayoutController::max_target_slots() 同口径（u64 生产路径）：
// capacity 槽减去 headroom 时间量折成的槽数，再乘回 packet_ms。下限/固定值 >= T_max
// 时 target_ms_for 的 [floor, T_max] 区间会反转（或固定值顶到结构上限），等于把安全帽
// 击穿，所以必须拒绝。两种字段共用这一个口径，避免两份 T_max 各自漂移。
namespace {

struct PlayoutTargetCeiling {
    double t_max_ms = 0.0;
    double capacity_ms = 0.0;
};

PlayoutTargetCeiling playout_target_ceiling(const ClientRuntimeConfig& config,
    std::uint32_t capacity_slots, double packet_ms) noexcept
{
    const auto headroom_ms = audio::PlayoutPolicyConfig { }.target_headroom_ms;
    PlayoutTargetCeiling ceiling;
    ceiling.capacity_ms = config.playout_capacity_ms;
    if (capacity_slots != 0 && packet_ms > 0.0) {
        const auto headroom_slots = static_cast<std::uint32_t>(
            std::ceil(headroom_ms / packet_ms));
        const auto max_slots = capacity_slots > headroom_slots
            ? capacity_slots - headroom_slots
            : 1u;
        ceiling.t_max_ms = static_cast<double>(max_slots) * packet_ms;
        ceiling.capacity_ms = static_cast<double>(capacity_slots) * packet_ms;
    } else if (config.playout_capacity_slots != 0) {
        // 显式槽覆盖优先于毫秒容量；会话几何未知时不能按毫秒容量误拒，
        // 连接期会用实际 capacity_slots/packet_ms 再验一次。
        ceiling.t_max_ms = std::numeric_limits<double>::infinity();
        ceiling.capacity_ms = config.playout_capacity_ms;
    } else {
        // 尚无会话几何（CLI/start 期）：用毫秒容量近似。连接期会按换算后的实际
        // 槽数再验一次，槽取整造成的 T_max 偏差由那一次兜住。
        ceiling.t_max_ms = config.playout_capacity_ms - headroom_ms;
        ceiling.capacity_ms = config.playout_capacity_ms;
    }
    return ceiling;
}

} // namespace

std::optional<std::string> validate_playout_floor_target(
    const ClientRuntimeConfig& config, std::uint32_t capacity_slots, double packet_ms)
{
    const auto floor_ms = config.playout_floor_target_ms;
    if (!std::isfinite(floor_ms)) {
        return std::string { "playout_floor_target_ms must be a finite number" };
    }
    if (floor_ms < 0.0) {
        return std::string { "playout_floor_target_ms must be >= 0 (0 = off)" };
    }
    if (floor_ms == 0.0) {
        return std::nullopt;
    }
    const auto headroom_ms = audio::PlayoutPolicyConfig { }.target_headroom_ms;
    const auto ceiling = playout_target_ceiling(config, capacity_slots, packet_ms);
    if (floor_ms >= ceiling.t_max_ms) {
        return std::format(
            "playout_floor_target_ms ({:g} ms) must be strictly less than T_max "
            "({:.3f} ms = capacity {:.3f} ms - {:g} ms headroom); raise "
            "--capacity-ms or lower --floor-target-ms",
            floor_ms, ceiling.t_max_ms, ceiling.capacity_ms, headroom_ms);
    }
    return std::nullopt;
}

std::optional<std::string> validate_playout_fixed_target(
    const ClientRuntimeConfig& config, std::uint32_t capacity_slots, double packet_ms)
{
    const auto fixed_ms = config.playout_fixed_target_ms;
    if (!std::isfinite(fixed_ms)) {
        return std::string { "playout_fixed_target_ms must be a finite number" };
    }
    if (fixed_ms < 0.0) {
        return std::string { "playout_fixed_target_ms must be >= 0 (0 = adaptive)" };
    }
    if (fixed_ms == 0.0) {
        return std::nullopt;
    }
    const auto headroom_ms = audio::PlayoutPolicyConfig { }.target_headroom_ms;
    const auto ceiling = playout_target_ceiling(config, capacity_slots, packet_ms);
    if (fixed_ms >= ceiling.t_max_ms) {
        return std::format(
            "playout_fixed_target_ms ({:g} ms) must be strictly less than T_max "
            "({:.3f} ms = capacity {:.3f} ms - {:g} ms headroom); raise "
            "--capacity-ms or lower --fixed-target-ms",
            fixed_ms, ceiling.t_max_ms, ceiling.capacity_ms, headroom_ms);
    }
    return std::nullopt;
}

PlayoutTargetMode resolve_playout_target_mode(const ClientRuntimeConfig& config) noexcept
{
    PlayoutTargetMode mode;
    // 毫秒字段是权威口径；旧布尔只在毫秒字段关闭时表达"历史固定 4 槽"。
    if (config.playout_fixed_target_ms > 0.0 && std::isfinite(config.playout_fixed_target_ms)) {
        mode.fixed = true;
        mode.fixed_ms = config.playout_fixed_target_ms;
    } else if (!config.playout_adaptive_target) {
        mode.fixed = true;
        mode.legacy_four_slots = true;
    }
    if (mode.fixed_ms > 0.0) {
        // 这两个旋钮只服务自适应评估/起步抬升；固定毫秒模式下没有评估、也不抬起步，
        // 显式配置了却在暗中失效是最糟的体验，启动期各警告一次。旧布尔（C ABI/GUI
        // 的 4 槽兼容路径）保持既有静默语义，不新增日志噪声。
        mode.startup_target_ignored = config.startup_target_explicit
            || config.playout_startup_target_slots != 0;
        mode.test_force_hook_inert = config.playout_test_force_target_slots != 0;
    }
    return mode;
}

bool playout_target_is_adaptive(const ClientRuntimeConfig& config) noexcept
{
    return !resolve_playout_target_mode(config).fixed;
}

PlayoutFixedTargetGeometry resolve_playout_fixed_target_geometry(
    const ClientRuntimeConfig& config, std::uint32_t frame_count, std::uint32_t sample_rate,
    std::uint32_t geometric_floor_slots, std::uint32_t capacity_slots) noexcept
{
    PlayoutFixedTargetGeometry geometry;
    if (!(config.playout_fixed_target_ms > 0.0)
        || !std::isfinite(config.playout_fixed_target_ms)) {
        return geometry; // legacy 4 槽 / 自适应：槽数由旧的起步逻辑处理
    }
    // 唯一 fixed_ms → 槽换算点：向上取整守住"不低于请求值"。
    auto slots = aqua::audio::slots_for_ms_ceil(
        config.playout_fixed_target_ms, frame_count, sample_rate);
    if (slots == 0) {
        return geometry; // 几何不可用（调用方已保证 F/采样率 > 0；防御性返回 0）
    }
    // 固定 target 只受**结构性容量**约束：target 必须留在窗口内（capacity−1）。
    // 不套自适应起步的 capacity×2/3 产品比例——那会把用户明确要求的固定值悄悄改小。
    const auto ceiling = capacity_slots > 0 ? capacity_slots - 1 : 1u;
    slots = std::clamp(slots, 1u, std::max(1u, ceiling));
    geometry.slots = slots;
    geometry.below_geometric_floor = slots < geometric_floor_slots;
    return geometry;
}

bool ClientRuntime::start()
{
    std::lock_guard lock(lifecycle_mutex_);
    start_error_.clear();
    terminal_reason_.store(TerminalReason::None, std::memory_order_release);
    const auto fail = [this](std::string why) {
        start_error_ = std::move(why);
        stop_locked();
        return false;
    };
    if (!enter_starting()) {
        return false;
    }
    // 端点配置是最先生效的前提：没有合法端点，后面的设备/资源副作用都不该发生。
    if (const auto endpoint_error = validate_client_endpoint(config_)) {
        log_error_fmt("event=client.config_rejected reason=invalid_endpoint err=\"{}\"", aqua::log_quote(*endpoint_error));
        return fail("连接参数无效：" + *endpoint_error);
    }
    if (const auto identity_error = validate_client_identity(config_)) {
        log_error_fmt("event=client.config_rejected reason=invalid_identity err=\"{}\"", aqua::log_quote(*identity_error));
        return fail("客户端名称无效：" + *identity_error);
    }
    // 手工 target 硬下限：先做与几何无关的合法性（有限、>=0、< capacity−headroom）。
    // 连接成功后再按会话 F 换算出的真实 T_max 精确校验一次（槽取整）。
    if (const auto floor_error = validate_playout_floor_target(config_)) {
        log_error_fmt("event=client.config_rejected reason=invalid_floor_target err=\"{}\"",
            aqua::log_quote(*floor_error));
        return fail("手工硬下限无效：" + *floor_error);
    }
    // 固定 target：同一套与几何无关的合法性（有限、>=0、< capacity−headroom），
    // 连接成功后再按真实槽几何精确校验。
    if (const auto fixed_error = validate_playout_fixed_target(config_)) {
        log_error_fmt("event=client.config_rejected reason=invalid_fixed_target err=\"{}\"",
            aqua::log_quote(*fixed_error));
        return fail("固定目标无效：" + *fixed_error);
    }
    // 固定模式下被忽略的旋钮：显式配置不能静默失效。只依赖配置，start 期打一次。
    {
        const auto target_mode = resolve_playout_target_mode(config_);
        if (target_mode.startup_target_ignored) {
            log_warn_fmt("event=client.fixed_target_startup_ignored fixed_target_ms={:g} startup_target_ms={:g} startup_target_slots={} note=\"fixed target mode does not use the startup target; it only applies to the adaptive starting target\"",
                target_mode.fixed_ms, config_.playout_startup_target_ms,
                config_.playout_startup_target_slots);
        }
        if (target_mode.test_force_hook_inert) {
            log_warn_fmt("event=client.fixed_target_force_hook_ignored fixed_target_ms={:g} force_target_slots={} note=\"the forced-target test hook runs inside the adaptive evaluation, which fixed target mode skips\"",
                target_mode.fixed_ms, config_.playout_test_force_target_slots);
        }
    }
    // 其余 playout 数值旋钮（capacity / startup / stall cap / decay / threshold /
    // 事件评估 / drop 百分比）：非有限值必须在碰设备和网络之前拒绝，否则会以
    // "默认值 / 1 槽 / 未定义转换"的形态静默生效。合法哨兵由校验函数区分。
    if (const auto playout_error = validate_client_playout_config(config_)) {
        log_error_fmt("event=client.config_rejected reason=invalid_playout_config err=\"{}\"",
            aqua::log_quote(*playout_error));
        return fail("播放参数无效：" + *playout_error);
    }
    if (config_.playout_capacity_slots != 0
        && (config_.playout_capacity_slots < config::PLAYOUT_MIN_CAPACITY_SLOTS
            || config_.playout_capacity_slots > config::PLAYOUT_MAX_CAPACITY_SLOTS)) {
        log_error_fmt("event=client.config_rejected reason=capacity_slots_out_of_range min_slots={} max_slots={}",
            config::PLAYOUT_MIN_CAPACITY_SLOTS, config::PLAYOUT_MAX_CAPACITY_SLOTS);
        return fail("缓冲容量超出允许范围");
    }

    if (config_.heartbeat_handshake_interval <= std::chrono::milliseconds(0)) {
        log_error_fmt("event=client.config_rejected reason=invalid_heartbeat_interval heartbeat_handshake_interval_ms={}",
            config_.heartbeat_handshake_interval.count());
        return fail("心跳间隔无效");
    }

    const auto pb_requested = config_.playback.route.endpoint_request();
    log_debug_fmt("event=client.config server={} client_name=\"{}\" capacity_ms={:g} capacity_slots_override={} startup_target_ms={:g} heartbeat_handshake_interval_ms={} playback_route={} output_device=\"{}\" device_buffer_frames={} playback_low_latency={} prefer_current={}",
        aqua::net::format_host_port(config_.server_ip, config_.server_port), aqua::log_quote(config_.client_name),
        config_.playout_capacity_ms, config_.playout_capacity_slots, config_.playout_startup_target_ms,
        config_.heartbeat_handshake_interval.count(),
        audio::audio_route_authority_name(config_.playback.route.authority),
        aqua::log_quote(pb_requested ? pb_requested->value() : std::string("system")),
        config_.playback.frames_per_buffer,
        config_.playback.low_latency,
        config_.playback_prefer_current);

    // TEST ONLY 注入缝：测试注入了携带
    // mock backend 的 PlaybackManager 时跳过真实设备管理器创建——device_mgr_
    // 保持 nullptr，测试不依赖声卡（setup_playback 的设备查询与
    // PlaybackManager::tick 均有 null 守护）。生产路径 test_playback_ 恒空，
    // 走原工厂逻辑，行为逐行不变。
    if (test_playback_) {
        playback_ = std::move(test_playback_);
    } else {
        device_mgr_ = audio::create_device_manager();
        if (!device_mgr_) {
            log_error("event=client.start_failed reason=audio_device_manager_unavailable");
            return fail("无法初始化音频设备");
        }
        playback_ = std::make_unique<audio::PlaybackManager>(*device_mgr_);
    }
    if (!playback_->available()) {
        log_error("event=client.start_failed reason=audio_playback_backend_unavailable");
        return fail("当前平台没有可用的播放后端");
    }

    connect_result_ = { };
    log_info_fmt("event=client.control_connect peer={}",
        aqua::net::format_host_port(config_.server_ip, config_.server_port));
    if (!control_.connect_to_server(config_.server_ip, config_.server_port)) {
        log_error_fmt("event=client.control_connect_failed peer={}",
            aqua::net::format_host_port(config_.server_ip, config_.server_port));
        return fail("无法连接到服务器（TCP 控制面不可达）");
    }
    net::ControlClient::StreamPreference preference;
    preference.codec = config_.request_codec; // optional<MediaCodecKind> 原样传递
    preference.packet_ms = config_.request_packet_ms;
    preference.opus_bitrate_kbps = config_.request_opus_bitrate_kbps;
    const auto handshake = control_.connect(
        config_.client_name, /*capabilities*/ 0, preference);
    if (!handshake) {
        log_error_fmt("event=client.control_connect_failed stage=handshake error={}",
            net::control_client_error_name(handshake.error()));
        switch (handshake.error()) {
        case net::ControlClientError::Rejected:
            return fail(rejection_summary(control_.last_rejection()));
        case net::ControlClientError::InvalidPreference:
            return fail("服务器拒绝连接：请求的打包时长非法");
        case net::ControlClientError::IoFailed:
            return fail("握手超时或连接中断");
        case net::ControlClientError::MalformedReply:
            return fail("服务器握手回复格式错误");
        case net::ControlClientError::InvalidAddress:
            return fail("服务器地址无效");
        case net::ControlClientError::ConnectFailed:
            return fail("无法连接到服务器");
        }
        return fail("握手失败");
    }
    connect_result_ = *handshake;
    if (!connect_result_.is_valid()) {
        log_error_fmt("event=client.control_connect_failed peer={}",
            aqua::net::format_host_port(config_.server_ip, config_.server_port));
        return fail("服务器返回的连接结果不完整");
    }

    // 会话 codec 由服务端一次运行决定；客户端不支持就明确失败（不静默降级）。
    // Opus 支持前只有 PCM 实现。
    const session::StreamProfile profile {
        connect_result_.audio_format, connect_result_.codec, connect_result_.frame_count,
        connect_result_.timeline_filler,
    };
    if (!profile.is_valid()) {
        log_error_fmt("event=client.stream_rejected reason=invalid_profile codec={} frame_count={} channels={} sample_rate_hz={}",
            audio::media_codec_kind_name(connect_result_.codec), connect_result_.frame_count,
            connect_result_.audio_format.channels, connect_result_.audio_format.sample_rate);
        return fail("服务器下发了不支持的音频格式");
    }
    // PCM 定长（精确校验）；Opus 变长（只校验上限）。
    const bool exact_payload = connect_result_.codec == audio::MediaCodecKind::Pcm;
    const auto expected_payload_bytes = exact_payload
        ? connect_result_.audio_format.bytes_for_frames(connect_result_.frame_count)
        : aqua::config::UDP_AUDIO_PAYLOAD_BYTES;
    if (expected_payload_bytes == 0) {
        log_error("event=client.stream_rejected reason=frame_geometry_overflow");
        return fail("服务器下发的音频帧几何无效");
    }

    // 控制面 Keepalive 探活（Connect 成功后立即启动）：控制面死亡或会话失效
    // 即 Degraded（supervision 观察到后 stop + 退出），不重试。
    control_.start_keepalive(connect_result_.session_id, config::CONTROL_KEEPALIVE_INTERVAL,
        [gate = callback_gate_](net::ControlClient::KeepaliveStatus status) noexcept {
            gate->invoke([status](ClientRuntime& owner) noexcept {
                owner.on_control_plane_dead(status);
            });
        });
    if (const auto playback = setup_playback(connect_result_.audio_format, connect_result_.frame_count);
        !playback) {
        log_error("event=client.start_failed reason=playback_pipeline_create");
        return fail(playback.error());
    }
    log_debug_fmt("event=client.playback_ready frame_count={} frame_bytes={} slots={}",
        frame_count_, frame_bytes_, playout_capacity_slots_);
    {
        // 请求是意图、回复是事实。放在 setup_playback 之后：此时毫秒容量已按会话
        // F 换算成槽（之前读 playout_capacity_slots_ 只会得到 0）。
        const auto packet_us = connect_result_.packet_us != 0
            ? connect_result_.packet_us
            : audio::duration_us_for_frames(
                connect_result_.frame_count, connect_result_.audio_format.sample_rate);
        log_info_fmt("event=client.stream_negotiated requested_codec={} requested_packet_ms={:.3f} requested_opus_bitrate_kbps={} codec={} frame_count={} packet_ms={:.3f} packet_us={} opus_bitrate_kbps={} stream=0x{:08X} ssrc=0x{:08X} payload_bytes={} capacity_slots={}",
            config_.request_codec.has_value()
                ? audio::media_codec_kind_name(*config_.request_codec)
                : "any",
            config_.request_packet_ms,
            config_.request_opus_bitrate_kbps,
            audio::media_codec_kind_name(connect_result_.codec), connect_result_.frame_count,
            static_cast<double>(packet_us) / 1000.0, packet_us, connect_result_.opus_bitrate_kbps,
            connect_result_.stream_id, connect_result_.ssrc, expected_payload_bytes,
            playout_capacity_slots_);
    }

    // ---- 数据面：两种传输，二选一 ----
    // 控制面恒为 TCP；这里只选音频走哪条通道。两条路径共用同一个"帧 → 播放窗口"helper，
    // 因此 marker / 解码 / 几何校验的语义不会分叉。
    // TCP 只承载信令；音频恒走 UDP（分片 + 播放窗口掩盖丢包）。
    {
        const auto effective_udp_port = config_.udp_force_port.value_or(connect_result_.udp_port);
        if (config_.udp_force_port) {
            log_info_fmt("event=client.udp_port_override announced_port={} forced_port={}",
                connect_result_.udp_port, *config_.udp_force_port);
        }
        if (const auto remote = udp_.set_remote(connect_result_.udp_address, effective_udp_port);
            !remote) {
            log_error_fmt("event=client.udp_remote_failed peer={} error={}",
                aqua::net::format_host_port(connect_result_.udp_address, effective_udp_port),
                aqua::net::net_error_name(remote.error()));
            return fail("服务器通告的数据面地址不可用");
        }

        log_debug_fmt("event=client.udp_start expected_payload_bytes={}", expected_payload_bytes);
        // 分片重组配置：帧身份 = unwrap(timestamp) / F（客户端唯一的帧序号语义）。
        // 一帧的上限按"PCM 等价"取 F × frame_bytes，Opus 的编码结果必然更小；
        // 超时取 max(20ms, 2 × packet_ms)——分片在同一拍内到达，超时只需覆盖抖动。
        {
            const std::uint32_t max_frame_bytes = std::max<std::uint32_t>(
                frame_count_ * frame_bytes_, aqua::config::UDP_AUDIO_PAYLOAD_BYTES);
            const auto packet_ms = sample_rate_ > 0
                ? static_cast<double>(frame_count_) * 1000.0
                    / static_cast<double>(sample_rate_)
                : 0.0;
            const auto timeout_ns = static_cast<std::uint64_t>(
                std::max(20.0, 2.0 * packet_ms) * 1'000'000.0);
            udp_.configure_assembly(frame_count_, max_frame_bytes, timeout_ns);
        }
        const auto payload_type = connect_result_.codec == audio::MediaCodecKind::Opus
            ? net::kRtpPayloadTypeOpus
            : net::kRtpPayloadTypePcm;
        if (const auto started = udp_.start_receive(expected_payload_bytes,
                [playout_controller = playout_controller_, payload_type,
                    drop_basis_points = drop_basis_points_, injected = injected_drops_,
                    push_gate = push_gate_, receive_lifetime = receive_lifetime_gate_,
                    packet_trace = config_.playout_packet_trace](
                    std::uint64_t sequence, std::uint64_t media_frame,
                    std::uint32_t timestamp, std::uint32_t ssrc,
                    std::span<const std::byte> payload) {
                    auto lifetime = receive_lifetime->try_acquire();
                    // 生命门先于 resync 门：stop 后 PushGate 会被 finish 恢复
                    // Running，但收包生命不可恢复。检查失败不访问任何捕获依赖。
                    if (!lifetime || !push_gate->allows_push()) {
                        return;
                    }
                    // --packet-trace 伴生行：POT（arrival 观测）不带 media_frame，
                    // 这里补帧身份四元组供离线对账（media_frame/F == seq）。
                    if (packet_trace) {
                        log_trace_fmt("event=playout.pof seq={} media_frame={} timestamp={} ssrc=0x{:08X}",
                            sequence, media_frame, timestamp, ssrc);
                    }
                    push_received_frame(sequence, media_frame, timestamp, ssrc, payload,
                        playout_controller.get(), payload_type, drop_basis_points, injected);
                },
                exact_payload, connect_result_.ssrc, payload_type);
            !started) {
            log_error_fmt("event=client.udp_start_failed error={}",
                aqua::net::net_error_name(started.error()));
            return fail("UDP 数据面启动失败");
        }
        log_debug("event=client.udp_started");
        log_debug_fmt("event=client.heartbeat_start handshake_interval_ms={}",
            config_.heartbeat_handshake_interval.count());
        if (!udp_.start_heartbeat(connect_result_.session_id, config_.heartbeat_handshake_interval,
                [gate = callback_gate_](std::uint32_t misses) noexcept {
                    gate->invoke([misses](ClientRuntime& owner) noexcept {
                        owner.on_network_liveness_failure(misses);
                    });
                })) {
            log_error("event=client.heartbeat_start_failed");
            return fail("UDP 心跳启动失败");
        }
        log_debug("event=client.heartbeat_started");
    }

    auto pb_cfg = config_.playback;
    pb_cfg.format = playback_endpoint_format_;
    // 路由起步（连接属性）：prefer_current（C API `playback_prefer_current`；安卓侧恒 false）。
    playback_->set_prefer_current_on_start(config_.playback_prefer_current);
    auto playback_start = playback_->start(pb_cfg, [this](std::span<std::byte> output) noexcept { return pull_playback(output); }, [gate = callback_gate_](const audio::AudioStreamEvent& event) noexcept {
        gate->invoke([event](ClientRuntime& owner) noexcept {
            owner.on_playback_event(event);
        });
    });
    if (!playback_start && pb_cfg.route.is_pinned()) {
        // 起步指定设备失效（连接间隙被拔 / 格式不兼容）：回退系统默认重试
        // 一次（"永不主动静音"），连接不因此失败；回退成功后补装 sticky 意图，
        // 使 auto_return 与诊断与运行期 fallback 一致（否则永不自动切回）。
        const auto pinned_id = *pb_cfg.route.device;
        log_warn_fmt("event=client.playback_device_fallback device=\"{}\" error={} fallback=system",
            aqua::log_quote(pinned_id.value()), audio::audio_error_name(playback_start.error()));
        pb_cfg.route = audio::AudioRoute::follow_system();
        playback_start = playback_->start(pb_cfg, [this](std::span<std::byte> output) noexcept { return pull_playback(output); }, [gate = callback_gate_](const audio::AudioStreamEvent& event) noexcept {
            gate->invoke([event](ClientRuntime& owner) noexcept {
                owner.on_playback_event(event);
            });
        });
        if (playback_start) {
            playback_->adopt_user_intent(pinned_id);
        }
    }
    if (!playback_start) {
        log_error_fmt("event=client.playback_start_failed error={}",
            audio::audio_error_name(playback_start.error()));
        return fail("无法启动播放设备（" + std::string(audio::audio_error_name(playback_start.error())) + "）");
    }
    log_debug("event=client.playback_start");

    RuntimeState expected = RuntimeState::Starting;
    (void)state_.compare_exchange_strong(expected, RuntimeState::Running,
        std::memory_order_acq_rel, std::memory_order_acquire);
    const auto final_state = state_.load(std::memory_order_acquire);
    log_debug_fmt("event=client.startup_completed state={}", runtime_state_name(final_state));
    if (final_state == RuntimeState::Running || final_state == RuntimeState::Degraded) {
        log_info_fmt("event=client.started session=0x{:08X} server={} codec={} channels={} sample_rate_hz={} frame_count={} packet_ms={:.3f} capacity_slots={}",
            connect_result_.session_id, connect_result_.udp_address,
            audio::media_codec_kind_name(connect_result_.codec),
            connect_result_.audio_format.channels, connect_result_.audio_format.sample_rate,
            connect_result_.frame_count,
            1000.0 * static_cast<double>(connect_result_.frame_count)
                / static_cast<double>(connect_result_.audio_format.sample_rate),
            playout_capacity_slots_);
        // playback 已启动：若首 callback 已带出实际帧数，立即校正几何地板；
        // 否则（首回调未达）由 poll_control 的 500ms tick 兜底。
        sync_geometric_floor();
        return true;
    }
    return fail("启动未完成");
}

void ClientRuntime::stop() noexcept
{
    // ---- 先停 keepalive 探活，且**不能持 lifecycle_mutex_** ----
    // control_.stop_keepalive() 会 join ping 线程；而 ping 线程的失败回调经
    // callback_gate_ 投递（gate->invoke 要拿 gate.mutex）。历史上 ioc 线程可能
    // 正持 gate.mutex 等 lifecycle_mutex_（旧 resync ioc 任务在 gate->invoke 内
    // 取这把锁；resync 编排已搬离 ioc，现存 gate->invoke 路径只取
    // device_events_/control_wake_ 短临界区，不再取 lifecycle_mutex_）。于是：
    //     stop 线程 持 lifecycle_mutex_ → 等 ping 线程
    //     ping 线程              → 等 gate.mutex
    //     ioc 线程 持 gate.mutex → 等 lifecycle_mutex_
    // 三方成环 = 死锁（Android 上表现为"断开"按钮永远不返回 / ANR）。
    // 保留 join 在锁外的纪律作纵深防御（gate->invoke 内不得新增 lifecycle 取锁）。
    //
    // join 不是 UAF 安全的必要条件：迟到的 ping 回调由 gate 的 detach 丢弃
    // （见 stop_locked 里的注释），而 on_control_plane_dead 只碰原子量、不取
    // lifecycle_mutex_。所以把 join 移出临界区即可，且探活停止本身也不需要这把锁。
    control_.stop_keepalive();
    std::lock_guard lock(lifecycle_mutex_);
    stop_locked();
}

void ClientRuntime::stop_locked() noexcept
{
    rate_control_active_.store(false, std::memory_order_relaxed);
    log_debug("event=client.stop_requested");
    if (!enter_stopping()) {
        return;
    }

    // 进入 Stopping 后的第一步：永久关闭收包生命门并排空已通过 gate 的
    // frame/arrival/marker tap。必须先于 resync.finish()（后者会把 PushGate
    // 恢复 Running），也先于 playback/UDP teardown。共享指针只避免 UAF，不能
    // 保证 Stopped 快照静止；屏障返回后三个 tap 才不会再更新 estimator/
    // tracker/store。等待发生在控制线程，接收回调只做无锁 CAS/原子释放。
    receive_lifetime_gate_->stop();

    // 先取消控制面 Keepalive 探活（join ping 线程；之后不再有 on_control_plane_dead 投递）。
    // ping 线程只经 gate 派发，即使残留也因 detach 被丢弃，无 UAF。
    // 幂等：stop() 已在**取锁之前**停过一次（那里必须避开三方锁环，见其注释），
    // 这次调用是空操作（线程已 join，joinable() 为 false）。
    //
    // ⚠️ 唯一仍持锁 join 的路径：start() 内部的失败分支（那些分支本来就在
    // lifecycle_mutex_ 内）。那里的残余风险可以忽略：start_keepalive() 刚启动
    // ping 线程，而它要进 cb() 必须先发生一次探活失败（间隔是秒级），不可能
    // 与"start 刚失败"的瞬间重合。
    control_.stop_keepalive();

    // 取消设备事件合并窗口（窗口已不在 ioc 上，直接清挂起快照即可，
    // 无需 post；对称旧 device_event_timer_.cancel() 的"不决策"语义）。
    // 锁序：lifecycle_mutex_ → device_events_ 内部 mutex；反向不存在
    // （record/take_due 的临界区不取 lifecycle_mutex_，决策在锁外）。
    device_events_.cancel();

    // 取消进行中的 resync 静止：gate 还原 Running + 状态机回
    // Idle。迟到的 recv strand drain 确认因 CAS 失败而 no-op（push_gate_
    // 由 shared_ptr 保活，残留任务不野）。不半活：teardown 后 push 门不残留。
    resync_quiescence_.finish();

    if (playback_) {
        log_debug("event=client.stopping_playback");
        playback_->stop();
    }
    log_debug("event=client.stopping_udp");
    // 两条传输都停；未启动的那条是幂等空操作。
    udp_.stop();
    // 控制面已死时跳过 Disconnect：对端不可达，RPC 必超时，只会白白拖延退出
    // （正常路径仍 best-effort 清理）。
    // UDP 心跳已判死同样跳过：server 大概率已不在（或 UDP 不可达），1s 的
    // Disconnect deadline 会全额打满；残留 session 由 server 侧 5s reaper 兜底。
    // ACK 陈旧（超过 2 个心跳间隔无应答）也跳过：不断重连试探的零散 ACK 之后，
    // 一次 Disconnect 的清理价值抵不上确定的 1s 关机拖尾。age<0（从未收到 ACK）
    // 不跳过：刚启动就 Ctrl+C 时首个 ACK 可能在路上，此时 Disconnect 仍有效。
    const auto ack_age_ms = udp_.heartbeat_ack_age_ms();
    // 门限必须用**稳态**心跳间隔。旧代码误用了 heartbeat_handshake_interval
    // ——那是握手期旋钮（App 可设 0~2000ms），而稳态 ACK age 由
    // HEARTBEAT_INTERVAL(1000ms) 决定：把它设小（如 100ms ⇒ 门限 200ms）会让
    // ack_stale 在正常运行时**恒为真**，于是干净退出也永远不发 Disconnect，
    // 每个 session 都白白留到 server 侧 5s reaper 才回收。
    const auto ack_stale = ack_age_ms >= 0
        && ack_age_ms > 2 * static_cast<std::int64_t>(config::HEARTBEAT_INTERVAL.count());
    if (connect_result_.session_id != 0
        && !control_plane_dead_.load(std::memory_order_acquire)
        && !udp_.heartbeat_failed()
        && !ack_stale) {
        log_debug_fmt("event=client.disconnect session=0x{:08X}", connect_result_.session_id);
        try {
            (void)control_.disconnect(connect_result_.session_id);
        } catch (const std::system_error& e) {
            log_debug_fmt("event=client.disconnect_failed code={} message=\"{}\"",
                e.code().value(), aqua::log_quote(format_system_error_message(e.code())));
        } catch (const std::exception& e) {
            log_debug_fmt("event=client.disconnect_failed err=\"{}\"", aqua::log_quote(format_exception_message(e)));
        } catch (...) {
            log_debug("event=client.disconnect_failed");
        }
    }
    control_.close();
    enter_stopped();
    log_info("event=client.stopped");
}

std::expected<void, std::string> ClientRuntime::setup_playback(
    const audio::AudioFormat& format, std::uint32_t frame_count)
{
    // start() 的聚合校验已先过这一道；setup 自身再守一次，确保未来新增调用方
    // 也不能在格式映射/解码器/窗口分配之后才发现几何超限。
    if (config_.playback.frames_per_buffer > audio::StreamResampler::kMaxFramesPerProcess) {
        log_error_fmt("event=client.playback_setup_failed reason=invalid_frames_per_buffer frames_per_buffer={} max_frames={}",
            config_.playback.frames_per_buffer, audio::StreamResampler::kMaxFramesPerProcess);
        return std::unexpected(std::format("播放设备回调帧数无效：{}（上限 {}）",
            config_.playback.frames_per_buffer, audio::StreamResampler::kMaxFramesPerProcess));
    }
    if (state_.load(std::memory_order_acquire) != RuntimeState::Starting) {
        log_error("event=client.playback_setup_failed reason=not_starting");
        return std::unexpected("播放管线启动状态无效");
    }
    if (!format.is_valid() || frame_count == 0) {
        log_error_fmt("event=client.playback_setup_failed reason=invalid_geometry format_valid={} frame_count={}",
            format.is_valid(), frame_count);
        return std::unexpected("服务器下发的音频帧几何无效");
    }
    const auto frame_bytes = format.frame_bytes();
    if (frame_bytes == 0
        || static_cast<std::size_t>(frame_count)
            > std::numeric_limits<std::size_t>::max() / frame_bytes) {
        log_error_fmt("event=client.playback_setup_failed reason=frame_geometry_overflow frame_count={} frame_bytes={}",
            frame_count, frame_bytes);
        return std::unexpected("服务器下发的音频帧大小无效");
    }
    frame_count_ = frame_count;
    sample_rate_ = format.sample_rate;
    frame_bytes_ = frame_bytes;

    // Query the selected WASAPI endpoint's real shared-mode mix geometry before
    // opening playback. Android intentionally keeps the negotiated/session identity
    // format because AAudioAudioDeviceManager does not expose endpoint format queries.
    playback_endpoint_format_ = format;
    bool require_endpoint_format_match = false;
    std::optional<audio::AudioFormat> endpoint_format;
    if (device_mgr_ != nullptr) {
        const auto requested = config_.playback.route.endpoint_request();
        auto queried = device_mgr_->default_format(audio::AudioDeviceDirection::OUTPUT, requested);
        if (queried) {
            endpoint_format = *queried;
        } else if (requested.has_value()) {
            // A pinned device may disappear between the control handshake and start;
            // use the system endpoint geometry for the existing startup fallback path.
            auto fallback = device_mgr_->default_format(audio::AudioDeviceDirection::OUTPUT, std::nullopt);
            if (fallback) {
                endpoint_format = *fallback;
            } else if (queried.error() != audio::AudioError::NotSupported
                && queried.error() != audio::AudioError::InvalidArgument) {
                log_error_fmt("event=client.playback_setup_failed reason=endpoint_format_query requested_error={} fallback_error={}",
                    audio::audio_error_name(queried.error()), audio::audio_error_name(fallback.error()));
                return std::unexpected(std::format("无法查询播放设备格式：{} / {}",
                    audio::audio_error_name(queried.error()), audio::audio_error_name(fallback.error())));
            }
        } else if (queried.error() != audio::AudioError::NotSupported
            && queried.error() != audio::AudioError::InvalidArgument) {
            log_error_fmt("event=client.playback_setup_failed reason=endpoint_format_query error={}",
                audio::audio_error_name(queried.error()));
            return std::unexpected(std::format("无法查询播放设备格式：{}",
                audio::audio_error_name(queried.error())));
        }
    }
    // 开设备的格式选**会话格式**，不是端点混音格式：共享模式下 WASAPI 允许请求与
    // 混音格式不同的几何（IsFormatSupported 返回 S_FALSE），由引擎自己重采样。
    // 这样 PCM 数据一路直通到设备，不需要在客户端再做一次 SRC。
    // 端点混音格式只用来诊断——"设备 44.1k、会话 48k"意味着引擎在重采样，
    // 那段延迟我们看不到，必须在日志里说清楚，而不是假装没有。
    playback_endpoint_format_ = format;
    require_endpoint_format_match = false;
    if (endpoint_format.has_value()
        && endpoint_format->sample_rate != format.sample_rate) {
        log_info_fmt("event=client.device_mix device_sample_rate_hz={} session_sample_rate_hz={}",
            endpoint_format->sample_rate, format.sample_rate);
    }
    const auto stage_max_frames = static_cast<std::size_t>(std::max<std::uint32_t>(
        config_.playback.frames_per_buffer, audio::StreamResampler::kMaxFramesPerProcess)) + 8u;
    const auto stage_result = playback_format_stage_.configure(
        format, playback_endpoint_format_, stage_max_frames);
    if (!stage_result) {
        log_error_fmt("event=client.playback_setup_failed reason=unsupported_format_map session_channels={} session_sample_rate_hz={} session_encoding={} endpoint_channels={} endpoint_sample_rate_hz={} endpoint_encoding={} error={}",
            format.channels, format.sample_rate, static_cast<int>(format.encoding),
            playback_endpoint_format_.channels, playback_endpoint_format_.sample_rate,
            static_cast<int>(playback_endpoint_format_.encoding),
            audio::audio_error_name(stage_result.error()));
        return std::unexpected(std::format("播放格式映射失败：{}",
            audio::audio_error_name(stage_result.error())));
    }
    config_.playback.format = playback_endpoint_format_;
    config_.playback.require_endpoint_format_match = require_endpoint_format_match;
    log_info_fmt("event=client.playback_format session_channels={} session_sample_rate_hz={} session_encoding={} endpoint_channels={} endpoint_sample_rate_hz={} endpoint_encoding={} mode={} strict_endpoint_match={}",
        format.channels, format.sample_rate, static_cast<int>(format.encoding),
        playback_endpoint_format_.channels, playback_endpoint_format_.sample_rate,
        static_cast<int>(playback_endpoint_format_.encoding),
        playback_format_stage_.identity() ? "identity" : "mono_to_stereo",
        require_endpoint_format_match);
    // 解码边界：几何在构造期锁定，decode() 只做一次 O(1) 校验（PCM）或
    // 定长解码（Opus）。失败的 payload 由 receive 侧直接丢弃，不进播放窗口。
    decoder_ = audio::make_media_decoder(connect_result_.codec, format, frame_count);
    if (!decoder_) {
        log_error_fmt("event=client.playback_setup_failed reason=decoder_create codec={} frame_count={} frame_bytes={}",
            audio::media_codec_kind_name(connect_result_.codec), frame_count, frame_bytes);
        return std::unexpected("无法创建音频解码器");
    }
    lead_trend_.reset();
    // 毫秒口径 → 槽：*_slots 非 0 时是显式覆盖（C API），否则用毫秒值换算。
    // 换算结果随会话 ptime 变化（110ms 在 2ms 槽上是 55 槽、5ms 槽上是 22 槽），
    // 所以下面必须按换算后的槽值做边界检查。
    const auto resolved_capacity_slots = config_.playout_capacity_slots != 0
        ? config_.playout_capacity_slots
        : aqua::audio::slots_for_ms(config_.playout_capacity_ms, frame_count, format.sample_rate);
    const auto resolved_startup_target_slots = config_.playout_startup_target_slots != 0
        ? config_.playout_startup_target_slots
        : aqua::audio::slots_for_ms_ceil(config_.playout_startup_target_ms, frame_count, format.sample_rate);
    // 毫秒是权威单位，但一个槽值多少毫秒由会话 F 决定：4ms 容量在 Opus 10ms
    // 槽上只有 1 槽。换算后必须落在结构边界内，否则开局就会退化。
    if (resolved_capacity_slots < config::PLAYOUT_MIN_CAPACITY_SLOTS
        || resolved_capacity_slots > config::PLAYOUT_MAX_CAPACITY_SLOTS) {
        log_error_fmt("event=client.playback_setup_failed reason=window_out_of_range capacity_slots={} capacity_ms={:g} packet_ms={:.3f} min_slots={} max_slots={}",
            resolved_capacity_slots, config_.playout_capacity_ms,
            1000.0 * static_cast<double>(frame_count) / static_cast<double>(format.sample_rate),
            config::PLAYOUT_MIN_CAPACITY_SLOTS, config::PLAYOUT_MAX_CAPACITY_SLOTS);
        return std::unexpected(std::format(
            "播放窗口容量无效：{} 槽（允许 {}..{}），当前每包 {:.3f} ms",
            resolved_capacity_slots, config::PLAYOUT_MIN_CAPACITY_SLOTS,
            config::PLAYOUT_MAX_CAPACITY_SLOTS,
            1000.0 * static_cast<double>(frame_count) / static_cast<double>(format.sample_rate)));
    }
    // ---- 连续速率执行器 ----
    // 重采样器只支持 f32 / s16 的 PCM 字节；会话编码是 s24/s32/u8 时禁用（调试日志
    // 会说明）。注意这里的 format 是**会话格式**：Opus 会话的 ack.format 也是
    // s16/f32，所以速率执行在"解码后的 PCM 域"对 Opus 同样生效
    // （doc/client_playback.md §6.4 的顺序契约：速率在解码/掩盖之后、格式映射之前）。
    const auto rate_control_enabled = config_.playout_rate_control
        && config_.playout_rate_actuator.enabled
        && (format.encoding == audio::AudioEncoding::PCM_F32LE
            || format.encoding == audio::AudioEncoding::PCM_S16LE);
    rate_control_active_.store(rate_control_enabled, std::memory_order_relaxed);
    if (config_.playout_rate_control && !rate_control_enabled) {
        log_warn_fmt("event=client.rate_control_disabled reason=unsupported_encoding encoding={}",
            static_cast<int>(format.encoding));
    }
    packet_ms_ = 1000.0 * static_cast<double>(frame_count) / static_cast<double>(format.sample_rate);
    log_debug_fmt("event=client.rate_control state={} requested={} encoding={} packet_ms={:.3f}",
        rate_control_enabled ? "enabled" : "disabled", config_.playout_rate_control,
        static_cast<int>(format.encoding), packet_ms_);
    const double packet_ms = static_cast<double>(frame_count) * 1000.0
        / static_cast<double>(format.sample_rate);
    // 手工 target 硬下限（--floor-target-ms）：连接期用**会话实际几何**
    // 精确校验。CLI/start 期只能按毫秒容量估算 T_max；这里 capacity 已换算成槽，
    // 必须再验一次，越界直接拒绝启动（不静默钳制），否则 target_ms_for 的
    // [floor, T_max] 区间会反转，安全帽被下界击穿。
    if (const auto floor_error = validate_playout_floor_target(
            config_, resolved_capacity_slots, packet_ms)) {
        log_error_fmt("event=client.playback_setup_failed reason=invalid_floor_target capacity_slots={} packet_ms={:.3f} err=\"{}\"",
            resolved_capacity_slots, packet_ms, aqua::log_quote(*floor_error));
        return std::unexpected("手工硬下限无效：" + *floor_error);
    }
    // 固定 target 也在连接期按**会话实际几何**再验一次（CLI/start 期只能按毫秒容量
    // 估算 T_max；槽取整会让实际 T_max 略偏离）。越界拒绝启动，绝不静默钳制。
    if (const auto fixed_error = validate_playout_fixed_target(
            config_, resolved_capacity_slots, packet_ms)) {
        log_error_fmt("event=client.playback_setup_failed reason=invalid_fixed_target capacity_slots={} packet_ms={:.3f} err=\"{}\"",
            resolved_capacity_slots, packet_ms, aqua::log_quote(*fixed_error));
        return std::unexpected("固定目标无效：" + *fixed_error);
    }
    const auto headroom_slots = static_cast<std::uint32_t>(std::ceil(
        audio::PlayoutPolicyConfig { }.target_headroom_ms / packet_ms));
    const auto max_target_slots = resolved_capacity_slots > headroom_slots
        ? resolved_capacity_slots - headroom_slots
        : 1u;
    // 几何地板：一次 playback callback 能消耗的包数（向上取整）。target 低于它
    // 必然在每一拍抽空，所以它是策略层唯一无条件的下限。
    const auto engine_frames = config_.playback.frames_per_buffer == 0
        ? format.sample_rate / 100 // 10 ms 名义引擎周期（后端解析后由 sync 校正）
        : config_.playback.frames_per_buffer;
    const auto geometric_floor = std::min<std::uint32_t>(
        audio::geometric_floor_slots(engine_frames, frame_count, format.sample_rate),
        resolved_capacity_slots > 0 ? resolved_capacity_slots - 1 : 0);
    applied_geometric_floor_slots_.store(geometric_floor, std::memory_order_relaxed);

    // 起步 target（槽）由 Core 的 target 模式决定：
    //   - 固定毫秒：ceil(fixed_ms / 槽) 槽（slots_for_ms_ceil 守住"不低于请求值"），
    //     只受结构容量（capacity−1）约束；固定目标**不套** capacity×2/3 的产品比例，
    //     也不被几何地板抬高（低于地板只 warn，见下）。
    //   - 旧固定 4 槽（C ABI/GUI 兼容）：历史值 + 同一条 2/3 钳制，行为逐位不变。
    //   - 自适应（默认）：max(startup, 几何地板 + 1)，钳到 2/3 上限（留抖动吸收）。
    const auto target_mode = resolve_playout_target_mode(config_);
    const auto fixed_geometry = resolve_playout_fixed_target_geometry(config_,
        frame_count, format.sample_rate, geometric_floor, resolved_capacity_slots);
    const auto target_cap = std::max<std::uint32_t>(1,
        static_cast<std::uint32_t>(static_cast<double>(resolved_capacity_slots)
            * config::PLAYOUT_TARGET_CAPACITY_RATIO));
    std::uint32_t initial_target_slots = 0;
    if (target_mode.legacy_four_slots) {
        initial_target_slots = std::clamp(
            config::PLAYOUT_DEFAULT_INITIAL_TARGET_SLOTS, 1u, target_cap);
    } else if (target_mode.fixed) {
        initial_target_slots = fixed_geometry.slots;
    } else {
        initial_target_slots = std::max(resolved_startup_target_slots,
            geometric_floor + static_cast<std::uint32_t>(1));
        initial_target_slots = std::clamp(initial_target_slots, 1u, target_cap);
    }
    if (target_mode.fixed) {
        log_info_fmt("event=client.playout_fixed_target source={} fixed_target_ms={:g} fixed_target_slots={} t_max_ms={:.3f} max_target_slots={} initial_target_slots={}",
            target_mode.legacy_four_slots ? "legacy_four_slots" : "ms",
            target_mode.fixed_ms, initial_target_slots,
            static_cast<double>(max_target_slots) * packet_ms, max_target_slots,
            initial_target_slots);
        // 低于几何地板只警告（固定就是固定）：target 比一次 callback 能抽走的还浅，
        // 每拍都可能欠载。不拒绝、也不偷偷抬高。
        if (fixed_geometry.below_geometric_floor) {
            log_warn_fmt("event=client.fixed_target_below_floor fixed_target_ms={:g} fixed_target_slots={} geometric_floor_slots={} note=\"fixed target is not raised to the geometric floor; a playback callback can drain more than the target\"",
                target_mode.fixed_ms, initial_target_slots, geometric_floor);
        }
    }
    // ClientRuntime 只有一条媒体路径：u64 exact-media（push_received_frame 恒调用
    // u64 push 重载）。u16 legacy 只存在于直接构造 PlayoutController 的旧调用方，
    // 因此这里的 floor 播种只作用于 u64 生产会话；u16 冻结由 controller 内部的
    // has_u64_media() 门控保证（startup_target_slots / update_target）。
    constexpr bool kSessionUsesU64ExactMedia = true;
    // 手工硬下限也约束**起步**：开播/prefill/reset 重播种都走 policy.initial_target_ms
    // 与 controller 的 startup 口径；不抬这一项就会出现"开播低于请求下限、等第一次
    // 5s 评估才抬"的窗口。floor 只允许把上限从 2/3 比例放宽到 T_max，绝不越过 T_max。
    // 固定 target 与 floor 互斥（validate_client_playout_config 已拒绝），所以固定
    // 模式下这一段不会执行。
    if (kSessionUsesU64ExactMedia && config_.playout_floor_target_ms > 0.0) {
        const auto floor_target_slots = aqua::audio::slots_for_ms_ceil(
            config_.playout_floor_target_ms, frame_count, format.sample_rate);
        initial_target_slots = std::max(initial_target_slots, floor_target_slots);
        // 上限只从 2/3 比例放宽到 floor 本身；不因为开了 floor 就顺便抬其他项。
        initial_target_slots = std::min(initial_target_slots,
            std::max(target_cap, floor_target_slots));
        log_info_fmt("event=client.playout_floor_target floor_target_ms={:g} t_max_ms={:.3f} max_target_slots={} initial_target_slots={}",
            config_.playout_floor_target_ms, static_cast<double>(max_target_slots) * packet_ms,
            max_target_slots, initial_target_slots);
    }
    playout_capacity_slots_ = resolved_capacity_slots;
    playout_initial_target_ms_ = static_cast<double>(initial_target_slots) * packet_ms;

    // 测试注入：按比例换算出万分比 / basis points；0 时完全零开销（不走到哈希）。
    drop_basis_points_ = static_cast<std::uint32_t>(config_.drop_audio_percent * 100.0);
    if (drop_basis_points_ != 0) {
        log_info_fmt("event=client.audio_drops_injected drop_pct={:.2f}",
            config_.drop_audio_percent);
    }

    // PacketStore + PlayoutController 是**唯一**的播放路径（旧 JitterBuffer 已删除）。
    // 门槛：非 PCM 会话必须有可用解码器，否则 store 会把压缩字节当 PCM 播。
    if (connect_result_.codec != audio::MediaCodecKind::Pcm && decoder_ == nullptr) {
        log_error_fmt("event=client.playback_setup_failed reason=decoder_required");
        return std::unexpected("压缩音频流缺少可用解码器");
    }
    audio::PlayoutPolicyConfig policy;
    policy.initial_target_ms = playout_initial_target_ms_;
    // 固定毫秒 target：把**已解析的槽数**交给策略，起步/prefill/reset 都直接用它，
    // 避免 ms→槽 ceil 在浮点往返里漂成别的槽数。legacy 4 槽/自适应不写（走
    // initial_target_ms 的既有路径，行为逐位不变）。
    policy.fixed_initial_target_slots = (target_mode.fixed && !target_mode.legacy_four_slots)
        ? initial_target_slots
        : 0u;
    policy.target_floor_ms = static_cast<double>(geometric_floor) * packet_ms;
    // 手工 target 硬下限（0 = 关闭，默认 → 策略行为逐位不变）。controller 在每次
    // 评估里把它并进 effective_floor，并在构造/reset/prefill 时抬起步 target。
    // 固定 target 与 floor 互斥（连接期已由 start 的聚合校验拒绝），这里 0 即可。
    policy.target_floor_min_ms = config_.playout_floor_target_ms;
    // 现场旋钮必须真的接进策略，否则"解析了、记录了、没生效"：
    //   --disable-concealment：全局关闭 PCM 渲染器与 Opus decode_plc
    //   --disable-splice ：关掉接缝淡化（身份路径 A/B）
    //   --stall-peak-cap-ms：毫秒口径，>=0（含 0 = 关闭）直接生效；
    //   <0 时回退旧的槽口径（C ABI/GUI），保持旧前端行为不变
    policy.concealment = config_.playout_concealment;
    policy.splice = config_.playout_splice_enabled;
    policy.stall_cap_ms = resolve_playout_stall_cap_ms(config_, packet_ms);
    // stall 事件触发评估：阈值 0 = 关闭；间隔 <=0 同样在 controller 门里关闭。
    // 与 stall 上限一样，解析后的值必须真的接进策略，否则就是"解析了、没生效"。
    policy.event_eval_stall_threshold_ms = config_.event_eval_stall_peak_ms;
    policy.event_eval_min_interval_ms = config_.playout_event_eval_min_interval_ms;
    {
        auto store_player = audio::PlayoutController::create(playout_capacity_slots_,
            frame_count_, format.frame_bytes(), format.silence_byte(), policy,
            format.encoding);
        if (!store_player) {
            log_error_fmt("event=client.playback_setup_failed reason=playout_store_create error={}",
                audio::audio_error_name(store_player.error()));
            return std::unexpected(std::format("无法创建播放窗口：{}",
                audio::audio_error_name(store_player.error())));
        }
        playout_controller_ = std::shared_ptr<audio::PlayoutController>(std::move(*store_player));
        // 毫秒口径的地基：packet_ms / lead_ms 都靠它换算，必须在任何 pull 之前接上。
        playout_controller_->set_sample_rate(connect_result_.audio_format.sample_rate);
        // 测试钩子（test-only，默认 0=off）：强制 T 设定值到旧几何 cap−2，
        // 供 e2e 确定性复现锁死（删除快攻后控制律自身顶不到 cap）。
        playout_controller_->set_test_forced_target_slots(config_.playout_test_force_target_slots);
        // PCM 不注入（直通、字节不变）；Opus 注入同一会话的解码器。
        if (connect_result_.codec != audio::MediaCodecKind::Pcm) {
            playout_controller_->set_decoder(decoder_.get());
        }
        audio::StorePlaybackConfig stage_config;
        stage_config.frame_bytes = frame_bytes_;
        stage_config.channels = format.channels;
        stage_config.encoding = format.encoding;
        stage_config.packet_ms = packet_ms_;
        stage_config.sample_rate = connect_result_.audio_format.sample_rate;
        stage_config.rate_control = rate_control_enabled;
        stage_config.actuator = config_.playout_rate_actuator;
        stage_config.max_frames = static_cast<std::uint32_t>(
            std::max(config_.playback.frames_per_buffer,
                audio::StreamResampler::kMaxFramesPerProcess));
        if (!store_stage_.configure(*playout_controller_, stage_config)) {
            log_error_fmt("event=client.playback_setup_failed reason=store_stage_configure");
            return std::unexpected("播放管线配置失败");
        }
        log_info_fmt("event=client.playout_store prefill_slots={} capacity_slots={}",
            initial_target_slots, playout_capacity_slots_);
    }
    // estimator 与播放窗口同几何构造（timestamp_rate = sample_rate）。
    // controller 与 estimator 同寿（自适应开时）。
    // stall 门在 Core 解析成最终毫秒值（--stall-threshold-ms；旧包周期
    // 字段只服务 C ABI/GUI）：0 = 关检测（"stall 剔除到底有没有用"的唯一 A/B
    // 手段），>0 = 精确门（不再套 15ms 下限），<0 = auto。峰值衰减速度决定
    // "峰值记多久"（0 = 永久保持）。语义与极值含义见 playout_config.h。
    const auto stall_gate = resolve_estimator_stall_gate(config_, packet_ms);
    if (stall_gate.below_floor) {
        // 显式门低于采集块成串间隔（实测 7~11ms）时只警告一次：正常发包的块间
        // 空档可能被误判成 stall 并把 target 抬高，但显式值不静默改写。
        log_warn_fmt("event=client.stall_gate_below_floor threshold_ms={:.3f} floor_ms={:g} threshold_source={} note=\"capture burst gaps are 7-11ms; an explicit gate below the floor can classify steady-state sending as a stall\"",
            stall_gate.threshold_ms, config::ESTIMATOR_STALL_FLOOR_MS,
            aqua::audio::estimator_stall_gate_source_name(stall_gate.source));
    }
    estimator_ = std::make_shared<audio::JitterEstimator>(
        format.sample_rate, frame_count, stall_gate.threshold_ms,
        config_.estimator_stall_peak_decay_ms_per_sec, stall_gate.source);
    // 源时钟观测器，与 estimator 同几何/同 strand。纯观测，不改播放决策。
    source_clock_ = std::make_shared<audio::SourceClockTracker>(format.sample_rate);
    // pull 线程读 tracker 快照的 marker_media 做 SourceSilence ratchet（只读）。
    if (playout_controller_ != nullptr) {
        playout_controller_->set_source_clock(source_clock_.get());
    }
    // observer 在 start_receive 之前安装（UdpClient 要求启动前配置）：
    // estimator →（自适应时）store.update_target，全部在 push strand 上。
    auto arrival_observer =
        [estimator = estimator_, store = playout_controller_, packet_ms,
            tracker = source_clock_,
            adaptive = playout_target_is_adaptive(config_),
            push_gate = push_gate_, receive_lifetime = receive_lifetime_gate_,
            // 时间戳连续性观测（只观测，不改播放行为）：同一时间线内，相邻 seq 的
            // RTP timestamp 差必须恰好是 frame_count。差得更多 = 服务端那条时间线
            // 在这里跳了；而 seq 仍是连续的，客户端若只看 seq 会把两段相差 N ms 的
            // 音频拼起来播。
            prev_seq = std::uint64_t { 0 }, prev_ts = std::uint32_t { 0 }, have_prev_ts = false,
            ts_jumps = std::uint64_t { 0 }, ts_jump_log = ReanchorLogState { },
            frame_count = frame_count, sample_rate = format.sample_rate,
            last_stalls = std::uint64_t { 0 },
            observer_hook = test_arrival_observer_hook_,
            packet_trace = config_.playout_packet_trace](
            std::uint64_t sequence, std::uint32_t timestamp,
            std::uint32_t ssrc, std::int64_t arrival_ns) mutable {
            auto lifetime = receive_lifetime->try_acquire();
            // 收包生命门先于 resync 门：stop 后生命门永不恢复，排队的成功
            // 收包 handler 不触碰 estimator/tracker/store。两个门都不阻塞。
            if (!lifetime || !push_gate->allows_push()) {
                return;
            }
            if (observer_hook) {
                observer_hook();
            }
            estimator->observe(sequence, timestamp, ssrc, arrival_ns);
            const auto jump_delta = observe_timeline_jump(have_prev_ts, prev_seq,
                prev_ts, sequence, timestamp, frame_count, ts_jumps);
            if (jump_delta != 0) {
                const bool first = !ts_jump_log.logged;
                if (first || arrival_ns - ts_jump_log.last_log_ns >= kRejectLogIntervalNs) {
                    // t_ns = transport strand 的 arrival_ns，与 TGT_*/EST_* 行同一单调钟，
                    // 可直接把"源时间线跳变"与 target 决策/estimator 事件按时间 join。
                    log_warn_fmt("event=client.timeline_jump t_ns={} prev_seq={} seq={} delta_frames={} expected_frames={} delta_ms={:.1f} cumulative_jumps={}",
                        arrival_ns, prev_seq, sequence, jump_delta, frame_count,
                        static_cast<double>(jump_delta) * 1000.0
                            / static_cast<double>(sample_rate),
                        ts_jumps);
                    ts_jump_log.logged = true;
                    ts_jump_log.last_log_ns = arrival_ns;
                }
                if (tracker != nullptr) {
                    tracker->note_timeline_jump();
                }
            }
            prev_seq = sequence;
            prev_ts = timestamp;
            have_prev_ts = true;

            const auto estimates = estimator->estimates();
            // 源时钟观测 + 快照发布（纯观测）。playhead/loss/deficit 读现有访问器，
            // 不反写 controller/store/estimator。playhead_media 用槽量化 play_sequence×F
            // （亚槽偏移才精确发布）。
            if (tracker != nullptr) {
                tracker->observe(sequence, timestamp, ssrc, arrival_ns);
                tracker->publish(store != nullptr ? store->play_sequence() * frame_count : 0,
                    0, estimates.gap_events, store != nullptr ? store->late_deficit() : 0);
            }
            // 动态目标水位：跟随实测抖动，只改设定值，不动播放头。
            // 末四项播放侧反馈 observe-only（只记录+诊断，不进 T）。
            // loss_events 接 loss_gap_events（乱序回填窗关闭后已剔瞬态乱序），
            // 不再接 gap_events（全量含乱序，会污染 controller clean 窗）。loss_events
            // 唯一用途 = clean_window（loss_clean），不驱动 T。tracker->publish 的
            // gap_events 是源时钟纯观测/诊断（只进 dsc.loss_events），保持不变。
            if (store != nullptr && adaptive) {
                store->update_target(
                    audio::PlayoutController::TargetInput { estimates.tail_p99_ms,
                        estimates.stall_peak_ms, estimates.loss_gap_events,
                        estimates.arrival_gap_p99_ms, store->lead_frames(),
                        store->late_deficit(), store->rate_saturated(),
                        store->conceal_loss_slots() },
                    arrival_ns);
            }
            if (estimates.stall_events != last_stalls) {
                // t_ns 与 timeline jump / TGT_* / EST_* 同域（arrival_ns），
                // 便于把"网络断流"与当次 target 评估/变更按时间对齐。
                log_debug_fmt("event=client.network_stall t_ns={} gap_ms={:.1f} packet_ms={} stalls={} jitter_ms={:.2f} transit_ms={:.1f} stall_peak_ms={:.1f}",
                    arrival_ns, estimates.last_stall_gap_ms, packet_ms,
                    estimates.stall_events, estimates.jitter_ms, estimates.transit_ms,
                    estimates.stall_peak_ms);
                last_stalls = estimates.stall_events;
            }
            // 逐包 trace（--packet-trace，默认关）：字段取够离线重放（seq/ts/arr_ns），
            // 尾巴是当时的观测与决策。级别 trace：274 行/s 不该进默认 debug 视图。
            if (packet_trace) {
                log_trace_fmt(
                    "event=playout.pot seq={} timestamp={} arrival_ns={} jitter_ms={:.3f} tail_p99_ms={:.2f} tail_samples={} stall_peak_ms={:.1f} target_slots={} lead_slots={} transit_ms={:.2f} transit_level_ms={:.2f} transit_steps={}",
                    sequence, timestamp, arrival_ns, estimates.jitter_ms,
                    estimates.tail_p99_ms, estimates.tail_samples, estimates.stall_peak_ms,
                    store != nullptr ? store->target_slots() : 0u,
                    store != nullptr ? store->lead_slots() : 0u, estimates.transit_ms,
                    estimates.transit_level_ms, estimates.transit_step_events);
            }
        };
    // UDP 与 TCP 各持一份（两条传输互斥，不共享可变状态；语义同一份实现）。
    udp_.set_arrival_observer(std::move(arrival_observer));
    // 时钟 marker 观测：与 arrival observer 同 strand，把源媒体时钟注解交给 estimator
    // 做跳变佐证（仅观测，不改播放）。marker 是 UDP PT=98 注解，TCP 路径无此 tap。
    udp_.set_marker_observer(
        [estimator = estimator_, store = playout_controller_, tracker = source_clock_,
            frame_count = frame_count, push_gate = push_gate_,
            receive_lifetime = receive_lifetime_gate_](
            std::uint32_t timestamp, std::uint32_t ssrc, std::int64_t arrival_ns) mutable {
        // 与 arrival/frame 同一顺序：终身门先于可恢复的 resync 门。
            auto lifetime = receive_lifetime->try_acquire();
            if (!lifetime || !push_gate->allows_push()) {
                return;
            }
            estimator->note_marker(timestamp, ssrc, arrival_ns);
        // marker 喂源时钟观测（源静默/marker 媒体位置）。
            if (tracker != nullptr) {
                tracker->note_marker(timestamp, ssrc, arrival_ns);
            // 静默期只有 marker 无音频，arrival observer 的 publish 不会触发；
            // 这里补 publish，pull 线程才能读到新鲜 marker_media 做 SourceSilence ratchet。
                tracker->publish(store != nullptr ? store->play_sequence() * frame_count : 0,
                    0, estimator->estimates().gap_events,
                    store != nullptr ? store->late_deficit() : 0);
            }
        // 把源断档位置交给播放窗口，Missing 槽据此区分源断档（静音）与丢包（PLC）。
            if (store != nullptr) {
                store->note_source_gap(timestamp);
            }
        });
    return {};
}

bool ClientRuntime::drain_receive_strand(std::chrono::milliseconds timeout)
{
    if (timeout <= std::chrono::milliseconds { 0 }) {
        return false;
    }
    auto promise = std::make_shared<std::promise<void>>();
    auto future = promise->get_future();
    if (!udp_.post_on_receive_strand_after_stop([promise] { promise->set_value(); })) {
        return false;
    }
    return future.wait_for(timeout) == std::future_status::ready;
}

std::uint64_t ClientRuntime::playback_pull_calls() const noexcept { return playback_pull_calls_.load(std::memory_order_relaxed); }
std::uint64_t ClientRuntime::playback_pull_frames() const noexcept { return playback_pull_frames_.load(std::memory_order_relaxed); }
std::uint64_t ClientRuntime::playback_pull_silence_frames() const noexcept { return playback_pull_silence_frames_.load(std::memory_order_relaxed); }

// ---- TEST ONLY：合成 resync e2e 回归的注入缝 ----
void ClientRuntime::set_test_playback(std::unique_ptr<audio::PlaybackManager> playback) noexcept
{
    test_playback_ = std::move(playback);
}

audio::PlayoutController* ClientRuntime::test_playout_controller() noexcept { return playout_controller_.get(); }
audio::SourceClockTracker* ClientRuntime::test_source_clock() noexcept { return source_clock_.get(); }
std::shared_ptr<PushGate> ClientRuntime::test_push_gate() noexcept { return push_gate_; }
std::weak_ptr<audio::PlayoutController> ClientRuntime::test_playout_controller_weak() noexcept { return playout_controller_; }
std::weak_ptr<audio::SourceClockTracker> ClientRuntime::test_source_clock_weak() noexcept { return source_clock_; }
bool ClientRuntime::test_post_on_receive_strand(std::function<void()> task)
{
    return udp_.post_on_receive_strand(std::move(task));
}

void ClientRuntime::latch_audio_error(audio::AudioError error) noexcept
{
    // 同值重复不递增 epoch（错误风暴下 UI 不重复播报同一错误）。
    // 错误值与 epoch 在同一次 CAS 中发布（见 audio_error_state_ 注释）。
    auto cur = audio_error_state_.load(std::memory_order_acquire);
    for (;;) {
        if (static_cast<audio::AudioError>(cur & kAudioErrorMask) == error) {
            return;
        }
        const std::uint64_t next
            = (static_cast<std::uint64_t>(std::to_underlying(error)) & kAudioErrorMask)
            | (((cur >> kAudioErrorEpochShift) + 1) << kAudioErrorEpochShift);
        if (audio_error_state_.compare_exchange_weak(cur, next,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            return;
        }
    }
}

void ClientRuntime::clear_audio_error() noexcept
{
    auto cur = audio_error_state_.load(std::memory_order_acquire);
    for (;;) {
        if (static_cast<audio::AudioError>(cur & kAudioErrorMask) == audio::AudioError::None) {
            return;
        }
        // 清零 = 低 8 位置 0，epoch 递增（同一次 CAS 发布）。
        const std::uint64_t next = ((cur >> kAudioErrorEpochShift) + 1) << kAudioErrorEpochShift;
        if (audio_error_state_.compare_exchange_weak(cur, next,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            return;
        }
    }
}

void ClientRuntime::on_playback_event(const audio::AudioStreamEvent& event) noexcept
{
    if (event.empty()) {
        return;
    }
    const auto error = event.error;
    latch_audio_error(error);

    // 切换事务进行中（Switching）：该错误是事务 stop() 阶段投递的旧流滞留
    // 错误（或切换窗口内旧流的临终错误）。路由由事务自身的候选链负责，
    // 不再派发恢复——否则一次手动切换会叠加一次多余的 restart_on_error，
    // 拉长静音窗口并消耗重试预算。
    if (playback_ != nullptr
        && playback_->state() == audio::PlaybackState::Switching) {
        log_debug_fmt("event=client.playback_event kind={} reason=switching recovery=skipped",
            audio::audio_error_name(error));
        return;
    }

    // 设备类错误（拔出/不可用/消失）：置标志并立即唤醒控制线程（恢复
    // 派发不再 post 到网络 ioc——restart 的 stop/join/start 是数百 ms 的阻塞
    // 事务，不得卡住收包/心跳）。§7：本回调运行在 backend event 线程，事务
    // 不得在此执行；condvar 即时唤醒保住恢复延迟（不等待控制线程的下一个
    // 500ms tick——检测延迟是设备切换静音期的大头），service_playback_recovery
    // 由控制线程在 poll_control 内就地执行（stop+start，播放窗口不清空 = 结转）。
    // 外层 callback_gate_ 已保活 runtime；此处直接唤醒，避免递归进入同一 gate。
    if (event.is_device_loss()) {
        playback_device_error_pending_.store(true, std::memory_order_release);
        log_warn_fmt("event=client.device_error error={} recovery=dispatching",
            audio::audio_error_name(error));
        try {
            wake_control();
        } catch (const std::exception& e) {
            log_warn_fmt("event=client.recovery_wake_failed err=\"{}\"",
                aqua::log_quote(format_exception_message(e)));
        } catch (...) {
            log_warn("event=client.recovery_wake_failed");
        }
        return;
    }

    // 其余错误（格式/后端内部错误等）：保持既有 Degraded 语义。
    auto state = state_.load(std::memory_order_acquire);
    for (;;) {
        if (state == RuntimeState::Starting || state == RuntimeState::Running) {
            if (state_.compare_exchange_weak(state, RuntimeState::Degraded,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                log_warn_fmt("event=client.degraded reason=playback_error error={}", audio::audio_error_name(error));
                return;
            }
            continue;
        }
        return;
    }
}

void ClientRuntime::service_playback_recovery() noexcept
{
    bool flagged = playback_device_error_pending_.load(std::memory_order_acquire);
    if (flagged
        && last_audio_error() == audio::AudioError::None) {
        // 标志已过期：切换/恢复成功时错误被 clear_audio_error() 清零，但设备
        // 错误的**回调线程**可能迟到，在事务完成之后才置位标志（AAudio 的错误
        // 回调与 switch 事务天然竞态）。错误已清零 = 这件事已经处理完了，再
        // restart 一次只会把刚恢复好的流又拆一遍（多一段静音 + 消耗预算）。
        // 真正的"设备出事"一定是先 latch 错误再置标志，顺序保证不会出现
        // "标志置位但错误为空"的真阳性被误吞。
        // CAS 而非 load+store：backend 事件线程可能在两步之间置位新的真错误，
        // 裸 store(false) 会把这次真错误一并吞掉（只能等下一拍或静默死流兜底）。
        // CAS 失败 = 期间又被置位，保留标志交给本轮后续逻辑处理。
        bool still_set = true;
        if (playback_device_error_pending_.compare_exchange_strong(still_set, false,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            log_debug("event=client.device_error_stale error=cleared");
            flagged = false;
        }
    }
    // playback_ 的读取必须在 lifecycle_mutex_ 内：它与 destroy()/stop() 并发
    // 时是 use-after-free（CallbackGate 只保护异步 post 路径，supervision tick
    // 与本方法都是直接调用）。锁是 500ms 一次的非竞争临界区，成本可忽略。
    std::lock_guard lock(lifecycle_mutex_);
    if (!playback_) {
        return;
    }
    // 静默死流兜底：PlaybackState 认为 Running 但 backend 已停止消费
    // （如回调线程因未投递的错误退出）。播放窗口只进不出会被打满且永久静音，
    // 与设备错误同等对待，走同一 restart 事务（受重试预算约束）。
    const bool silent_death = !flagged
        && playback_->state() == audio::PlaybackState::Running
        && !playback_->is_running();
    if (!flagged && !silent_death) {
        return;
    }

    const bool had_flag = playback_device_error_pending_.exchange(false, std::memory_order_acq_rel);
    // 仅会话运行中恢复：Stopping/Stopped/Degraded 交给既有终止路径。
    if (state_.load(std::memory_order_acquire) != RuntimeState::Running) {
        return;
    }
    if (!playback_) {
        return;
    }
    // 锁内双检查：既无标志也不再处于死流状态（可能已被并发恢复），则无事可做。
    if (!had_flag
        && (playback_->state() != audio::PlaybackState::Running || playback_->is_running())) {
        return;
    }
    // 旧流的迟到错误：设备错误往往由 backend 的错误线程**异步**投递，可能在我
    // 们已经完成切换/恢复之后才到（典型：手动从蓝牙切到扬声器，蓝牙流的
    // Disconnected 晚一步）。此时新流健康，再 restart 一次只会制造静音窗口、
    // 消耗 10s/3 次的重试预算，甚至把会话带进 Fatal（用户观感：换个设备结果
    // 整条连接断了）。真正的"正在用的设备出事"一定伴随后端停止消费
    // （is_running() == false），因此不会误吞真阳性。
    if (had_flag && playback_->state() == audio::PlaybackState::Running
        && playback_->is_running()) {
        log_info_fmt("event=client.device_error_ignored reason=stale_replaced_stream trigger=device_error");
        clear_audio_error();
        return;
    }
    log_info_fmt("event=client.recovery_start trigger={}",
        had_flag ? "device_error" : "silent_stream_death");
    // 链耗尽 → PlaybackState=Fatal；supervision 下一 tick 按 Fatal 终止。
    // 链耗尽但可回滚重试 → RetryPending（state 保持 Switching）：重试由
    // PlaybackManager::tick 分次驱动（tick pacing），此处不 sleep。
    const auto result = playback_->restart_on_error();
    if (result.has_value()
        && result->outcome != audio::SwitchOutcome::RetryPending) {
        // 恢复成功（含降级成功）：错误不再是"正在发生"，清零（epoch 递增
        // 通知轮询方）；Fatal 路径保留错误供停止原因查询。
        // RetryPending 不是成功：回滚重试尚未落定，保留错误通道，终态由
        // tick 收敛（成功时 service_default_device_follow 吸收清零）。
        clear_audio_error();
    }
}

void ClientRuntime::service_playback_resync() noexcept
{
    // generation/SSRC 变化（pull 置 resync_pending_）
    // → 编排 reset+Prebuffer。**编排在控制线程就地执行**（目标态：流/设备
    // 事务全部离开网络 ioc），tick 驱动状态机（ResyncQuiescence，范式同
    // drive_pending_rollback）：不 sleep、不阻塞 ioc、不 post ioc 任务。
    // push 静止由 PushGate + recv strand drain 确认保证，
    // 替代旧"单 ioc.run() 线程与 push handler 串行"假设——control≠ioc 后
    // 该假设不再成立；drain 确认仍由 recv strand FIFO 保证。
    const auto step = resync_quiescence_.advance();
    if (step == ResyncQuiescence::Step::Timeout) {
        // 超时终态（不半活）：advance 已把 gate 还原 Running——WaitDrain 期间
        // playback 从未 stop，push 恢复流动，会话照常播放。resync_pending 保留，
        // 下一 tick 重新 begin 重试。strand 真死（ioc 停摆）时 heartbeat/控制面
        // 探活会先把会话判死（Degraded），不会无限重试下去。
        log_warn_fmt("event=client.resync_timeout timeout_ms={} reason=recv_strand_stalled gate=running retry=next_tick",
            ResyncQuiescence::kQuiesceTimeout.count());
        return;
    }
    if (step == ResyncQuiescence::Step::Execute) {
        std::lock_guard lock(lifecycle_mutex_);
        // 锁内双检（对称旧 ioc 任务）：静止等待期间状态可能已变（stop/Degraded）。
        if (state_.load(std::memory_order_acquire) != RuntimeState::Running
            || playback_ == nullptr || playout_controller_ == nullptr
            || !playout_controller_->resync_pending()) {
            resync_quiescence_.finish(); // gate 还原 Running，不留半活
            return;
        }
        log_info("event=client.resync reason=generation_ssrc_change action=reset_prebuffer");
        // pull 静止：stop 同步 join 音频回调线程（AudioPlayback::stop 契约：返回后
        // 旧回调不再访问播放窗口）。push 静止：gate 已 Quiesced（recv strand drain
        // 确认在途 handler 排空），三个 tap 见非 Running 即跳过 → store/estimator
        // 无并发访问。
        playback_->stop();
        // 双方静止 → 安全 reset 清状态 → Prebuffer（不在 pull 线程 reset）。
        playout_controller_->service_resync();
        // estimator per-stream reset：不清则新流 TargetInput
        // 新旧混合、几何地板读到的 arrival_gap_p99 被旧流污染。Quiesced 期间
        // observe/note_marker 被门跳过，控制线程直接 reset strand 封闭状态无竞争。
        if (estimator_ != nullptr) {
            estimator_->reset();
        }
        // 同设备 restart（stop 幂等 + start，复用记住的 config/callback）→ 重新攒 T。
        const auto result = playback_->restart();
        if (result.has_value()) {
            clear_audio_error();
        } else {
            // PlaybackManager::restart() 是无 fallback 的同设备事务，失败会落
            // Inactive；resync 又已清空播放窗口，runtime 若仍 Running 就同时
            // 躲过 silent-death（它只认 Running）和 Fatal 监督，形成永久 limbo。
            // 这里把失败收敛为 Degraded 终态，poll_control 同一轮即返回停止裁决。
            latch_audio_error(result.error());
            auto state = state_.load(std::memory_order_acquire);
            while (state == RuntimeState::Starting || state == RuntimeState::Running) {
                if (state_.compare_exchange_weak(state, RuntimeState::Degraded,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    log_warn_fmt("event=client.degraded reason=resync_restart_failed error={}",
                        audio::audio_error_name(result.error()));
                    break;
                }
            }
        }
        // 事务落定（成功 / Degraded 终态）：gate 一律还原 Running，绝不把 push 门
        // 留在静止态；终态由 supervision 停止 runtime。
        resync_quiescence_.finish();
        return;
    }
    if (step == ResyncQuiescence::Step::WaitDrain) {
        return; // drain 确认未到（drain 任务会 wake_control 即时推进），本 tick 无事
    }
    // Idle：检测新的 resync 请求。锁内读 playout_controller_（与 stop/destroy 并发安全）。
    std::lock_guard lock(lifecycle_mutex_);
    if (state_.load(std::memory_order_acquire) != RuntimeState::Running
        || playback_ == nullptr || playout_controller_ == nullptr
        || !playout_controller_->resync_pending()) {
        return;
    }
    resync_quiescence_.begin();
    // drain 确认投到 recv strand：strand FIFO 保证先于它入队的 push handler
    // 全部执行完；任务只做 CAS Quiescing→Quiesced + wake_control（经
    // callback_gate_ 保活，析构 detach 后残留任务是 no-op）。
    // 锁序：drain 任务不取 lifecycle_mutex_（gate 是原子；wake 只取
    // control_wake_mutex_ 短临界区）；控制线程等 Quiesced 期间**不持**
    // lifecycle_mutex_（tick 之间释放）→ 无锁环。迟到的上一轮 drain 任务
    // CAS 失败（gate 已 Running）→ no-op，不会误 gate 本轮。
    const bool posted = udp_.post_on_receive_strand(
        [gate = push_gate_, cb = callback_gate_]() noexcept {
            if (gate->try_mark_quiesced()) {
                cb->invoke([](ClientRuntime& owner) noexcept {
                    owner.wake_control();
                });
            }
        });
    if (!posted) {
        // 派发失败（transport 已 stop / 调度异常）：还原 gate，pending 保留下 tick 重试。
        resync_quiescence_.finish();
        log_warn("event=client.resync_dispatch_failed gate=running retry=next_tick");
    }
}

void ClientRuntime::service_default_device_follow() noexcept
{
    std::lock_guard lock(lifecycle_mutex_);
    // 仅会话运行中跟随；Stopping/Stopped/Degraded 交给既有终止路径。
    if (state_.load(std::memory_order_acquire) != RuntimeState::Running) {
        return;
    }
    if (!playback_) {
        return;
    }
    // 设备轮询与切换决策在 PlaybackManager::tick()（它持 AudioDeviceManager
    // 引用，负责 FollowSystem 的默认设备变化检测）；本方法只做生命周期门禁 +
    // lifecycle_mutex_ 串行化后转发，ClientRuntime 不感知具体设备语义。
    // 跟随事务成功且仍在运行 = 同一次设备变化已被处理完毕：吸收可能待处理的
    // 设备错误标志，否则旧流临终错误会让下一次恢复再做一次多余 restart
    // （对称 server 侧 service_capture_switching 的吸收逻辑）。
    const bool followed = playback_->tick();
    if (followed && playback_->state() == audio::PlaybackState::Running) {
        playback_device_error_pending_.store(false, std::memory_order_release);
        clear_audio_error();
    }
}

void ClientRuntime::sync_geometric_floor() noexcept
{
    if (playout_controller_ == nullptr) {
        return;
    }
    // 观测来源优先级：实际 callback 帧数 > 后端已解析的引擎周期。
    // 出厂默认 frames_per_buffer = 0（后端取最小周期），构造期地板只能按名义
    // 10 ms 估；start() 返回后引擎周期已可用，这里据实校正（回调帧数只有第一拍
    // 之后才有，所以先看引擎周期、再看回调）。
    std::uint32_t callback_frames = last_callback_frames_.load(std::memory_order_relaxed);
    const char* source = "callback";
    if (callback_frames == 0 && playback_ != nullptr) {
        const auto info = playback_->stream_info();
        const std::uint32_t burst = info.engine_period_frames != 0
            ? info.engine_period_frames
            : info.frames_per_burst;
        if (burst > 0) {
            callback_frames = burst;
            source = "engine_period";
        }
    }
    if (callback_frames == 0 || frame_count_ == 0) {
        return; // 尚无任何几何信息（playback 未起 / 后端未上报），下次 poll 再试
    }
    // 渲染断流阈值按端点几何 = endpoint_buffer + callback + slack，抓住
    // 70–85ms 设备切换空档（固定 100ms 会漏）。取 max(2×callback, 该和) 防误判。
    if (playback_ != nullptr && sample_rate_ != 0) {
        const auto info = playback_->stream_info();
        const double callback_ms = static_cast<double>(callback_frames) * 1000.0 / sample_rate_;
        const double endpoint_ms = info.output_buffering_frames != 0
            ? static_cast<double>(info.output_buffering_frames) * 1000.0 / sample_rate_
            : callback_ms;
        const double render_gap_ms = std::max(2.0 * callback_ms, endpoint_ms + 2.0 * callback_ms);
        playout_controller_->set_render_gap_threshold_ns(
            static_cast<std::uint64_t>(render_gap_ms * 1'000'000.0));
    }
    // 几何地板的采集块用实测到达节奏 P99（替代写死 10ms）；未建立时退回默认。
    std::uint32_t capture_block_frames = 0;
    if (estimator_ != nullptr && sample_rate_ != 0) {
        const auto gap_p99 = estimator_->estimates().arrival_gap_p99_ms;
        if (gap_p99 >= 0.0) {
            capture_block_frames = static_cast<std::uint32_t>(gap_p99 * sample_rate_ / 1000.0);
        }
    }
    const auto floor = audio::geometric_floor_slots(callback_frames, frame_count_, sample_rate_,
        capture_block_frames);
    const auto previous = applied_geometric_floor_slots_.load(std::memory_order_relaxed);
    if (floor == previous) {
        return;
    }
    applied_geometric_floor_slots_.store(floor, std::memory_order_relaxed);
    // target 的地板只影响"设定值的下限"；播放头与已缓冲数据不动。
    playout_controller_->set_target_floor_ms(static_cast<double>(floor) * packet_ms_);
    log_info_fmt("event=client.geometric_floor source={} callback_frames={} frame_count={} floor_slots={} previous_floor_slots={}",
        source, callback_frames, frame_count_, floor, previous);
}

ClientRuntime::ControlPoll ClientRuntime::poll_control() noexcept
{
    // 错误驱动的播放恢复（链耗尽 → Fatal）与默认设备跟随（FollowSystem），
    // 与 service_* 同控制线程串行；随后按终态裁决，stop 由调用方执行。
    service_playback_recovery();
    service_playback_resync();
    service_default_device_follow();
    // 设备快照合并窗口到期决策（notify_devices_changed 任意线程记录 +
    // 唤醒，替代旧 ioc steady_timer；到期只决策一次，最新快照胜出）。
    // 快照在 device_events_ 锁内 move 出来，决策（lifecycle_mutex_）在锁外。
    if (auto due_ids = device_events_.take_due()) {
        service_devices_changed(std::move(*due_ids));
    }
    // 设备切换事务可能改变 callback 几何：用实际值校正几何地板。
    sync_geometric_floor();
    // 心跳异步初始化可能已经失败并锁存 heartbeat_failed，但没有 liveness
    // 回调；控制轮询必须直接裁决，不能继续停留在 Running。
    if (udp_.heartbeat_failed()) {
        log_error("event=client.udp_heartbeat_failed");
        terminal_reason_.store(TerminalReason::HeartbeatFailed, std::memory_order_release);
        RuntimeState running = RuntimeState::Running;
        (void)state_.compare_exchange_strong(running, RuntimeState::Degraded,
            std::memory_order_acq_rel, std::memory_order_acquire);
    }
    if (state_.load(std::memory_order_acquire) == RuntimeState::Degraded) {
        return ControlPoll::StopDegraded;
    }
    if (playback_state() == audio::PlaybackState::Fatal) {
        terminal_reason_.store(TerminalReason::PlaybackFatal, std::memory_order_release);
        return ControlPoll::StopFatal;
    }
    return ControlPoll::Continue;
}

void ClientRuntime::wake_control() noexcept
{
    {
        std::lock_guard lock(control_wake_mutex_);
        control_wake_flag_ = true;
    }
    control_wake_cv_.notify_one();
}

bool ClientRuntime::wait_control_wake(std::chrono::milliseconds timeout) noexcept
{
    std::unique_lock lock(control_wake_mutex_);
    const bool woke = control_wake_cv_.wait_for(lock, timeout,
        [this] { return control_wake_flag_; });
    control_wake_flag_ = false;
    return woke;
}

void ClientRuntime::notify_devices_changed(
    std::vector<audio::AudioDeviceId> present_ids) noexcept
{
    // 任意线程可调用（Kotlin lifecycle executor / 平台回调线程 / GUI 枚举
    // 线程）：这里只记录快照 + 合并窗口 deadline 并唤醒控制线程，不做设备
    // 事务（决策在控制线程 poll_control 到期执行，网络 ioc 不再承载
    // 设备切换）。首份通知钉死 1s deadline，窗口内后续通知只覆盖快照、
    // 不重置 deadline（蓝牙连接风暴合并，到期只决策一次）。
    // 经 callback_gate_ 保活（析构 detach 后残留通知是 no-op，不触碰已销毁
    // runtime）；gate->invoke 内部兜住异常。派发失败时丢弃该份快照——设备
    // 快照是幂等的，后续事件或 FollowSystem 轮询会重新覆盖。
    callback_gate_->invoke(
        [ids = std::move(present_ids)](ClientRuntime& owner) mutable noexcept {
            owner.device_events_.record(std::move(ids));
            owner.wake_control();
        });
}

void ClientRuntime::service_devices_changed(
    std::vector<audio::AudioDeviceId> present_ids) noexcept
{
    std::lock_guard lock(lifecycle_mutex_);
    // 非运行期不决策（快照已被 take_due 消费；下一份事件重新进入窗口）。
    if (state_.load(std::memory_order_acquire) != RuntimeState::Running) {
        return;
    }
    if (!playback_) {
        return;
    }
    // 路由决策全部在 PlaybackManager（跟随 / eager 回退 / 自动切回）。
    // 触发了事务则吸收可能待处理的设备错误标志：notify 驱动的 eager
    // restart 与错误驱动恢复处理的是同一次设备消失，避免双重 restart。
    if (playback_->on_devices_changed(present_ids)) {
        playback_device_error_pending_.store(false, std::memory_order_release);
        // 事务完成且仍在运行 = 设备错误已被此次切换处理完毕：清零锁存
        // （epoch 递增通知轮询方）。否则"设备已断开"会作为残值永久挂在
        // 错误通道——错误驱动路径由 service_playback_recovery 成功后清零，
        // notify 驱动路径此前无人清零。时序安全：旧流临终错误在事务
        // stop() 阶段 latch（join 保证先于事务返回），此处必在其后。
        // 链耗尽 → Fatal（非 Running）：保留错误供停止原因查询。
        if (playback_->state() == audio::PlaybackState::Running) {
            clear_audio_error();
        }
    }
}

std::expected<audio::SwitchResult, audio::AudioError>
ClientRuntime::set_playback_device(std::optional<audio::AudioDeviceId> target) noexcept
{
    std::lock_guard lock(lifecycle_mutex_);
    if (state_.load(std::memory_order_acquire) != RuntimeState::Running) {
        return std::unexpected(audio::AudioError::NotRunning);
    }
    if (!playback_) {
        return std::unexpected(audio::AudioError::NotRunning);
    }
    if (config_.playback.require_endpoint_format_match) {
        if (device_mgr_ == nullptr) {
            return std::unexpected(audio::AudioError::FormatUnsupported);
        }
        try {
            const auto target_format = device_mgr_->default_format(
                audio::AudioDeviceDirection::OUTPUT, target);
            if (!target_format) {
                log_error_fmt("event=client.route_rejected reason=endpoint_format_query error={}",
                    audio::audio_error_name(target_format.error()));
                return std::unexpected(target_format.error());
            }
            if (*target_format != playback_endpoint_format_) {
                log_error_fmt("event=client.route_rejected reason=format_mismatch target_channels={} target_sample_rate_hz={} target_encoding={} configured_channels={} configured_sample_rate_hz={} configured_encoding={}",
                    target_format->channels, target_format->sample_rate,
                    static_cast<int>(target_format->encoding), playback_endpoint_format_.channels,
                    playback_endpoint_format_.sample_rate,
                    static_cast<int>(playback_endpoint_format_.encoding));
                return std::unexpected(audio::AudioError::FormatUnsupported);
            }
        } catch (...) {
            log_error("event=client.route_rejected reason=endpoint_format_query_threw");
            return std::unexpected(audio::AudioError::BackendFailed);
        }
    }
    log_info_fmt("event=client.set_playback_device device_target=\"{}\" route_mode={} active_device=\"{}\" lead_slots={} target_slots={}",
        aqua::log_quote(target ? target->value() : std::string("follow_system")),
        audio::route_intent_owner_label(playback_->intent_owner()),
        aqua::log_quote(playback_->active_device() ? playback_->active_device()->value() : std::string("unknown")),
        playout_controller_ != nullptr ? playout_controller_->lead_slots() : 0u,
        playout_controller_ != nullptr ? playout_controller_->target_slots() : 0u);
    const auto result = playback_->set_playback_device(std::move(target));
    if (!result.has_value()) {
        log_warn_fmt("event=client.set_playback_device_failed err={}",
            audio::audio_error_name(result.error()));
    } else if (result->outcome == audio::SwitchOutcome::Switched
        || result->outcome == audio::SwitchOutcome::None) {
        log_info_fmt("event=client.set_playback_device_done outcome={} duration_ms={}",
            audio::switch_outcome_name(result->outcome), result->duration_ms);
    } else {
        // RolledBack / FellBackToSystem / RetryPending / Fatal：事务没有一次成功，
        // 用 warn 暴露降级并带上原因，便于现场区分"切成了"与"回滚/重试"。
        log_warn_fmt("event=client.set_playback_device_done outcome={} duration_ms={} err={}",
            audio::switch_outcome_name(result->outcome), result->duration_ms,
            audio::audio_error_name(result->last_error));
    }
    if (result.has_value()
        && result->outcome != audio::SwitchOutcome::RetryPending) {
        // 切换成功：吸收切换事务期间（以及旧流 stop() 阶段）投递的设备错误
        // 标志——否则下一次 service_playback_recovery 会把它当成"设备出了事"，
        // 在**刚切好的新流**上再做一次多余 restart（stop+start），轻则多一段
        // 静音、重则耗尽重试预算直达 Fatal 把整条连接停掉。与自动跟随路径
        // （service_default_device_follow）的吸收语义对称。
        // RetryPending（回滚重试挂起，tick 驱动）不算落定：不清错误也不吸收
        // 标志——终态 RolledBack 时由 tick 路径吸收，Fatal 时保留错误供停止
        // 原因查询。
        playback_device_error_pending_.store(false, std::memory_order_release);
        // 用户显式切换成功（含回滚/兜底）：此前的设备错误已被手动恢复覆盖。
        clear_audio_error();
    }
    return result;
}

void ClientRuntime::on_network_liveness_failure(std::uint32_t consecutive_misses) noexcept
{
    // 存活分层、双致命：UDP liveness 在 association 未建立时致命（连不上 server 的
    // UDP 端口，重试无意义）；建立后稳态连续 HEARTBEAT_ACK_MISS_THRESHOLD 个周期
    // 无 ACK 同样致命（server 对每个 heartbeat 都回 ACK，无 ACK 即路径死亡）。
    // 任一死亡都置 Degraded，supervision 观察到后 stop + 退出，不重试。
    const bool associated = udp_.learned_peer_endpoint().has_value();
    auto state = state_.load(std::memory_order_acquire);
    for (;;) {
        if (state == RuntimeState::Starting || state == RuntimeState::Running) {
            if (state_.compare_exchange_weak(state, RuntimeState::Degraded,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                if (associated) {
                    log_warn_fmt("event=client.degraded reason=udp_path_dead misses={} association=established",
                        consecutive_misses);
                } else {
                    log_warn_fmt("event=client.degraded reason=heartbeat_ack_missing misses={} association=not_established",
                        consecutive_misses);
                }
                return;
            }
            continue;
        }
        return;
    }
}

void ClientRuntime::on_control_plane_dead(net::ControlClient::KeepaliveStatus status) noexcept
{
    // 控制面死亡即 Degraded（supervision 观察到后 stop + 退出），不重试：
    // TCP 断了 ping 救不回来，会话没了重 ping 也没用。幂等 latch。
    control_plane_dead_.store(true, std::memory_order_release);
    terminal_reason_.store(
        status == net::ControlClient::KeepaliveStatus::SessionGone
            ? TerminalReason::ControlSessionGone
            : TerminalReason::ControlTransportDead,
        std::memory_order_release);
    auto state = state_.load(std::memory_order_acquire);
    for (;;) {
        if (state == RuntimeState::Starting || state == RuntimeState::Running) {
            if (state_.compare_exchange_weak(state, RuntimeState::Degraded,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                log_warn_fmt("event=client.degraded reason=control_plane_dead cause={}",
                    status == net::ControlClient::KeepaliveStatus::SessionGone
                        ? "session_gone"
                        : "transport_dead");
                return;
            }
            continue;
        }
        return;
    }
}

// 端到端延迟（客户端侧）累加：只做加法和环形写入，RT 路径上无分配、无排序。
// 端到端延迟（客户端侧）累加：1ms 桶直方图 + 原子计数，RT 路径上无分配、无锁、无排序。
void ClientRuntime::accumulate_playout_age(std::uint64_t age_ns) noexcept
{
    if (age_ns == 0) {
        return;
    }
    age_sum_ns_.fetch_add(age_ns, std::memory_order_relaxed);
    age_count_.fetch_add(1, std::memory_order_relaxed);
    std::uint64_t previous = age_max_ns_.load(std::memory_order_relaxed);
    while (age_ns > previous
        && !age_max_ns_.compare_exchange_weak(previous, age_ns,
            std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
    const auto bucket_ms = static_cast<std::size_t>(
        std::min<std::uint64_t>(age_ns / 1000000u, kAgeBuckets - 1));
    age_hist_[bucket_ms].fetch_add(1, std::memory_order_relaxed);
}

// p99：从直方图读（诊断线程 1Hz 调用）。桶宽 1ms，返回桶中值。
double ClientRuntime::playout_age_p99_ms() const noexcept
{
    const auto total = age_count_.load(std::memory_order_relaxed);
    if (total == 0) {
        return 0.0;
    }
    const auto target = std::max<std::uint64_t>(1, (total * 99 + 99) / 100);
    std::uint64_t cumulative = 0;
    for (std::size_t i = 0; i < kAgeBuckets; ++i) {
        cumulative += age_hist_[i].load(std::memory_order_relaxed);
        if (cumulative >= target) {
            return static_cast<double>(i) + 0.5;
        }
    }
    return static_cast<double>(kAgeBuckets - 1);
}

std::uint32_t ClientRuntime::pull_playback(std::span<std::byte> output) noexcept
{
    // Identity remains a direct playout pull into the backend-owned buffer.
    // The mapped case performs one same-callback pull into bounded preallocated
    // session scratch, then copies samples into the endpoint channel geometry.
    if (playback_format_stage_.identity()) {
        return pull_session_playback(output);
    }

    const auto endpoint_frame_bytes = playback_format_stage_.endpoint_frame_bytes();
    if (endpoint_frame_bytes == 0 || output.size() % endpoint_frame_bytes != 0) {
        playback_format_stage_.fill_endpoint_silence(output);
        playback_format_overflow_.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const auto frames = output.size() / endpoint_frame_bytes;
    auto session_output = playback_format_stage_.session_buffer(frames);
    if (session_output.empty() && frames != 0) {
        playback_format_stage_.fill_endpoint_silence(output);
        playback_format_overflow_.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const auto filled = pull_session_playback(session_output);
    if (!playback_format_stage_.map_mono_to_stereo(session_output, output, frames)) {
        playback_format_stage_.fill_endpoint_silence(output);
        playback_format_overflow_.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    return filled;
}

std::uint32_t ClientRuntime::pull_session_playback(std::span<std::byte> output) noexcept
{
    // 几何地板的权威观测：本次 callback 实际请求的帧数（backend 决定，可能
    // 大于 start 时的请求值）。relaxed 原子缓存，控制线程据此校正策略下限。
    if (frame_bytes_ != 0) {
        last_callback_frames_.store(
            static_cast<std::uint32_t>(output.size() / frame_bytes_),
            std::memory_order_relaxed);
    }
    if (playout_controller_ == nullptr || frame_bytes_ == 0) {
        std::fill(output.begin(), output.end(),
            connect_result_.audio_format.silence_byte());
        return 0;
    }
    // 取帧 / 解码 / 掩盖 / 速率修正全部在 StorePlaybackStage 内（可单测）。
    const auto result = store_stage_.pull(output, util::steady_now_ns());
    psv_missing_.fetch_add(result.missing_slots, std::memory_order_relaxed);
    psv_marker_.fetch_add(result.marker_slots, std::memory_order_relaxed);
    psv_late_.fetch_add(result.late, std::memory_order_relaxed);
    psv_oow_.fetch_add(result.out_of_window, std::memory_order_relaxed);
    psv_plc_.fetch_add(result.plc_slots, std::memory_order_relaxed);
    psv_fill_.fetch_add(result.fill_slots, std::memory_order_relaxed);
    psv_plc_fail_.fetch_add(result.plc_fail_slots, std::memory_order_relaxed);
    psv_decode_fail_.fetch_add(result.decode_fail_slots, std::memory_order_relaxed);
    if (result.reanchor) {
        // 重锚 = 可闻的时间线断点。RT 线程日志，必须与其它 RT 行同门控。
#if AQUA_CLIENT_RT_DEBUG_LOG
        log_warn_fmt("event=client.reanchor reason={} epoch={} play_slot={} lead_slots={} target_slots={}",
            audio::playout_reanchor_reason_name(playout_controller_->last_reanchor_reason()),
            playout_controller_->epoch(), playout_controller_->play_sequence(),
            playout_controller_->lead_slots(), playout_controller_->target_slots());
#endif
    }
    accumulate_playout_age(result.play_age_ns);
    playback_pull_calls_.fetch_add(1, std::memory_order_relaxed);
    playback_pull_frames_.fetch_add(result.frames_filled, std::memory_order_relaxed);
    playback_pull_silence_frames_.fetch_add(result.silence_frames, std::memory_order_relaxed);
#if AQUA_CLIENT_RT_DEBUG_LOG
    log_trace_fmt("event=client.playback_pull req_frames={} filled_frames={} silence_frames={} lead_slots={} target_slots={}",
        output.size() / frame_bytes_, result.frames_filled, result.silence_frames,
        playout_controller_->lead_slots(), playout_controller_->target_slots());
#endif
    return result.frames_filled;
}

aqua::diagnostics::ClientDiagnosticsSnapshot ClientRuntime::take_diagnostics_snapshot() const noexcept
{
    // playback_ 的读取必须在 lifecycle_mutex_ 内：它与 destroy()/stop() 并发时
    // 是 use-after-free（CallbackGate 只保护异步 post 路径，而本方法由 C API /
    // JNI 轮询线程直接调用，不走 post）。临界区只做快照拷贝。
    std::lock_guard lock(lifecycle_mutex_);
    aqua::diagnostics::ClientDiagnosticsSnapshot snapshot;
    snapshot.state = state_.load(std::memory_order_acquire);
    snapshot.playback_running = playback_running();
    snapshot.playback_state = playback_state();
    if (playback_ != nullptr) {
        snapshot.route_mode = playback_->intent_owner();
        snapshot.switch_result = playback_->last_switch_result().value_or(
            audio::SwitchResult { });
        snapshot.requested_device_id = playback_->preferred_or_active_device().value_or(
            audio::AudioDeviceId { });
        snapshot.switch_seq = playback_->switch_seq();
    }

    snapshot.net.injected_audio_drops = injected_drops_->load(std::memory_order_relaxed);
    snapshot.net.heartbeat_ack_count = udp_.heartbeat_ack_count();
    snapshot.net.heartbeat_ack_misses = udp_.consecutive_heartbeat_ack_misses();
    snapshot.net.heartbeat_ack_age_ms = udp_.heartbeat_ack_age_ms();
    snapshot.net.heartbeat_failed = udp_.heartbeat_failed();
    snapshot.net.heartbeat_handshake_send_attempts = udp_.heartbeat_handshake_send_attempts();
    snapshot.net.heartbeat_ack_miss_events = udp_.heartbeat_ack_miss_events();
    if (estimator_ != nullptr) {
        const auto estimates = estimator_->estimates();
        snapshot.net.estimator_jitter_ms = estimates.jitter_ms;
        snapshot.net.estimator_base_delay_ms = estimates.base_delay_ms;
        snapshot.net.estimator_transit_ms = estimates.transit_ms;
        snapshot.net.estimator_transit_level_ms = estimates.transit_level_ms;
        snapshot.net.estimator_transit_step_events = estimates.transit_step_events;
        snapshot.net.estimator_last_transit_step_ms = estimates.last_transit_step_ms;
        snapshot.net.estimator_reordered_packets = estimates.reordered;
        snapshot.net.estimator_duplicate_packets = estimates.duplicates;
        snapshot.net.estimator_late_packets = estimates.late;
        auto& ne = snapshot.net_ex;
        ne.estimator_packets = estimates.packets;
        ne.estimator_gap_events = estimates.gap_events;
        ne.estimator_missing_packets = estimates.missing_packets;
        ne.estimator_timeline_gap_events = estimates.timeline_gap_events;
        ne.estimator_timeline_gap_packets = estimates.timeline_gap_packets;
        ne.markers_received = udp_.markers_received();
        ne.estimator_markers_noted = estimates.markers_noted;
        ne.estimator_marker_confirmed_skips = estimates.marker_confirmed_skips;
        ne.estimator_marker_heuristic_only_skips = estimates.marker_heuristic_only_skips;
        ne.estimator_marker_only_skips = estimates.marker_only_skips;
        ne.estimator_base_set = estimates.base_set;
        // 到达丢包六分类分账（只进诊断，不进控制；总账 loss_gap 口径不变）。
        ne.estimator_loss_pure_events = estimates.loss_pure_events;
        ne.estimator_loss_early_events = estimates.loss_early_events;
        ne.estimator_loss_delay_events = estimates.loss_delay_events;
    }
    snapshot.net.transport = udp_.stats();
    snapshot.net.audio_frames_accepted = udp_.audio_frames_accepted();
    snapshot.net.rx_audio_sequence_gap_events = udp_.rx_audio_sequence_gap_events();
    snapshot.net.rx_audio_sequence_missing_frames = udp_.rx_audio_sequence_missing_frames();
    snapshot.net.malformed_datagrams = udp_.malformed_datagrams();
    snapshot.net.unexpected_sender_datagrams = udp_.unexpected_sender_datagrams();
    snapshot.net.wrong_session_acks = udp_.wrong_session_acks();
    snapshot.net.audio_payload_mismatches = udp_.audio_payload_mismatches();
    snapshot.net.non_audio_datagrams = udp_.non_audio_datagrams();

    // ---- 播放窗口（PacketStore + PlayoutController，唯一持时窗口）----
    auto& po = snapshot.playout;
    const auto sample_rate = connect_result_.audio_format.sample_rate;
    const double packet_ms = sample_rate > 0 && frame_count_ > 0
        ? static_cast<double>(frame_count_) * 1000.0 / static_cast<double>(sample_rate)
        : 0.0;
    // 端到端（客户端侧）：到达 → 出声。端点延迟优先用 GetStreamLatency；
    // 共享模式下不少驱动返回 0，此时退化为"端点里还压着的帧 + 一个周期"。
    double endpoint_ms = 0.0;
    if (playback_ != nullptr) {
        const auto& si = playback_->stream_info();
        endpoint_ms = static_cast<double>(si.endpoint_latency_ns) / 1.0e6;
        if (endpoint_ms <= 0.0 && si.sample_rate != 0) {
            const auto queued = static_cast<double>(si.output_buffering_frames
                + si.engine_period_frames);
            endpoint_ms = queued * 1000.0 / static_cast<double>(si.sample_rate);
        }
    }
    if (playout_controller_ != nullptr) {
        po.enabled = true;
        po.capacity_slots = playout_capacity_slots_;
        po.packet_ms = packet_ms;
        po.anchored = playout_controller_->seeded();
        po.play_sequence = playout_controller_->play_sequence();
        po.frontier = playout_controller_->frontier();
        po.media_frontier = playout_controller_->media_frontier();
        po.epoch = playout_controller_->epoch();
        po.lead_slots = playout_controller_->lead_slots();
        po.lead_ms = static_cast<double>(playout_controller_->lead_frames()) * 1000.0
            / (sample_rate != 0 ? static_cast<double>(sample_rate) : 1.0);
        const auto lead = playout_controller_->take_lead_stats();
        po.lead_p50_ms = lead.p50_ms;
        po.lead_p99_ms = lead.p99_ms;
        po.lead_over_double_target = lead.over_double_target;
        po.target_slots = playout_controller_->target_slots();
        po.target_ms = static_cast<double>(po.target_slots) * packet_ms;
        po.init_target_ms = static_cast<double>(
            playout_controller_->policy().config().initial_target_slots(packet_ms)) * packet_ms;
        po.target_changes = playout_controller_->target_changes();
        po.start_lead_ms = static_cast<double>(playout_controller_->start_lead_frames()) * packet_ms
            / static_cast<double>(frame_count_);
        po.start_skip_ms = static_cast<double>(playout_controller_->start_skip_frames()) * packet_ms
            / static_cast<double>(frame_count_);
        po.forward_jumps = playout_controller_->forward_jumps();
        po.reanchor_count = playout_controller_->reanchor_count();
        po.reanchor_deficit_posts = playout_controller_->reanchor_deficit_posts();
        po.reanchor_consecutive_posts = playout_controller_->reanchor_consecutive_posts();
        po.reanchor_fraction_posts = playout_controller_->reanchor_fraction_posts();
        po.reanchor_suppressed_cooldown = playout_controller_->reanchor_suppressed_cooldown();
        po.reanchor_suppressed_gate = playout_controller_->reanchor_suppressed_gate();
        // 源时钟观测快照（纯观测，读 tracker 发布的固定槽快照）。
        if (source_clock_ != nullptr) {
            const auto sc = source_clock_->snapshot();
            auto& dsc = snapshot.source_clock;
            dsc.valid = sc.valid;
            dsc.generation = sc.generation;
            dsc.frontier_media = sc.frontier_media;
            dsc.exact_source_media = sc.exact_source_media;
            dsc.playhead_media = sc.playhead_media;
            dsc.gap_cause = static_cast<std::int32_t>(sc.gap_cause);
            dsc.source_silence = sc.source_silence;
            dsc.marker_media = sc.marker_media;
            dsc.loss_events = sc.loss_events;
            dsc.late_deficit = sc.late_deficit;
            // 漂移前馈观测进 po{}（与 scp 同源快照）。
            po.drift_ppm = sc.drift_ppm;
            po.drift_valid = sc.drift_valid;
        }
        po.stream_restart_reanchors = playout_controller_->stream_restart_reanchor_count();
        po.conceal_source_slots = playout_controller_->conceal_source_slots();
        po.conceal_loss_slots = playout_controller_->conceal_loss_slots();
        po.render_gap_events = playout_controller_->render_gap_events();
        // 状态机恢复计数（u64 恢复信号，与 reanchor_count 分开）。
        po.drop_events = playout_controller_->drop_events();
        po.drop_frames = playout_controller_->drop_frames();
        po.resync_events = playout_controller_->resync_events();
        po.target_floor_ms = playout_controller_->target_floor_ms();
        po.drift_floor_ms = playout_controller_->drift_floor_ms();
        // 锁死归因观测（tmax/hr 与 max_target_ms 同一 has_u64_media
        // 守卫派生；play_floor 未落地取 0 哨兵，have_play_floor 内部区分）。
        po.playout_state = static_cast<std::uint32_t>(playout_controller_->state());
        po.play_floor_slot = playout_controller_->have_play_floor() ? playout_controller_->play_floor() : 0ull;
        // ah 口径：ah = A − H_slot = frontier − floor(media_frontier/F) − 1
        // （槽单位、向下取整；H 含亚槽余数，槽化有 <1 槽量化误差）。仅 u64 有效：
        // u16 路径 media_frontier≡0，ah 无意义 → 0 哨兵。正常稳态（前沿槽==已接受槽）
        // = −1；>0 = 到达领先内容前沿（锁死最早期指标）。纯诊断，控制律不消费。
        po.arrival_ahead_slots = playout_controller_->has_u64_media()
            ? static_cast<std::int64_t>(playout_controller_->frontier())
                - static_cast<std::int64_t>(playout_controller_->media_frontier()
                    / (frame_count_ != 0 ? frame_count_ : 1u))
                - 1
            : 0;
        po.consecutive_oow = playout_controller_->consecutive_out_of_window();
        po.max_target_slots = playout_controller_->max_target_slots();
        po.target_headroom_slots = playout_controller_->target_headroom_slots();
        po.forward_reanchors = playout_controller_->forward_reanchors();
        po.last_drop_reason = static_cast<std::uint32_t>(playout_controller_->last_drop_reason());
        // observe-only：经 atomic 访问器读（push strand 写、诊断线程跨读）。
        // lead/conceal 复用上面的 lead_ms/conceal_loss_slots，不重复发布。
        po.obs_rate_saturated = playout_controller_->obs_rate_saturated();
        po.obs_late_deficit = playout_controller_->obs_late_deficit();
        if (estimator_ != nullptr) {
            po.arrival_gap_p99_ms = estimator_->estimates().arrival_gap_p99_ms;
        }
        // 重锚"该发生却没发生"只有这两个计数能解释：冷却/闸门压制 vs 已有挂起
        // 请求被丢弃。变化时打一行（冷路径、至多 1/s），避免把原因埋进计数器。
        {
            const auto suppressed = playout_controller_->reanchor_suppressed();
            const auto dropped = playout_controller_->dropped_reanchor_requests();
            if (suppressed != last_reanchor_suppressed_ || dropped != last_reanchor_dropped_) {
                log_debug_fmt("event=client.reanchor_requests suppressed={} suppressed_added={} dropped={} dropped_added={}",
                    suppressed, suppressed - last_reanchor_suppressed_, dropped,
                    dropped - last_reanchor_dropped_);
                last_reanchor_suppressed_ = suppressed;
                last_reanchor_dropped_ = dropped;
            }
        }
        po.last_reanchor_reason =
            static_cast<std::int32_t>(playout_controller_->last_reanchor_reason());
        po.rate_ratio = store_stage_.last_ratio();
        po.bl_ewma_ms = store_stage_.bl_ewma();
        po.rate_integral = store_stage_.integral();
        // target trace（只读）：T 代次把 1s 快照与 TGT_EVAL/TGT_CHG 串起来；
        // rate_state/rate_saturated 是音频侧速率环最近一拍的执行状态。
        po.target_generation = playout_controller_->target_generation();
        po.rate_state = static_cast<std::uint32_t>(store_stage_.rate_state());
        po.rate_saturated = store_stage_.rate_saturated();
        // 最近一次硬动作（DropToTarget）现场：reason/gen/T/lead 同一组读。
        po.last_drop_target_slots = playout_controller_->last_drop_target_slots();
        po.last_drop_target_gen = playout_controller_->last_drop_target_gen();
        po.last_drop_lead_slots = playout_controller_->last_drop_lead_slots();
        po.pull_calls = playback_pull_calls();
        po.pull_frames = playback_pull_frames();
        po.pull_silence_frames = playback_pull_silence_frames();
        po.missing_slots = psv_missing_.load(std::memory_order_relaxed);
        po.marker_slots = psv_marker_.load(std::memory_order_relaxed);
        po.late = psv_late_.load(std::memory_order_relaxed);
        po.out_of_window = psv_oow_.load(std::memory_order_relaxed);
        po.plc_slots = psv_plc_.load(std::memory_order_relaxed);
        po.fill_slots = psv_fill_.load(std::memory_order_relaxed);
        po.plc_fail_slots = psv_plc_fail_.load(std::memory_order_relaxed);
        po.decode_fail_slots = psv_decode_fail_.load(std::memory_order_relaxed);
        po.underrun_ratio = po.pull_frames > 0
            ? static_cast<double>(po.missing_slots
                  * static_cast<std::uint64_t>(frame_count_))
                / static_cast<double>(po.pull_frames)
            : 0.0;
        po.fill_duty = po.pull_frames > 0
            ? static_cast<double>(po.fill_slots
                  * static_cast<std::uint64_t>(frame_count_))
                / static_cast<double>(po.pull_frames)
            : 0.0;
        {
            const auto dec = decoder_ != nullptr
                ? decoder_->take_decode_timing()
                : audio::CodecTimingStats { };
            po.decode_mean_us = dec.mean_us;
            po.decode_p99_us = dec.p99_us;
            po.decode_max_us = dec.max_us;
        }
        // 开播行：**无论是否发生过跳槽**都要出一次。start_lead 在控制器第一次 ready
        // 的 pull（!started_ → started_）时锁存，start_skip 只有"开播即目标深度"需要
        // 前跳时才非 0——正常几何下 skip==0，旧条件 (skip>0) 会把这条行整个吞掉。
        if (!start_skip_logged_ && (po.start_skip_ms > 0.0 || po.start_lead_ms > 0.0)) {
            start_skip_logged_ = true;
            // tgt= 是**开播时实际生效**的动态 T（不是策略初始值）；gen= 是它的代次
            // （可能为 0/初始——尚未发生过实际变更）。init_tgt= 仍保留策略初始目标。
            log_info_fmt("event=client.playout_start play_slot={} skipped_slots={} skipped_ms={:.1f} init_target_slots={} target_slots={} target_generation={}",
                playout_controller_->play_sequence(), playout_controller_->start_skip_slots(),
                static_cast<double>(playout_controller_->start_skip_slots()) * packet_ms,
                playout_controller_->policy().config().initial_target_slots(packet_ms),
                playout_controller_->target_slots(), playout_controller_->target_generation());
        }
        // lead 趋势：锚定后先预热 10 s（启动段从 0 爬到 target，不是漂移）。
        if (playout_controller_->seeded()) {
            const auto now_tp = std::chrono::steady_clock::now();
            if (anchor_at_ == std::chrono::steady_clock::time_point { }) {
                anchor_at_ = now_tp;
            }
            if (now_tp - anchor_at_ >= std::chrono::seconds(10)) {
                lead_trend_.sample(now_tp, po.lead_ms);
            }
        }
    }
    snapshot.lead_trend = lead_trend_.stats();
    const auto age_count = age_count_.load(std::memory_order_relaxed);
    const auto age_sum_ns = age_sum_ns_.load(std::memory_order_relaxed);
    po.playout_age_ms = age_count == 0
        ? 0.0
        : static_cast<double>(age_sum_ns) / static_cast<double>(age_count) / 1.0e6;
    po.playout_age_max_ms = static_cast<double>(age_max_ns_.load(std::memory_order_relaxed)) / 1.0e6;
    po.playout_age_p99_ms = playout_age_p99_ms();
    po.e2e_ms = po.anchored ? po.playout_age_ms + endpoint_ms : 0.0;
    age_sum_ns_.store(0, std::memory_order_relaxed);
    age_count_.store(0, std::memory_order_relaxed);
    age_max_ns_.store(0, std::memory_order_relaxed);
    for (auto& bucket : age_hist_) {
        bucket.store(0, std::memory_order_relaxed);
    }

    // ---- 目标水位的决策输入 ----
    auto& pd = snapshot.playout_decision;
    {
        const auto target_mode = resolve_playout_target_mode(config_);
        pd.adaptive = !target_mode.fixed;
        pd.fixed_target_ms = target_mode.fixed_ms;
    }
    pd.geometric_floor_slots = applied_geometric_floor_slots_.load(std::memory_order_relaxed);
    if (estimator_ != nullptr) {
        const auto estimates = estimator_->estimates();
        pd.tail_p99_ms = estimates.tail_p99_ms;
        pd.tail_samples = estimates.tail_samples;
        pd.stall_events = estimates.stall_events;
        pd.stall_peak_ms = estimates.stall_peak_ms;
        pd.last_stall_gap_ms = estimates.last_stall_gap_ms;
        pd.arrival_interval_ms = estimates.arrival_interval_ms;
    }

    snapshot.playback.pull_calls = playback_pull_calls();
    snapshot.playback.pull_frames = playback_pull_frames();
    snapshot.playback.pull_silence_frames = playback_pull_silence_frames();
    snapshot.playback.format_stage_overflows = playback_format_overflow_.load(std::memory_order_relaxed);

    snapshot.stream = playback_ ? playback_->stream_info() : audio::AudioStreamInfo { };

    {
        const audio::AudioStreamInfo& si = snapshot.stream;
        auto& se = snapshot.stream_ex;
        se.engine_period_frames = si.engine_period_frames;
        se.engine_period_min_frames = si.engine_period_min_frames;
        se.engine_period_max_frames = si.engine_period_max_frames;
        se.engine_period_default_frames = si.engine_period_default_frames;
        se.engine_period_fundamental_frames = si.engine_period_fundamental_frames;
        se.engine_resampling = si.engine_resampling;
        se.mix_sample_rate = si.mix_sample_rate;
        se.mix_channels = si.mix_channels;
        se.endpoint_latency_ns = si.endpoint_latency_ns;

        // ---- 延迟账本：解码 / 存店等待 / 端点缓冲互不重叠 ----
        {
            auto& ledger = snapshot.ledger;
            ledger.clear();
            const double decode_ms = po.decode_mean_us / 1000.0;
            ledger.add_info("dec", decode_ms);
            const double age_ms = po.playout_age_ms;
            ledger.add("store", std::max(0.0, age_ms - decode_ms));
            ledger.add("ep", endpoint_ms);
            // e2e 与这些段来自同一组派生值，不是独立总延迟测量；保留默认
            // total_measured=false，让 tot=sum，避免恒成立的“校验”掩盖漏埋点。
        }
        se.clock_position_ticks = si.clock_position_ticks;
        se.clock_frequency_hz = si.clock_frequency_hz;
        se.buffer_size_frames = si.buffer_size_frames;
        se.output_buffering_frames = si.output_buffering_frames;

        auto& pe = snapshot.playback_ex;
        pe.stale_events_dropped = playback_ != nullptr ? playback_->stale_events_dropped() : 0;
        pe.empty_event_skips = si.empty_event_skips;
        pe.catchup_frames = si.catchup_frames;
        pe.catchup_frames_max = si.catchup_frames_max;
        pe.callback_frames = last_callback_frames_.load(std::memory_order_relaxed);
        pe.sample_rate_adjusted = si.sample_rate != 0
            && connect_result_.audio_format.sample_rate != 0
            && si.sample_rate != connect_result_.audio_format.sample_rate;
        pe.callback_cost_ns = si.callback_cost_ns;
        pe.callback_cost_max_ns = si.callback_cost_max_ns;
        pe.callback_overruns = si.callback_overruns;

        auto& ne = snapshot.net_ex;
        ne.rx_consecutive_errors = snapshot.net.transport.rx_consecutive_errors;
        ne.rx_last_error_code = snapshot.net.transport.rx_last_error_code;
        ne.udp_address_from_sentinel = false;
        ne.udp_family = static_cast<std::int32_t>(connect_result_.udp_family);
        ne.learned_peer_endpoint.clear();
        if (const auto learned = learned_peer_endpoint()) {
            ne.learned_peer_endpoint = learned->address().to_string() + ":"
                + std::to_string(learned->port());
        }

        auto& rf = snapshot.remote;
        rf.sample_rate = connect_result_.audio_format.sample_rate;
        rf.channels = connect_result_.audio_format.channels;
        rf.encoding = static_cast<std::int32_t>(connect_result_.audio_format.encoding);
        const auto& fmt = connect_result_.audio_format;
        // PCM 的线上码率 = 字节率 × 8；Opus 只有服务端回传的编码码率是真值
        // （用 PCM 等价字节率展示会给出一个实际没在用的数字）。
        if (connect_result_.codec == audio::MediaCodecKind::Opus) {
            rf.bitrate_kbps = connect_result_.opus_bitrate_kbps;
        } else {
            rf.bitrate_kbps = fmt.sample_rate != 0
                ? static_cast<std::uint32_t>(fmt.bytes_per_sample() * fmt.channels
                      * fmt.sample_rate * 8 / 1000)
                : 0;
        }
        rf.frame_count = connect_result_.frame_count;
    }
    return snapshot;
}

} // namespace aqua::runtime
