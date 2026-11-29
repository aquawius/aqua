#include "aqua/runtime/server_runtime.h"

#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/duration.h"
#include "aqua/logger/logger.h"
#include "aqua/net/address/address_utils.h"
#include "aqua/net/net_error.h"
#include "aqua/runtime/packet_geometry.h"
#include "aqua/session/stream_profile.h"
#include "aqua/util/steady_time.h"

#include <cstdint>
#include <format>
#include <limits>
#include <new>
#include <random>
#include <span>
#include <stop_token>
#include <system_error>
#include <utility>

// Server 音频实时链诊断开关：on_capture_block / packetizer sink / dispatcher
// 都跑在音频实时线程上，同步日志破坏 RT 契约，仅 debug 构建开启。
#ifndef AQUA_SERVER_RT_DEBUG_LOG
#define AQUA_SERVER_RT_DEBUG_LOG 0
#endif

namespace aqua::runtime {
namespace {

    [[nodiscard]] audio::AudioDeviceDirection capture_direction(audio::AudioCaptureSource source) noexcept
    {
        switch (source) {
        case audio::AudioCaptureSource::INPUT_DEVICE:
            return audio::AudioDeviceDirection::INPUT;
        case audio::AudioCaptureSource::OUTPUT_LOOPBACK:
            return audio::AudioDeviceDirection::OUTPUT;
        }
        return audio::AudioDeviceDirection::NONE;
    }

    [[nodiscard]] std::optional<audio::AudioDeviceId> resolve_effective_capture_device(
        const ServerRuntimeConfig& config,
        const audio::AudioDeviceManager* device_mgr)
    {
        if (device_mgr == nullptr) {
            return std::nullopt;
        }
        const auto direction = capture_direction(config.capture.source);
        if (direction == audio::AudioDeviceDirection::NONE) {
            return std::nullopt;
        }
        const auto resolved = device_mgr->resolve(direction, config.capture.route.endpoint_request());
        if (!resolved) {
            return std::nullopt;
        }
        return resolved->id;
    }

    [[nodiscard]] audio::AudioFormat resolve_effective_format(
        const ServerRuntimeConfig& config,
        const audio::AudioDeviceManager* device_mgr,
        const std::optional<audio::AudioDeviceId>& effective_device)
    {
        if (config.format) {
            return *config.format;
        }
        if (device_mgr == nullptr || !effective_device) {
            return { };
        }
        const auto direction = capture_direction(config.capture.source);
        if (direction == audio::AudioDeviceDirection::NONE) {
            return { };
        }
        const auto result = device_mgr->default_format(direction, effective_device);
        return result ? *result : audio::AudioFormat { };
    }

    // 会话格式（编码器与 packetizer 认的几何）。Opus 只能 48 kHz，所以设备是 44.1k
    // 时会话仍是 48k，差异由采集侧的 resampler 消化。
    [[nodiscard]] audio::AudioFormat session_format_for(
        const audio::AudioFormat& capture, audio::MediaCodecKind codec) noexcept
    {
        if (codec != audio::MediaCodecKind::Opus || !capture.is_valid()) {
            return capture;
        }
        auto session = capture;
        session.sample_rate = config::DEFAULT_AUDIO_SAMPLE_RATE;
        return session;
    }

    // 会话的帧几何。规则本身在 runtime/packet_geometry.h（纯函数、可单测）；
    // 这里只把失败原因转成启动期日志。
    [[nodiscard]] std::uint32_t resolve_effective_packet_frames(
        std::uint32_t requested, double requested_ms, const audio::AudioFormat& format,
        audio::MediaCodecKind codec) noexcept
    {
        const auto geometry = resolve_packet_geometry(format, codec, requested, requested_ms);
        if (geometry.ok()) {
            return geometry.frames;
        }
        if (geometry.error == PacketGeometry::Error::PacketTooShort) {
            log_warn_fmt("event=server.config_rejected reason=packet_duration_too_short requested_frames={} requested_ms={:.3f} min_ms={}",
                requested, requested_ms, config::UDP_AUDIO_MIN_PACKET_MS);
        }
        return 0;
    }

    // 毫秒 → 微秒（ServerCapabilities 的 per-codec 默认时长用整数微秒表达）。
    // 取整公式在 audio::duration_us_from_ms（与客户端握手偏好的换算共用一份）；
    // 非法值（<=0 / >100 / NaN / inf）返回 0：start() 会先于能力使用拒绝配置。
    [[nodiscard]] std::uint32_t packet_us_for_ms(double ms) noexcept
    {
        if (!net::is_valid_packet_duration_ms(ms)) {
            return 0;
        }
        return audio::duration_us_from_ms(ms, config::UDP_AUDIO_MAX_PACKET_MS).value_or(0);
    }

    // 单族数据面的配置解析结果。
    struct FamilyPlane {
        // nullopt = 该族被关闭（CLI 的 `none`）。
        std::optional<net::UdpBindTarget> bind;
    };

    // 解析并校验一个族的绑定配置（控制面与数据面共用）；失败时打印可操作错误并返回 nullopt。
    //   - bind 为空 = 关闭该族；
    //   - bind 必须是**本族**字面量（v4 槽不收 v6/v4-mapped，反之亦然）；
    //   - v6 link-local 绑定必须带 zone id（否则内核 EINVAL，这里先给可读消息）。
    [[nodiscard]] std::optional<FamilyPlane> resolve_family_plane(
        const char* bind_option, const std::string& bind_address, net::IpFamily family)
    {
        const char* family_name = family == net::IpFamily::V4 ? "IPv4" : "IPv6";
        FamilyPlane plane;

        if (bind_address.empty()) {
            return plane;
        }

        asio::ip::address bind_addr {};
        try {
            bind_addr = ::aqua::net::parse_ip_address(bind_address);
        } catch (const std::exception& e) {
            log_error_fmt("event=server.config_rejected reason=invalid_ip_literal option=\"{}\" address=\"{}\" err=\"{}\"",
                aqua::log_quote(bind_option), aqua::log_quote(bind_address), aqua::log_quote(format_exception_message(e)));
            return std::nullopt;
        }
        if (!net::is_native_family(bind_addr, family)) {
            log_error_fmt("event=server.config_rejected reason=family_mismatch option=\"{}\" address=\"{}\" family={}",
                aqua::log_quote(bind_option), aqua::log_quote(bind_address), family_name);
            if (family == net::IpFamily::V4 && bind_addr.is_v6() && bind_addr.to_v6().is_v4_mapped()) {
                // 语义上是 IPv4，但文本形态是 IPv6：原样交给套接字层会开出 AF_INET6 socket。
                log_error_fmt("event=server.config_rejected reason=v4_mapped_ipv6 address=\"{}\"",
                    aqua::log_quote(bind_address));
            }
            return std::nullopt;
        }
        if (family == net::IpFamily::V6 && bind_addr.to_v6().is_link_local()
            && bind_address.find('%') == std::string::npos) {
            // scope id 是逐主机本地的接口索引；缺了它内核无法判断该走哪块网卡。
            log_error_fmt("event=server.config_rejected reason=link_local_zone_missing option=\"{}\" address=\"{}\" zone_id_required_for=\"{}\"",
                aqua::log_quote(bind_option), aqua::log_quote(bind_address), aqua::log_quote(bind_address));
            return std::nullopt;
        }

        // 显式 pin 具体地址 ⇒ 绑定失败必须致命；通配默认 ⇒ 允许降级（INV-5）。
        plane.bind = net::UdpBindTarget { bind_address, !bind_addr.is_unspecified() };
        return plane;
    }

    [[nodiscard]] std::string_view net_error_name_or_none(const std::optional<net::NetError>& error) noexcept
    {
        return error ? net::net_error_name(*error) : std::string_view { "none" };
    }

    struct DefaultStreamFailure {
        net::StreamReject reject = net::StreamReject::None;
        std::string detail;
    };

