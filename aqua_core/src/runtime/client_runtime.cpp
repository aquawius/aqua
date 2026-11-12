#include "aqua/runtime/client_runtime.h"
#include "aqua/audio/buffer/buffer_config.h"

#include "aqua/logger/logger.h"
#include "aqua/session/stream_profile.h"
#include "aqua/net/address/address_utils.h"
#include "aqua/net/address/ip_family.h"
#include "aqua/net/control/control_config.h"
#include "aqua/net/net_error.h"
#include "aqua/net/udp/udp_config.h"

#include <algorithm>
#include <cstring>
#include <exception>
#include <format>
#include <limits>
#include <system_error>
#include <utility>

// 控制面（push strand / 控制线程）日志开关：默认关闭。开启后本编译单元的
// 决策与判定日志会同步打 spdlog；仅开发期使用。
// 边界：运行在 push strand / 控制线程上的决策与判定；RT 音频回调与 JitterBuffer
// pull() 的日志归 AQUA_CLIENT_RT_DEBUG_LOG。点位全表见
// aqua_core/doc/modules/observability.md。
#ifndef AQUA_CLIENT_JB_TARGET_CONTROL_DEBUG_LOG
#define AQUA_CLIENT_JB_TARGET_CONTROL_DEBUG_LOG 0
#endif

namespace aqua::runtime {

namespace {

// 单调时钟（ns）。只用于测量"到达 → 播放"的等待时长，不参与控制律。
[[nodiscard]] std::uint64_t steady_now_ns() noexcept
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// 两路传输（UDP 接收 strand / TCP 接收线程）共用的"帧 → JitterBuffer"路径。
// 只依赖传入的指针与 span，不碰 ClientRuntime 成员：调用方按值捕获这些依赖，
// 保证回调生命周期内不产生悬空访问。marker / 解码 / 几何校验只有这一份。
// 确定性丢弃判据：splitmix32 把序号打散，无锁、无状态，同一 F 与比例两次运行
// 丢的包完全相同（便于对账）。返回 true 表示"这一包被测试注入丢弃"。
bool should_inject_drop(std::uint64_t sequence, std::uint32_t ppm) noexcept
{
    std::uint32_t x = static_cast<std::uint32_t>(sequence) + 0x9E3779B9u;
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return (x % 10000u) < ppm;
}

void push_received_frame(std::uint64_t sequence, std::span<const std::byte> payload,
    audio::JitterBuffer* jb, audio::MediaDecoder* decoder, std::uint32_t frame_count,
    std::span<const std::byte> silence, std::uint64_t arrival_ns,
    net::PacketStoreAudit* audit, audio::PlayoutController* playout_check,
    audio::PlayoutController* playout_store, std::uint32_t drop_ppm,
    std::atomic<std::uint64_t>* injected_drops) noexcept
{
    // --drop-audio-percent（测试专用）：先判零，关闭时零开销。
    // **注入点故意放在这里**（arrival_observer_ 之后）：estimator 已经看见这个包，
    // 自适应 target 不会因为注入而抬高。目的只是隔离"播放侧对缺口的反应"，
    // 不等价于真实丢包（真实丢包对 estimator 是可见的）。
    if (drop_ppm != 0) {
        if (!payload.empty() && should_inject_drop(sequence, drop_ppm)) {
            if (injected_drops != nullptr) {
                injected_drops->fetch_add(1, std::memory_order_relaxed);
            }
            return;
        }
    }
    // --playout-store：store 是唯一持时窗口，包只进 controller，不进 JB。
    if (playout_store != nullptr) {
        (void)playout_store->push(static_cast<std::uint16_t>(sequence & 0xFFFFu),
            payload.empty() ? net::kRtpPayloadTypeTimelineMarker : net::kRtpPayloadTypePcm,
            payload, arrival_ns);
        return;
    }
    // 播放侧对账（默认关闭）：把同一个包也交给 store，供 pull 侧按序号比对。
    if (playout_check != nullptr && !payload.empty()) {
        (void)playout_check->push(static_cast<std::uint16_t>(sequence & 0xFFFFu),
            net::kRtpPayloadTypePcm, payload, arrival_ns);
    }
    // 影子对账（默认关闭）：把同一个包再交给 PacketStore 并逐字节比对。
    // 它不参与下面的任何决定，也不改变播放结果。
    if (audit != nullptr) {
        audit->observe(static_cast<std::uint16_t>(sequence & 0xFFFFu),
            payload.empty() ? net::kRtpPayloadTypeTimelineMarker : net::kRtpPayloadTypePcm,
            payload, sequence, arrival_ns);
    }
    // 零负载时间线标记（PT 98）：源这一刻没有产生样本。写成静音槽并让播放头
    // 正常前进——不欠载、不 conceal、不抬 target（S6）。
    if (payload.empty()) {
        (void)jb->push(audio::AudioFrame { sequence, frame_count, silence }, arrival_ns);
        return;
    }
    const auto pcm = decoder->decode(payload, frame_count);
    if (pcm.empty()) {
        return; // 几何不符：JB 只接受与 F 完全匹配的帧
    }
    (void)jb->push(audio::AudioFrame { sequence, frame_count, pcm }, arrival_ns);
}

} // namespace

namespace {

    // push strand 事件日志的节流状态（#7 reject / #9 reanchor 共用模式）：
    // 首次即时，之后每秒最多一行；行内给出与上次打印之间的增量（累计计数器
    // 的差分）。只在 arrival observer（push strand）内读写，无并发。
    struct JbRejectLogState {
        std::uint64_t late = 0;
        std::uint64_t busy = 0;
        std::uint64_t invalid = 0;
        std::uint64_t sanity = 0;
        std::int64_t last_log_ns = 0;
        bool logged = false;
    };

    // reanchor 应用事件的节流状态（#9）：每次重锚定都意味着扔掉
    // 一批已缓存音频（可闻断裂），值得一行 warn；风暴期按秒汇总次数，
    // 不逐次刷屏。同样只在 arrival observer 内读写。
    struct ReanchorLogState {
        std::uint64_t count = 0;
        std::int64_t last_log_ns = 0;
        bool logged = false;
    };

    // push strand 事件节流周期（reject #7 门内日志与 reanchor #9 无门日志共用）。
    constexpr std::int64_t kJbRejectLogIntervalNs
        = static_cast<std::int64_t>(config::JB_CONTROL_LOG_REJECT_INTERVAL_MS * 1'000'000.0);

} // namespace

ClientRuntime::ClientRuntime(asio::io_context& ioc, const ClientRuntimeConfig& config)
    : config_(config)
    , ioc_(ioc)
    , device_event_timer_(ioc)
    , control_()
    , udp_(ioc)
    , callback_gate_(std::make_shared<CallbackGate>(this))
{
    log_debug("ClientRuntime instance created");
}

ClientRuntime::~ClientRuntime()
{
    stop();
    if (callback_gate_) {
        callback_gate_->detach();
    }
}

bool ClientRuntime::enter_starting() noexcept
{
    RuntimeState expected = RuntimeState::Created;
    const bool entered = state_.compare_exchange_strong(expected, RuntimeState::Starting,
        std::memory_order_acq_rel, std::memory_order_acquire);
    if (entered) {
        log_debug("ClientRuntime state: Created -> Starting");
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
            log_debug("ClientRuntime state: -> Stopping");
            return true;
        }
    }
}

void ClientRuntime::enter_stopped() noexcept
{
    state_.store(RuntimeState::Stopped, std::memory_order_release);
    log_debug("ClientRuntime state: -> Stopped");
}

