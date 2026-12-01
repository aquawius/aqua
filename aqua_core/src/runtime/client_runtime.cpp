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
    // 契约：启动失败返回 false、写 start_error_、回 Stopped。start_impl() 里
    // 有多处可能抛的分配（PacketStore/PlayoutController/PlaybackManager 的构造、
    // 配置拷贝、格式化），异常穿透会把对象留在 Starting 且让 bool API 失效
    // （C API 侧有兜底，CLI/GUI 没有）。先回滚再记日志：日志也可能抛。
    try {
        return start_impl();
    } catch (const std::exception& e) {
        const char* what = e.what(); // noexcept
        {
            std::lock_guard lock(lifecycle_mutex_);
            stop_locked();
            try {
                start_error_ = std::string("启动异常：") + (what != nullptr ? what : "unknown");
            } catch (...) {
            }
        }
        try {
            log_error_fmt("event=client.start_failed reason=exception err=\"{}\"",
                aqua::log_quote(what != nullptr ? what : "unknown"));
        } catch (...) {
        }
        return false;
    } catch (...) {
        {
            std::lock_guard lock(lifecycle_mutex_);
            stop_locked();
            try {
                start_error_ = "启动异常：unknown";
            } catch (...) {
            }
        }
        try {
            log_error("event=client.start_failed reason=unknown_exception");
        } catch (...) {
        }
        return false;
    }
}

bool ClientRuntime::start_impl()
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
        if (const auto started = udp_.start_receive(expected_payload_bytes, [playout_controller = playout_controller_, payload_type, drop_basis_points = drop_basis_points_, injected = injected_drops_, push_gate = push_gate_, receive_lifetime = receive_lifetime_gate_, packet_trace = config_.playout_packet_trace](std::uint64_t sequence, std::uint64_t media_frame, std::uint32_t timestamp, std::uint32_t ssrc, std::span<const std::byte> payload) {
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
                        playout_controller.get(), payload_type, drop_basis_points, injected); }, exact_payload, connect_result_.ssrc, payload_type); !started) {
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
    auto playback_start = playback_->start(pb_cfg, [this](std::span<std::byte> output) noexcept { return pull_playback(output); }, [gate = callback_gate_](const audio::AudioStreamEvent& event) noexcept { gate->invoke([event](ClientRuntime& owner) noexcept {
                                                                                                                                                                                                                owner.on_playback_event(event);
                                                                                                                                                                                                            }); });
    if (!playback_start && pb_cfg.route.is_pinned()) {
        // 起步指定设备失效（连接间隙被拔 / 格式不兼容）：回退系统默认重试
        // 一次（"永不主动静音"），连接不因此失败；回退成功后补装 sticky 意图，
        // 使 auto_return 与诊断与运行期 fallback 一致（否则永不自动切回）。
        const auto pinned_id = *pb_cfg.route.device;
        log_warn_fmt("event=client.playback_device_fallback device=\"{}\" error={} fallback=system",
            aqua::log_quote(pinned_id.value()), audio::audio_error_name(playback_start.error()));
        pb_cfg.route = audio::AudioRoute::follow_system();
        playback_start = playback_->start(pb_cfg, [this](std::span<std::byte> output) noexcept { return pull_playback(output); }, [gate = callback_gate_](const audio::AudioStreamEvent& event) noexcept { gate->invoke([event](ClientRuntime& owner) noexcept {
                                                                                                                                                                                                               owner.on_playback_event(event);
                                                                                                                                                                                                           }); });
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
        // start() 全程持 lifecycle_mutex_，这里必须用 _locked 版本。
        sync_geometric_floor_locked();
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

} // namespace aqua::runtime
