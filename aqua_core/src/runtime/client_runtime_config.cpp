#include "aqua/runtime/client_runtime_config.h"

#include "aqua/audio/playback/playout/playout_policy.h"
#include "aqua/audio/playback/playout/stream_resampler.h"
#include "aqua/logger/logger.h"
#include "aqua/net/address/address_utils.h"
#include "aqua/net/address/ip_family.h"
#include "aqua/net/udp/packet_duration.h"

#include <algorithm>
#include <cmath>
#include <exception>
#include <format>
#include <optional>
#include <string>

namespace aqua::runtime {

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

// client_name 会被写进服务端日志，也决定日志里的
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

// start()/connect 之前把当前暴露的 playout 数值旋钮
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
            "(--fixed-target-ms > 0): the fixed target "
            "skips every adaptive evaluation, so the floor would never be evaluated"
        };
    }
    if (const auto error = require_finite(
            "playout_stall_peak_cap_ms", config.playout_stall_peak_cap_ms)) {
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

// 见 client_runtime_config.h：stall 门毫秒口径是唯一输入。auto 的 15ms 地板只在
// 这里合成一次；JitterEstimator 只收最终毫秒门，不在组件内部重新推导。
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
    if (config.estimator_stall_threshold_ms >= 0.0) {
        return config.estimator_stall_threshold_ms > 0.0
            ? aqua::audio::EstimatorStallGateSource::Exact
            : aqua::audio::EstimatorStallGateSource::Disabled;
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

// 见 client_runtime_config.h：毫秒字段是唯一口径。策略默认值从 PlayoutPolicyConfig
// 自身取（44ms），不在 runtime 再写一份字面量。
double resolve_playout_stall_cap_ms(const ClientRuntimeConfig& config, double /*packet_ms*/) noexcept
{
    if (config.playout_stall_peak_cap_ms >= 0.0) {
        return config.playout_stall_peak_cap_ms;
    }
    return audio::PlayoutPolicyConfig { }.stall_cap_ms;
}

// 手工 target 硬下限与固定 target 的合法性由 Core 守，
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
    // 固定 target 只由毫秒字段决定；0 或负值都表示自适应。
    if (config.playout_fixed_target_ms > 0.0 && std::isfinite(config.playout_fixed_target_ms)) {
        mode.fixed = true;
        mode.fixed_ms = config.playout_fixed_target_ms;
    }
    if (mode.fixed) {
        // 这两个旋钮只服务自适应评估/起步抬升；固定毫秒模式下没有评估、也不抬起步，
        // 显式配置了却在暗中失效是最糟的体验，启动期各警告一次。
        mode.startup_target_ignored = config.startup_target_explicit;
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
        return geometry; // 自适应：槽数由起步逻辑处理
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

} // namespace aqua::runtime
