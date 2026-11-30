#include "aqua/runtime/client_runtime.h"
#include "aqua/runtime/timeline_jump.h"
#include "aqua/audio/audio_format.h"
#include "aqua/audio/playback/playout/playout_config.h"
#include "aqua/audio/playback/playout/playout_policy.h"

#include "aqua/config/diagnostics_config.h"
#include "aqua/logger/logger.h"
#include "aqua/session/stream_profile.h"
#include "aqua/net/address/address_utils.h"
#include "aqua/config/control_config.h"
#include "aqua/net/net_error.h"
#include "aqua/config/network_config.h"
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

// 音频收包唯一入口（UDP 接收 strand）的"帧 → 播放窗口"路径。TCP 只承载控制面。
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

} // namespace

ClientRuntime::ClientRuntime(asio::io_context& ioc, const ClientRuntimeConfig& config)
    : config_(config)
    , control_()
    , udp_(ioc)
    , rate_control_active_(config.playout_rate_control)
    , callback_gate_(std::make_shared<CallbackGate>(this))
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
            log_warn_fmt("event=client.fixed_target_startup_ignored fixed_target_ms={:g} startup_target_ms={:g} note=\"fixed target mode does not use the startup target; it only applies to the adaptive starting target\"",
                target_mode.fixed_ms, config_.playout_startup_target_ms);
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
    if (config_.heartbeat_handshake_interval <= std::chrono::milliseconds(0)) {
        log_error_fmt("event=client.config_rejected reason=invalid_heartbeat_interval heartbeat_handshake_interval_ms={}",
            config_.heartbeat_handshake_interval.count());
        return fail("心跳间隔无效");
    }

    const auto pb_requested = config_.playback.route.endpoint_request();
    log_debug_fmt("event=client.config server={} client_name=\"{}\" capacity_ms={:g} startup_target_ms={:g} heartbeat_handshake_interval_ms={} playback_route={} output_device=\"{}\" device_buffer_frames={} playback_low_latency={} prefer_current={}",
        aqua::net::format_host_port(config_.server_ip, config_.server_port), aqua::log_quote(config_.client_name),
        config_.playout_capacity_ms, config_.playout_startup_target_ms,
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
    const auto profile = connect_result_.profile();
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
        // F 换算成槽。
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

    // ---- 数据面：音频恒走 UDP ----
    // 控制面恒为 TCP（只承载信令）；音频只有 UDP 一条通道（分片 + 播放窗口掩盖
    // 丢包），"帧 → 播放窗口"helper 只有这一份，marker / 解码 / 几何校验不分叉。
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
    if (state_.load(std::memory_order_acquire) == RuntimeState::Running) {
        // AAudio RT 兜底只锁存错误，平台不保证随后再发 error callback；控制线程
        // 每拍领取一次，避免 pending fence 永久阻止 silent-death/错误恢复。
        (void)playback_->dispatch_pending_error();
        flagged = flagged || playback_device_error_pending_.load(std::memory_order_acquire);
    }
    // 静默死流兜底：PlaybackState 认为 Running 但 backend 已停止消费
    // （如回调线程因未投递的错误退出）。播放窗口只进不出会被打满且永久静音，
    // 与设备错误同等对待，走同一 restart 事务（受重试预算约束）。
    const bool silent_death = !flagged
        && playback_->state() == audio::PlaybackState::Running
        && !playback_->is_running()
        && !playback_->has_pending_error();
    if (silent_death && !playback_silent_death_pending_
        && last_audio_error() == audio::AudioError::None) {
        // backend 停止消费与错误事件投递不是同一原子动作。首拍只建立握手，
        // 让当前 generation 的真实错误先进入 latch/恢复路径；下一拍仍无错误
        // 且后端没有 pending fence 时，才认定为真正的 silent death。
        playback_silent_death_pending_ = true;
        log_info("event=client.recovery_deferred reason=awaiting_error_event");
        return;
    }
    playback_silent_death_pending_ = false;
    if (!flagged && !silent_death) {
        return;
    }

    const bool had_flag = playback_device_error_pending_.exchange(false, std::memory_order_acq_rel);
    // 仅会话运行中恢复：Stopping/Stopped/Degraded 交给既有终止路径。
    if (state_.load(std::memory_order_acquire) != RuntimeState::Running) {
        playback_silent_death_pending_ = false;
        return;
    }
    if (!playback_) {
        return;
    }
    // 锁内双检查：既无标志也不再处于死流状态（可能已被并发恢复），则无事可做。
    if (!had_flag
        && (playback_->state() != audio::PlaybackState::Running
            || playback_->is_running() || playback_->has_pending_error())) {
        return;
    }
    // 旧流的迟到错误：设备错误往往由 backend 的错误线程**异步**投递，可能在我
    // 们已经完成切换/恢复之后才到（典型：手动从蓝牙切到扬声器，蓝牙流的
    // Disconnected 晚一步）。此时新流健康，再 restart 一次只会制造静音窗口、
    // 消耗 10s/3 次的重试预算，甚至把会话带进 Fatal（用户观感：换个设备结果
    // 整条连接断了）。真正的"正在用的设备出事"一定伴随后端停止消费
    // （is_running() == false），因此不会误吞真阳性。
    if (had_flag && playback_->state() == audio::PlaybackState::Running
        && playback_->is_running() && !playback_->has_pending_error()) {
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

} // namespace aqua::runtime