// 见 client_runtime.h 的说明：rpc_ip 既是控制面目标，也是 sentinel 回落时数据面的
// 拨号目标，因此必须是**具体**的 IP 字面量（INV-8）。C API / JNI 也走这里。
std::optional<std::string> validate_client_endpoint(const ClientRuntimeConfig& config)
{
    if (config.rpc_port == 0) {
        return std::string { "rpc_port must be > 0" };
    }
    asio::ip::address address { };
    try {
        address = ::aqua::net::parse_ip_address(config.rpc_ip);
    } catch (const std::exception& e) {
        return std::format("rpc_ip '{}' is not a valid IP literal - {}", config.rpc_ip,
            format_exception_message(e));
    }
    if (address.is_unspecified()) {
        return std::format("rpc_ip '{}' must be a concrete reachable IP, not a wildcard: it is both "
                           "the control-plane target and the data-plane dial target when the server "
                           "sends a wildcard sentinel",
            config.rpc_ip);
    }
    if (!::aqua::net::is_native_family(address, ::aqua::net::effective_family(address))) {
        return std::format("rpc_ip '{}' is a v4-mapped IPv6 literal; write it as a plain IPv4 address",
            config.rpc_ip);
    }
    // link-local 必须带 zone：缺了它连控制面都拨不通（内核对无 scope 的 link-local 一律 EINVAL），
    // 更没有 zone 可以借给数据面。这条与 ServerRuntime 的数据面 bind 校验对称，
    // 也兑现 modules/address.md 的"两端都缺 zone 就报明确错误"。
    if (const auto scoped = ::aqua::net::apply_link_local_scope(config.rpc_ip, config.rpc_ip);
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

bool ClientRuntime::start()
{
    std::lock_guard lock(lifecycle_mutex_);
    if (!enter_starting()) {
        return false;
    }
    // 端点配置是最先生效的前提：没有合法端点，后面的设备/资源副作用都不该发生。
    if (const auto endpoint_error = validate_client_endpoint(config_)) {
        log_error_fmt("ClientRuntime: invalid endpoint configuration - {}", *endpoint_error);
        stop_locked();
        return false;
    }
    if (const auto identity_error = validate_client_identity(config_)) {
        log_error_fmt("ClientRuntime: invalid client identity - {}", *identity_error);
        stop_locked();
        return false;
    }
    if (config_.jb_capacity_slots != 0
        && (config_.jb_capacity_slots < config::JB_MIN_CAPACITY_SLOTS
            || config_.jb_capacity_slots > config::JB_MAX_CAPACITY_SLOTS)) {
        log_error_fmt("ClientRuntime: jb_capacity_slots must be {}..{}",
            config::JB_MIN_CAPACITY_SLOTS, config::JB_MAX_CAPACITY_SLOTS);
        stop_locked();
        return false;
    }

    if (config_.heartbeat_handshake_interval <= std::chrono::milliseconds(0)) {
        log_error_fmt("ClientRuntime: invalid configuration: heartbeat_handshake_interval={}ms must be > 0",
            config_.heartbeat_handshake_interval.count());
        stop_locked();
        return false;
    }

    const auto pb_requested = config_.playback.route.endpoint_request();
    log_debug_fmt("ClientRuntime config: server={} client_name='{}' jb_capacity={} heartbeat_handshake_interval={}ms playback_route={} playback_device={} playback_buffer_frames={} playback_low_latency={} prefer_current={}",
        aqua::net::format_host_port(config_.rpc_ip, config_.rpc_port), config_.client_name, config_.jb_capacity_slots,
        config_.heartbeat_handshake_interval.count(),
        audio::audio_route_authority_name(config_.playback.route.authority),
        pb_requested ? pb_requested->value() : std::string("system"),
        config_.playback.frames_per_buffer,
        config_.playback.low_latency,
        config_.playback_prefer_current);

    device_mgr_ = audio::create_device_manager();
    if (!device_mgr_) {
        log_error("ClientRuntime: audio device manager is unavailable on this platform");
        stop_locked();
        return false;
    }
    playback_ = std::make_unique<audio::PlaybackManager>(*device_mgr_);
    if (!playback_->available()) {
        log_error("ClientRuntime: audio playback backend is unavailable on this platform");
        stop_locked();
        return false;
    }

    connect_result_ = { };
    log_info_fmt("ClientRuntime: connecting to control plane {}",
        aqua::net::format_host_port(config_.rpc_ip, config_.rpc_port));
    if (!control_.connect_to_server(config_.rpc_ip, config_.rpc_port)) {
        log_error_fmt("ClientRuntime: control-plane connection to {} failed",
            aqua::net::format_host_port(config_.rpc_ip, config_.rpc_port));
        stop_locked();
        return false;
    }
    net::ControlClient::StreamPreference preference;
    preference.codec = config_.request_codec; // optional<MediaCodecKind> 原样传递
    preference.packet_us = config_.request_packet_us;
    preference.opus_bitrate_kbps = config_.request_opus_bitrate_kbps;
    const auto handshake = control_.connect(
        config_.client_name, /*capabilities*/ 0, preference);
    if (!handshake) {
        log_error_fmt("ClientRuntime: control-plane handshake failed: {}",
            net::control_client_error_name(handshake.error()));
        stop_locked();
        return false;
    }
    connect_result_ = *handshake;
    if (!connect_result_.is_valid()) {
        log_error_fmt("ClientRuntime: control-plane connection to {} failed",
            aqua::net::format_host_port(config_.rpc_ip, config_.rpc_port));
        stop_locked();
        return false;
    }

    // 会话 codec 由服务端一次运行决定；客户端不支持就明确失败（不静默降级，D12）。
    // S7 之前只有 PCM 实现。
    const session::StreamProfile profile {
        connect_result_.audio_format, connect_result_.codec, connect_result_.frame_count,
        connect_result_.timeline_filler,
    };
    if (!profile.is_valid()) {
        log_error_fmt("ClientRuntime: server announced an invalid stream profile "
                      "(codec={} F={} {}ch/{}Hz)",
            audio::media_codec_kind_name(connect_result_.codec), connect_result_.frame_count,
            connect_result_.audio_format.channels, connect_result_.audio_format.sample_rate);
        stop_locked();
        return false;
    }
    // PCM 定长（精确校验）；Opus 变长（只校验上限）。
    const bool exact_payload = connect_result_.codec == audio::MediaCodecKind::Pcm;
    const auto expected_payload_bytes = exact_payload
        ? connect_result_.audio_format.bytes_for_frames(connect_result_.frame_count)
        : aqua::config::UDP_AUDIO_PAYLOAD_BYTES;
    if (expected_payload_bytes == 0) {
        log_error("ClientRuntime: remote frame geometry overflows");
        stop_locked();
        return false;
    }

    log_debug_fmt("ClientRuntime: validated remote stream geometry: payload_bytes={} jb_capacity={}",
        expected_payload_bytes, resolved_capacity_slots_);
    // proto keepalive 探活（Connect 成功后立即启动）：控制面死亡或会话失效
    // 即 Degraded（supervision 观察到后 stop + 退出），不重试。
    control_.start_keepalive(connect_result_.session_id, config::CONTROL_KEEPALIVE_INTERVAL,
        [gate = callback_gate_](net::ControlClient::KeepaliveStatus status) noexcept {
            gate->invoke([status](ClientRuntime& owner) noexcept {
                owner.on_control_plane_dead(status);
            });
        });
    if (!setup_playback(connect_result_.audio_format, connect_result_.frame_count)) {
        log_error("ClientRuntime: failed to create playback/JitterBuffer pipeline");
        stop_locked();
        return false;
    }
    log_debug_fmt("ClientRuntime playback/JitterBuffer pipeline ready: frame_count={} frame_bytes={} jb_slots={}",
        frame_count_, frame_bytes_, resolved_capacity_slots_);

    // ---- 数据面：两种传输，二选一 ----
    // 控制面恒为 TCP；这里只选音频走哪条通道。两条路径共用同一个"帧 → JB"helper，
    // 因此 marker / 解码 / 几何校验的语义不会分叉。
    if (config_.media_transport == MediaTransportKind::Tcp) {
        log_debug_fmt("ClientRuntime: media transport=tcp, control endpoint {}:{}",
            config_.rpc_ip, config_.rpc_port);
        if (config_.udp_force_port) {
            log_warn("ClientRuntime: --udp-force-port is meaningless on the TCP media transport");
        }
        const auto subscribed = tcp_media_.subscribe(
            config_.rpc_ip, config_.rpc_port, connect_result_.session_id);
        if (!subscribed) {
            log_error_fmt("ClientRuntime: failed to open TCP media channel: {}",
                net::tcp_media_error_name(subscribed.error()));
            stop_locked();
            return false;
        }
        if (const auto started = tcp_media_.start(
                [gate = callback_gate_, jb = jb_, decoder = decoder_.get(), arrival = &arrival_observer_,
                    audit = packet_store_audit_.get(), playout_check = playout_check_.get(),
                    playout_store = playout_store_.get(),
                    drop_ppm = drop_ppm_, injected = &injected_drops_,
                    frame_count = frame_count_,
                    silence = std::span<const std::byte>(silence_slot_.data(), silence_slot_.size())](
                    const net::TcpMediaClient::FrameInfo& info,
                    std::span<const std::byte> payload) {
                    // 先喂观测链（estimator → controller → target），再入 JB：
                    // 与 UDP 路径的先后关系一致。
                    if (arrival != nullptr && *arrival) {
                        (*arrival)(info.raw_sequence,
                            info.timestamp, info.ssrc, info.arrival_ns);
                    }
                    push_received_frame(info.extended_sequence, payload, jb.get(), decoder, frame_count, silence,
                        steady_now_ns(), audit, playout_check, playout_store, drop_ppm, injected);
                    const auto rejected = jb->take_reanchor_sanity_rejections();
                    if (rejected != 0) {
                        gate->invoke([rejected](ClientRuntime& owner) noexcept {
                            owner.on_reanchor_sanity_failure(rejected);
                        });
                    }
                });
            !started) {
            log_error_fmt("ClientRuntime: failed to start TCP media reader: {}",
                net::tcp_media_error_name(started.error()));
            stop_locked();
            return false;
        }
        // TCP 没有 UDP 数据面：heartbeat 与"从首包学 endpoint"都不适用，
        // 存活由控制面 keepalive + TCP 连接本身负责。
        log_debug("ClientRuntime TCP media channel started");
    } else {
        const auto effective_udp_port = config_.udp_force_port.value_or(connect_result_.udp_port);
        if (config_.udp_force_port) {
            log_info_fmt("ClientRuntime: overriding Server-advertised UDP port {} with forced port {}",
                connect_result_.udp_port, *config_.udp_force_port);
        }
        if (const auto remote = udp_.set_remote(connect_result_.udp_address, effective_udp_port);
            !remote) {
            log_error_fmt("ClientRuntime: failed to configure UDP remote {}: {}",
                aqua::net::format_host_port(connect_result_.udp_address, effective_udp_port),
                aqua::net::net_error_name(remote.error()));
            stop_locked();
            return false;
        }

        log_debug_fmt("ClientRuntime: starting UDP receive, expected payload={} bytes", expected_payload_bytes);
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
        if (const auto started = udp_.start_receive(expected_payload_bytes,
                [gate = callback_gate_, jb = jb_, decoder = decoder_.get(),
                    frame_count = frame_count_,
                    audit = packet_store_audit_.get(), playout_check = playout_check_.get(),
                    playout_store = playout_store_.get(),
                    drop_ppm = drop_ppm_, injected = &injected_drops_,
                    silence = std::span<const std::byte>(silence_slot_.data(), silence_slot_.size())](
                    std::uint64_t sequence, std::span<const std::byte> payload) {
                    push_received_frame(sequence, payload, jb.get(), decoder, frame_count, silence,
                        steady_now_ns(), audit, playout_check, playout_store, drop_ppm, injected);
                    const auto rejected = jb->take_reanchor_sanity_rejections();
                    if (rejected != 0) {
                        gate->invoke([rejected](ClientRuntime& owner) noexcept {
                            owner.on_reanchor_sanity_failure(rejected);
                        });
                    }
                },
                exact_payload);
            !started) {
            log_error_fmt("ClientRuntime: failed to start UDP receive loop: {}",
                aqua::net::net_error_name(started.error()));
            stop_locked();
            return false;
        }
        log_debug("ClientRuntime UDP receive loop started");
        log_debug_fmt("ClientRuntime: starting heartbeat, handshake interval={}ms",
            config_.heartbeat_handshake_interval.count());
        if (!udp_.start_heartbeat(connect_result_.session_id, config_.heartbeat_handshake_interval,
                [gate = callback_gate_](std::uint32_t misses) noexcept {
                    gate->invoke([misses](ClientRuntime& owner) noexcept {
                        owner.on_network_liveness_failure(misses);
                    });
                })) {
            log_error("ClientRuntime: failed to start heartbeat");
            stop_locked();
            return false;
        }
        log_debug("ClientRuntime heartbeat started");
    }

    auto pb_cfg = config_.playback;
    pb_cfg.format = playback_endpoint_format_;
    // 路由起步（连接属性）：prefer_current（C API `playback_prefer_current`；安卓侧恒 false）。
    playback_->set_prefer_current_on_start(config_.playback_prefer_current);
    auto playback_start = playback_->start(pb_cfg, [this](std::span<std::byte> output) noexcept { return pull_playback(output); }, [this](const audio::AudioStreamEvent& event) noexcept { on_playback_event(event); });
    if (!playback_start && pb_cfg.route.is_pinned()) {
        // 起步指定设备失效（连接间隙被拔 / 格式不兼容）：回退系统默认重试
        // 一次（"永不主动静音"），连接不因此失败；回退成功后补装 sticky 意图，
        // 使 auto_return 与诊断与运行期 fallback 一致（否则永不自动切回）。
        const auto pinned_id = *pb_cfg.route.device;
        log_warn_fmt("ClientRuntime: initial playback device '{}' failed ({}), falling back to system default",
            pinned_id.value(), audio::audio_error_name(playback_start.error()));
        pb_cfg.route = audio::AudioRoute::follow_system();
        playback_start = playback_->start(pb_cfg, [this](std::span<std::byte> output) noexcept { return pull_playback(output); }, [this](const audio::AudioStreamEvent& event) noexcept { on_playback_event(event); });
        if (playback_start) {
            playback_->adopt_user_intent(pinned_id);
        }
    }
    if (!playback_start) {
        log_error_fmt("ClientRuntime: failed to start audio playback: {}",
            audio::audio_error_name(playback_start.error()));
        stop_locked();
        return false;
    }
    log_debug("ClientRuntime playback backend started");

    RuntimeState expected = RuntimeState::Starting;
    (void)state_.compare_exchange_strong(expected, RuntimeState::Running,
        std::memory_order_acq_rel, std::memory_order_acquire);
    const auto final_state = state_.load(std::memory_order_acquire);
    log_debug_fmt("ClientRuntime startup completed with state={}", runtime_state_name(final_state));
    if (final_state == RuntimeState::Running || final_state == RuntimeState::Degraded) {
        log_info_fmt("ClientRuntime started: session=0x{:08X} server={} audio={}ch/{}Hz F={} JB={} slots",
            connect_result_.session_id,
            connect_result_.udp_address,
            connect_result_.audio_format.channels,
            connect_result_.audio_format.sample_rate,
            connect_result_.frame_count,
            resolved_capacity_slots_);
        // playback 已启动：若首 callback 已带出实际帧数，立即校正几何地板；
        // 否则（首回调未达）由 poll_control 的 500ms tick 兜底。
        sync_geometric_floor();
        return true;
    }
    return false;
}

void ClientRuntime::stop() noexcept
{
    // ---- 先停 keepalive 探活，且**不能持 lifecycle_mutex_** ----
    // control_.stop_keepalive() 会 join ping 线程；而 ping 线程的失败回调经
    // callback_gate_ 投递（gate->invoke 要拿 gate.mutex）。与此同时 ioc 线程可能
    // 正持 gate.mutex 等 lifecycle_mutex_（service_devices_changed /
    // service_playback_recovery 都要这把锁）。于是：
    //     stop 线程 持 lifecycle_mutex_ → 等 ping 线程
    //     ping 线程              → 等 gate.mutex
    //     ioc 线程 持 gate.mutex → 等 lifecycle_mutex_
    // 三方成环 = 死锁（Android 上表现为"断开"按钮永远不返回 / ANR）。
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
    log_debug("ClientRuntime stop requested");
    if (!enter_stopping()) {
        return;
    }

    // 先取消 proto keepalive 探活（join ping 线程；之后不再有 on_control_plane_dead 投递）。
    // ping 线程只经 gate 派发，即使残留也因 detach 被丢弃，无 UAF。
    // 幂等：stop() 已在**取锁之前**停过一次（那里必须避开三方锁环，见其注释），
    // 这次调用是空操作（线程已 join，joinable() 为 false）。
    //
    // ⚠️ 唯一仍持锁 join 的路径：start() 内部的失败分支（那些分支本来就在
    // lifecycle_mutex_ 内）。那里的残余风险可以忽略：start_keepalive() 刚启动
    // ping 线程，而它要进 cb() 必须先发生一次探活失败（间隔是秒级），不可能
    // 与"start 刚失败"的瞬间重合。
    control_.stop_keepalive();

    // 取消设备事件合并窗口（挂起的 handler 以 operation_aborted 返回，不决策）。
    // post 可能抛 std::bad_alloc；本函数是 noexcept，未捕获会直接 terminate
    // （对称 server_runtime 的同构写法）。派发失败只意味着定时器随 ioc 停止，
    // 不影响 teardown 正确性。
    try {
        asio::post(ioc_, [gate = callback_gate_]() noexcept {
            gate->invoke([](ClientRuntime& owner) noexcept {
                owner.device_event_timer_.cancel();
                owner.device_event_pending_ = false;
            });
        });
    } catch (const std::exception& e) {
        log_debug_fmt("ClientRuntime: failed to cancel device event window: {}",
            format_exception_message(e));
    } catch (...) {
        log_debug("ClientRuntime: failed to cancel device event window");
    }

    if (playback_) {
        log_debug("ClientRuntime stopping playback backend");
        playback_->stop();
    }
    log_debug("ClientRuntime stopping UDP transport");
    // 两条传输都停；未启动的那条是幂等空操作。
    tcp_media_.stop();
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
        log_debug_fmt("ClientRuntime disconnecting session=0x{:08X}", connect_result_.session_id);
        try {
            (void)control_.disconnect(connect_result_.session_id);
        } catch (const std::system_error& e) {
            log_debug_fmt("ClientRuntime disconnect threw during stop: code={} message={}",
                e.code().value(), format_system_error_message(e.code()));
        } catch (const std::exception& e) {
            log_debug_fmt("ClientRuntime disconnect threw during stop: {}", format_exception_message(e));
        } catch (...) {
            log_debug("ClientRuntime disconnect threw during stop");
        }
    }
    enter_stopped();
    log_info("ClientRuntime stopped");
}

double ClientRuntime::jb_water_level() const noexcept
{
    return jb_ ? jb_->water_level() : 0.0;
}

std::uint32_t ClientRuntime::jb_used_slots() const noexcept
{
    return jb_ ? jb_->used_slots() : 0;
}

std::uint32_t ClientRuntime::jb_capacity_slots() const noexcept
{
    return resolved_capacity_slots_;
}

std::uint64_t ClientRuntime::jb_reanchor_count() const noexcept
{
    return jb_ ? jb_->reanchor_count() : 0;
}

std::uint64_t ClientRuntime::jb_reanchor_sanity_rejections() const noexcept
{
    return jb_ ? jb_->reanchor_sanity_rejections() : 0;
}

std::uint64_t ClientRuntime::jb_last_reanchor_sequence() const noexcept
{
    if (!jb_ || jb_->reanchor_count() == 0) {
        return 0;
    }
    return jb_->last_reanchor_sequence();
}

bool ClientRuntime::setup_playback(const audio::AudioFormat& format,
    std::uint32_t frame_count)
{
    if (state_.load(std::memory_order_acquire) != RuntimeState::Starting) {
        log_error("ClientRuntime::setup_playback: not in Starting state");
        return false;
    }
    if (!format.is_valid() || frame_count == 0) {
        log_error_fmt("ClientRuntime::setup_playback: invalid geometry (format_valid={} frame_count={})",
            format.is_valid(), frame_count);
        return false;
    }
    const auto frame_bytes = format.frame_bytes();
    if (frame_bytes == 0
        || static_cast<std::size_t>(frame_count)
            > std::numeric_limits<std::size_t>::max() / frame_bytes) {
        log_error_fmt("ClientRuntime::setup_playback: frame geometry overflows (frame_count={} frame_bytes={})",
            frame_count, frame_bytes);
        return false;
    }
    frame_count_ = frame_count;
    sample_rate_ = format.sample_rate;
    // 源静默标记的零填充槽：按会话格式的静音字节填充（PCM_U8 是 0x80）。
    silence_slot_.assign(static_cast<std::size_t>(frame_count_) * frame_bytes_, format.silence_byte());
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
                log_error_fmt("ClientRuntime::setup_playback: endpoint and fallback format queries failed (requested={} fallback={})",
                    audio::audio_error_name(queried.error()), audio::audio_error_name(fallback.error()));
                return false;
            }
        } else if (queried.error() != audio::AudioError::NotSupported
            && queried.error() != audio::AudioError::InvalidArgument) {
            log_error_fmt("ClientRuntime::setup_playback: endpoint format query failed: {}",
                audio::audio_error_name(queried.error()));
            return false;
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
        log_info_fmt("ClientRuntime: device mix is {} Hz but the session is {} Hz; "
                     "opening playback at the session rate and letting the audio engine "
                     "resample (that conversion latency is not accounted)",
            endpoint_format->sample_rate, format.sample_rate);
    }
    const auto stage_max_frames = static_cast<std::size_t>(std::max<std::uint32_t>(
        config_.playback.frames_per_buffer, audio::StreamResampler::kMaxFramesPerProcess)) + 8u;
    const auto stage_result = playback_format_stage_.configure(
        format, playback_endpoint_format_, stage_max_frames);
    if (!stage_result) {
        log_error_fmt("ClientRuntime::setup_playback: unsupported session-to-endpoint format map (session={}ch/{}Hz/enc={} endpoint={}ch/{}Hz/enc={} error={})",
            format.channels, format.sample_rate, static_cast<int>(format.encoding),
            playback_endpoint_format_.channels, playback_endpoint_format_.sample_rate,
            static_cast<int>(playback_endpoint_format_.encoding),
            audio::audio_error_name(stage_result.error()));
        return false;
    }
    config_.playback.format = playback_endpoint_format_;
    config_.playback.require_endpoint_format_match = require_endpoint_format_match;
    log_info_fmt("ClientRuntime: playback format stage session={}ch/{}Hz/enc={} endpoint={}ch/{}Hz/enc={} mode={} strict_endpoint_match={}",
        format.channels, format.sample_rate, static_cast<int>(format.encoding),
        playback_endpoint_format_.channels, playback_endpoint_format_.sample_rate,
        static_cast<int>(playback_endpoint_format_.encoding),
        playback_format_stage_.identity() ? "identity" : "mono_to_stereo",
        require_endpoint_format_match);
    // 解码边界：几何在构造期锁定，decode() 只做一次 O(1) 校验（PCM）或
    // 定长解码（Opus）。失败的 payload 由 receive 侧直接丢弃，不进 JB。
    decoder_ = audio::make_media_decoder(connect_result_.codec, format, frame_count);
    if (!decoder_) {
        log_error_fmt("ClientRuntime::setup_playback: failed to create decoder (codec={} frame_count={} frame_bytes={})",
            audio::media_codec_kind_name(connect_result_.codec), frame_count, frame_bytes);
        return false;
    }
    lead_trend_.reset();
    // 毫秒口径 → 槽（S4-b）：*_slots 非 0 时是显式覆盖（C API），否则用毫秒值换算。
    // PCM f32（F=175@48k）换算回 30/3 槽，与旧行为逐值一致；Opus（F=480）得到
    // 11/2 槽 = 110/20ms，而不是旧口径的 300/30ms。
    const auto resolved_capacity_slots = config_.jb_capacity_slots != 0
        ? config_.jb_capacity_slots
        : config::slots_for_ms(config_.jb_capacity_ms, frame_count, format.sample_rate);
    const auto resolved_min_target_slots = config_.jb_min_target_slots != 0
        ? config_.jb_min_target_slots
        : config::slots_for_ms(config_.jb_min_target_ms, frame_count, format.sample_rate);
    resolved_capacity_slots_ = resolved_capacity_slots;
    resolved_min_target_slots_ = resolved_min_target_slots;
    // ---- 连续速率执行器（S5）----
    // 只支持 f32 / s16：其余编码走原来的直通路径（比率恒等），并在调试日志里说明。
    // 连续执行器只用于**细槽**：一槽必须远小于缓冲，修正量才能被"分摊"掉。
    // 实测 Opus（10ms 槽、40ms 缓冲）用连续路径反而更差（5.7 次欠载/s、0.9% 掩盖），
    // 因为一槽就是缓冲的四分之一；同一配置走离散路径是 0.5 次欠载/s、0.15% 掩盖。
    // 判据与结构下限一致：包时长 ≥9ms 视为粗槽。
    // 注：粗槽 codec（Opus）在 30/40/60ms 下都仍有抖动，原因未定位（见 architecture_v2 §7.8）；
    // 这里仍统一启用执行器——对 Opus 它把"剪切"换成"交叉淡化重复"，失真实测更轻。
    rate_control_enabled_ = config_.jb_rate_control
        && (format.encoding == audio::AudioEncoding::PCM_F32LE
            || format.encoding == audio::AudioEncoding::PCM_S16LE);
    if (config_.jb_rate_control && !rate_control_enabled_) {
        log_warn_fmt("ClientRuntime: rate control requires f32/s16 PCM (encoding={}), disabled",
            static_cast<int>(format.encoding));
    }
    packet_ms_ = 1000.0 * static_cast<double>(frame_count) / static_cast<double>(format.sample_rate);
    log_debug_fmt("ClientRuntime: rate control {} (requested={}, encoding={}, packet_ms={:.3f})",
        rate_control_enabled_ ? "enabled" : "disabled", config_.jb_rate_control,
        static_cast<int>(format.encoding), packet_ms_);
    rate_actuator_.set_config(config_.jb_rate_actuator);
    rate_actuator_.reset();
    rate_resampler_.reset(static_cast<std::uint32_t>(format.channels));
    last_rate_pull_ = std::chrono::steady_clock::time_point { };
    {
        // 预分配 scratch：一次 pull 最多要 frames_per_buffer 帧 + 8 帧余量。
        const auto max_frames = static_cast<std::size_t>(std::max<std::uint32_t>(
            config_.playback.frames_per_buffer, audio::StreamResampler::kMaxFramesPerProcess))
            + 8u;
        rate_scratch_.assign(max_frames * frame_bytes_, std::byte { 0 });
    }
    audio::JitterBufferConfig cfg;
    cfg.capacity_slots = resolved_capacity_slots;
    cfg.rate_control_active = rate_control_enabled_;
    // 速率控制生效时，把离散修正降级为"源帧预算"，由执行器分摊执行——
    // Opus 的 pull 只占 0.7 槽，一槽 10ms 的瞬时跳变大于一次 pull，必须分摊。
    cfg.defer_step_corrections = rate_control_enabled_;
    // 自适应会话启用"双侧绝对余量"：比例带在低 target 下会窄于到达抖动（实测
    // Opus target=3 时 normal=[2,4]，lead 却在 1..5 之间摆，FILL/DROP 同时开火）。
    cfg.band_margin_ms = config::JB_BAND_MARGIN_MS;
    cfg.format = format;
    cfg.frame_count = frame_count;
    // Phase 2：concealment 由 Runtime 配置决定（组件默认关，产品默认开）。
    cfg.concealment.enabled = config_.jb_pcm_concealment;
    cfg.concealment.max_slots = config::JB_CONCEALMENT_DEFAULT_MAX_SLOTS;
    // 修正拼接 crossfade：组件默认关（v1 硬拼接），产品默认开。
    // --jb-no-splice 关闭（出厂即用；只改输出样本、不动时间轴/target/episode，
    // 出问题关掉重跑即 A/B）。
    cfg.splice.enabled = config_.jb_splice_enabled;
    // Phase 1 自适应起步：起步 target 取硬下限
    // = max(--jb-min-target, 几何地板 + 1)（见 TargetControllerParams::
    // min_target_slots）。低于地板的起步水位会让锚定后的 lead 立刻落进 normal
    // 区以下触发 FILL（静音等待），等于把启动延迟换成静音，所以地板无条件托底。
    // J 在约 16 个包（≈60ms）内收敛，target 随即涨到稳态值。
    const double packet_ms = static_cast<double>(frame_count) * 1000.0
        / static_cast<double>(format.sample_rate);
    // controller 参数先于 cfg 组装：起步水位需要它的硬下限，而 controller
    // 本身要等 JB 建好才能持有。
    audio::TargetControllerParams controller_params;
    // 固定模式下的起步 target。固定模式不跑自适应，所以这里**必须**是绝对值而不是
    // 相对量。原先写的是字面量 4，而buffer_config.h 里
    // JB_ADAPTIVE_DEFAULT_INITIAL_TARGET_SLOTS(=4) 只被 target_controller.h 的结构体
    // 默认值引用、而那个默认值总在下面被覆盖——于是那个常量是死的，这里的魔数是活的，
    // 文档描述的是一个无法生效的旋钮。现在用同一个常量，两处不会再分叉。
    std::uint32_t adaptive_initial_target = config::JB_ADAPTIVE_DEFAULT_INITIAL_TARGET_SLOTS;
    if (config_.jb_adaptive_target) {
        // target 的结构上限 = 2/3 × capacity，而不是 capacity 本身。
        // 水位带随 target 等比缩放（warning_high ≈ 1.5×target，见下方 band 缩放）：
        // target 顶到 capacity 时整条高水位带落到 ring 之外，DROP 机制失效；
        // consumer 随后把 lead 顶满 ring，新到的包全部撞上未消费槽位被
        // slot-busy 拒收——人为造洞，consumer 再在洞上欠载（极端 gain 实测：
        // busy≈25% rx、underrun≈30%，UDP 零丢包但声音全破）。上 1/3 留给
        // 抖动吸收，与固定模式的 0.6 target / 0.9 ceiling 是同一结构。
        controller_params.capacity_slots = std::max<std::uint32_t>(1,
            static_cast<std::uint32_t>(static_cast<double>(resolved_capacity_slots)
                * config::JB_ADAPTIVE_TARGET_CAPACITY_RATIO));
        controller_params.packet_ms = packet_ms;
        // 毫秒口径的硬下限（跨 codec 一致）+ 槽兜底：控制器内部仍按槽决策。
        controller_params.min_target_ms = config_.jb_min_target_ms;
        controller_params.slot_ms = packet_ms;
        controller_params.min_target_slots = resolved_min_target_slots;
        // stall 峰值项上限与欠载惩罚步长透传（--jb-stall-peak-cap /
        // --jb-underrun-penalty）：两者都是"分离峰值项/反馈项各自贡献"的对照点。
        // 0 是合法极值（分别 = 关闭峰值项 / 关闭整条反馈闭环），语义见 buffer_config.h。
        controller_params.stall_peak_cap_slots = config_.jb_stall_peak_cap_slots;
        controller_params.underrun_penalty_per_event = config_.jb_underrun_penalty_slots;
        // 回落限速 / 涨后锁跌 / 惩罚累计上限与回落速率：取 buffer_config.h
        // 默认，不经 CLI 暴露（区间很窄，暴露只会制造误调）。
        // 几何地板（见 TargetControllerParams::geometric_floor_slots）：一次 playback
        // callback 消耗的包数。
        //
        // ⚠️ frames_per_buffer == 0（**出厂默认**，"后端取设备最小周期"）时这里是 0，
        // 构造期**没有**几何地板，floor_target() 退化成 min_target_slots。地板随后由
        // sync_geometric_floor 用后端已解析的引擎周期补上——它在 playback_->start()
        // 返回后立刻调用（此时 info().frames_per_burst 已可用），所以窗口是"start() 到
        // 首次 pull"这一小段，而不是等到 500ms 的 poll。
        //
        // 非 0 时用请求值（WASAPI 实际周期可能略大，但 ceil 后同值）。两种口径都是
        // u64 域运算：frames_per_buffer 是 u32（允许 0xFFFFFFFF 级病态请求，WASAPI
        // 侧会另行钳制到 engine 周期），u32 加法先回绕再除会算出 0，把起步 target
        // 拉到地板下。
        // 结构下限：一次 pull + 一个采集块（见 geometric_floor_slots 的说明）。
        // frames_per_buffer == 0（出厂默认"后端取最小周期"）时不能把地板留成 0：
        // JB 的 startup 水位与水位带在**构造期**就固定了，若此时地板是 0，起步 target
        // 会按 min_target 定成 2 槽，之后 sync_geometric_floor 再把下限升到 3，水面就永远
        // 比 target 低一槽（实测 lead 87% 时间停在 1-2）。按 10ms 名义引擎周期估：
        // sync 之后若实际周期不同仍会校正。
        controller_params.geometric_floor_slots = config_.playback.frames_per_buffer == 0
            ? audio::geometric_floor_slots(format.sample_rate / 100, frame_count, format.sample_rate)
            : std::min<std::uint32_t>(
                  audio::geometric_floor_slots(config_.playback.frames_per_buffer, frame_count,
                      format.sample_rate),
                  controller_params.capacity_slots);
        // 记录构造期用的地板口径：sync_geometric_floor 拿实际 callback 帧数
        // 比对，不同才更新（多数情况请求值即实际值，零额外动作）。
        applied_geometric_floor_slots_.store(controller_params.geometric_floor_slots,
            std::memory_order_relaxed);
        // 起步 target = 硬下限 = max(--jb-min-target, 几何地板 + 1)，
        // 再夹到结构上限内，保证 JB 的起步水位带与 controller 一致。
        adaptive_initial_target = audio::TargetController::floor_target(controller_params);
        // 起步 target 也不能越过结构上限：controller 构造时会把它夹到
        // max_target_，这里先夹，保证 JB 的起步水位带与 controller 一致。
        adaptive_initial_target = std::min(
            adaptive_initial_target, controller_params.capacity_slots);
        controller_params.initial_target_slots = adaptive_initial_target;

        // band / startup_level 的自适应映射在 buffer 层共用（apply_adaptive_bands）：
        // 离线回放 harness（tests/audio/jitter_control_replay_test.cpp）必须与生产
        // 用同一份口径，否则"仿真里的带几何"和实际跑的会悄悄分叉。理由与不变量
        // 见该函数上方注释。
        audio::apply_adaptive_bands(cfg, resolved_capacity_slots, adaptive_initial_target);
    }
    auto jb = audio::JitterBuffer::create(cfg);
    if (!jb) {
        jb_.reset();
        log_error_fmt("ClientRuntime::setup_playback: JitterBuffer create failed: {}",
            audio::audio_error_name(jb.error()));
        return false;
    }
    jb_ = std::move(*jb);
    // 测试注入：按比例换算出万分比；0 时完全零开销（不走到哈希）。
    drop_ppm_ = static_cast<std::uint32_t>(config_.drop_audio_percent * 100.0);
    if (drop_ppm_ != 0) {
        log_info_fmt("client: injecting audio drops {:.2f}% (test only, estimator unaffected)",
            config_.drop_audio_percent);
    }
    // 默认路径：store 承担播放（--legacy-jitter-buffer 回到 JB）。门槛是"有可用的解码器"（PCM 不需要，
    // 非 PCM 必须），identity 只有 --playout-store-check 才要求；速率控制可用——
    // 重采样在 store 之后，store 里的字节仍是唯一真相。
    playout_store_.reset();
    // 放在分支**之前**：只在 store 分支里打印，回退时就一行说明都没有——
    // 而这正是当初要这行的理由（上一轮分不清跑的是哪条路，白跑一轮）。
    log_info_fmt("ClientRuntime: playout backend={}",
        config_.playout_from_store
            ? "store (PacketStore holds and plays; jitter buffer is idle)"
            : "jitter-buffer (legacy; --legacy-jitter-buffer)");
    if (config_.playout_from_store) {
        // Opus 会话也能走 store：门槛从"必须是 PCM"改成"必须有可用的解码器"。
        // PCM 会话不注入 decoder（保持字节直通）；非 PCM 没有解码器则明确拒绝——
        // 否则 store 会把压缩字节当 PCM 播出去，比拒绝更糟。
        if (connect_result_.codec != audio::MediaCodecKind::Pcm && decoder_ == nullptr) {
            log_error_fmt("ClientRuntime: --playout-store requires a working decoder for this codec");
            return false;
        }
        // 速率执行器现在也接在 store 路径上：不再要求 identity。
        // 需要逐字节对账的 --playout-store-check 仍然要求 identity（见下）。
        audio::PlayoutPolicyConfig policy;
        // 起步门槛：JB 的槽数换算成毫秒（毫秒才是策略层的单位）。
        policy.initial_target_ms = static_cast<double>(jb_->target_slots()) * packet_ms_;
        // 动态 target 的下界：几何地板（一次 callback 至少要消耗的槽数）。
        // 没拿到（0）时 policy 会回退到起步值，不会掉进"地板 0"。
        // 几何地板 × 包时长；0 保持 0（= 用 target 公式的下限）。
        policy.target_floor_ms = static_cast<double>(
            applied_geometric_floor_slots_.load(std::memory_order_relaxed))
            * packet_ms_;
        auto store_player = audio::PlayoutController::create(jb_->capacity_slots(),
            frame_count_, format.frame_bytes(), format.silence_byte(), policy);
        if (!store_player) {
            log_error_fmt("ClientRuntime: playout store create failed: {}",
                audio::audio_error_name(store_player.error()));
            return false;
        }
        playout_store_ = std::move(*store_player);
        // 毫秒口径的地基：packet_ms / lead_ms 都靠它换算，必须在任何 pull 之前接上。
        playout_store_->set_sample_rate(connect_result_.audio_format.sample_rate);
        // PCM 不注入（直通、字节不变）；Opus 注入同一会话的解码器。
        if (connect_result_.codec != audio::MediaCodecKind::Pcm) {
            playout_store_->set_decoder(decoder_.get());
        }
        {
            audio::StorePlaybackConfig stage_config;
            stage_config.frame_bytes = frame_bytes_;
            stage_config.channels = format.channels;
            stage_config.encoding = format.encoding;
            stage_config.packet_ms = packet_ms_;
            stage_config.sample_rate = connect_result_.audio_format.sample_rate;
            stage_config.rate_control = rate_control_enabled_;
            stage_config.actuator = config_.jb_rate_actuator;
            stage_config.max_frames = static_cast<std::uint32_t>(
                std::max(config_.playback.frames_per_buffer,
                    audio::StreamResampler::kMaxFramesPerProcess));
            if (!store_stage_.configure(*playout_store_, stage_config)) {
                log_error_fmt("ClientRuntime: store playback stage configure failed");
                return false;
            }
        }
        log_info_fmt("ClientRuntime: playback served by PacketStore (prefill={} slots, capacity={})",
            policy.initial_target_ms, jb_->capacity_slots());
    }
    // P1.3 播放侧对账：与 JB 同容量、同几何。只有显式开启才创建。
    playout_check_.reset();
    if (config_.playout_store_check) {
        if (config_.jb_rate_control) {
            // 速率控制路径上重采样器会改写样本（ratio=1 也有 1 帧群延迟），
            // "store 的字节 == 播出的字节" 不成立，这个对账在那里没有意义。
            log_warn_fmt("ClientRuntime: playout store check requires the identity path; rate control is on, so the check is disabled (add --jb-no-rate-control)");
        }
        else if (connect_result_.codec != audio::MediaCodecKind::Pcm) {

            log_warn_fmt("ClientRuntime: playout store check ignored: only meaningful for PCM identity sessions");
        }
        else {
            auto check = audio::PlayoutController::create(jb_->capacity_slots(), frame_count_,
                format.frame_bytes(), format.silence_byte());
            if (!check) {
                log_error_fmt("ClientRuntime: playout store check create failed: {}",
                    audio::audio_error_name(check.error()));
                return false;
            }
            playout_check_ = std::move(*check);
        playout_check_->set_sample_rate(connect_result_.audio_format.sample_rate);
            log_info_fmt("ClientRuntime: playout store check enabled (capacity={} slots, JB remains authoritative)",
                jb_->capacity_slots());
        }
    }
    // P1.2 影子对账：只有显式开启才创建，容量沿用 JB 的槽数，避免多一份持时窗口。
    packet_store_audit_.reset();
    if (config_.packet_store_audit) {
        auto audit = net::PacketStoreAudit::create(static_cast<std::size_t>(jb_->capacity_slots()));
        if (!audit) {
            log_error_fmt("ClientRuntime: packet store audit create failed (capacity={})",
                jb_->capacity_slots());
            return false;
        }
        packet_store_audit_ = std::move(*audit);
        log_info_fmt("ClientRuntime: packet store audit enabled (capacity={} slots, shadow only)",
            jb_->capacity_slots());
    }
    // Phase 0 estimator 与 JB 同几何构造（timestamp_rate = sample_rate）。
    // Phase 1 controller 与 estimator 同寿（自适应开时）。
    // stall 门阈值与峰值衰减速率都可配（--jb-stall-threshold / --jb-stall-decay）：
    // 前者是"stall 剔除到底有没有用"的唯一 A/B 手段（≤0 = 回到裸 RFC 3550），
    // 后者决定"峰值记多久"（0 = 永久保持）。语义与极值含义见 buffer_config.h。
    estimator_ = std::make_shared<audio::JitterEstimator>(
        format.sample_rate, frame_count, config_.jb_stall_threshold_packets,
        config_.jb_stall_peak_decay_ms_per_sec);
    controller_.reset();
    if (config_.jb_adaptive_target) {
        controller_ = std::make_shared<audio::TargetController>(controller_params);
        log_debug_fmt(
            "ClientRuntime adaptive target controller: min={} floor={} geometric_floor={} target_max={} fall={:.2f}/s dwell={:.0f}ms penalty={:.2f}(max{} decay{:.2f}/s) stall_cap={:.1f} stall_decay={:.1f}ms/s stall_threshold={:.2f}pkt packet_ms={:.3f}",
            controller_params.min_target_slots,
            controller_->min_target(), controller_params.geometric_floor_slots,
            controller_->max_target(),
            controller_params.fall_rate_slots_per_sec, controller_params.rise_dwell_ms,
            controller_params.underrun_penalty_per_event, controller_params.underrun_penalty_max_slots,
            controller_params.underrun_penalty_decay_slots_per_sec,
            controller_->stall_peak_cap_slots(), config_.jb_stall_peak_decay_ms_per_sec,
            config_.jb_stall_threshold_packets, packet_ms);
    }
    // observer 在 start_receive 之前安装（UdpClient 要求启动前配置）：
    // estimator →（自适应时）controller → jb.set_target_slots() 全链
    // 都在 push strand 上，无跨线程写（JB 侧读原子）。
    auto arrival_observer = 
        [estimator = estimator_, controller = controller_, jb = jb_, packet_ms,
            store = playout_store_.get(),
            conceal_on = config_.jb_pcm_concealment,
            last_stalls = std::uint64_t { 0 },
            startup_anchored = false, in_storm = false, last_reanchors = std::uint64_t { 0 },
            reanchor_log = ReanchorLogState { },
            // rejects 只在 AQUA_CLIENT_JB_TARGET_CONTROL_DEBUG_LOG 的分支里被读写；
            // 宏关闭时捕获它会被 clang 报 -Wunused-lambda-capture。lambda 是本 TU
            // 局部的，按同一条件捕获不涉及跨 TU 布局，所以这里可以用 #if。
#if AQUA_CLIENT_JB_TARGET_CONTROL_DEBUG_LOG
            rejects = JbRejectLogState { },
#endif
            jb_trace = config_.jb_packet_trace](
            std::uint16_t sequence, std::uint32_t timestamp,
            std::uint32_t ssrc, std::int64_t arrival_ns) mutable {
            estimator->observe(sequence, timestamp, ssrc, arrival_ns);
            const auto estimates = estimator->estimates();
        // 控制面日志（#5，见本文件顶部说明）：启动 → 稳态的切换时刻。
        // pre-roll 期间 play_seq 恒为 0（只吐静音），锚定后第一拍才进入稳态；
        // 此前这一步没有任何事件可观察，启动窗口与稳态在日志里连成一片。
        // 每会话一次，push strand 上无热点顾虑，不设门。
        if (!startup_anchored && jb->play_sequence() != 0) {
            startup_anchored = true;
            log_debug_fmt(
                "ClientRuntime startup anchored (startup -> steady): play_seq={} lead={}({:.1f}ms)/{} target={} used_slots={} water={:.2f} jit_ms={:.2f} packets={}",
                jb->play_sequence(), jb->lead_slots(),
                static_cast<double>(jb->lead_slots()) * packet_ms, jb->capacity_slots(),
                jb->target_slots(), jb->used_slots(), jb->water_level(),
                estimates.jitter_ms, estimates.packets);
        }
        // 控制面日志（#9）：reanchor 应用边沿。每次应用都扔掉一批已缓存
        // （可闻断裂），值得一行 warn；风暴期按秒汇总（同 #7 节流模式）。
        // RT 侧只记计数（宏门内），这里在 push strand 上读计数做边沿，
        // 不碰 RT 契约。
        {
            const auto reanchors = jb->reanchor_count();
            if (reanchors != last_reanchors) {
                const bool first = !reanchor_log.logged;
                if (first
                    || arrival_ns - reanchor_log.last_log_ns >= kJbRejectLogIntervalNs) {
                    log_warn_fmt(
                        "ClientRuntime reanchor applied: +{} (cum {}) play_seq={} lead={}({:.1f}ms) target={} water={:.2f}",
                        reanchors - reanchor_log.count, reanchors,
                        jb->play_sequence(), jb->lead_slots(),
                        static_cast<double>(jb->lead_slots()) * packet_ms,
                        jb->target_slots(), jb->water_level());
                    reanchor_log.count = reanchors;
                    reanchor_log.last_log_ns = arrival_ns;
                    reanchor_log.logged = true;
                }
                last_reanchors = reanchors;
            }
        }
            if (estimates.stall_events != last_stalls) {
                // stall（时间断流）与抖动分开记：它不进 J，但要让人一眼看到
                // "刚才是断流不是抖动"，否则事后无法解释欠载/reanchor 的来源。
                // stall 间隙会刷进 estimator 的峰值跟踪（stall_peak），由
                // controller 的 margin 峰值项响应——这里一并打出方便对照。
                log_debug_fmt(
                    "ClientRuntime network stall: gap={:.1f}ms ({}ms/pkt) stalls={} jit_ms={:.2f} transit_ms={:.1f} stall_peak_ms={:.1f} - not into J, handled stall-peak margin/underrun feedback/reanchor",
                    estimates.last_stall_gap_ms, packet_ms,
                    estimates.stall_events, estimates.jitter_ms, estimates.transit_ms,
                    estimates.stall_peak_ms);
                last_stalls = estimates.stall_events;
            }
            if (controller != nullptr) {
                const auto previous = controller->current();
                // 欠载历史是 controller 的输入。JB 侧计数器由 RT 线程
                // 写，这里只 relaxed 读快照做增量，不涉及跨线程写。
                // 计罚口径经 select_penalty_events 映射（与离线 harness 同函数）：
                // conceal 开时只有掩盖不住的可闻缺损才抬地板，被盖住的孤立短缺口
                // 不买延迟；conceal 关时退回 underrun_events。
                const auto penalty_events = audio::select_penalty_events(
                    conceal_on, jb->underrun_events(), jb->concealed_saturated_slots());
                const auto target = controller->update(arrival_ns, penalty_events,
                    estimates.stall_peak_ms, estimates.tail_p99_ms, estimates.stall_events);
                jb->set_target_slots(target);
                if (store != nullptr) {
                    // store 的设定值用同一份实测抖动，但按自己的 5 s 节奏、每次最多 1 槽；
                    // 只改设定值，不动播放头、不触发 FILL/DROP。
                    store->update_target(
                        audio::PlayoutController::TargetInput { estimates.tail_p99_ms,
                            estimates.stall_peak_ms },
                        arrival_ns);
                }
                // 控制面日志（#10）：风暴模式边沿。storm_hold 只在"下跌被冻结"
                // 的拍出现，target 不动时风暴的进出完全隐形——这里按
                // in_storm() 状态做边沿，进出各一行（状态机保证低频，天然节流）。
                {
                    const bool storm_now = controller->in_storm();
                    if (storm_now != in_storm) {
                        in_storm = storm_now;
                        log_debug_fmt(
                            "ClientRuntime storm {}: target={} desired={} stall_events={} penalty={:.2f}",
                            storm_now ? "entered (falls frozen)" : "exited (falls resume)",
                            target, controller->last_desired(), estimates.stall_events,
                            controller->underrun_penalty());
                    }
                }
                if (target != previous) {
                    // 四个水位带整组取一次：target 会随每个包变化，分四次读
                    // 单值会拿到不同快照的带值，日志里的 bands[] 就不可解释了。
                    const auto bands = jb->bands();
                    // target 为什么变化必须可解释 —— 同一次变化里把
                    // 抖动/stall 峰值/margin 胜出方与夹持状态/欠载反馈/target
                    // 与水位带一起打出来。push strand 上，允许日志。
                    log_debug_fmt(
                        "ClientRuntime adaptive target: {} -> {} slots ({:.1f}ms) jit_ms={:.2f} transit_ms={:.2f} stall_peak_ms={:.1f} src={} floor_bind={} cap_bind={} underrun_penalty={:.2f} bands[wl={} nl={} nh={} wh={}] packet_ms={:.3f}",
                        previous, target, static_cast<double>(target) * packet_ms,
                        estimates.jitter_ms, estimates.transit_ms,
                        estimates.stall_peak_ms,
                        audio::target_margin_source_name(controller->margin_source()),
                        controller->floor_bound() ? 1 : 0,
                        controller->cap_bound() ? 1 : 0,
                        controller->underrun_penalty(),
                        bands.warning_low, bands.normal_low,
                        bands.normal_high, bands.warning_high, packet_ms);
                }
            }

        // 控制面日志（#7，见本文件顶部说明）：push 拒绝的原因分布。计数器要等
        // 1s 的 diag 行才看得到，而 busy=25% 那种病态需要精确定位第一个被拒的
        // 包。首次即时，之后每秒最多一行；行内是"与上次打印之间"的增量。
#if AQUA_CLIENT_JB_TARGET_CONTROL_DEBUG_LOG
            const auto rejected_late = jb->push_rejected_late();
            const auto rejected_busy = jb->push_rejected_slot_busy();
            const auto rejected_invalid = jb->push_rejected_invalid();
            const auto rejected_sanity = jb->push_rejected_sanity();
            const bool reject_changed = rejected_late != rejects.late
                || rejected_busy != rejects.busy
                || rejected_invalid != rejects.invalid
                || rejected_sanity != rejects.sanity;
            if (reject_changed
                && (!rejects.logged
                    || arrival_ns - rejects.last_log_ns >= kJbRejectLogIntervalNs)) {
                log_warn_fmt(
                    "ClientRuntime push rejected{}: +late={} +busy={} +invalid={} +sanity={} (cum late={} busy={} invalid={} sanity={} total={}) play_seq={} highest={} seq={}",
                    rejects.logged ? "" : " (first)",
                    rejected_late - rejects.late, rejected_busy - rejects.busy,
                    rejected_invalid - rejects.invalid, rejected_sanity - rejects.sanity,
                    rejected_late, rejected_busy, rejected_invalid, rejected_sanity,
                    jb->push_rejected(), jb->play_sequence(),
                    jb->highest_received_sequence(), sequence);
                rejects.late = rejected_late;
                rejects.busy = rejected_busy;
                rejects.invalid = rejected_invalid;
                rejects.sanity = rejected_sanity;
                rejects.last_log_ns = arrival_ns;
                rejects.logged = true;
            }
#endif
            // 逐包 trace（--jb-trace，默认关）：放在全链之后，因此 target 是"本包
            // 决策后的值"。字段取够离线重放（seq/ts/arr_ns 足以重建到达节奏），
            // 其余是当时观测与决策，便于直接画图看"P99 动了 target 有没有跟"。
            // 级别是 trace（不是 debug）：274 行/s 的 firehose 不该进默认 debug
            // 视图；采回放语料时用 --log-level trace + --log-file 接住。
            if (jb_trace) {
                // JBT 是离线回放的输入（parser 只认 seq/ts/arr_ns，尾巴字段可增不可减）：
                // p99/tsamp 给尾部深度（门限跨越、冷启动填充），tr/tstep 给路径跳变。
                log_trace_fmt(
                    "JBT seq={} ts={} arr_ns={} jit_ms={:.3f} p99_ms={:.2f} tsamp={} stall_peak_ms={:.1f} target={} lead={} tr_ms={:.2f} trlvl_ms={:.2f} tstep={}",
                    sequence, timestamp, arrival_ns, estimates.jitter_ms,
                    estimates.tail_p99_ms, estimates.tail_samples, estimates.stall_peak_ms,
                    jb->target_slots(), jb->lead_slots(), estimates.transit_ms,
                    estimates.transit_level_ms, estimates.transit_step_events);
            }
        };
    // UDP 与 TCP 各持一份（两条传输互斥，不共享可变状态；语义同一份实现）。
    arrival_observer_ = arrival_observer;
    udp_.set_arrival_observer(std::move(arrival_observer));
    return true;
}