    // 构造"只表态 codec、不表态时长"时客户端会拿到的默认流，并按会话几何验证。
    // 包时长下限不在 validate_stream_key 里（它只管帧数/字节/Opus 白名单），所以
    // 这里再判一次 requested 与 floor 后的实际时长：0.4 ms PCM 会被后者拒掉。
    [[nodiscard]] std::optional<DefaultStreamFailure> check_default_stream(
        const net::ServerCapabilities& caps, audio::MediaCodecKind codec,
        const audio::AudioFormat& session_format)
    {
        net::StreamKey key;
        key.codec = codec;
        key.sample_rate = session_format.sample_rate;
        key.channels = session_format.channels;
        key.encoding = session_format.encoding;
        key.packet_us = caps.default_packet_us(codec);
        if (codec == audio::MediaCodecKind::Opus) {
            key.opus_bitrate_kbps = caps.default_opus_bitrate_kbps;
        }

        const auto validation = net::validate_stream_key(caps, key);
        if (!validation.ok()) {
            return DefaultStreamFailure { validation.reject,
                std::format("codec={} duration_ms={:.3f} sample_rate_hz={} channels={} detail={}",
                    audio::media_codec_kind_name(codec),
                    static_cast<double>(key.packet_us) / 1000.0, key.sample_rate,
                    key.channels, validation.detail) };
        }
        return std::nullopt;
    }

} // namespace

net::ServerCapabilities make_server_capabilities(const ServerRuntimeConfig& config) noexcept
{
    net::ServerCapabilities caps;
    // 两种 codec 是否可以提供给客户端完全由配置决定：PCM 是直通，Opus 用同一帧
    // 重新编码。能不能真的服务由 validate_stream_key 判（Opus 的 48k/声道/帧长
    // 白名单），不由"服务端自己跑的是哪个"预先排除——否则 PCM 服务端永远无法
    // 并行提供 Opus，而"PCM 低延迟 + Opus 省带宽并存"正是这个设计的用途。
    caps.allow_pcm = config.allow_pcm_connection;
    caps.allow_opus = config.allow_opus_connection;
    // 每流不同帧长需要块环（帧队列只能供一种帧长）。
    caps.per_stream_packet_duration = true;
    caps.max_frame_bytes = static_cast<std::uint32_t>(aqua::config::UDP_AUDIO_MAX_FRAME_BYTES);
    caps.min_frame_count = config::MIN_FRAMES_PER_SLOT;
    caps.max_datagram_bytes = static_cast<std::uint32_t>(aqua::config::UDP_AUDIO_PAYLOAD_BYTES);
    caps.default_pcm_packet_us = packet_us_for_ms(config.default_pcm_packet_duration_ms);
    caps.default_opus_packet_us = packet_us_for_ms(config.default_opus_packet_duration_ms);
    caps.default_opus_bitrate_kbps = config.default_opus_bitrate_kbps;
    return caps;
}

DefaultStreamCapabilities validate_default_stream_capabilities(
    const ServerRuntimeConfig& config, const audio::AudioFormat& session_format)
{
    DefaultStreamCapabilities out;
    out.caps = make_server_capabilities(config);

    // 主 codec 的默认流不可表达 = 服务端连"未表态客户端"的默认请求都答不出来，
    // 启动必须失败，而不是把 allow_xxx 广告出去再在第一次握手时拒人。
    if (const auto primary = check_default_stream(out.caps, config.default_codec, session_format)) {
        out.reject = primary->reject;
        out.detail = primary->detail;
        return out;
    }

    // 次级 codec 的默认流不可表达时，关闭它并保留主 codec 的服务能力（典型场景：
    // 44.1 kHz PCM 会话 + 默认允许的 Opus；Opus 固定 48 kHz，会话里无法表达）。
    const auto secondary = config.default_codec == audio::MediaCodecKind::Opus
        ? audio::MediaCodecKind::Pcm
        : audio::MediaCodecKind::Opus;
    const bool secondary_allowed = secondary == audio::MediaCodecKind::Opus
        ? out.caps.allow_opus
        : out.caps.allow_pcm;
    if (!secondary_allowed) {
        return out;
    }
    if (const auto failure = check_default_stream(out.caps, secondary, session_format)) {
        if (secondary == audio::MediaCodecKind::Opus) {
            out.caps.allow_opus = false;
        } else {
            out.caps.allow_pcm = false;
        }
        out.disabled_codecs.push_back(secondary);
        out.disabled_detail = failure->detail;
    }
    return out;
}

ServerRuntime::ServerRuntime(asio::io_context& ioc, const ServerRuntimeConfig& config)
    : config_(config)
    , ioc_(ioc)
    , device_mgr_(audio::create_device_manager())
    , effective_capture_device_(resolve_effective_capture_device(config_, device_mgr_.get()))
    , capture_format_(resolve_effective_format(config_, device_mgr_.get(), effective_capture_device_))
    , effective_format_(session_format_for(capture_format_, config_.default_codec))
    , effective_packet_frames_(resolve_effective_packet_frames(
          config_.packet_frames, config_.session_packet_duration_ms(), effective_format_,
          config_.default_codec))
    , sessions_(std::make_shared<session::SessionManager>())
    , udp_(ioc, sessions_)
    , timeline_(effective_format_)
    , dispatcher_(udp_)
{
    // RTP 流身份：ssrc 非零（0 留作"未定"哨兵，client 首包钉住后不再接受 0）；
    // timestamp 首帧偏移随机（RFC 3550，避免初值污染接收端延迟估计）。
    // thread_local mt19937_64 与 SessionManager 同源（random_device 播种一次）。
    thread_local std::mt19937_64 rng { [] {
        std::random_device rd;
        return static_cast<std::uint64_t>(rd()) << 32 | rd();
    }() };
    do {
        rtp_ssrc_ = static_cast<std::uint32_t>(rng());
    } while (rtp_ssrc_ == 0);
    rtp_timestamp_offset_ = static_cast<std::uint32_t>(rng());
    dispatcher_.set_rtp_timestamp_offset(rtp_timestamp_offset_);
    log_debug_fmt("event=server.created packet_frames={} frame_bytes={} rtp_ssrc=0x{:08X}",
        effective_packet_frames_, effective_format_.frame_bytes(), rtp_ssrc_);
}

ServerRuntime::~ServerRuntime()
{
    stop();
}

bool ServerRuntime::enter_starting() noexcept
{
    RuntimeState expected = RuntimeState::Created;
    const bool entered = state_.compare_exchange_strong(expected, RuntimeState::Starting,
        std::memory_order_acq_rel, std::memory_order_acquire);
    if (entered) {
        log_debug("event=server.state from=created to=starting");
    }
    return entered;
}

bool ServerRuntime::enter_stopping() noexcept
{
    auto state = state_.load(std::memory_order_acquire);
    for (;;) {
        if (state == RuntimeState::Stopping || state == RuntimeState::Stopped) {
            return false;
        }
        if (state_.compare_exchange_weak(state, RuntimeState::Stopping,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            log_debug("event=server.state to=stopping");
            return true;
        }
    }
}

void ServerRuntime::enter_stopped() noexcept
{
    state_.store(RuntimeState::Stopped, std::memory_order_release);
    log_debug("event=server.state to=stopped");
}

bool ServerRuntime::start()
{
    std::lock_guard lock(lifecycle_mutex_);
    if (!enter_starting()) {
        return false;
    }
    if (config_.capture.format.has_value()) {
        log_error("event=server.config_rejected reason=duplicate_capture_format option=capture.format");
        stop_locked();
        return false;
    }
    if (weak_from_this().expired()) {
        log_error("event=server.start_failed reason=not_shared_ptr");
        stop_locked();
        return false;
    }

    // ---- 配置期拒绝（在碰任何后端之前）----
    // per-codec 默认打包时长是**会话与逐流协商共同**的输入，非法值不能等到
    // 第一次握手才暴露；Opus 档位是产品菜单，不是编码器能力。
    if (!net::is_valid_packet_duration_ms(config_.default_pcm_packet_duration_ms)) {
        log_error_fmt("event=server.config_rejected reason=default_packet_duration_invalid codec=pcm option=--default-pcm-packet-duration-ms duration_ms={} valid_range_ms=0<ms<={}",
            config_.default_pcm_packet_duration_ms, config::UDP_AUDIO_MAX_PACKET_MS);
        stop_locked();
        return false;
    }
    if (!net::is_valid_packet_duration_ms(config_.default_opus_packet_duration_ms)) {
        log_error_fmt("event=server.config_rejected reason=default_packet_duration_invalid codec=opus option=--default-opus-packet-duration-ms duration_ms={} valid_range_ms=0<ms<={}",
            config_.default_opus_packet_duration_ms, config::UDP_AUDIO_MAX_PACKET_MS);
        stop_locked();
        return false;
    }
    if (!audio::is_product_opus_packet_duration_ms(config_.default_opus_packet_duration_ms)) {
        log_error_fmt("event=server.config_rejected reason=default_opus_packet_duration_not_product duration_ms={} product_ms=2.5/5/10/20",
            config_.default_opus_packet_duration_ms);
        stop_locked();
        return false;
    }
    if (config_.default_opus_bitrate_kbps < config::OPUS_MIN_BITRATE_KBPS
        || config_.default_opus_bitrate_kbps > config::OPUS_MAX_BITRATE_KBPS) {
        log_error_fmt("event=server.config_rejected reason=default_opus_bitrate_invalid option=--default-opus-bitrate-kbps bitrate_kbps={} valid_range_kbps={}..{}",
            config_.default_opus_bitrate_kbps, config::OPUS_MIN_BITRATE_KBPS,
            config::OPUS_MAX_BITRATE_KBPS);
        stop_locked();
        return false;
    }
    if (!config_.allow_pcm_connection && !config_.allow_opus_connection) {
        log_error("event=server.config_rejected reason=no_codec_connection_allowed options=--allow-pcm-connection,--allow-opus-connection");
        stop_locked();
        return false;
    }
    if (config_.default_codec == audio::MediaCodecKind::Pcm && !config_.allow_pcm_connection) {
        log_error("event=server.config_rejected reason=default_codec_disallowed codec=pcm option=--allow-pcm-connection=false");
        stop_locked();
        return false;
    }
    if (config_.default_codec == audio::MediaCodecKind::Opus && !config_.allow_opus_connection) {
        log_error("event=server.config_rejected reason=default_codec_disallowed codec=opus option=--allow-opus-connection=false");
        stop_locked();
        return false;
    }

    const auto frame_bytes = effective_format_.frame_bytes();
    // Validate user/configuration-facing invariants individually so the first visible
    // startup failure always carries an actionable reason at Error level.
    if (!effective_format_.is_valid()) {
        if (config_.format) {
            log_error("event=server.start_failed reason=invalid_audio_format");
        } else {
            log_error("event=server.start_failed reason=default_capture_format_unavailable");
        }
        stop_locked();
        return false;
    }
    if (effective_packet_frames_ < config::MIN_FRAMES_PER_SLOT) {
        if (config_.packet_frames != 0) {
            log_error_fmt("event=server.config_rejected reason=packet_frames_not_expressible frame_count={} codec={} channels={} sample_rate_hz={} min_frames={}",
                config_.packet_frames, static_cast<int>(config_.default_codec),
                effective_format_.channels, effective_format_.sample_rate,
                config::MIN_FRAMES_PER_SLOT);
        } else {
            // 默认时长这条路失败时，必须说清是"这个时长在当前 codec/格式下表达不出来"，
            // 而不是把用户送到 frame_count 的错误信息里（Opus 的产品档位只有 2.5/5/10/20 ms）。
            log_error_fmt("event=server.config_rejected reason=default_packet_duration_not_expressible codec={} duration_ms={} channels={} sample_rate_hz={}",
                static_cast<int>(config_.default_codec),
                config_.default_packet_duration_ms(config_.default_codec),
                effective_format_.channels, effective_format_.sample_rate);
        }
        stop_locked();
        return false;
    }
    // ---- 默认流能力校验（在广告 caps 之前）----
    // 每个 allow 的 codec 都会有一条"只表态 codec、不表态时长"的默认流；它必须能在
    // 当前会话几何下表达，否则不能写进握手能力。主 codec 失败 = 拒绝启动；次级
    // codec 失败 = 关闭该 codec 并告警（44.1 kHz 会话无法提供 Opus 就是这条路）。
    // caps 只在这里生成一次：流表/控制面协商与启动校验共用同一个对象，不会漂移。
    auto default_caps = validate_default_stream_capabilities(config_, effective_format_);
    if (default_caps.reject != net::StreamReject::None) {
        log_error_fmt("event=server.config_rejected reason=default_packet_duration_not_expressible codec={} duration_ms={} channels={} sample_rate_hz={} detail=\"{}\"",
            audio::media_codec_kind_name(config_.default_codec),
            config_.default_packet_duration_ms(config_.default_codec),
            effective_format_.channels, effective_format_.sample_rate,
            aqua::log_quote(default_caps.detail));
        stop_locked();
        return false;
    }
    if (!default_caps.disabled_codecs.empty()) {
        disabled_codec_detail_ = default_caps.disabled_detail;
        for (const auto codec : default_caps.disabled_codecs) {
            log_warn_fmt("event=server.codec_connection_disabled reason=default_packet_duration_not_expressible codec={} duration_ms={} channels={} sample_rate_hz={} detail=\"{}\" action=allow_disabled",
                audio::media_codec_kind_name(codec),
                config_.default_packet_duration_ms(codec),
                effective_format_.channels, effective_format_.sample_rate,
                aqua::log_quote(default_caps.disabled_detail));
        }
    }
    const auto& caps = default_caps.caps;
    // 会话 profile：格式 / codec / F 只在这里解析一次，之后 dispatcher、控制面握手、
    // 客户端都读同一个结构（不允许任何一层自行推导）。
    const session::StreamProfile profile {
        .format = effective_format_,
        .codec = config_.default_codec,
        .packet_frames = effective_packet_frames_,
    };
    // 打包时长的**实际值**由 F 反算（44.1k 上 2 ms 会落在 1.995 ms）。
    // 这是"请求是意图、回复是事实"的唯一权威点。
    {
        const double actual_ms = effective_format_.duration_ms(effective_packet_frames_);
        log_info_fmt("event=server.packet_duration requested={} actual_ms={:.3f} frame_count={} sample_rate_hz={} channels={} frame_bytes={}",
            config_.packet_frames != 0
                ? std::string("frame_override")
                : std::format("{:.3f}", config_.default_packet_duration_ms(config_.default_codec)),
            actual_ms, effective_packet_frames_,
            effective_format_.sample_rate, effective_format_.channels,
            effective_format_.frame_bytes());
    }
    if (!profile.is_valid()) {
        // PCM 的 payload 预算在这里判；Opus 分支的约束（48k / 合法帧长）在
        // StreamProfile::is_valid 里，不会散落到 runtime。
        log_error_fmt("event=server.start_failed reason=invalid_stream_profile codec={} frame_count={} channels={} sample_rate_hz={}",
            audio::media_codec_kind_name(config_.default_codec), effective_packet_frames_,
            effective_format_.channels, effective_format_.sample_rate);
        stop_locked();
        return false;
    }
    if (config_.session_timeout <= std::chrono::milliseconds(0)) {
        log_error_fmt("event=server.config_rejected reason=session_timeout_not_positive session_timeout_ms={}", config_.session_timeout.count());
        stop_locked();
        return false;
    }
    if (config_.session_reap_interval <= std::chrono::milliseconds(0)) {
        log_error_fmt("event=server.config_rejected reason=session_reap_interval_not_positive session_reap_interval_ms={}", config_.session_reap_interval.count());
        stop_locked();
        return false;
    }
    if (config_.tcp_port == 0) {
        log_error("event=server.config_rejected reason=tcp_port_not_positive");
        stop_locked();
        return false;
    }
    if (!timeline_.valid() || frame_bytes == 0) {
        log_error("event=server.start_failed reason=invalid_audio_geometry");
        stop_locked();
        return false;
    }
    if (static_cast<std::size_t>(effective_packet_frames_)
        > std::numeric_limits<std::size_t>::max() / frame_bytes) {
        log_error("event=server.start_failed reason=frame_geometry_overflow");
        stop_locked();
        return false;
    }

    // 数据面端口必须显式 > 0：临时端口一旦被握手通告给客户端就是错的。本层自己守住
    // 这条不变量（Core 是公共入口，不依赖 CLI 是否拦过）。
    if (config_.udp_port == 0) {
        log_error("event=server.config_rejected reason=udp_port_not_positive");
        stop_locked();
        return false;
    }
    // 逐族绑定地址（控制面与数据面共用）：解析 + 族一致性校验 + link-local zone。
    const auto v4_plane = resolve_family_plane("--bind-ipv4", config_.ipv4, net::IpFamily::V4);
    if (!v4_plane) {
        stop_locked();
        return false;
    }
    const auto v6_plane = resolve_family_plane("--bind-ipv6", config_.ipv6, net::IpFamily::V6);
    if (!v6_plane) {
        stop_locked();
        return false;
    }
    if (!v4_plane->bind && !v6_plane->bind) {
        log_error("event=server.config_rejected reason=no_family_enabled");
        stop_locked();
        return false;
    }

    try {
        reap_state_ = std::make_shared<ReapState>(ioc_);
    } catch (const std::bad_alloc&) {
        log_error("event=server.start_failed reason=reaper_state_alloc");
        stop_locked();
        return false;
    }

    log_debug_fmt("event=server.config bind_v4={} bind_v6={} tcp_port={} udp_port={} default_codec={} channels={} sample_rate_hz={} encoding={} frame_count={} packet_ms={:.3f} default_pcm_ms={:.3f} default_opus_ms={:.3f} default_opus_kbps={} allow_pcm={} allow_opus={} session_timeout_ms={} session_reap_interval_ms={} capture_source={} device=\"{}\"",
        v4_plane->bind ? v4_plane->bind->address : std::string { "<none>" },
        v6_plane->bind ? v6_plane->bind->address : std::string { "<none>" },
        config_.tcp_port, config_.udp_port,
        audio::media_codec_kind_name(config_.default_codec),
        effective_format_.channels, effective_format_.sample_rate,
        static_cast<int>(effective_format_.encoding), effective_packet_frames_,
        effective_format_.sample_rate > 0
            ? 1000.0 * static_cast<double>(effective_packet_frames_)
                / static_cast<double>(effective_format_.sample_rate)
            : 0.0,
        config_.default_pcm_packet_duration_ms, config_.default_opus_packet_duration_ms,
        config_.default_opus_bitrate_kbps,
        config_.allow_pcm_connection, config_.allow_opus_connection,
        config_.session_timeout.count(), config_.session_reap_interval.count(),
        static_cast<int>(config_.capture.source),
        aqua::log_quote(effective_capture_device_ ? effective_capture_device_->value() : std::string("unresolved")));

    if (test_capture_) {
        capture_manager_ = std::move(test_capture_);
    } else {
        if (!device_mgr_) {
            log_error("event=server.start_failed reason=audio_device_manager_unavailable");
            stop_locked();
            return false;
        }
        if (!effective_capture_device_) {
            log_error("event=server.start_failed reason=capture_device_unresolved");
            stop_locked();
            return false;
        }
        capture_manager_ = std::make_unique<audio::CaptureManager>(*device_mgr_);
    }
    log_debug("event=server.capture_manager_created");
    if (!capture_manager_->available()) {
        log_error("event=server.start_failed reason=capture_backend_unavailable");
        stop_locked();
        return false;
    }
    // 切换事务的生产者空档：close_stream() 丢弃 CaptureTimeline 的旧流墙钟锚点，
    // 新设备首块重新锚定。
    capture_manager_->set_producer_gap_hook([this]() noexcept {
        timeline_.close_stream();
    });

    // 逐族绑定：两个 socket 共用同一端口。v6 socket 保持 v6_only=true —— 这既是
    // "同端口共存"的前提，也是"绑 0.0.0.0 不会收到 IPv6 来源"的前提（INV-1）。
    net::UdpBindPlan bind_plan;
    bind_plan.port = config_.udp_port;
    bind_plan.v4 = v4_plane->bind;
    bind_plan.v6 = v6_plane->bind;
    const auto bind_outcome = udp_.bind(bind_plan);
    // INV-5：pin 具体地址的族绑定失败 ⇒ 启动失败（响亮，不静默换地址）；
    // 通配默认的族失败（如机器禁用 IPv6）⇒ 该族降级不可用 + warn，另一族继续。
    const bool v4_pinned_failed = bind_plan.v4 && bind_plan.v4->required && bind_outcome.v4_error.has_value();
    const bool v6_pinned_failed = bind_plan.v6 && bind_plan.v6->required && bind_outcome.v6_error.has_value();
    if (v4_pinned_failed || v6_pinned_failed) {
        log_error_fmt("event=server.udp_bind_failed v4_error={} v6_error={}",
            net_error_name_or_none(bind_outcome.v4_error), net_error_name_or_none(bind_outcome.v6_error));
        stop_locked();
        return false;
    }
    if (bind_outcome.v4_error || bind_outcome.v6_error) {
        log_warn_fmt("event=server.family_degraded served={} v4_error={} v6_error={}",
            bind_outcome.served.to_string(),
            net_error_name_or_none(bind_outcome.v4_error), net_error_name_or_none(bind_outcome.v6_error));
    }

    if (const auto started = udp_.start(); !started) {
        log_error_fmt("event=server.udp_start_failed err={}",
            ::aqua::net::net_error_name(started.error()));
        stop_locked();
        return false;
    }
    log_info_fmt("event=server.udp_ready served={} port={} v4_bind={} v6_bind={}",
        bind_outcome.served.to_string(), udp_.local_endpoint().port(),
        v4_plane->bind ? v4_plane->bind->address : std::string { "<none>" },
        v6_plane->bind ? v6_plane->bind->address : std::string { "<none>" });
    // 媒体环 + 流表必须在 dispatcher 线程与采集 RT 启动**之前**就绪（启动顺序）：
    // on_capture_block 接受 Starting 态并直接解引用 block_ring_，
    // 而 dispatcher 的环指针 set 后从不清除——若在线程已跑后才 emplace 原地重建，
    // 首启存在空 optional 解引用窗口、encode/send 存在读旧环的数据竞争窗口。
    // 几何（effective_format_/F）与 rtp_ssrc_ 构造期已定稿，这里提前构建无依赖
    // 问题;control_config.streams 仍在下方控制面配置处接线。
    {
        // caps 已在上方按默认流能力校验/收敛；这里直接复用同一个对象（不再重建）。
        // ring 是唯一媒体分发路径（服务单流/多流）。环携带以帧为单位的源媒体时钟
        // （含跳变）;RTP 随机偏移由 dispatcher 统一加一次，不在环里叠加。
        // seqlock 跳变历史在环构造期一次性预分配，RT 首拍起即无锁无分配。
        block_ring_.emplace(effective_format_.frame_bytes(), config::BLOCK_RING_CAPACITY_FRAMES);
        dispatcher_.set_block_ring(&*block_ring_);
        log_info_fmt("event=server.dispatch_source kind=block_ring capacity_frames={} bytes_per_frame={}",
            block_ring_->capacity_frames(), block_ring_->bytes_per_frame());
        // 流表：种子用本 run 的 rtp_ssrc_，让第一条流的 SSRC 与 UDP 数据面一致
        // （客户端钉住首包 SSRC，两个数不一致会让它把音频全丢掉）。
        stream_table_.emplace(caps, rtp_ssrc_);
        // 发送侧按流表驱动：每条流一个编码器、一个 SSRC、一套序号、自己的打包帧长。
        dispatcher_.set_stream_context(&*stream_table_, effective_format_, effective_packet_frames_);
    }
    if (!dispatcher_.start()) {
        log_error("event=server.dispatch_start_failed");
        stop_locked();
        return false;
    }

    auto capture_cfg = config_.capture;
    // 采集要的是**设备格式**：Opus 会话下这两个不再相等（会话 48k / 设备 44.1k），
    // 这里钉住设备格式，转换交给 resampler_。
    if (capture_format_.is_valid()) {
        capture_cfg.format = capture_format_;
    } else {
        capture_cfg.format.reset();
    }
    // resampler_/resample_scratch_ 是 on_capture_block 的 RT 读成员（非原子），
    // 必须在采集 RT 启动**之前**完全初始化（同 block_ring_ 的启动顺序前移）：
    // 否则启动窗内 RT 与 control 线程并发读写 = 数据竞争，且
    // resampler_ 尚空时 RT 走 bypass，错率音频进 48k 环。只依赖构造期定稿的
    // capture_format_/effective_format_，与 capture 是否启动无关。后端若选了
    // 不同格式，由下方 post-start 格式校验拒绝（info() 要 start 后才可得）。
    // 设备与会话采样率不同 → 建一个流式转换器。只在 Opus 会话 + 非 48k 设备
    // 时出现；PCM 会话恒等，不建转换器也就没有额外延迟。
    if (capture_format_.sample_rate != effective_format_.sample_rate) {
        const audio::SampleRateConverterConfig conv_cfg {
            .input_rate = capture_format_.sample_rate,
            .output_rate = effective_format_.sample_rate,
            .channels = effective_format_.channels,
            .encoding = effective_format_.encoding,
            .quality = 5,
        };
        auto created = audio::SampleRateConverter::create(conv_cfg);
        if (!created) {
            log_error_fmt("event=server.resample_config_failed input_hz={} output_hz={} err={}",
                capture_format_.sample_rate, effective_format_.sample_rate,
                audio::audio_error_name(created.error()));
            stop_locked();
            return false;
        }
        resampler_ = std::move(*created);
        resample_latency_ms_ = resampler_->latency_ms();
        // 采集块是变长的（WASAPI 一次事件可能含多个 packet）。按 100 ms 预留输出，
        // 超过的病态块会在回调里被截断并计数，而不是在 RT 路径上分配。
        const auto max_out_frames = resampler_->output_frames_for(capture_format_.sample_rate / 10);
        resample_scratch_.assign(
            static_cast<std::size_t>(max_out_frames + 64) * effective_format_.frame_bytes(),
            std::byte { });
        log_info_fmt("event=server.resampler_config input_hz={} output_hz={} codec={} group_delay_ms={:.3f} ledger_stage=resample",
            capture_format_.sample_rate, effective_format_.sample_rate,
            audio::media_codec_kind_name(config_.default_codec), resample_latency_ms_);
    }
    // 采集路由来自用户配置（doc/devices_and_switching.md §3.2）：device 为空 =
    // FollowSystem，有值 = PreferredDevice。构造期解析的 effective_capture_device_
    // 只用于格式探测（packetizer 几何），不再钉给运行期流——设备故障/默认变化
    // 由 CaptureManager 候选链重建端点。首流若恰遇默认设备在探测与启动之间
    // 变化，下方格式校验会以明确错误拒绝（而非静默改变流几何）。
    const auto capture_start = capture_manager_->start(capture_cfg,
        [this](const audio::AudioBlock& block) noexcept { on_capture_block(block); },
        [this](const audio::AudioStreamEvent& event) noexcept { on_capture_event(event); },
        [this](const audio::AudioCaptureStateEvent& event) noexcept { on_capture_state(event); });
    if (!capture_start) {
        log_error_fmt("event=server.capture_start_failed err={}",
            audio::audio_error_name(capture_start.error()));
        stop_locked();
        return false;
    }
    if (capture_manager_->info().format != capture_format_) {
        log_error_fmt("event=server.capture_format_mismatch selected_channels={} selected_sample_rate_hz={} selected_encoding={} expected_channels={} expected_sample_rate_hz={} expected_encoding={}",
            capture_manager_->info().format.channels, capture_manager_->info().format.sample_rate,
            static_cast<int>(capture_manager_->info().format.encoding),
            capture_format_.channels, capture_format_.sample_rate,
            static_cast<int>(capture_format_.encoding));
        stop_locked();
        return false;
    }
    log_debug_fmt("event=server.capture_started channels={} sample_rate_hz={} frame_count={} source={}",
        capture_manager_->info().format.channels, capture_manager_->info().format.sample_rate,
        effective_packet_frames_, static_cast<int>(capture_cfg.source));

    // 新流的初始时间线状态：backend 在启动时不发 Active 事件（没有"恢复"语义），
    // 这里显式清零，避免上一轮流下的 quiescent 标记污染本次会话。
    capture_quiescent_.store(false, std::memory_order_release);
    capture_last_gap_frames_.store(0, std::memory_order_release);
    capture_quiescent_logged_ = false;

    // 控制面：与数据面**共用每个族的绑定地址**。只对实际绑定成功的族开监听，
    // 于是"能连上控制面 ⟹ 该族数据面在服务"由构造成立，不再需要运行期族准入。
    net::ControlServerConfig control_config;
    if (bind_outcome.served.v4 && v4_plane->bind) {
        control_config.ipv4 = v4_plane->bind->address;
    }
    if (bind_outcome.served.v6 && v6_plane->bind) {
        control_config.ipv6 = v6_plane->bind->address;
    }
    control_config.tcp_port = config_.tcp_port;
    control_config.udp_port = config_.udp_port;
    control_config.profile = profile;
    // 流表已在 dispatcher/采集启动之前构建（见上方启动顺序注释）；控制面在此接线。
    control_config.streams = &*stream_table_;
    // 控制面不承载媒体：音频只走 UDP（doc/network.md §1）。
    control_ = std::make_unique<net::ControlServer>(*sessions_, std::move(control_config));
    if (const auto control_started = control_->start(); !control_started) {
        log_error_fmt("event=server.control_start_failed err={}",
            net::control_error_name(control_started.error()));
        stop_locked();
        return false;
    }
    log_debug("event=server.control_ready");
    try {
        control_thread_ = std::jthread([this](std::stop_token st) {
            // stop 请求 → shutdown：run() 阻塞在 io_context 上，不打断就永不返回
            // （jthread 析构的 auto-join 会挂死）。control_ 声明在线程之前，析构安全。
            std::stop_callback cb(st, [this] { control_->shutdown(); });
            control_->run();
        });
    } catch (const std::system_error& e) {
        log_error_fmt("event=server.control_thread_start_failed code={} message=\"{}\"",
            e.code().value(), aqua::log_quote(format_system_error_message(e.code())));
        stop_locked();
        return false;
    } catch (const std::exception& e) {
        log_error_fmt("event=server.control_thread_start_failed err=\"{}\"",
            aqua::log_quote(format_exception_message(e)));
        stop_locked();
        return false;
    } catch (...) {
        log_error("event=server.control_thread_start_failed");
        stop_locked();
        return false;
    }

    RuntimeState expected = RuntimeState::Starting;
    (void)state_.compare_exchange_strong(expected, RuntimeState::Running,
        std::memory_order_acq_rel, std::memory_order_acquire);
    const auto reap = reap_state_;
    if (reap) {
        const auto weak_self = weak_from_this();
        try {
            asio::post(reap->strand, [reap, weak_self, interval = config_.session_reap_interval, timeout = config_.session_timeout] {
                schedule_reap(reap, weak_self, interval, timeout);
            });
        } catch (const std::exception& e) {
            log_error_fmt("event=server.session_reap_failed err=\"{}\"", aqua::log_quote(format_exception_message(e)));
            stop_locked();
            return false;
        } catch (...) {
            log_error("event=server.session_reap_failed");
            stop_locked();
            return false;
        }
    }
    const auto final_state = state_.load(std::memory_order_acquire);
    log_debug_fmt("event=server.startup_completed state={}", runtime_state_name(final_state));
    if (final_state == RuntimeState::Running || final_state == RuntimeState::Degraded) {
        log_info_fmt("event=server.started bind_v4={} bind_v6={} tcp_port={} udp_port={} served={} codec={} channels={} sample_rate_hz={} frame_count={} packet_ms={:.3f}",
            config_.ipv4.empty() ? std::string { "<none>" } : config_.ipv4,
            config_.ipv6.empty() ? std::string { "<none>" } : config_.ipv6,
            control_->bound_port(), udp_.local_endpoint().port(),
            udp_.served_families().to_string(),
            audio::media_codec_kind_name(config_.default_codec), effective_format_.channels,
            effective_format_.sample_rate, effective_packet_frames_,
            effective_format_.duration_ms(effective_packet_frames_));
        return true;
    }
    return false;
}

void ServerRuntime::stop() noexcept
{
    std::lock_guard lock(lifecycle_mutex_);
    stop_locked();
}

std::vector<session::SessionManager::SessionInfo> ServerRuntime::sessions_snapshot() const
{
    // sessions_ 在构造期创建、生命周期内不重置（stop 只 clear 表），所以这里不需要
    // lifecycle_mutex_：SessionManager 自己用 shared_mutex 保护表。
    if (!sessions_) {
        return { };
    }
    return sessions_->snapshot_sessions();
}

std::optional<net::StreamEntry> ServerRuntime::stream_snapshot(std::uint32_t stream_id) const
{
    if (stream_id == 0) {
        return std::nullopt;
    }
    // stream_table_ 只在 start() 内 emplace 一次，但与 lifecycle 操作并行查询仍须
    // 串行化，避免读取尚未完成构造的 optional。find() 自己拷贝条目并持表锁。
    std::lock_guard lock(lifecycle_mutex_);
    if (!stream_table_) {
        return std::nullopt;
    }
    return stream_table_->find(stream_id);
}

aqua::diagnostics::ServerDiagnosticsSnapshot ServerRuntime::take_diagnostics_snapshot() const noexcept
{
    // capture_manager_ 的读取必须在 lifecycle_mutex_ 内：它与 switch_to/tick/stop
    // 并发时是 optional<string>/SwitchResult 的数据竞争。Client 侧快照已持锁，
    // Server 侧对称处理；临界区只做快照拷贝，成本可忽略。
    // 本方法不被任何已持该锁的方法调用，无嵌套死锁。
    std::lock_guard lock(lifecycle_mutex_);
    aqua::diagnostics::ServerDiagnosticsSnapshot snapshot;
    snapshot.state = state_.load(std::memory_order_acquire);
    snapshot.last_audio_error = last_audio_error_.load(std::memory_order_acquire);
    snapshot.capture_running = capture_running();
    snapshot.audio_format = effective_format_;
    snapshot.capture_format = capture_format_;
    snapshot.codec = config_.default_codec;
    snapshot.frame_count = effective_packet_frames_;
    if (stream_table_) {
        const auto& caps = stream_table_->capabilities();
        snapshot.allow_pcm_connection = caps.allow_pcm;
        snapshot.allow_opus_connection = caps.allow_opus;
        snapshot.disabled_codec_detail = disabled_codec_detail_;
    }

    const auto cap = capture_stats();
    snapshot.capture.audio_events = cap.audio_events;
    snapshot.capture.packet_queries = cap.packet_queries;
    snapshot.capture.packet_empty = cap.packet_empty;
    snapshot.capture.packets_ready = cap.packets_ready;
    snapshot.capture.get_buffer_success = cap.get_buffer_success;
    snapshot.capture.callbacks = cap.callbacks;
    snapshot.capture.silent_callbacks = cap.silent_callbacks;
    snapshot.capture.quiescent_events = cap.quiescent_events;
    snapshot.capture.quiescent_ms = cap.quiescent_ms;
    snapshot.capture.state = cap.state;
    snapshot.capture.last_resume_gap_frames = cap.last_resume_gap_frames;
    snapshot.capture.last_timeline_gap_ms =
        static_cast<double>(timeline_.last_gap_ns()) / 1'000'000.0;
    snapshot.capture.captured_frames = cap.captured_frames;
    snapshot.capture.captured_bytes = cap.captured_bytes;
    snapshot.capture.packet_frames_last = cap.packet_frames_last;
    snapshot.capture.packet_frames_min = cap.packet_frames_min;
    snapshot.capture.packet_frames_max = cap.packet_frames_max;
    snapshot.capture.current_quiescent_ms = cap.current_quiescent_ms;
    snapshot.capture.max_quiescent_ms = cap.max_quiescent_ms;
    snapshot.capture.data_discontinuity_events = cap.data_discontinuity_events;
    snapshot.capture.stream_generation = cap.stream_generation;
    snapshot.capture.position_epoch = cap.position_epoch;
    snapshot.capture.pos_valid = cap.has_position_sample;
    snapshot.capture.position_invalid_events = cap.position_invalid_events;
    snapshot.capture.first_device_position = cap.first_device_position;
    snapshot.capture.last_device_position = cap.last_device_position;
    snapshot.capture.first_qpc_ns = cap.first_qpc_ns;
    snapshot.capture.last_qpc_ns = cap.last_qpc_ns;
    snapshot.capture.first_position_captured_frames = cap.first_position_captured_frames;
    snapshot.capture.last_position_captured_frames = cap.last_position_captured_frames;
    snapshot.capture.first_position_steady_ns = cap.first_position_steady_ns;
    snapshot.capture.last_position_steady_ns = cap.last_position_steady_ns;

    if (capture_manager_) {
        // 端点缓冲帧数（采集侧延迟的硬地板）+ 事件归属契约的可观测量。
        const auto cap_info = capture_manager_->info();
        snapshot.capture.endpoint_buffer_frames = cap_info.frames_per_buffer;
        snapshot.capture.stale_events_dropped = capture_manager_->stale_events_dropped();
        snapshot.capture.stale_state_events_dropped = capture_manager_->stale_state_events_dropped();

        auto& cs = snapshot.capture_switch;
        cs.state = capture_manager_->state();
        cs.route = capture_manager_->intent_owner();
        cs.source = config_.capture.source;
        const auto active = capture_manager_->active_device();
        cs.active_device_id = active ? active->value() : std::string { };
        const auto requested = capture_manager_->preferred_device();
        cs.requested_device_id = requested ? requested->value() : std::string { };
        const auto switch_result = capture_manager_->last_switch_result();
        cs.last_outcome = switch_result ? switch_result->outcome : audio::SwitchOutcome::None;
        cs.last_switch_error = switch_result ? switch_result->last_error : audio::AudioError::None;
        cs.last_switch_duration_ms = switch_result ? switch_result->duration_ms : 0;
    }

    snapshot.packetizer.input_blocks = timeline_.input_blocks();
    snapshot.packetizer.input_bytes = timeline_.input_frames() * effective_format_.frame_bytes();
    snapshot.packetizer.frames_emitted = block_ring_ ? block_ring_->written_frames() : 0;
    snapshot.packetizer.rejected_unaligned_blocks = timeline_.rejected_unaligned_blocks();
    snapshot.capture.timeline_skipped_frames = timeline_.skipped_frames();
    snapshot.capture.resample_dropped_frames
        = resample_short_consumed_.load(std::memory_order_relaxed);

    if (block_ring_.has_value()) {
        snapshot.ring.written_frames = block_ring_->written_frames();
        snapshot.ring.skipped_frames = dispatcher_.ring_skipped_frames();
    }
    snapshot.ring.backlog_ms = dispatcher_.ring_backlog_ms();

    snapshot.dispatcher.frames_encoded = dispatcher_.frames_encoded();
    snapshot.dispatcher.frames_broadcast = dispatcher_.frames_broadcast();
    snapshot.dispatcher.frames_without_clients = dispatcher_.frames_without_clients();
    snapshot.dispatcher.encode_failures = dispatcher_.encode_failures();
    snapshot.dispatcher.dispatch_failures = dispatcher_.dispatch_failures();
    snapshot.dispatcher.dropped_frames = dispatcher_.dropped_frames();
    snapshot.dispatcher.published_frames = dispatcher_.published_frames();
    snapshot.dispatcher.worker_wakeups = dispatcher_.worker_wakeups();
    snapshot.dispatcher.paced_sends = dispatcher_.paced_sends();
    snapshot.dispatcher.catchup_drains = dispatcher_.catchup_drains();
    snapshot.dispatcher.catchup_bursts = dispatcher_.catchup_bursts();
    snapshot.dispatcher.max_burst = dispatcher_.max_burst();
    snapshot.dispatcher.phase_resets = dispatcher_.phase_resets();
    {
        const auto age = dispatcher_.take_block_age_stats();
        snapshot.dispatcher.block_age_ms = age.mean_ms;
        snapshot.dispatcher.block_age_p99_ms = age.p99_ms;
        const auto enc = dispatcher_.take_encode_timing();
        snapshot.dispatcher.encode_mean_us = enc.mean_us;
        snapshot.dispatcher.encode_p99_us = enc.p99_us;
        snapshot.dispatcher.encode_max_us = enc.max_us;
        // ---- 延迟账本----
        // 采集块首样本 → 写环（blk）→ 环积压（lag）→ 编码（enc）。服务端没有独立
        // 的总延迟测量，所以 total 只是各段之和：账本可读，但不是校验。端到端的
        // 校验在客户端（e2e 是独立测量值）。
        auto& ledger = snapshot.ledger;
        ledger.clear();
        // 采集端点缓冲：WASAPI 共享模式端点里等待被读走的音频，属于采集侧
        // 延迟的硬地板（设备格式帧 → ms）。这是后端真实提供的量，不是拿块龄
        // 猜出来的；端点不提供缓冲大小时如实标未埋点。
        if (snapshot.capture.endpoint_buffer_frames > 0
            && snapshot.capture_format.sample_rate > 0) {
            ledger.add("ep", snapshot.capture.endpoint_buffer_frames * 1000.0
                    / snapshot.capture_format.sample_rate);
        } else {
            ledger.add_unknown("ep");
        }
        // 块龄没有样本时是"不知道"，不是"零延迟"：渲染成 —，且不计入求和。
        if (age.samples > 0) {
            ledger.add("blk", snapshot.dispatcher.block_age_ms);
        } else {
            ledger.add_unknown("blk");
        }
        ledger.add("lag", snapshot.ring.backlog_ms);
        ledger.add("enc", snapshot.dispatcher.encode_mean_us / 1000.0);
    }

    // 逐族取（INV-6）：合计是渲染/C API 的既有口径，但"哪一族在收包"才是双栈
    // 之下最需要看到的诊断（one family silent 不是合计能表达的）。
    const auto served_families = udp_.served_families();
    snapshot.net.transport.served_v4 = served_families.v4;
    snapshot.net.transport.served_v6 = served_families.v6;
    snapshot.net.transport.v4 = udp_.stats(net::IpFamily::V4);
    snapshot.net.transport.v6 = udp_.stats(net::IpFamily::V6);
    snapshot.net.heartbeat_received = udp_.heartbeat_received();
    snapshot.net.heartbeat_rejected = udp_.heartbeat_rejected();
    snapshot.net.heartbeat_received_v4 = udp_.heartbeat_received(net::IpFamily::V4);
    snapshot.net.heartbeat_received_v6 = udp_.heartbeat_received(net::IpFamily::V6);
    snapshot.net.heartbeat_rejected_v4 = udp_.heartbeat_rejected(net::IpFamily::V4);
    snapshot.net.heartbeat_rejected_v6 = udp_.heartbeat_rejected(net::IpFamily::V6);
    snapshot.net.sessions_established = udp_.sessions_established();
    snapshot.net.sessions_refreshed = udp_.sessions_refreshed();
    snapshot.net.heartbeat_ack_attempts = udp_.heartbeat_ack_attempts();
    snapshot.net.malformed_datagrams = udp_.malformed_datagrams();
    snapshot.net.non_heartbeat_datagrams = udp_.non_heartbeat_datagrams();

    const auto sess = session_stats();
    snapshot.session.active = session_count();
    snapshot.session.created = sess.created;
    snapshot.session.connected = sess.connected;
    snapshot.session.refreshed = sess.refreshed;
    snapshot.session.removed = sess.removed;
    snapshot.session.expired = sess.expired;
    snapshot.session.removed_by_clear = sess.removed_by_clear;
    // 活跃度年龄：SessionManager::activity_age() 早就写好了，
    // 此前零调用点——"哪个 client 快掉了"在 server 侧无法回答。
    if (sessions_) {
        const auto age = sessions_->activity_age();
        snapshot.session.activity_count = age.count;
        snapshot.session.activity_oldest_age_ms = age.oldest_age_ms;
        snapshot.session.activity_newest_age_ms = age.newest_age_ms;
        snapshot.session.session_age_ms = age.oldest_created_age_ms;
    }
    return snapshot;
}

void ServerRuntime::stop_locked() noexcept
{
    log_debug("event=server.stop_requested");
    if (!enter_stopping()) {
        return;
    }

    // 停止顺序与启动相反（doc/architecture.md §8.3）：先停止接受连接与信令，再停
    // 发送侧，最后停采集。反序（先停采集）会让 teardown 窗口里新连上的客户端
    // 拿到一个永远不会有音频的会话，也会让数据面比会话活得更久。
    if (control_) {
        log_debug("event=server.control_shutdown");
        control_->shutdown();
    }
    // jthread：request_stop 触发线程体内 stop_callback（shutdown 幂等）；析构仍兜底。
    control_thread_.request_stop();
    if (control_thread_.joinable()) {
        control_thread_.join();
    }
    // shutdown() 只停 acceptor/io_context；已握手 Connection 仍由控制 ioc 的
    // 排队 handler 持有。线程 join 后销毁 ControlServer（含其 ioc/handler），
    // 才能关闭已连接 socket/FD，而不是等到 ServerRuntime 析构。
    control_.reset();
    if (reap_state_ != nullptr) {
        const auto reap = reap_state_;
        try {
            asio::post(reap->strand, [reap] {
                asio::error_code ec;
                reap->timer->cancel(ec);
            });
        } catch (...) {
            // 定时器由 State 共享并归 strand 所有；若 executor 已停止，
            // 最后一个 shared 状态的析构会取消未完成的等待。
        }
    }
    log_debug("event=server.dispatch_stop");
    dispatcher_.stop();
    log_debug("event=server.udp_stop");
    udp_.stop();
    if (capture_manager_) {
        log_debug("event=server.capture_stop");
        capture_manager_->stop();
    }
    sessions_->clear();
    enter_stopped();
    log_info("event=server.stopped");
}

void ServerRuntime::record_resample_progress(std::span<const std::byte> input,
    std::size_t input_frame_bytes, audio::SampleRateConverter::Progress progress) noexcept
{
    if (input_frame_bytes == 0) {
        return;
    }
    const auto expected_frames = input.size() / input_frame_bytes;
    if (progress.consumed_frames >= expected_frames) {
        return;
    }
    resample_short_consumed_.fetch_add(
        expected_frames - progress.consumed_frames, std::memory_order_relaxed);
}

void ServerRuntime::on_capture_block(const audio::AudioBlock& block) noexcept
{
    const auto state = state_.load(std::memory_order_acquire);
    // 时间线 tick 合法地没有 data（源静默）；真实块仍然必须有数据。
    const bool timeline_tick
        = has_block_flag(block.flags, audio::AudioBlockFlag::TimelineTick);
    // 块龄只统计**真实音频**：loopback 在没有应用播放时交付的是 SILENT 块，
    // 其 QPC 可能因引擎成簇唤醒而很旧（实测会出现 190ms 的均值）；把它算进
    // "采集块 → 写环"会让无播放时的账本凭空多出一段吓人的延迟。
    const bool real_audio_block
        = !timeline_tick && !has_block_flag(block.flags, audio::AudioBlockFlag::Silent);
    if ((state != RuntimeState::Starting && state != RuntimeState::Running
            && state != RuntimeState::Degraded)
        || (!timeline_tick && block.data.empty())) {
#if AQUA_SERVER_RT_DEBUG_LOG
        // 静默丢弃也要留痕：停止/切换窗口期间采集仍在交付，这段“采到了但
        // 没进网络”的时长此前完全不可见。
        log_trace_fmt("event=capture.block_dropped state={} bytes={}",
            runtime_state_name(state), block.data.size());
#endif
        return;
    }
    // 媒体环先于采集启动构建（start() 顺序保证，见启动顺序注释）。防御性空检查：
    //  engaged 标志只在采集线程启动前由控制线程写一次（线程创建 happens-before），
    //  RT 读它是普通 bool 读，无锁无分配;防未来重排 reintroduce 空 optional 解引用。
    if (!block_ring_.has_value()) {
        return;
    }

    // 真实数据到达 = 时间线已恢复。设备切换后新流的首个 block 也走这里，
    // 不必等 backend 的 Resumed 事件（旧流可能停在 quiescent，新流不会再发
    // 一次"进入"事件）。RT 线程只写原子。
    // 只有真实块才算恢复：TimelineTick 是静默期每 20ms 的心跳，恰恰代表"仍在
    // 静默"，若也清零会把 backend 刚置位的 Quiescent 立刻抹掉，quiescent 日志
    // 永远触发不了。
    if (!timeline_tick && capture_quiescent_.load(std::memory_order_relaxed)) {
        capture_quiescent_.store(false, std::memory_order_release);
    }

#if AQUA_SERVER_RT_DEBUG_LOG
    // 本回调交付字节/帧数（时间轴层只写环 + 报告跳变，打包在各流切分器）。
    const auto input_frames_before = timeline_.input_frames();
    {
        const auto bytes = block.data.size();
        const auto fb = effective_format_.frame_bytes();
        log_trace_fmt("event=capture.block bytes={} frames={} qpc_ns={}",
            bytes, fb != 0 ? bytes / fb : 0, block.qpc_ns);
    }
#endif
    // CaptureTimeline：块级 QPC 识别真实断流 → 媒体时间戳按墙钟推进；变长 block
    // 重切成定长帧。它不合成样本；TimelineTick 只把无内容墙钟段折算为媒体时钟
    // 跳变，接收端欠载由客户端 JB concealment 承担。
    // 块龄：块首样本的采集时刻。包从"被采集"到"入队"的延迟由它给出上界
    // （包首样本在块内还要再晚 offset），这是"引擎块大小"对延迟的直接贡献。
    const auto block_qpc_ns = block.qpc_ns;
    // 设备采样率 ≠ 会话采样率时先转换。转换在**采集线程**上做：流式、无分配
    // （输出写进启动时预留的 resample_scratch_），且时间线看到的帧数与会话率一致。
    audio::AudioBlock converted = block;
    if (resampler_ && !block.data.empty()) {
        const auto in_frame_bytes = capture_format_.frame_bytes();
        const auto out_frame_bytes = effective_format_.frame_bytes();
        if (in_frame_bytes == 0 || out_frame_bytes == 0) {
            return;
        }
        const auto capacity_frames = resample_scratch_.size() / out_frame_bytes;
        const auto progress = resampler_->process(block.data,
            std::span(resample_scratch_).first(capacity_frames * out_frame_bytes));
        // 输入必须被整块消费：speexdsp 在输出空间不足时会只吃一部分，
        // 剩下的会随本次回调的视图一起消失。RT 只计数，控制线程节流告警。
        record_resample_progress(block.data, in_frame_bytes, progress);
        if (progress.produced_frames > capacity_frames) {
            // 不可能：process 不会写出超过 span。防御性。
            return;
        }
        converted.data = std::span<const std::byte>(resample_scratch_.data(),
            static_cast<std::size_t>(progress.produced_frames) * out_frame_bytes);
        converted.frames = progress.produced_frames;
        // 设备位置语义是"设备帧"，与会话帧不同；时间线不用它，清零避免误用。
        converted.device_position = 0;
        if (progress.produced_frames == 0) {
            return; // 转换器还在攒首帧
        }
    }
    // 时间轴层把真实 PCM 写进共享媒体环、把 QPC 缺口报告给环推进媒体时钟。
    // 打包/编码/发送由各流切分器在 dispatcher 里按各自帧长完成。
    timeline_.push(converted, *block_ring_);
    {
        const auto enqueue_ns = util::steady_now_ns();
        if (real_audio_block) {
            // 静默/停采后 WASAPI 可能先交出一个停采前的旧 packet，其 QPC 与
            // 当前时刻差可达数秒；把它计入块龄均值会污染很久。只在"连续
            // 真实块"之间统计：与上一个真实块的间隔超过 100ms（或带
            // DATA_DISCONTINUITY）时，本块只作为新的连续性基准，不计入。
            constexpr std::uint64_t kBlockAgeResumeGapNs = 100'000'000ULL;
            // 采集块龄的正常量级是引擎块大小（几 ms 到几十 ms）；秒级绝对不是
            // "块龄"，而是停采/唤醒留下的陈旧时间戳。超过 1s 直接丢弃，避免
            // 一个离群样本把长期均值拉成几千 ms。
            constexpr std::uint64_t kMaxPlausibleBlockAgeNs = 1'000'000'000ULL;
            const bool resumed_from_gap = last_real_block_enqueue_ns_ == 0
                || (enqueue_ns > last_real_block_enqueue_ns_
                    && enqueue_ns - last_real_block_enqueue_ns_ > kBlockAgeResumeGapNs);
            const bool discontinuity
                = has_block_flag(block.flags, audio::AudioBlockFlag::DataDiscontinuity);
            if (!resumed_from_gap && !discontinuity && block_qpc_ns != 0
                && enqueue_ns > block_qpc_ns) {
                const auto age_ns = enqueue_ns - block_qpc_ns;
                if (age_ns <= kMaxPlausibleBlockAgeNs) {
                    dispatcher_.note_block_age(age_ns);
                }
            }
            last_real_block_enqueue_ns_ = enqueue_ns;
        }
    }
    dispatcher_.publish_from_realtime(true);
#if AQUA_SERVER_RT_DEBUG_LOG
    log_trace_fmt("event=capture.written frames={} skipped_frames={}",
        timeline_.input_frames() - input_frames_before, timeline_.skipped_frames());
#endif
}

void ServerRuntime::on_capture_event(const audio::AudioStreamEvent& event) noexcept
{
    if (event.empty()) {
        return;
    }
    const auto error = event.error;
    last_audio_error_.store(error, std::memory_order_release);

    // 切换事务进行中（Switching）：该错误是事务 stop() 阶段投递的旧流滞留
    // 错误（stop 会 SetEvent(error_event) 并 join event 线程，旧流的临终
    // DeviceDisconnected 与 join 竞态，可能恰在事务窗口内回放）。路由由事务
    // 自身的候选链负责，不再置待处理标志——否则一次 tick/错误驱动的切换
    // 会在下一 control tick 叠加一次多余的 restart_on_error（二次 restart
    // 状态机缺陷，对称 client 侧 on_playback_event 的 Switching gate，
    // 见 doc/devices_and_switching.md §5.1）。新流事务窗口内的真实错误
    // 由 silent_death 兜底（Running && !is_running -> 下一 tick 恢复）。
    if (capture_manager_ != nullptr
        && capture_manager_->state() == audio::CaptureSwitchState::Switching) {
        log_debug_fmt("event=server.capture_event_ignored error={} reason=switching pending=skipped",
            audio::audio_error_name(error));
        return;
    }

    // 触发源白名单（doc/devices_and_switching.md §5.3）：仅 DeviceDisconnected
    // 驱动切换——记录待处理标志，restart 由 service_capture_switching
    // （CLI 专用 control 线程）执行；本回调运行在 backend event 线程，
    // stop/join/start 不得在此执行。设备错误不再迁移 Degraded（纯 capture
    // 设备错误不误杀会话）。禁止用 silence/low energy 等音频特征推断设备
    // 失效——"活着但无声"是 loopback 合法稳态。
    if (error == audio::AudioError::DeviceDisconnected) {
        capture_device_error_pending_.store(true, std::memory_order_release);
        log_warn_fmt("event=server.capture_error error={} recovery=switch_pending",
            audio::audio_error_name(error));
        return;
    }

    // 其余错误（后端内部错误等）：保持既有 Degraded 语义（网络/分发/后端
    // 致命原因，control timer 观察到后 stop）。
    auto state = state_.load(std::memory_order_acquire);
    for (;;) {
        if (state == RuntimeState::Starting || state == RuntimeState::Running) {
            if (state_.compare_exchange_weak(state, RuntimeState::Degraded,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                log_warn_fmt("event=server.degraded err={}", audio::audio_error_name(error));
                return;
            }
            continue;
        }
        return;
    }
}

void ServerRuntime::on_capture_state(const audio::AudioCaptureStateEvent& event) noexcept
{
    // 运行在 backend 实时音频线程：只做原子写，日志/锁/分配一律禁止。
    // Quiescent 是时间线事实，不是错误——绝不能走 on_capture_event 的 Degraded 路径。
    const bool quiescent = event.state == audio::AudioCaptureState::Quiescent;
    capture_quiescent_.store(quiescent, std::memory_order_release);
    if (!quiescent) {
        capture_last_gap_frames_.store(event.gap_frames, std::memory_order_release);
    }
}

ServerRuntime::CaptureServiceAction ServerRuntime::service_capture_switching() noexcept
{
    // 快速路径：无待处理错误时仍需 tick（FollowSystem 默认跟随轮询），
    // 但 manager 未创建（未 start）时无事可做。
    if (capture_manager_ == nullptr) {
        return CaptureServiceAction::None;
    }

    std::lock_guard lock(lifecycle_mutex_);

    // 仅会话运行中服务：Stopping/Stopped/Degraded 交给既有终止路径；
    // Starting 由 start() 自身负责首次打开。
    if (state_.load(std::memory_order_acquire) != RuntimeState::Running) {
        capture_silent_death_pending_ = false;
        return CaptureServiceAction::None;
    }

    const auto resample_dropped = resample_short_consumed_.load(std::memory_order_relaxed);
    if (resample_dropped > resample_warned_frames_) {
        const auto now = std::chrono::steady_clock::now();
        if (resample_warned_frames_ == 0
            || now - last_resample_warn_at_ >= std::chrono::seconds { 5 }) {
            log_warn_fmt("event=server.resampler_underrun dropped_frames={} total_dropped_frames={}",
                resample_dropped - resample_warned_frames_, resample_dropped);
            resample_warned_frames_ = resample_dropped;
            last_resample_warn_at_ = now;
        }
    }

    // 时间线状态迁移的日志落点：backend 的 state 回调运行在实时线程，只做原子
    // 写；真正的 log 在这里（控制线程，500ms 一拍）做边沿触发。
    const bool quiescent = capture_quiescent_.load(std::memory_order_acquire);
    if (quiescent != capture_quiescent_logged_) {
        capture_quiescent_logged_ = quiescent;
        if (quiescent) {
            log_info("event=server.capture_quiescent reason=no_real_data");
        } else {
            log_info_fmt("event=server.capture_resumed gap_frames={}",
                capture_last_gap_frames_.load(std::memory_order_acquire));
        }
    }

    const auto switch_state = capture_manager_->state();
    if (switch_state == audio::CaptureSwitchState::Fatal) {
        // Fatal 语义（§5）：链耗尽/预算超限 = server 无法提供所请求的
        // 音频源，会话终止（无 capture 的会话无意义）。
        return CaptureServiceAction::Fatal;
    }

    const bool had_error = capture_device_error_pending_.exchange(false, std::memory_order_acq_rel);
    // 静默死流兜底（对称 client 侧 service_playback_recovery）：管理状态认为
    // Running 但 backend 已停止（如音频线程退出而 event 线程已结束，错误无处
    // 投递）。这种情形下没有错误事件、诊断却显示"运行中"，server 会永久静默，
    // 因此与设备错误同等对待，走同一 restart 事务（同样受重试预算约束）。
    const bool silent_death = !had_error
        && capture_manager_->state() == audio::CaptureSwitchState::Running
        && !capture_manager_->is_running()
        && !capture_manager_->has_pending_error();

    if (silent_death && !capture_silent_death_pending_) {
        // backend 先停消费、错误事件随后经 event thread -> manager -> runtime
        // 投递。首拍若立刻 restart，会在 manager 撤销 generation 后把真实错误
        // 当旧世代丢掉，再用“restart 成功”清掉错误通道。用一拍确定性握手：
        // 先只记录候选，错误到达则走 had_error/Degraded；下一拍仍死且无错误
        // 才允许 silent-death 恢复。
        capture_silent_death_pending_ = true;
        log_info("event=server.capture_recovery_deferred reason=awaiting_error_event");
        return CaptureServiceAction::None;
    }
    capture_silent_death_pending_ = false;

    if (had_error || silent_death) {
        log_info_fmt("event=server.capture_recovery_start trigger={}",
            had_error ? "device_error" : "silent_stream_death");
        const auto result = capture_manager_->restart_on_error();
        const auto after = capture_manager_->state();
        if (after == audio::CaptureSwitchState::Fatal) {
            return CaptureServiceAction::Fatal;
        }
        if (result.has_value() && after == audio::CaptureSwitchState::Running) {
            // 事务成功 = 设备错误已被此次切换处理完毕：清零锁存错误。
            // 时序安全：旧流临终错误在事务 stop() 阶段 latch（join 保证
            // 先于事务返回），清零必在其后（对称 client 侧修复，见
            // doc/devices_and_switching.md §5.1）。
            last_audio_error_.store(audio::AudioError::None, std::memory_order_release);
            return CaptureServiceAction::Restarted;
        }
        return CaptureServiceAction::None;
    }

    // 无待处理错误：路由轮询（FollowSystem 跟随系统默认设备变化；
    // 决策与查询都在 CaptureManager 内）。tick 内部预算超限也会落 Fatal。
    const bool followed = capture_manager_->tick();
    const auto after_follow = capture_manager_->state();
    if (after_follow == audio::CaptureSwitchState::Fatal) {
        return CaptureServiceAction::Fatal;
    }
    if (followed && after_follow == audio::CaptureSwitchState::Running) {
        // tick 驱动的事务成功 = 同一次设备变化已被处理完毕：吸收事务
        // 前后 latch 的待处理设备错误标志，否则旧流临终错误（在事务
        // stop() 阶段、gate 尚不可见的窗口内置位）会让下一 control tick
        // 对同一事件做第二次 restart（对称 client 侧 service_devices_changed
        // 的吸收逻辑）。时序安全：旧流临终错误在事务 stop() 阶段 latch
        // （join 保证先于事务返回），清零必在其后；新流事务窗口内的真实
        // 错误被吸收的残余风险由 silent_death 兜底。
        capture_device_error_pending_.store(false, std::memory_order_release);
        last_audio_error_.store(audio::AudioError::None, std::memory_order_release);
        return CaptureServiceAction::Restarted;
    }
    return CaptureServiceAction::None;
}

// UDP 收包健康观测（语义告警）。在 reap 周期（默认 200ms）上跑，只在“有人在等我们、
// 却持续零 heartbeat”时告警 —— 这是“socket 开着却收不到包”唯一可观测的信号。
// 与 SessionManager 的超时清理互补：session 会正常过期，但被毒化的 socket 不会自愈，
// 于是表现为“session 正常删除、新 client 却永远握不上手”（见 udp_transport.cpp 里
// SIO_UDP_CONNRESET 的注释）。
void ServerRuntime::check_udp_receive_health(ReapState& reap, std::chrono::milliseconds interval) const
{
    // 告警门限按**时长**表达、再按本次 reap 周期换算成拍数，而不是写死拍数 ——
    // 否则调 SESSION_REAP_INTERVAL 会顺手破坏校准。曾经的坑：这里是"连续 3 拍"，
    // 而 reap 周期由 1000ms 改成 200ms 后，3 拍 = 600ms < HEARTBEAT_INTERVAL(1000ms)，
    // 于是健康链路在每个心跳间隙都误报一次"收包路径已死"、下一拍又"恢复"，每秒抖一次。
    // 3s ≈ 3×心跳周期：容得起身旁两次丢心跳的抖动，又早于 SESSION_TIMEOUT(5s) 预警。
    constexpr auto silent_warn_duration = config::SERVER_SILENT_WARN_DURATION;
    constexpr auto silent_repeat_duration = config::SERVER_SILENT_WARN_REPEAT_INTERVAL;
    const std::int64_t tick_ms =
        interval.count() > 0 ? static_cast<std::int64_t>(interval.count()) : 1;
    const auto ceil_div = [](std::int64_t num, std::int64_t den) { return (num + den - 1) / den; };
    std::int64_t warn_ticks = ceil_div(silent_warn_duration.count(), tick_ms);
    if (warn_ticks < 1) {
        warn_ticks = 1;
    }
    std::int64_t repeat_ticks = ceil_div(silent_repeat_duration.count(), tick_ms);
    if (repeat_ticks <= warn_ticks) {
        repeat_ticks = warn_ticks + 1;
    }
    const std::uint32_t kSilentWarnTicks = static_cast<std::uint32_t>(warn_ticks);
    const std::uint32_t kSilentRepeatTicks = static_cast<std::uint32_t>(repeat_ticks);

    const auto served = udp_.served_families();
    const auto connected = sessions_->connected_family_counts();
    const auto pending = sessions_->pending_family_counts();
    const auto waiting_v4 = connected.v4 + pending.v4;
    const auto waiting_v6 = connected.v6 + pending.v6;

    // 三个探针：v4 / v6 / "族未定"的 pending 桶。
    //
    // 为什么闸门必须**逐族**：原来的闸门是"合计 heartbeat 冻结"。v4 在滴答时它永远不
    // 满足，于是"v6 收包路径已死"——双栈下最可能的故障形状（该族被防火墙挡住、或客户端
    // 其实从另一族打过来）——没有任何告警（INV-6）。
    //
    // 为什么必须有第三个桶：还没收到首包的 session 在 connected_family_counts 里不属于
    // 任何一族，而它们恰恰是"控制面连上了、UDP 打不通"的那批人。只有 Connect 期记下的
    // expected_family 能把它们归到 v4/v6；peer 族解析失败的那部分（fail-open 路径）只能
    // 整体计一桶，否则这种情形会彻底静默。
    struct Probe {
        net::IpFamily family;
        const char* label;
        bool served;
        std::size_t waiting;
        std::uint64_t heartbeats;
    };
    const Probe probes[3] = {
        { net::IpFamily::V4, "v4", served.v4, waiting_v4, udp_.heartbeat_received(net::IpFamily::V4) },
        { net::IpFamily::V6, "v6", served.v6, waiting_v6, udp_.heartbeat_received(net::IpFamily::V6) },
        { net::IpFamily::Unknown, "family-undetermined", true, pending.unknown,
            udp_.heartbeat_received() },
    };

    const auto v4_stats = udp_.stats(net::IpFamily::V4);
    const auto v6_stats = udp_.stats(net::IpFamily::V6);

    for (std::size_t i = 0; i < 3; ++i) {
        const auto& probe = probes[i];
        auto& last = reap.last_heartbeat[i];
        auto& ticks = reap.silent_ticks[i];

        // 该族没被服务（客户端在 Connect 期就被拒）或没人在等：静默是预期行为，
        // 复位即可，否则 --bind-ipv6 none 会每 10 拍刷一次屏。
        if (!probe.served || probe.waiting == 0) {
            ticks = 0;
            last = probe.heartbeats;
            continue;
        }
        // "族未定"桶只在没有别的族在等时才单独告警：否则它会与 v4/v6 的告警同拍刷屏，
        // 而那两行已经把等待数一并打印出来了。
        if (probe.family == net::IpFamily::Unknown && (waiting_v4 + waiting_v6) > 0) {
            ticks = 0;
            last = probe.heartbeats;
            continue;
        }

        if (probe.heartbeats != last) {
            // 只有"还有人在等、且心跳恢复了"才算恢复：session 散光了属于曲终人散，
            // 报 recovered 会误导（看起来像 socket 自愈了，其实只是没人等了）。
            if (ticks >= kSilentWarnTicks) {
                log_info_fmt("event=server.udp_health state=recovered family={} silent_ticks={} heartbeat_family={} heartbeat_received={}",
                    probe.label, ticks, probe.label, probe.heartbeats);
            }
            ticks = 0;
            last = probe.heartbeats;
            continue;
        }

        ++ticks;
        last = probe.heartbeats;
        if (ticks == kSilentWarnTicks || ticks % kSilentRepeatTicks == 0) {
            log_warn_fmt("event=server.udp_health state=degraded family={} silent_ticks={} waiting_sessions={} heartbeat_family={} heartbeat_received={} served={} rx_packets_v4={} rx_packets_v6={} waiting_v4={} waiting_v6={} detail=\"{}\"",
                probe.label, ticks, probe.waiting, probe.label, probe.heartbeats, served.to_string(),
                v4_stats.rx_packets, v6_stats.rx_packets, waiting_v4, waiting_v6,
                aqua::log_quote(pending.unknown > 0
                    ? std::format(" waiting(family-undetermined)={}", pending.unknown)
                    : std::string { }));
        }
    }
}

void ServerRuntime::schedule_reap(const std::shared_ptr<ReapState>& reap,
    const std::weak_ptr<ServerRuntime>& weak_self,
    std::chrono::milliseconds interval, std::chrono::milliseconds timeout)
{
    if (!reap || !reap->timer) {
        return;
    }
    reap->timer->expires_after(interval);
    reap->timer->async_wait(asio::bind_executor(reap->strand,
        [reap, weak_self, interval, timeout](const asio::error_code& ec) {
            if (ec) {
                return;
            }
            const auto self = weak_self.lock();
            if (!self) {
                return;
            }
            const auto state = self->state_.load(std::memory_order_acquire);
            if (state != RuntimeState::Running && state != RuntimeState::Degraded) {
                return;
            }
            self->check_udp_receive_health(*reap, interval);
            // 超时 session 必须连同它的流引用一起释放：只删 session 不 leave 流，
            // 每次客户端消失都会永久占掉一个流槽（max_streams 用尽后新配置全部被拒）。
            const auto expired = self->sessions_->remove_expired_sessions(timeout);
            if (self->stream_table_) {
                for (const auto& info : expired) {
                    if (info.stream_id != 0) {
                        (void)self->stream_table_->leave(info.stream_id);
                    }
                }
            }
            schedule_reap(reap, weak_self, interval, timeout);
        }));
}

} // namespace aqua::runtime