std::uint64_t ClientRuntime::jb_push_accepted() const noexcept { return jb_ ? jb_->push_accepted() : 0; }
std::uint64_t ClientRuntime::jb_push_rejected() const noexcept { return jb_ ? jb_->push_rejected() : 0; }
std::uint64_t ClientRuntime::jb_push_rejected_late() const noexcept { return jb_ ? jb_->push_rejected_late() : 0; }
std::uint64_t ClientRuntime::jb_push_rejected_slot_busy() const noexcept { return jb_ ? jb_->push_rejected_slot_busy() : 0; }
std::uint64_t ClientRuntime::jb_push_rejected_invalid() const noexcept { return jb_ ? jb_->push_rejected_invalid() : 0; }
std::uint64_t ClientRuntime::jb_push_rejected_sanity() const noexcept { return jb_ ? jb_->push_rejected_sanity() : 0; }
std::uint64_t ClientRuntime::jb_pull_calls() const noexcept { return jb_ ? jb_->pull_calls() : 0; }
std::uint64_t ClientRuntime::jb_pull_frames() const noexcept { return jb_ ? jb_->pull_frames() : 0; }
std::uint64_t ClientRuntime::jb_pull_silence_frames() const noexcept { return jb_ ? jb_->pull_silence_frames() : 0; }
std::uint64_t ClientRuntime::jb_fill_episodes() const noexcept { return jb_ ? jb_->fill_episodes() : 0; }
std::uint64_t ClientRuntime::jb_fill_corrected_slots() const noexcept { return jb_ ? jb_->fill_corrected_slots() : 0; }
std::uint64_t ClientRuntime::jb_drop_episodes() const noexcept { return jb_ ? jb_->drop_episodes() : 0; }
std::uint64_t ClientRuntime::jb_drop_skipped_slots() const noexcept { return jb_ ? jb_->drop_skipped_slots() : 0; }
std::uint64_t ClientRuntime::jb_splice_events() const noexcept { return jb_ ? jb_->splice_events() : 0; }
std::uint64_t ClientRuntime::jb_reanchor_requests() const noexcept { return jb_ ? jb_->reanchor_requests() : 0; }
std::uint64_t ClientRuntime::jb_reanchor_cancels() const noexcept { return jb_ ? jb_->reanchor_cancels() : 0; }
std::uint64_t ClientRuntime::playback_pull_calls() const noexcept { return playback_pull_calls_.load(std::memory_order_relaxed); }
std::uint64_t ClientRuntime::playback_pull_frames() const noexcept { return playback_pull_frames_.load(std::memory_order_relaxed); }
std::uint64_t ClientRuntime::playback_pull_silence_frames() const noexcept { return playback_pull_silence_frames_.load(std::memory_order_relaxed); }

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
        log_debug_fmt("client runtime: playback event {} during Switching, recovery dispatch skipped (transaction owns routing)",
            audio::audio_error_name(error));
        return;
    }

    // 设备类错误（拔出/不可用/消失）：置标志并立即把派发请求 post 到 ioc
    // （§7：本回调运行在 backend event 线程，restart 的 stop/join/start
    // 不得在此执行；不等待控制线程的下一个 500ms tick——检测延迟是设备
    // 切换静音期的大头）。派发经 callback_gate_（析构时 detach），ioc 上
    // 残留的任务不会触碰已销毁的 runtime；service_playback_recovery 在
    // ioc 线程就地执行 restart 事务（stop+start，JB 不清空 = 结转）。
    if (event.is_device_loss()) {
        playback_device_error_pending_.store(true, std::memory_order_release);
        log_warn_fmt("client runtime: device error {}, recovery dispatching",
            audio::audio_error_name(error));
        // post 可能抛 std::bad_alloc；本回调签名是 noexcept，未捕获会 terminate。
        // 派发失败时保留待处理标志，由 supervision tick（500ms）兜底恢复。
        try {
            asio::post(ioc_, [gate = callback_gate_]() noexcept {
                gate->invoke([](ClientRuntime& owner) noexcept {
                    owner.service_playback_recovery();
                });
            });
        } catch (const std::exception& e) {
            log_warn_fmt("client runtime: playback recovery dispatch failed, falling back to supervision tick: {}",
                format_exception_message(e));
        } catch (...) {
            log_warn("client runtime: playback recovery dispatch failed, falling back to supervision tick");
        }
        return;
    }

    // 其余错误（格式/后端内部错误等）：保持既有 Degraded 语义。
    auto state = state_.load(std::memory_order_acquire);
    for (;;) {
        if (state == RuntimeState::Starting || state == RuntimeState::Running) {
            if (state_.compare_exchange_weak(state, RuntimeState::Degraded,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                log_warn_fmt("client runtime degraded: {}", audio::audio_error_name(error));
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
            log_debug("client runtime: stale device error flag absorbed (error already cleared)");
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
    // （如回调线程因未投递的错误退出）。JB 只进不出会被打满且永久静音，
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
        log_info_fmt("client runtime: device error flag ignored - current stream is healthy "
                     "(stale error from a replaced stream, trigger=device_error)");
        clear_audio_error();
        return;
    }
    log_info_fmt("client runtime: starting playback recovery (trigger={})",
        had_flag ? "device_error" : "silent_stream_death");
    // 链耗尽 → PlaybackState=Fatal；supervision 下一 tick 按 Fatal 终止。
    const auto result = playback_->restart_on_error();
    if (result.has_value()) {
        // 恢复成功（含降级成功）：错误不再是"正在发生"，清零（epoch 递增
        // 通知轮询方）；Fatal 路径保留错误供停止原因查询。
        clear_audio_error();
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
    // 固定模式 / controller 未建：无事可做。
    if (controller_ == nullptr) {
        return;
    }
    // 观测来源优先级：实际 callback 帧数 > 后端已解析的引擎周期。
    //
    // 为什么要有第二来源：出厂默认 frames_per_buffer = 0（"由后端决定，取设备允许的
    // 最小周期"），而构造期地板是按**请求值**算的（见 setup_playback），0 会让地板
    // 直接退化成 min_target_slots —— 也就是"构造期没有地板"。而后端在 start() 内部
    // 就已经解析出真实周期（WASAPI 存在 info_frames_per_burst_，且它在
    // signal_start_state(None) **之前**写入；AAudio 同理），所以 start() 一返回就能
    // 拿到。不等第一次 pull 的话，`last_callback_frames_` 仍是 0，这里只能空转，
    // 而下一次机会是 poll_control 的 500ms —— 那段时间 target 的硬下限是错的。
    //
    // 注意这只修好 controller 的 min_target_；JB 的 startup_slots_ 与四个水位带是
    // 构造期一次性的（apply_adaptive_bands 只调一次），首次锚定可能已经发生，
    // 因此锚点偏低的那一下（至多一次强制静音 Hold）无法事后回补。
    std::uint32_t callback_frames = last_callback_frames_.load(std::memory_order_relaxed);
    const char* source = "callback";
    if (callback_frames == 0 && playback_ != nullptr) {
        const auto info = playback_->stream_info();
        // 回退值优先取 engine_period_frames（显式的"选定周期"）。frames_per_burst
        // 自 2026-10-19 起也存选定周期（此前存 fundamental，与真正传给
        // InitializeSharedAudioStream 的周期可能差数倍——几何地板会算错），
        // 双读只为兼容尚未更新的后端。
        std::uint32_t burst = info.engine_period_frames != 0 ? info.engine_period_frames
                                                            : info.frames_per_burst;
        if (burst > 0) {
            callback_frames = burst;
            source = "engine period";
        }
    }
    if (callback_frames == 0 || frame_count_ == 0) {
        return; // 尚无任何几何信息（playback 未起 / 后端未上报），下次 poll 再试
    }
    // u64 域运算：与构造期地板同口径（见上），避免 u32 加法回绕。
    const auto floor = audio::geometric_floor_slots(callback_frames, frame_count_, sample_rate_);
    if (floor == applied_geometric_floor_slots_.load(std::memory_order_relaxed)) {
        return; // 与已应用口径一致：幂等退出
    }
    const auto previous = controller_->min_target();
    controller_->update_geometric_floor(floor);
    applied_geometric_floor_slots_.store(floor, std::memory_order_relaxed);
    log_info_fmt(
        "ClientRuntime geometric floor recalibrated from {}: "
        "callback_frames={} frame_count={} floor={} (min_target {} -> {})",
        source, callback_frames, frame_count_, floor, previous, controller_->min_target());
}

ClientRuntime::ControlPoll ClientRuntime::poll_control() noexcept
{
    // 错误驱动的播放恢复（链耗尽 → Fatal）与默认设备跟随（FollowSystem），
    // 与 service_* 同控制线程串行；随后按终态裁决，stop 由调用方执行。
    service_playback_recovery();
    service_default_device_follow();
    // 设备切换事务可能改变 callback 几何：用实际值校正几何地板。
    sync_geometric_floor();
    if (state_.load(std::memory_order_acquire) == RuntimeState::Degraded) {
        return ControlPoll::StopDegraded;
    }
    if (playback_state() == audio::PlaybackState::Fatal) {
        return ControlPoll::StopFatal;
    }
    return ControlPoll::Continue;
}

void ClientRuntime::notify_devices_changed(
    std::vector<audio::AudioDeviceId> present_ids) noexcept
{
    // 任意线程可调用（Kotlin lifecycle executor / 平台回调线程）：合并去抖
    // 与决策都在 ioc 线程，经 callback_gate_ 保活（析构 detach 后残留任务
    // 不触碰 runtime）。post 可能抛 std::bad_alloc；本函数是 noexcept，
    // 未捕获会 terminate。派发失败时丢弃该份快照——设备快照是幂等的，
    // 后续事件或 FollowSystem 轮询会重新覆盖。
    try {
        asio::post(ioc_,
            [gate = callback_gate_, ids = std::move(present_ids)]() mutable noexcept {
                gate->invoke([&ids, gate](ClientRuntime& owner) noexcept {
                    // 1s 合并窗口（ioc 线程串行）：窗口内最新快照覆盖，到期只
                    // 决策一次（蓝牙连接风暴常伴随多次 add/remove）。
                    owner.pending_device_ids_ = std::move(ids);
                    if (owner.device_event_pending_) {
                        return;
                    }
                    owner.device_event_pending_ = true;
                    owner.device_event_timer_.expires_after(kDeviceEventMergeWindow);
                    owner.device_event_timer_.async_wait(
                        [gate](const asio::error_code& ec) noexcept {
                            if (ec) {
                                return; // 窗口被取消（stop 路径）：不决策
                            }
                            gate->invoke([](ClientRuntime& owner) noexcept {
                                owner.service_devices_changed();
                            });
                        });
                });
            });
    } catch (const std::exception& e) {
        log_warn_fmt("client runtime: device event dispatch failed, snapshot dropped: {}",
            format_exception_message(e));
    } catch (...) {
        log_warn("client runtime: device event dispatch failed, snapshot dropped");
    }
}

void ClientRuntime::service_devices_changed() noexcept
{
    device_event_pending_ = false;
    std::lock_guard lock(lifecycle_mutex_);
    // 非运行期不决策（快照留在 pending_device_ids_；下一份事件重新进入窗口）。
    if (state_.load(std::memory_order_acquire) != RuntimeState::Running) {
        return;
    }
    if (!playback_) {
        return;
    }
    // 路由决策全部在 PlaybackManager（跟随 / eager 回退 / 自动切回）。
    // 触发了事务则吸收可能待处理的设备错误标志：notify 驱动的 eager
    // restart 与错误驱动恢复处理的是同一次设备消失，避免双重 restart。
    if (playback_->on_devices_changed(pending_device_ids_)) {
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
                log_error_fmt("ClientRuntime: rejecting playback route change; endpoint format query failed: {}",
                    audio::audio_error_name(target_format.error()));
                return std::unexpected(target_format.error());
            }
            if (*target_format != playback_endpoint_format_) {
                log_error_fmt("ClientRuntime: rejecting playback route change before stopping current stream (target={}ch/{}Hz/enc={}, configured={}ch/{}Hz/enc={})",
                    target_format->channels, target_format->sample_rate,
                    static_cast<int>(target_format->encoding), playback_endpoint_format_.channels,
                    playback_endpoint_format_.sample_rate,
                    static_cast<int>(playback_endpoint_format_.encoding));
                return std::unexpected(audio::AudioError::FormatUnsupported);
            }
        } catch (...) {
            log_error("ClientRuntime: endpoint format query threw during playback route change");
            return std::unexpected(audio::AudioError::BackendFailed);
        }
    }
    log_info_fmt("client runtime: set_playback_device target={} route_mode={} active_device={} jb_water={:.2f} jb_used={}/{}",
        target ? target->value() : std::string("follow_system"),
        audio::route_intent_owner_label(playback_->intent_owner()),
        playback_->active_device() ? playback_->active_device()->value() : std::string("unknown"),
        jb_ ? jb_->water_level() : 0.0,
        jb_ ? jb_->used_slots() : 0,
        jb_ ? jb_->capacity_slots() : 0);
    const auto result = playback_->set_playback_device(std::move(target));
    log_info_fmt("client runtime: set_playback_device done: {} jb_water={:.2f} jb_used={}/{}",
        result.has_value() ? "ok" : audio::audio_error_name(result.error()),
        jb_ ? jb_->water_level() : 0.0,
        jb_ ? jb_->used_slots() : 0,
        jb_ ? jb_->capacity_slots() : 0);
    if (result.has_value()) {
        // 切换成功：吸收切换事务期间（以及旧流 stop() 阶段）投递的设备错误
        // 标志——否则下一次 service_playback_recovery 会把它当成"设备出了事"，
        // 在**刚切好的新流**上再做一次多余 restart（stop+start），轻则多一段
        // 静音、重则耗尽重试预算直达 Fatal 把整条连接停掉。与自动跟随路径
        // （service_default_device_follow）的吸收语义对称。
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
                    log_warn_fmt(
                        "client runtime degraded: UDP path dead (no heartbeat ACK for {} intervals, association was established)",
                        consecutive_misses);
                } else {
                    log_warn_fmt("client runtime degraded: no heartbeat ACK for {} consecutive intervals",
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
    auto state = state_.load(std::memory_order_acquire);
    for (;;) {
        if (state == RuntimeState::Starting || state == RuntimeState::Running) {
            if (state_.compare_exchange_weak(state, RuntimeState::Degraded,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                log_warn_fmt("client runtime degraded: control plane dead ({})",
                    status == net::ControlClient::KeepaliveStatus::SessionGone
                        ? "session gone"
                        : "transport dead");
                return;
            }
            continue;
        }
        return;
    }
}

void ClientRuntime::on_reanchor_sanity_failure(std::uint64_t rejections) noexcept
{
    if (rejections == 0) {
        return;
    }
    auto state = state_.load(std::memory_order_acquire);
    for (;;) {
        if (state == RuntimeState::Starting || state == RuntimeState::Running) {
            if (state_.compare_exchange_weak(state, RuntimeState::Degraded,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                log_warn_fmt("client runtime degraded: rejected {} absurd JitterBuffer reanchor requests",
                    rejections);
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
    const auto target = static_cast<std::uint64_t>(static_cast<double>(total) * 0.99);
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
    // Identity remains a direct JB/playout pull into the backend-owned buffer.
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

// 播放侧对账：JB 刚播出的 slots 个槽，逐个去 store 取同一个序号比较字节。
//
// **前提：本次 pull 必须正好耗尽整数个槽。** 设备周期不是 F 的整数倍时
// （例如 336 帧对 F=175 = 1.92 槽），播出的样本流与槽边界不对齐，
// 按槽切分比较会得到大面积假差异——实测 F=175 时 diff≈96%，F=168 时 diff≈0。
// 因此该对账只在 frame_count 整除 frames_filled 时才有意义。
// 只读不写播放状态；store 的 floor 会被这次读取推进，所以序号倒退（reanchor）
// 之后的槽会取不到，按 absent 计数——那不是错误，是"对账窗口已滑过"。
void ClientRuntime::check_playout_store(std::uint64_t first_seq, std::uint32_t slots,
    std::span<const std::byte> played) noexcept
{
    if (playout_check_ == nullptr || frame_bytes_ == 0) {
        return;
    }
    const auto slot_bytes = static_cast<std::size_t>(frame_count_) * frame_bytes_;
    if (slot_bytes == 0 || played.size() < static_cast<std::size_t>(slots) * slot_bytes) {
        return;
    }
    std::uint64_t same = 0;
    std::uint64_t diff = 0;
    std::uint64_t absent = 0;
    for (std::uint32_t i = 0; i < slots; ++i) {
        const auto pulled = playout_check_->pull_sequence(first_seq + i);
        const auto* expected = played.data() + static_cast<std::size_t>(i) * slot_bytes;
        if (pulled.kind != net::PacketStorePullKind::Packet
            || pulled.packet.payload_size != slot_bytes) {
            ++absent;
        }
        else if (std::memcmp(pulled.packet.payload_storage.data(), expected, slot_bytes) == 0) {
            ++same;
        }
        else {
            ++diff;
        }
    }
    psc_slots_.fetch_add(slots, std::memory_order_relaxed);
    psc_same_.fetch_add(same, std::memory_order_relaxed);
    psc_diff_.fetch_add(diff, std::memory_order_relaxed);
    psc_absent_.fetch_add(absent, std::memory_order_relaxed);
}

std::uint32_t ClientRuntime::pull_session_playback(std::span<std::byte> output) noexcept
{
    // ---- --playout-store：store 是唯一持时窗口，JB 不参与 ----
    // 具体取帧/速率修正/回退都在 audio::StorePlaybackStage 里（可单测）。
    if (playout_store_ != nullptr) {
        const auto result = store_stage_.pull(output, steady_now_ns());
        psv_silence_.fetch_add(result.silence_frames, std::memory_order_relaxed);
        psv_missing_.fetch_add(result.missing_slots, std::memory_order_relaxed);
        psv_marker_.fetch_add(result.marker_slots, std::memory_order_relaxed);
        psv_late_.fetch_add(result.late, std::memory_order_relaxed);
        psv_oow_.fetch_add(result.out_of_window, std::memory_order_relaxed);
        psv_plc_.fetch_add(result.plc_slots, std::memory_order_relaxed);
        psv_fill_.fetch_add(result.fill_slots, std::memory_order_relaxed);
        psv_plc_fail_.fetch_add(result.plc_fail_slots, std::memory_order_relaxed);
        psv_decode_fail_.fetch_add(result.decode_fail_slots, std::memory_order_relaxed);
        if (result.reanchor) {
            psv_reanchor_.fetch_add(1, std::memory_order_relaxed);
        }
        accumulate_playout_age(result.play_age_ns);
        if (frame_bytes_ != 0) {
            last_callback_frames_.store(
                static_cast<std::uint32_t>(output.size() / frame_bytes_),
                std::memory_order_relaxed);
        }
        return result.frames_filled;
    }

    // 几何地板的权威观测：本次 callback 实际请求的帧数（backend 决定，可能
    // 大于 start 时的请求值）。relaxed 原子缓存，控制线程的
    // sync_geometric_floor 读取后校正 controller。
    if (frame_bytes_ != 0) {
        last_callback_frames_.store(
            static_cast<std::uint32_t>(output.size() / frame_bytes_),
            std::memory_order_relaxed);
    }
    if (jb_ == nullptr) {
        return 0;
    }
    // ---- 速率执行器（S5）----
    // 水位误差 → 播放速度倍率 → 从 JB 取 k/ratio 帧、重采样成恰好 k 帧。
    // ratio 恒等时结果与直通逐样本相同（除了重采样器的 1 帧群延迟）。
    std::uint32_t frames_filled = 0;
    std::uint32_t silence_frames = 0;
    if (!rate_control_enabled_ || frame_bytes_ == 0) {
        const auto result = jb_->pull(output, steady_now_ns());
        accumulate_playout_age(result.playout_age_ns);
        frames_filled = result.frames_filled;
        silence_frames = result.silence_frames;
        // 播放侧对账（只在恒等直通路径上做：速率控制路径的取帧预算与
        // "JB 播了哪些槽"不是一一对应，硬对齐会得到假的差异）。
        if (playout_check_ != nullptr && frame_count_ != 0) {
            const auto played_slots = result.frames_filled / frame_count_;
            const auto advanced = static_cast<std::uint64_t>(played_slots) + result.skipped_slots;
            if (played_slots != 0 && jb_->play_sequence() >= advanced) {
                const auto slot_bytes = static_cast<std::size_t>(frame_count_) * frame_bytes_;
                check_playout_store(jb_->play_sequence() - advanced, played_slots,
                    std::span<const std::byte>(output.data(),
                        static_cast<std::size_t>(played_slots) * slot_bytes));
            }
        }
    } else {
        const auto now = std::chrono::steady_clock::now();
        double dt_ms = packet_ms_;
        if (last_rate_pull_ != std::chrono::steady_clock::time_point { }) {
            dt_ms = std::chrono::duration<double, std::milli>(now - last_rate_pull_).count();
            dt_ms = std::clamp(dt_ms, 0.1, 100.0);
        }
        last_rate_pull_ = now;

        const double lead_ms = static_cast<double>(jb_->lead_slots()) * packet_ms_;
        const double target_ms = static_cast<double>(jb_->target_slots()) * packet_ms_;
        const double ratio = rate_actuator_.update(lead_ms, target_ms, dt_ms);

        const auto k = static_cast<std::uint32_t>(output.size() / frame_bytes_);
        // 平滑的源帧预算：只由 ratio 决定，不受重采样器缓冲余量影响。
        rate_source_accum_ += static_cast<double>(k) * ratio;
        // 待执行的离散修正：每拍最多吃 k/4 帧，把一槽（F 帧）摊到约 4-6 拍（
        // 25-40ms）——听不出台阶，但比跳一整个槽温和得多。
        const auto budget = jb_->take_pending_correction_frames();
        // 排水速率随溢出量放大（与 target 的"远距快速跌落"同思路）：
        //   近平衡（<4 槽）用 k/64 ≈ 1.5%，听不出台阶；
        //   远距（≥4 槽）用 k/16 ≈ 6%，否则服务端一次 80ms 的采集突发要几十秒才排掉
        //   （实测 PCM 水位从 5 冲到 26 槽后长时间回不来）。
        const auto overhang_slots = jb_->lead_slots() > jb_->target_slots()
            ? jb_->lead_slots() - jb_->target_slots()
            : 0u;
        const auto divisor = overhang_slots >= 4u ? 16u : 64u;
        const auto max_corr = static_cast<std::int64_t>(std::max(1u, k / divisor));
        const auto correction = std::clamp(budget, -max_corr, max_corr);
        if (correction != budget) {
            jb_->refund_correction_frames(budget - correction);
        }
        rate_source_accum_ += static_cast<double>(correction);
        auto want = static_cast<std::uint32_t>(
            std::max(0.0, rate_source_accum_));
        rate_source_accum_ -= static_cast<double>(want);
        const auto bytes = static_cast<std::size_t>(want) * frame_bytes_;
        // RT 路径**不允许扩容**：scratch 只按"一次 pull 的最大帧数"预分配。
        // 若实际 demand 超出契约（后端给出意外大的 callback、或源帧预算异常），
        // 本拍退回直通——丢掉速率修正，但音频与计数都正确，且绝不在音频线程分配。
        if (want != 0 && bytes > rate_scratch_.size()) {
            rate_scratch_overflow_.fetch_add(1, std::memory_order_relaxed);
            const auto result = jb_->pull(output, steady_now_ns());
            accumulate_playout_age(result.playout_age_ns);
            frames_filled = result.frames_filled;
            silence_frames = result.silence_frames;
        } else {
            if (want != 0) {
                const auto result = jb_->pull(
                    std::span<std::byte>(rate_scratch_.data(), bytes), steady_now_ns());
                accumulate_playout_age(result.playout_age_ns);
                silence_frames += result.silence_frames;
                if (connect_result_.audio_format.encoding == audio::AudioEncoding::PCM_F32LE) {
                    rate_resampler_.push_f32(
                        std::span<const float>(reinterpret_cast<const float*>(rate_scratch_.data()),
                            static_cast<std::size_t>(want) * connect_result_.audio_format.channels),
                        want);
                } else {
                    rate_resampler_.push_s16(
                        std::span<const std::int16_t>(
                            reinterpret_cast<const std::int16_t*>(rate_scratch_.data()),
                            static_cast<std::size_t>(want)
                                * connect_result_.audio_format.channels),
                        want);
                }
            }
            if (connect_result_.audio_format.encoding == audio::AudioEncoding::PCM_F32LE) {
                rate_resampler_.pull_f32(
                    std::span<float>(reinterpret_cast<float*>(output.data()),
                        static_cast<std::size_t>(k) * connect_result_.audio_format.channels),
                    k, ratio);
            } else {
                rate_resampler_.pull_s16(
                    std::span<std::int16_t>(reinterpret_cast<std::int16_t*>(output.data()),
                        static_cast<std::size_t>(k) * connect_result_.audio_format.channels),
                    k, ratio);
            }
            frames_filled = k;
        }
    }
    playback_pull_calls_.fetch_add(1, std::memory_order_relaxed);
    playback_pull_frames_.fetch_add(frames_filled, std::memory_order_relaxed);
    playback_pull_silence_frames_.fetch_add(silence_frames, std::memory_order_relaxed);
#if AQUA_CLIENT_RT_DEBUG_LOG
    // 消费侧节拍（约 100Hz）：请求/吐出/静音 + 当时水位。到达侧 JBT 给的是
    // "包到了"，这行给的是"播走了"——两边对上才能看见 10ms/10.667ms 拍频。
    log_trace_fmt("ClientRT pull: req={}fr filled={} sil={} lead={} target={} skipped={}",
        output.size() / (frame_bytes_ != 0 ? frame_bytes_ : 1), frames_filled,
        silence_frames, jb_->lead_slots(), jb_->target_slots(), 0);
#endif
    return frames_filled;
}

aqua::diagnostics::ClientDiagnosticsSnapshot ClientRuntime::take_diagnostics_snapshot() const noexcept
{
    // playback_ 的读取必须在 lifecycle_mutex_ 内：它与 destroy()/stop() 并发时
    // 是 use-after-free（CallbackGate 只保护异步 post 路径，而本方法由 C API /
    // JNI 轮询线程**直接**调用，不走 post）。此前本方法漏了这把锁，与
    // service_playback_recovery 等处建立的约定不一致；另外
    // preferred_or_active_device() 会读 std::string，与 switch_to 并发即数据竞争。
    // 本方法不被任何已持该锁的方法调用（调用方只有 C API 两处），无嵌套死锁。
    // 临界区只做快照拷贝，成本可忽略。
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
    }

    snapshot.net.injected_audio_drops = injected_drops_.load(std::memory_order_relaxed);
    snapshot.net.heartbeat_ack_count = udp_.heartbeat_ack_count();
    snapshot.net.heartbeat_ack_misses = udp_.consecutive_heartbeat_ack_misses();
    snapshot.net.heartbeat_ack_age_ms = udp_.heartbeat_ack_age_ms();
    snapshot.net.heartbeat_failed = udp_.heartbeat_failed();
    snapshot.net.heartbeat_handshake_send_attempts = udp_.heartbeat_handshake_send_attempts();
    snapshot.net.heartbeat_ack_miss_events = udp_.heartbeat_ack_miss_events();
    // Phase 0 观测快照（estimator 缺席如未启动时保持 0）。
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
        // ---- 第二轮诊断扩充（2026-10-19）：观测分母 + base 是否确立 ----
        // packets 是丢包率的分母（此前只有分子）；base_set 消除
        // "base_delay=0 是没建立还是真为 0"的歧义。
        auto& ne = snapshot.net_ex;
        ne.estimator_packets = estimates.packets;
        ne.estimator_gap_events = estimates.gap_events;
        ne.estimator_missing_packets = estimates.missing_packets;
        ne.estimator_base_set = estimates.base_set;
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

    auto& jb = snapshot.jitter_buffer;
    if (jb_ != nullptr) {
        jb.water_level = jb_->water_level();
        jb.used_slots = jb_->used_slots();
    jb.source_frames_pushed = jb_->source_frames_pushed();
    jb.source_frames_consumed = jb_->source_frames_consumed();

    jb.rate_ratio = rate_actuator_.ratio();
    jb.anchored = jb_->started();
    // --playout-store 的窗口计数。
    if (playout_store_ != nullptr) {
        auto& psv = snapshot.playout_store;
        psv.enabled = true;
        psv.silence_frames = psv_silence_.load(std::memory_order_relaxed);
        psv.missing_slots = psv_missing_.load(std::memory_order_relaxed);
        psv.marker_slots = psv_marker_.load(std::memory_order_relaxed);
        psv.reanchors = psv_reanchor_.load(std::memory_order_relaxed);
        psv.late = psv_late_.load(std::memory_order_relaxed);
        psv.out_of_window = psv_oow_.load(std::memory_order_relaxed);
        psv.epoch = playout_store_->epoch();
        psv.play_sequence = playout_store_->play_sequence();
        psv.start_lead_ms = static_cast<double>(playout_store_->start_lead_frames()) * packet_ms_
            / static_cast<double>(frame_count_);
        psv.start_skip_ms = static_cast<double>(playout_store_->start_skip_frames()) * packet_ms_
            / static_cast<double>(frame_count_);
        const auto lead = playout_store_->take_lead_stats();
        psv.lead_p50_ms = lead.p50_ms;
        psv.lead_p99_ms = lead.p99_ms;
        psv.lead_over_double = lead.over_double_target;
        psv.forward_jumps = playout_store_->forward_jumps();
        psv.plc_slots = psv_plc_.load(std::memory_order_relaxed);
        psv.fill_slots = psv_fill_.load(std::memory_order_relaxed);
        psv.plc_fail_slots = psv_plc_fail_.load(std::memory_order_relaxed);
        psv.decode_fail_slots = psv_decode_fail_.load(std::memory_order_relaxed);
        psv.decode_p99_us = decoder_ != nullptr
            ? decoder_->take_decode_timing().p99_us
            : 0.0;
        psv.init_target_ms = static_cast<double>(
            playout_store_->policy().config().target_packets(packet_ms_)) * packet_ms_;
        psv.target_now_ms = static_cast<double>(playout_store_->target_packets()) * packet_ms_;
        psv.target_changes = playout_store_->target_changes();
        // 开播跳槽只发生一次：在诊断线程补一行 info，真机上"开播少了一小段"才查得到。
        if (!start_skip_logged_ && psv.start_skip_ms > 0.0) {
            start_skip_logged_ = true;
            log_info_fmt(
                "ClientRuntime: playout starts at slot {} (skipped {} slots = {:.1f}ms) init_tgt={}",
                playout_store_->play_sequence(), playout_store_->start_skip_slots(),
                static_cast<double>(playout_store_->start_skip_slots()) * packet_ms_,
                playout_store_->policy().config().target_packets(packet_ms_));
        }    }
    // P1.3 播放侧对账窗口（读后清零）。
    if (playout_check_ != nullptr) {
        auto& psc = snapshot.playout_store_check;
        psc.enabled = true;
        psc.slots = psc_slots_.exchange(0, std::memory_order_relaxed);
        psc.same = psc_same_.exchange(0, std::memory_order_relaxed);
        psc.diff = psc_diff_.exchange(0, std::memory_order_relaxed);
        psc.absent = psc_absent_.exchange(0, std::memory_order_relaxed);
    }
    // P1.2 影子对账：只在开启时读（读后清零），关闭时零开销。
    if (packet_store_audit_ != nullptr) {
        auto& psa = snapshot.packet_store_audit;
        const auto s = packet_store_audit_->take();
        psa.enabled = true;
        psa.pushes = s.pushes;
        psa.verified = s.verified;
        psa.mismatch = s.mismatch;
        psa.holes = s.holes;
        psa.late = s.late;
        psa.out_of_window = s.out_of_window;
        psa.extension_mismatch = s.extension_mismatch;
        psa.markers_verified = s.markers_verified;
        psa.kind_mismatch = s.kind_mismatch;
    }
    {
        const auto dec = decoder_ != nullptr
            ? decoder_->take_decode_timing()
            : audio::CodecTimingStats { };
        jb.decode_mean_us = dec.mean_us;
        jb.decode_p99_us = dec.p99_us;
        jb.decode_max_us = dec.max_us;
    }
    const auto age_count = age_count_.load(std::memory_order_relaxed);
    const auto age_sum_ns = age_sum_ns_.load(std::memory_order_relaxed);
    jb.playout_age_ms = age_count == 0
        ? 0.0
        : static_cast<double>(age_sum_ns) / static_cast<double>(age_count) / 1.0e6;
    jb.playout_age_max_ms = static_cast<double>(age_max_ns_.load(std::memory_order_relaxed)) / 1.0e6;
    jb.playout_age_p99_ms = playout_age_p99_ms();
    age_sum_ns_.store(0, std::memory_order_relaxed);
    age_count_.store(0, std::memory_order_relaxed);
    age_max_ns_.store(0, std::memory_order_relaxed);
    for (auto& bucket : age_hist_) {
        bucket.store(0, std::memory_order_relaxed);
    }
        jb.capacity_slots = jb_->capacity_slots();
        jb.reanchor_count = jb_->reanchor_count();
        jb.reanchor_requests = jb_->reanchor_requests();
        jb.reanchor_cancels = jb_->reanchor_cancels();
        jb.reanchor_sanity_rejections = jb_->reanchor_sanity_rejections();
        jb.last_reanchor_sequence = jb_last_reanchor_sequence();
        jb.push_accepted = jb_->push_accepted();
        jb.push_rejected = jb_->push_rejected();
        jb.push_rejected_late = jb_->push_rejected_late();
        jb.push_rejected_slot_busy = jb_->push_rejected_slot_busy();
        jb.push_rejected_invalid = jb_->push_rejected_invalid();
        jb.push_rejected_sanity = jb_->push_rejected_sanity();
        jb.pull_calls = jb_->pull_calls();
        jb.pull_frames = jb_->pull_frames();
        jb.pull_silence_frames = jb_->pull_silence_frames();
        jb.fill_episodes = jb_->fill_episodes();
        jb.fill_corrected_slots = jb_->fill_corrected_slots();
        jb.drop_episodes = jb_->drop_episodes();
        jb.drop_skipped_slots = jb_->drop_skipped_slots();
        jb.splice_events = jb_->splice_events();
        jb.lead_slots = jb_->lead_slots();
        // Phase 1：当前 target + 实际 lead + estimator jitter 同一快照可读，
        // 可解释 target 为什么变化、JB 为什么没达到 target。
        jb.target_slots = jb_->target_slots();
        const auto sample_rate = connect_result_.audio_format.sample_rate;
        const double packet_ms = sample_rate > 0 && frame_count_ > 0
            ? static_cast<double>(frame_count_) * 1000.0 / static_cast<double>(sample_rate)
            : 0.0;
        jb.target_ms = static_cast<double>(jb.target_slots) * packet_ms;
        jb.lead_ms = static_cast<double>(jb.lead_slots) * packet_ms;
        // lead 趋势（S3）：只有这里采样，节奏与诊断 tick 一致。
        // 预滚期间 lead 从 0 爬到 target，是启动瞬态而不是漂移；把它算进斜率会让
        // 每次连接的 slope 都变成几十 ms/min。
        // 判断用 `started()`（play_seq != kNoPlaySeq）——**不能用 `play_sequence != 0`**：
        // 序列号 0 是合法值，而"未锚定"的哨兵是 UINT64_MAX（见 jitter_buffer.cpp 的
        // kNoPlaySeq）。用错哨兵等于没有过滤，实测斜率因此被启动段污染成 +25ms/min。
        if (jb_->started()) {
            const auto now_tp = std::chrono::steady_clock::now();
            if (anchor_at_ == std::chrono::steady_clock::time_point { }) {
                anchor_at_ = now_tp;
            }
            // 预热：锚定后水位还要从 startup 水位爬到 target（几秒），那段是启动
            // 的一部分，不是漂移。不预热的话前两三分钟的斜率会被它主导（实测
            // 曾出现 +87.9ms/min → −19.0ms/min 的乱跳）。
            if (now_tp - anchor_at_ >= std::chrono::seconds(10)) {
                lead_trend_.sample(now_tp, jb.lead_ms);
            }
        }
        snapshot.lead_trend = lead_trend_.stats();
        jb.play_sequence = jb_->play_sequence();
        jb.highest_received_sequence = jb_->highest_received_sequence();
        jb.consecutive_silence_frames = jb_->consecutive_silence_frames();
        jb.max_silence_run_frames = jb_->max_silence_run_frames();
        jb.episode_state = static_cast<std::int32_t>(jb_->episode_state());
        jb.reanchor_pending = jb_->reanchor_pending();
        jb.reanchor_target_sequence = jb_->reanchor_target_sequence();
        // Phase 2 欠载预算 / concealment（ratio 与单次长度是验收
        // 指标，所以分子分母必须同快照给出）。
        jb.underrun_events = jb_->underrun_events();
        jb.underrun_frames = jb_->underrun_frames();
        jb.max_consecutive_underrun_slots = jb_->max_consecutive_underrun_slots();
        jb.concealed_slots = jb_->concealed_slots();
        jb.concealed_saturated_slots = jb_->concealed_saturated_slots();
        jb.late_useful_packets = jb_->late_useful_packets();
        const auto pull_frames = jb.pull_frames;
        jb.underrun_ratio = pull_frames > 0
            ? static_cast<double>(jb.underrun_frames) / static_cast<double>(pull_frames)
            : 0.0;
        // duty 用帧口径：F 来自会话格式（未建连时 frame_count_ = 0 → 比值 0）。
        const auto slot_frames = static_cast<std::uint64_t>(frame_count_);
        jb.fill_duty = pull_frames > 0
            ? static_cast<double>(jb.fill_corrected_slots * slot_frames) / static_cast<double>(pull_frames)
            : 0.0;
        jb.drop_duty = pull_frames > 0
            ? static_cast<double>(jb.drop_skipped_slots * slot_frames) / static_cast<double>(pull_frames)
            : 0.0;
        // ---- 第二轮诊断扩充（2026-10-19）：第三项序列 + 开关可见性 ----
        auto& jbe = snapshot.jitter_buffer_ex;
        jbe.oldest_received_sequence = jb_->oldest_received_sequence();
        jbe.conceal_enabled = jb_->conceal_enabled();
        jbe.conceal_max_slots = jb_->conceal_max_slots();
        jbe.splice_enabled = jb_->splice_enabled();
        jbe.splice_xfade_frames = jb_->splice_xfade_frames();
        jbe.startup_slots = jb_->startup_slots();
        jbe.initial_target_slots = jb_->initial_target_slots();
        jbe.reanchor_dropped_slots = jb_->reanchor_dropped_slots();
        jbe.reanchor_dropped_last = jb_->reanchor_dropped_last();
        jbe.reanchor_reason = jb_->last_reanchor_reason();
    }

    // ---- Buffer 决策层观测（末尾追加）----
    // 三部分来源不同，故不塞进上面的 jb/estimator 块：controller（决策层）/
    // estimator（观测层尾部）/ jb（执行层水位带与 run）。controller_ 只在自适应
    // 模式创建（--jb-fixed-target 时为空）→ adaptive=false，其余字段留 0。
    auto& jc = snapshot.jitter_control;
    if (jb_ != nullptr) {
        // 四个带值必须整体取（bands() 单快照）：连着读四个单值 getter 会拿到
        // 不同 target 的带值，诊断就没法解释"为什么 Fill/Drop"。
        const auto bands = jb_->bands();
        jc.band_warning_low = bands.warning_low;
        jc.band_normal_low = bands.normal_low;
        jc.band_normal_high = bands.normal_high;
        jc.band_warning_high = bands.warning_high;
        jc.conceal_run_slots = jb_->conceal_run_slots();
        jc.underrun_run_slots = jb_->underrun_run_slots();
    }
    if (estimator_ != nullptr) {
        const auto estimates = estimator_->estimates();
        jc.stall_events = estimates.stall_events;
        jc.stall_peak_ms = estimates.stall_peak_ms;
        jc.last_stall_gap_ms = estimates.last_stall_gap_ms;
        jc.arrival_interval_ms = estimates.arrival_interval_ms;
    }
    // 切换事务序号（末尾追加）：来源 PlaybackManager，每笔 switch_to 递增。
    // 放在 jb_/estimator_/controller_ 三个判断之外——它只依赖 playback_，固定
    // 模式下同样需要（手动/自动切换在固定模式也会发生）。
    if (playback_ != nullptr) {
        snapshot.switch_seq = playback_->switch_seq();
    }

    if (controller_ != nullptr) {
        jc.adaptive = true;
        jc.desired_slots = controller_->last_desired();
        jc.tail_margin_slots = controller_->last_tail_margin();
        if (estimator_ != nullptr) {
            const auto tail = estimator_->estimates();
            jc.tail_p99_ms = tail.tail_p99_ms;
            jc.tail_samples = tail.tail_samples;
        }
        jc.min_slots = controller_->min_target();
        jc.geometric_floor_slots = applied_geometric_floor_slots_.load(std::memory_order_relaxed);
        jc.max_slots = controller_->max_target();
        jc.margin_source = static_cast<std::int32_t>(controller_->margin_source());
        jc.path = static_cast<std::int32_t>(controller_->path());
        jc.floor_bound = controller_->floor_bound();
        jc.cap_bound = controller_->cap_bound();
        jc.underrun_penalty = controller_->underrun_penalty();
        jc.dwell_remaining_ms = controller_->dwell_remaining_ms();
        jc.fall_room_slots = controller_->fall_room_slots();
        // ---- 第二轮诊断扩充（2026-10-19）：拆解"target 为什么是这个值"的最后几项 ----
        auto& jce = snapshot.jitter_control_ex;
        jce.effective_min_slots = controller_->effective_min();
        jce.in_storm = controller_->in_storm();
        jce.last_stall_margin_slots = controller_->last_stall_margin();
        jce.stall_peak_cap_slots = controller_->stall_peak_cap_slots();
        jce.fall_rate_slots_per_sec = controller_->fall_rate_slots_per_sec();
    }

    snapshot.playback.pull_calls = playback_pull_calls();
    snapshot.playback.pull_frames = playback_pull_frames();
    snapshot.playback.pull_silence_frames = playback_pull_silence_frames();
    snapshot.playback.format_stage_overflows = playback_format_overflow_.load(std::memory_order_relaxed);

    snapshot.stream = playback_ ? playback_->stream_info() : audio::AudioStreamInfo { };

    // ---- 第二轮诊断扩充（2026-10-19；全部末尾追加，保 C API ABI）----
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
        // 端到端（客户端侧）：JB 等待 + 端点缓冲。两者都是"到达之后"的部分。
        // 端点延迟优先用 GetStreamLatency；共享模式下不少驱动对它返回 0，
        // 此时退化为"端点里还压着的帧 + 正在渲染的一个周期"——这是共享模式
        // 输出延迟的合理估计（不包含 DAC 之后的模拟段）。
        double endpoint_ms = static_cast<double>(si.endpoint_latency_ns) / 1.0e6;
        if (endpoint_ms <= 0.0 && si.sample_rate != 0) {
            const auto queued = static_cast<double>(si.output_buffering_frames
                + si.engine_period_frames);
            endpoint_ms = queued * 1000.0 / static_cast<double>(si.sample_rate);
        }
        snapshot.jitter_buffer.e2e_ms = snapshot.jitter_buffer.playout_age_ms + endpoint_ms;

        // ---- 延迟账本（P4）----
        // 互不重叠的四段：解码 / 存店等待 / 端点缓冲；e2e 是独立测出来的总数。
        // `playout_age_ms` 已经**包含**解码耗时（包到店时解码已完成），所以
        // store = age - decode；若某天解码移出这条路径，这里会立刻显示为"未归因"。
        {
            auto& ledger = snapshot.ledger;
            ledger.clear();
            const double decode_ms = snapshot.jitter_buffer.decode_mean_us / 1000.0;
            ledger.add_info("dec", decode_ms);
            const double age_ms = snapshot.jitter_buffer.playout_age_ms;
            ledger.add("store", std::max(0.0, age_ms - decode_ms));
            ledger.add("ep", endpoint_ms);
            ledger.set_total(snapshot.jitter_buffer.e2e_ms);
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
        // 最近一次回调请求的帧数 = 几何地板的权威输入（stream.frames_per_burst
        // 只是"start 到第一次回调"窗口内的回退值）。
        pe.callback_frames = last_callback_frames_.load(std::memory_order_relaxed);
        // 系统 SRC 是否改过采样率：两端都已知时比较即可（不依赖后端单独上报，
        // AAudio / WASAPI 通用）。任一为 0 = 尚未建立，不算差异。
        pe.sample_rate_adjusted = si.sample_rate != 0
            && connect_result_.audio_format.sample_rate != 0
            && si.sample_rate != connect_result_.audio_format.sample_rate;
        pe.callback_cost_ns = si.callback_cost_ns;
        pe.callback_cost_max_ns = si.callback_cost_max_ns;
        pe.callback_overruns = si.callback_overruns;

        auto& ne = snapshot.net_ex;
        ne.rx_consecutive_errors = snapshot.net.transport.rx_consecutive_errors;
        ne.rx_last_error_code = snapshot.net.transport.rx_last_error_code;
        ne.udp_address_from_sentinel = false; // v2：没有通告地址，也就没有 sentinel 回落
        ne.udp_family = static_cast<std::int32_t>(connect_result_.udp_family);
        // 实际对端（观测值）。**刻意不进 C API 的扁平诊断数组**：那边是标量数组，
        // 装不下字符串；而同一信息已经由 aqua_connect_result_t.learned_udp_address
        // 提供给 Android（见 aqua_capi.cpp），不必在诊断里再搬一遍。
        ne.learned_peer_endpoint.clear();
        if (const auto learned = learned_peer_endpoint()) {
            ne.learned_peer_endpoint = learned->address().to_string() + ":"
                + std::to_string(learned->port());
        }

        auto& rf = snapshot.remote;
        rf.sample_rate = connect_result_.audio_format.sample_rate;
        rf.channels = connect_result_.audio_format.channels;
        rf.encoding = static_cast<std::int32_t>(connect_result_.audio_format.encoding);
        // AudioFormat 不带码率（只有 encoding/channels/rate）：码率在边界现算，
        // 与 Android/CLI 显示同口径（bytes_per_sample × channels × rate）。
        const auto& fmt = connect_result_.audio_format;
        rf.bitrate_kbps = fmt.sample_rate != 0
            ? static_cast<std::uint32_t>(fmt.bytes_per_sample() * fmt.channels * fmt.sample_rate / 1000)
            : 0;
        rf.frame_count = connect_result_.frame_count;
    }
    return snapshot;
}

} // namespace aqua::runtime
