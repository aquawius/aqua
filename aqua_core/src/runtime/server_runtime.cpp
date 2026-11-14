#include "aqua/runtime/server_runtime.h"

#include "aqua/audio/codec/media_codec.h"
#include "aqua/logger/logger.h"
#include "aqua/net/address/address_utils.h"
#include "aqua/net/net_error.h"
#include "aqua/net/udp/network_frame.h"
#include "aqua/session/stream_profile.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <new>
#include <random>
#include <system_error>

// Server 音频实时链诊断开关：on_capture_block / packetizer sink / dispatcher
// 都跑在音频实时线程上，同步日志破坏 RT 契约，仅 debug 构建开启。
#ifndef AQUA_SERVER_RT_DEBUG_LOG
#define AQUA_SERVER_RT_DEBUG_LOG 0
#endif

namespace aqua::runtime {
namespace {

#if AQUA_SERVER_RT_DEBUG_LOG
    // 采集线程上的节流状态（首条即时 + 按秒汇总）。这两类事件一旦发生就是
    // 持续性的（容量/几何配错），逐包打会把真正的第一现场淹没。
    // 采集线程唯一，无需原子；整体包在宏内，宏关闭时不存在。
    bool queue_overflow_logged { false };
    std::int64_t queue_overflow_log_ns { 0 };
    bool unaligned_logged { false };
    std::int64_t unaligned_log_ns { 0 };
#endif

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
        session.sample_rate = 48000;
        return session;
    }

    [[nodiscard]] std::uint32_t resolve_effective_frame_count(
        std::uint32_t requested, double requested_ms, const audio::AudioFormat& format,
        audio::MediaCodecKind codec) noexcept
    {
        if (!format.is_valid()) {
            return 0;
        }
        if (requested_ms > 0.0) {
            // 打包时长 → 帧数：向下取整（44.1k 上 2 ms 落在 88 帧 = 1.995 ms）。
            // 实际时长由调用方从 F 反算并记录，客户端以握手里的 F 为准。
            const std::uint32_t derived = audio::frame_count_for_duration(format, requested_ms);
            if (derived == 0 || derived < config::MIN_FRAMES_PER_SLOT) {
                return 0;
            }
            if (codec == audio::MediaCodecKind::Opus) {
                return session::StreamProfile::is_valid_opus_frame_count(derived) ? derived : 0;
            }
            const auto bytes = format.bytes_for_frames(derived);
            // 一帧可跨多个 datagram：判帧上限，不判单包预算（切片是分片器的职责）。
            if (bytes == 0 || bytes > aqua::config::UDP_AUDIO_MAX_FRAME_BYTES) {
                return 0;
            }
            return derived;
        }
        if (codec == audio::MediaCodecKind::Opus) {
            // Opus 的 F 由 codec 帧长决定（默认 10ms = 480），与 MTU / 包时长上限无关。
            if (requested == 0) {
                return 480;
            }
            return session::StreamProfile::is_valid_opus_frame_count(requested) ? requested : 0;
        }
        std::uint32_t frames = 0;
        if (requested == 0) {
            // auto-F：MTU 预算与包时长上限取小（时长上限的取值理由见
            // udp_config.h UDP_AUDIO_MAX_PACKET_MS）。
            const auto budget_frames = audio::frame_count_for_budget(
                format, aqua::config::UDP_AUDIO_PAYLOAD_BYTES);
            const auto duration_frames = audio::frame_count_for_duration(
                format, aqua::config::UDP_AUDIO_MAX_PACKET_MS);
            if (budget_frames == 0 || duration_frames == 0) {
                return 0;
            }
            frames = std::min(budget_frames, duration_frames);
        } else {
            if (requested < config::MIN_FRAMES_PER_SLOT) {
                return 0;
            }
            const auto bytes = format.bytes_for_frames(requested);
            if (bytes == 0 || bytes > aqua::config::UDP_AUDIO_MAX_FRAME_BYTES) {
                return 0;
            }
            frames = requested;
        }
        // 包时长下界（UDP_AUDIO_MIN_PACKET_MS）：多声道 + 高位深 + 高采样率的
        // 极端格式下 frame_bytes 很大，MTU 预算只能给出极小的 F，包率会高到
        // pacing 无法实现（间隔低于可实现精度）、且交接队列按槽计只有几毫秒音频
        // 而采集每 10ms 交付数十包 —— 必然持续溢出丢帧。这类格式在 1400B payload
        // 预算下根本无法可靠传输（满足下界所需的 F 会超出预算），故启动期直接
        // 拒绝，而不是静默跑起来疯狂丢帧。
        if (format.sample_rate == 0) {
            return 0;
        }
        const double packet_ms
            = static_cast<double>(frames) * 1000.0 / static_cast<double>(format.sample_rate);
        if (packet_ms < aqua::config::UDP_AUDIO_MIN_PACKET_MS) {
            log_warn_fmt(
                "ServerRuntime: packet duration {:.3f}ms (F={} rate={}) below the {}ms floor "
                "- the format cannot be carried at the {}B payload budget; reduce channels/"
                "bit depth/sample rate or raise --audio-packet-frames explicitly",
                packet_ms, frames, format.sample_rate,
                aqua::config::UDP_AUDIO_MIN_PACKET_MS,
                aqua::config::UDP_AUDIO_PAYLOAD_BYTES);
            return 0;
        }
        return frames;
    }

    // 单族数据面的配置解析结果。
    struct FamilyPlane {
        // nullopt = 该族数据面被关闭（CLI 的 `none`）。
        std::optional<net::UdpBindTarget> bind;
        // 已解析的通告地址。绑定为通配时，这里是**通配字面量**（= 下发给客户端的
        // sentinel）；绑定为带 zone 的 link-local 时，这里是**剥掉 zone 的具体地址**。
        std::string advertised_address;
    };

    // 解析并校验一个族的数据面配置（绑定地址 + 通告地址）；失败时打印可操作错误并返回 nullopt。
    //   - bind 为空 = 关闭该族；此时不允许再配该族通告（自相矛盾的配置）；
    //   - bind 必须是**本族**字面量（v4 槽不收 v6/v4-mapped，反之亦然）；
    //   - v6 link-local 绑定必须带 zone id（否则内核 EINVAL，这里先给可读消息）；
    //   - advertise 为空 ⇒ 跟随 bind；bind 为通配 ⇒ 下发通配 sentinel；
    //   - advertise 非空 ⇒ 必须是本族**具体**地址（不通配）、不带 zone（INV-10）；
    //   - advertise 的族必须与 bind 同族（禁止跨族通告，见 doc/network_design.md §4.3；
    //     配置期响亮失败）。
    [[nodiscard]] std::optional<FamilyPlane> resolve_family_plane(
        const char* bind_option, const char* advertise_option,
        const std::string& bind_address, const std::string& advertised_address,
        net::IpFamily family)
    {
        const char* family_name = family == net::IpFamily::V4 ? "IPv4" : "IPv6";
        FamilyPlane plane;

        if (bind_address.empty()) {
            if (!advertised_address.empty()) {
                log_error_fmt("ServerRuntime: {} is disabled (none) but {} is set - remove one of them",
                    bind_option, advertise_option);
                return std::nullopt;
            }
            return plane;
        }

        asio::ip::address bind_addr {};
        try {
            bind_addr = ::aqua::net::parse_ip_address(bind_address);
        } catch (const std::exception& e) {
            log_error_fmt("ServerRuntime: {} '{}' is not a valid IP literal - {}",
                bind_option, bind_address, format_exception_message(e));
            return std::nullopt;
        }
        if (!net::is_native_family(bind_addr, family)) {
            log_error_fmt("ServerRuntime: {} '{}' is not a native {} address",
                bind_option, bind_address, family_name);
            if (family == net::IpFamily::V4 && bind_addr.is_v6() && bind_addr.to_v6().is_v4_mapped()) {
                // 语义上是 IPv4，但文本形态是 IPv6：原样交给套接字层会开出 AF_INET6 socket。
                log_error_fmt("ServerRuntime: note: '{}' is a v4-mapped IPv6 literal; write it as a plain "
                              "IPv4 address to bind the IPv4 data plane",
                    bind_address);
            }
            return std::nullopt;
        }
        if (family == net::IpFamily::V6 && bind_addr.to_v6().is_link_local()
            && bind_address.find('%') == std::string::npos) {
            // scope id 是逐主机本地的接口索引；缺了它内核无法判断该走哪块网卡。
            log_error_fmt("ServerRuntime: {} '{}' is link-local and needs a zone id (e.g. '{}%<ifIndex>')",
                bind_option, bind_address, bind_address);
            return std::nullopt;
        }

        // 显式 pin 具体地址 ⇒ 绑定失败必须致命；通配默认 ⇒ 允许降级（INV-5）。
        plane.bind = net::UdpBindTarget { bind_address, !bind_addr.is_unspecified() };

        if (advertised_address.empty()) {
            // 跟随绑定地址。
            //
            // 带 zone 的要**剥掉 zone 下发具体地址**，而不是回落成通配 sentinel。
            // 通配 sentinel 的语义是"用你自己连控制面时用的地址"，它成立的前提是
            // 数据面**通配绑定**（socket 收所有接口，客户端用什么地址都能到）。
            // 一旦绑定是具体的（link-local 钉接口、或带 zone 的全局地址），sentinel
            // 就变成"把客户端自己的地址塞给一个只收另一个地址的 socket"：
            //   server --rpc-ip 2001:db8::5 --udp-ipv6 fe80::1%24
            //   client --rpc-ip 2001:db8::5   ⇒ 槽值 :: ⇒ 客户端拨 2001:db8::5:50051
            //   而服务端 v6 socket 绑在 fe80::1%24 ⇒ 内核丢弃 ⇒ gRPC 通、session 建、
            //   心跳石沉大海 ⇒ 3 次 miss 后 Degraded。全程无告警。
            // 剥掉 zone 下发具体地址正好落在 §5.3 已有的机制上：客户端
            // apply_link_local_scope 会借 --rpc-ip 的 zone 补回来；借不到（控制面
            // 是全局地址）时它会**响亮失败**，把静默丢失变成明确的连接错误。
            //
            // 通配绑定（无 '%'）不受影响：advertised 仍是 `::`，sentinel 依旧正确。
            if (const auto pct = bind_address.find('%'); pct != std::string::npos) {
                plane.advertised_address = bind_address.substr(0, pct);
                log_info_fmt(
                    "ServerRuntime: {} '{}' carries a zone; advertising '{}' instead and letting the "
                    "client borrow its own zone (a wildcard sentinel would point it at an address "
                    "this socket does not accept)",
                    bind_option, bind_address, plane.advertised_address);
            } else {
                plane.advertised_address = bind_address;
            }
            return plane;
        }

        asio::ip::address adv {};
        try {
            adv = ::aqua::net::parse_ip_address(advertised_address);
        } catch (const std::exception& e) {
            log_error_fmt("ServerRuntime: {} '{}' is not a valid IP literal - {}",
                advertise_option, advertised_address, format_exception_message(e));
            return std::nullopt;
        }
        if (!net::is_native_family(adv, family)) {
            log_error_fmt("ServerRuntime: {} '{}' is not a native {} address (it must match {} '{}')",
                advertise_option, advertised_address, family_name, bind_option, bind_address);
            return std::nullopt;
        }
        if (adv.is_unspecified()) {
            // sentinel 是**下发**形态而不是配置值：要让客户端用自己的地址，留空即可。
            log_error_fmt("ServerRuntime: {} '{}' must be a concrete address; leave it unset to "
                          "advertise the wildcard sentinel",
                advertise_option, advertised_address);
            return std::nullopt;
        }
        if (family == net::IpFamily::V6 && advertised_address.find('%') != std::string::npos) {
            // INV-10：zone 是逐主机本地的接口索引，跨主机传递没有意义。
            log_error_fmt("ServerRuntime: {} '{}' must not carry a zone id ('%') - the zone is "
                          "host-local and does not survive the wire",
                advertise_option, advertised_address);
            return std::nullopt;
        }
        plane.advertised_address = advertised_address;
        return plane;
    }

    [[nodiscard]] std::string_view net_error_name_or_none(const std::optional<net::NetError>& error) noexcept
    {
        return error ? net::net_error_name(*error) : std::string_view { "none" };
    }

} // namespace

ServerRuntime::ServerRuntime(asio::io_context& ioc, const ServerRuntimeConfig& config)
    : config_(config)
    , ioc_(ioc)
    , device_mgr_(audio::create_device_manager())
    , effective_capture_device_(resolve_effective_capture_device(config_, device_mgr_.get()))
    , capture_format_(resolve_effective_format(config_, device_mgr_.get(), effective_capture_device_))
    , effective_format_(session_format_for(capture_format_, config_.codec))
    , effective_frame_count_(resolve_effective_frame_count(
          config_.frame_count, config_.packet_duration_ms, effective_format_, config_.codec))
    // 容量下限 MIN_AUDIO_QUEUE_CAPACITY_SLOTS（> pacing 追赶深度）：小于它时队列
    // 会先于追赶触发而丢最新帧，积压永远排不空、pacing 名存实亡。
    , effective_audio_queue_capacity_slots_(config_.audio_queue_capacity_slots
                      >= config::MIN_AUDIO_QUEUE_CAPACITY_SLOTS
                  && config_.audio_queue_capacity_slots <= config::MAX_AUDIO_QUEUE_CAPACITY_SLOTS
              ? config_.audio_queue_capacity_slots
              : 0) // 0 = 非法标记，start() 据此直接拒绝
    , sessions_(std::make_shared<session::SessionManager>())
    , udp_(ioc, sessions_)
    , timeline_(effective_frame_count_, effective_format_)
    , frame_queue_(effective_audio_queue_capacity_slots_, effective_frame_count_, effective_format_.frame_bytes())
    , dispatcher_(frame_queue_, udp_,
          audio::make_media_encoder(config_.codec, effective_format_, effective_frame_count_))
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
    dispatcher_.set_rtp_params(rtp_ssrc_, rtp_timestamp_offset_);
    // 发包 pacing：把 capture 周期的成串发包摊平到 packet 周期（F/sample_rate）上。
    // 接收端 J（RFC 3550 均值型）不再被确定性 burst 撑大，自适应 target 得以贴近
    // 几何地板——低延迟链路的关键杠杆。格式非法（F=0）时间隔为 0 = 关闭，
    // start() 会在那之前拒绝。
    std::chrono::nanoseconds pacing_interval { 0 };
    if (effective_frame_count_ > 0 && effective_format_.sample_rate > 0) {
        pacing_interval = std::chrono::nanoseconds(
            static_cast<std::uint64_t>(effective_frame_count_) * 1'000'000'000ULL
            / effective_format_.sample_rate);
    }
    dispatcher_.set_pacing(pacing_interval);
    {
        // 追赶水位按**毫秒**换算成槽：同一个物理积压上限在 PCM（3.65ms/包）与
        // Opus（10ms/包）下不能是同一个槽数（8 槽 = 29ms vs 80ms）。
        const auto packet_ms = static_cast<double>(pacing_interval.count()) / 1.0e6;
        if (packet_ms > 0.0) {
            const auto depth = static_cast<std::uint32_t>(
                std::max(1.0, std::ceil(config::DISPATCH_PACING_CATCHUP_DEPTH_MS / packet_ms)));
            const auto low_water = static_cast<std::uint32_t>(
                std::max(0.0, std::floor(config::DISPATCH_PACING_CATCHUP_LOW_WATER_MS / packet_ms)));
            dispatcher_.set_catchup_watermarks(depth, low_water);
        }
    }
    log_debug_fmt("ServerRuntime instance created: audio_queue_capacity_slots={} packet_frames={} frame_bytes={} rtp_ssrc=0x{:08X} pacing_ns={}",
        config_.audio_queue_capacity_slots, effective_frame_count_, effective_format_.frame_bytes(),
        rtp_ssrc_, pacing_interval.count());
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
        log_debug("ServerRuntime state: Created -> Starting");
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
            log_debug("ServerRuntime state: -> Stopping");
            return true;
        }
    }
}

void ServerRuntime::enter_stopped() noexcept
{
    state_.store(RuntimeState::Stopped, std::memory_order_release);
    log_debug("ServerRuntime state: -> Stopped");
}

// ---- 控制面可达族 / 覆盖判定 ----
//
// v2 起控制面与数据面**共用同一族绑定地址**（D8），所以"控制面可达族"恒等于
// "数据面服务族"：某族没绑上，两条面就都不监听。这条曾经的运行期判定（以及它
// 为 gRPC 双栈写的地址推断）因此整体删除。

bool ServerRuntime::start()
{
    std::lock_guard lock(lifecycle_mutex_);
    if (!enter_starting()) {
        return false;
    }
    if (weak_from_this().expired()) {
        log_error("ServerRuntime must be owned by std::shared_ptr");
        stop_locked();
        return false;
    }

    const auto frame_bytes = effective_format_.frame_bytes();
    // Validate user/configuration-facing invariants individually so the first visible
    // startup failure always carries an actionable reason at Error level.
    if (!effective_format_.is_valid()) {
        if (config_.format) {
            log_error("ServerRuntime: invalid server audio format");
        } else {
            log_error("ServerRuntime: backend did not provide a usable default capture format");
        }
        stop_locked();
        return false;
    }
    if (effective_frame_count_ < config::MIN_FRAMES_PER_SLOT) {
        if (config_.packet_duration_ms > 0.0) {
            // 打包时长这条路失败时，必须说清是"这个时长在当前 codec/格式下表达不出来"，
            // 而不是把用户送到 frame_count 的错误信息里（Opus 的合法帧长只有 2.5/5/10/20/40/60 ms）。
            log_error_fmt(
                "ServerRuntime: --packet-duration-ms {} cannot be expressed for codec={} "
                "format={}ch/{}Hz (derived frame count is invalid or exceeds the datagram budget)",
                config_.packet_duration_ms, static_cast<int>(config_.codec),
                effective_format_.channels, effective_format_.sample_rate);
        } else {
            log_error_fmt("ServerRuntime: frame_count must be auto-resolved or >= {} and fit within UDP payload budget", config::MIN_FRAMES_PER_SLOT);
        }
        stop_locked();
        return false;
    }
    // 会话 profile：格式 / codec / F 只在这里解析一次，之后 dispatcher、控制面握手、
    // 客户端都读同一个结构（S2：不允许任何一层自行推导）。
    const session::StreamProfile profile {
        .format = effective_format_,
        .codec = config_.codec,
        .frame_count = effective_frame_count_,
        .timeline_filler = false,
    };
    // 打包时长的**实际值**由 F 反算（44.1k 上 2 ms 会落在 1.995 ms）。
    // 这是"请求是意图、回复是事实"的唯一权威点。
    {
        const double actual_ms = effective_format_.sample_rate > 0
            ? static_cast<double>(effective_frame_count_) * 1000.0
                / static_cast<double>(effective_format_.sample_rate)
            : 0.0;
        log_info_fmt("ServerRuntime: packet duration requested={:.3f}ms actual={:.3f}ms F={} "
                     "({}Hz {}ch {}B/frame)",
            config_.packet_duration_ms, actual_ms, effective_frame_count_,
            effective_format_.sample_rate, effective_format_.channels,
            effective_format_.frame_bytes());
    }
    if (!profile.is_valid()) {
        // PCM 的 payload 预算在这里判；Opus 分支的约束（48k / 合法帧长）在
        // StreamProfile::is_valid 里，不会散落到 runtime。
        log_error_fmt("ServerRuntime: invalid stream profile (codec={} F={} format={}ch/{}Hz)",
            audio::media_codec_kind_name(config_.codec), effective_frame_count_,
            effective_format_.channels, effective_format_.sample_rate);
        stop_locked();
        return false;
    }
    if (effective_audio_queue_capacity_slots_ == 0) {
        log_error_fmt("ServerRuntime: audio_queue_capacity_slots must be {}..{}", config::MIN_AUDIO_QUEUE_CAPACITY_SLOTS, config::MAX_AUDIO_QUEUE_CAPACITY_SLOTS);
        stop_locked();
        return false;
    }
    if (config_.session_timeout <= std::chrono::milliseconds(0)) {
        log_error_fmt("ServerRuntime: session_timeout={}ms must be > 0", config_.session_timeout.count());
        stop_locked();
        return false;
    }
    if (config_.session_reap_interval <= std::chrono::milliseconds(0)) {
        log_error_fmt("ServerRuntime: session_reap_interval={}ms must be > 0", config_.session_reap_interval.count());
        stop_locked();
        return false;
    }
    if (config_.tcp_port == 0) {
        log_error("ServerRuntime: tcp_port must be > 0");
        stop_locked();
        return false;
    }
    if (!timeline_.valid() || !frame_queue_.valid() || frame_bytes == 0) {
        log_error("ServerRuntime: invalid audio/network queue geometry");
        stop_locked();
        return false;
    }
    if (static_cast<std::size_t>(effective_frame_count_)
        > std::numeric_limits<std::size_t>::max() / frame_bytes) {
        log_error("ServerRuntime: frame_count × frame_bytes overflows size_t");
        stop_locked();
        return false;
    }

    // 数据面端口必须显式 > 0：临时端口一旦被握手通告给客户端就是错的。本层自己守住
    // 这条不变量（Core 是公共入口，不依赖 CLI 是否拦过）。
    if (config_.udp_port == 0) {
        log_error("ServerRuntime: udp_port must be > 0 (an OS-chosen ephemeral port cannot be advertised)");
        stop_locked();
        return false;
    }
    // 逐族绑定地址（控制面与数据面共用，D8）：解析 + 族一致性校验 + link-local zone。
    const auto v4_plane = resolve_family_plane("--ipv4", "", config_.ipv4, "", net::IpFamily::V4);
    if (!v4_plane) {
        stop_locked();
        return false;
    }
    const auto v6_plane = resolve_family_plane("--ipv6", "", config_.ipv6, "", net::IpFamily::V6);
    if (!v6_plane) {
        stop_locked();
        return false;
    }
    if (!v4_plane->bind && !v6_plane->bind) {
        log_error("ServerRuntime: both families are disabled (--ipv4 none --ipv6 none); "
                  "at least one is required");
        stop_locked();
        return false;
    }

    try {
        reap_state_ = std::make_shared<ReapState>(ioc_);
    } catch (const std::bad_alloc&) {
        log_error("ServerRuntime: failed to allocate session reaper state");
        stop_locked();
        return false;
    }

    log_debug_fmt("ServerRuntime config: bind(v4)={} bind(v6)={} tcp_port={} udp_port={} format={}ch/{}Hz/enc={} packet_frames={} audio_queue_capacity={} session_timeout={}ms session_reap_interval={}ms capture_source={} device={}",
        v4_plane->bind ? v4_plane->bind->address : std::string { "<none>" },
        v6_plane->bind ? v6_plane->bind->address : std::string { "<none>" },
        config_.tcp_port, config_.udp_port,
        effective_format_.channels, effective_format_.sample_rate, static_cast<int>(effective_format_.encoding),
        effective_frame_count_, config_.audio_queue_capacity_slots,
        config_.session_timeout.count(), config_.session_reap_interval.count(),
        static_cast<int>(config_.capture.source),
        effective_capture_device_ ? effective_capture_device_->value() : std::string("unresolved"));

    if (!device_mgr_) {
        log_error("ServerRuntime: audio device manager is unavailable on this platform");
        stop_locked();
        return false;
    }
    if (!effective_capture_device_) {
        log_error("ServerRuntime: capture device could not be resolved");
        stop_locked();
        return false;
    }
    capture_manager_ = std::make_unique<audio::CaptureManager>(*device_mgr_);
    log_debug("ServerRuntime: audio device manager and capture manager created");
    if (!capture_manager_->available()) {
        log_error("ServerRuntime: audio capture backend is unavailable on this platform");
        stop_locked();
        return false;
    }
    // 切换事务的生产者空档：把旧流的半帧用静音补满（时间线连续、seq 不跳），
    // 并解除墙钟锚点——新设备首块重新锚定。
    capture_manager_->set_producer_gap_hook([this]() noexcept {
        timeline_.close_stream([this](const audio::AudioFrame& frame) noexcept {
            deliver_timeline_frame(frame, 0);
        });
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
        log_error_fmt("ServerRuntime: pinned UDP bind failed (v4_error={} v6_error={}); refusing to start",
            net_error_name_or_none(bind_outcome.v4_error), net_error_name_or_none(bind_outcome.v6_error));
        stop_locked();
        return false;
    }
    if (bind_outcome.v4_error || bind_outcome.v6_error) {
        log_warn_fmt("ServerRuntime: family degraded to {} (v4_error={} v6_error={}) - "
                     "the missing family serves neither control nor data plane",
            bind_outcome.served.to_string(),
            net_error_name_or_none(bind_outcome.v4_error), net_error_name_or_none(bind_outcome.v6_error));
    }

    if (const auto started = udp_.start(); !started) {
        log_error_fmt("ServerRuntime: failed to start UDP receive loop: {}",
            ::aqua::net::net_error_name(started.error()));
        stop_locked();
        return false;
    }
    log_info_fmt("ServerRuntime UDP data plane ready: served={} port={} (v4_bind={} v6_bind={})",
        bind_outcome.served.to_string(), udp_.local_endpoint().port(),
        v4_plane->bind ? v4_plane->bind->address : std::string { "<none>" },
        v6_plane->bind ? v6_plane->bind->address : std::string { "<none>" });
    if (!dispatcher_.start()) {
        log_error("ServerRuntime: failed to start audio network dispatcher");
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
    // 采集路由来自用户配置（capture_switching_design.md §4）：device 为空 =
    // FollowSystem，有值 = PreferredDevice。构造期解析的 effective_capture_device_
    // 只用于格式探测（packetizer 几何），不再钉给运行期流——设备故障/默认变化
    // 由 CaptureManager 候选链重建端点。首流若恰遇默认设备在探测与启动之间
    // 变化，下方格式校验会以明确错误拒绝（而非静默改变流几何）。
    const auto capture_start = capture_manager_->start(capture_cfg,
        [this](const audio::AudioBlock& block) noexcept { on_capture_block(block); },
        [this](const audio::AudioStreamEvent& event) noexcept { on_capture_event(event); },
        [this](const audio::AudioCaptureStateEvent& event) noexcept { on_capture_state(event); });
    if (!capture_start) {
        log_error_fmt("ServerRuntime: failed to start audio capture: {}",
            audio::audio_error_name(capture_start.error()));
        stop_locked();
        return false;
    }
    if (capture_manager_->info().format != capture_format_) {
        log_error_fmt("ServerRuntime: capture backend selected format {}ch/{}Hz/enc={} but runtime expected {}ch/{}Hz/enc={}",
            capture_manager_->info().format.channels, capture_manager_->info().format.sample_rate,
            static_cast<int>(capture_manager_->info().format.encoding),
            capture_format_.channels, capture_format_.sample_rate,
            static_cast<int>(capture_format_.encoding));
        stop_locked();
        return false;
    }
    // 设备与会话采样率不同 → 建一个流式转换器（P4）。只在 Opus 会话 + 非 48k 设备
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
            log_error_fmt("ServerRuntime: cannot resample {} Hz -> {} Hz ({})",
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
        log_info_fmt("ServerRuntime: resampling {} Hz -> {} Hz for codec={} "
                     "(group delay {:.3f} ms, ledger entry 'resample')",
            capture_format_.sample_rate, effective_format_.sample_rate,
            audio::media_codec_kind_name(config_.codec), resample_latency_ms_);
    }

    log_debug_fmt("ServerRuntime capture started: format={}ch/{}Hz frame_count={} source={}",
        capture_manager_->info().format.channels, capture_manager_->info().format.sample_rate,
        effective_frame_count_, static_cast<int>(capture_cfg.source));

    // 新流的初始时间线状态：backend 在启动时不发 Active 事件（没有"恢复"语义），
    // 这里显式清零，避免上一轮流下的 quiescent 标记污染本次会话。
    capture_quiescent_.store(false, std::memory_order_release);
    capture_last_gap_frames_.store(0, std::memory_order_release);
    capture_quiescent_logged_ = false;

    // 控制面：与数据面**共用每个族的绑定地址**（D8）。只对实际绑定成功的族开监听，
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
    // 流表：种子用本 run 的 rtp_ssrc_，让第一条流的 SSRC 与 UDP 数据面一致
    // （客户端钉住首包 SSRC，两个数不一致会让它把音频全丢掉）。
    {
        net::ServerCapabilities caps;
        // 两种 codec 都可以提供给客户端：PCM 是直通，Opus 用同一帧重新编码。
        // 能不能真的服务由 validate_stream_key 判（Opus 的 48k/声道/帧长白名单），
        // 不由"服务端自己跑的是哪个"预先排除——否则 PCM 服务端永远无法并行提供 Opus，
        // 而"PCM 低延迟 + Opus 省带宽并存"正是这个设计的用途。
        caps.allow_pcm = true;
        caps.allow_opus = true;
        // 每流不同帧长需要块环（帧队列只能供一种帧长）。
        caps.per_stream_packet_duration = config_.dispatch_from_block_ring;
        caps.max_frame_bytes = static_cast<std::uint32_t>(aqua::config::UDP_AUDIO_MAX_FRAME_BYTES);
        caps.min_frame_count = config::MIN_FRAMES_PER_SLOT;
        caps.max_datagram_bytes = static_cast<std::uint32_t>(aqua::config::UDP_AUDIO_PAYLOAD_BYTES);
        if (config_.dispatch_from_block_ring) {
            // 容量 9600 帧（48 kHz 下 200 ms）：远大于任何一条流的发送滞后。
            block_ring_.emplace(effective_format_.frame_bytes(), /*capacity_frames=*/9600);
            block_ring_->set_timestamp_base(static_cast<std::uint32_t>(rtp_timestamp_offset_));
            dispatcher_.set_block_ring(&*block_ring_, effective_frame_count_);
            log_info_fmt("ServerRuntime: dispatch source = block ring ({} frames, {} per frame)",
                block_ring_->capacity_frames(), block_ring_->bytes_per_frame());
        }
        stream_table_.emplace(caps, rtp_ssrc_);
        control_config.streams = &*stream_table_;
        // 发送侧也按同一张表驱动：每条流一个编码器、一个 SSRC、一套序号。
        // 当前表里只有会话自己那一条流，所以线上行为与"单编码器广播"逐字节一致；
        // 放开多流之后这里不需要再改。
        dispatcher_.set_stream_context(&*stream_table_, effective_format_, effective_frame_count_);
    }
    // 控制面不承载媒体：音频只走 UDP（architecture.md §5.1）。
    control_ = std::make_unique<net::ControlServer>(*sessions_, std::move(control_config));
    if (const auto control_started = control_->start(); !control_started) {
        log_error_fmt("ServerRuntime: control plane failed to start: {}",
            net::control_error_name(control_started.error()));
        stop_locked();
        return false;
    }
    log_debug("ServerRuntime control server constructed and ready; starting worker thread");
    try {
        control_thread_ = std::jthread([this](std::stop_token st) {
            // stop 请求 → shutdown：run() 阻塞在 io_context 上，不打断就永不返回
            // （jthread 析构的 auto-join 会挂死）。control_ 声明在线程之前，析构安全。
            std::stop_callback cb(st, [this] { control_->shutdown(); });
            control_->run();
        });
    } catch (const std::system_error& e) {
        log_error_fmt("ServerRuntime: failed to start control-plane worker thread: code={} message={}",
            e.code().value(), format_system_error_message(e.code()));
        stop_locked();
        return false;
    } catch (const std::exception& e) {
        log_error_fmt("ServerRuntime: failed to start control-plane worker thread: {}",
            format_exception_message(e));
        stop_locked();
        return false;
    } catch (...) {
        log_error("ServerRuntime: failed to start control-plane worker thread");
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
            log_error_fmt("ServerRuntime: failed to schedule session reaper: {}", format_exception_message(e));
            stop_locked();
            return false;
        } catch (...) {
            log_error("ServerRuntime: failed to schedule session reaper");
            stop_locked();
            return false;
        }
    }
    const auto final_state = state_.load(std::memory_order_acquire);
    log_debug_fmt("ServerRuntime startup completed with state={}", runtime_state_name(final_state));
    if (final_state == RuntimeState::Running || final_state == RuntimeState::Degraded) {
        log_info_fmt("ServerRuntime started: bind(v4)={} bind(v6)={} tcp_port={} udp_port={} served={} audio={}ch/{}Hz packet_frames={} audio_queue_capacity={} slots",
            config_.ipv4.empty() ? std::string { "<none>" } : config_.ipv4,
            config_.ipv6.empty() ? std::string { "<none>" } : config_.ipv6,
            control_->bound_port(),
            udp_.local_endpoint().port(),
            udp_.served_families().to_string(),
            effective_format_.channels, effective_format_.sample_rate,
            effective_frame_count_, config_.audio_queue_capacity_slots);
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
    snapshot.frame_count = effective_frame_count_;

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
    snapshot.packetizer.input_bytes = timeline_.input_bytes();
    snapshot.packetizer.frames_emitted = timeline_.frames_emitted();
    snapshot.packetizer.rejected_unaligned_blocks = timeline_.rejected_unaligned_blocks();
    snapshot.packetizer.pending_discards = timeline_.pending_discards();

    snapshot.queue.accepted_frames = frame_queue_.accepted_frames();
    snapshot.queue.consumed_frames = frame_queue_.consumed_frames();
    snapshot.queue.dropped_frames = frame_queue_.dropped_frames();
    snapshot.queue.depth_slots = frame_queue_.size_slots();
    // 终身峰值（单调）+ 最近一个 reap 周期（200ms）内的峰值。前者在长跑 server 上
    // 是"历史"（启动突发会把它钉死），后者才是当下的读数。
    if (block_ring_.has_value()) {
        snapshot.queue.ring_written_frames = block_ring_->written_frames();
        snapshot.queue.ring_skipped_frames = dispatcher_.ring_skipped_frames();
    }
    snapshot.queue.high_watermark_slots = queue_lifetime_peak_slots_.load(std::memory_order_relaxed);
    snapshot.queue.high_watermark_slots_recent = queue_window_peak_slots_.load(std::memory_order_relaxed);
    // 积压的时间维度（快照边界派生）：槽数 × 包周期。没有这一步，depth_slots = 6
    // 只说明"6 个槽"，不说明"多少毫秒的延迟"。
    if (snapshot.frame_count > 0 && snapshot.audio_format.sample_rate > 0) {
        const double slot_ms = static_cast<double>(snapshot.frame_count) * 1000.0
            / static_cast<double>(snapshot.audio_format.sample_rate);
        snapshot.queue.backlog_ms = static_cast<double>(snapshot.queue.depth_slots) * slot_ms;
    }

    snapshot.dispatcher.frames_encoded = dispatcher_.frames_encoded();
    snapshot.dispatcher.frames_broadcast = dispatcher_.frames_broadcast();
    snapshot.dispatcher.frames_without_clients = dispatcher_.frames_without_clients();
    snapshot.dispatcher.encode_failures = dispatcher_.encode_failures();
    snapshot.dispatcher.dispatch_failures = dispatcher_.dispatch_failures();
    snapshot.dispatcher.dropped_frames = dispatcher_.dropped_frames();
    snapshot.dispatcher.published_frames = dispatcher_.published_frames();
    snapshot.dispatcher.worker_wakeups = dispatcher_.worker_wakeups();
    // pacing / 追赶（2026-10-19）：此前这组数据只出现在 stop 日志行里。
    snapshot.dispatcher.paced_sends = dispatcher_.paced_sends();
    {
        const auto wait = dispatcher_.take_dispatch_wait_stats();
        snapshot.dispatcher.dispatch_wait_ms = wait.mean_ms;
        snapshot.dispatcher.dispatch_wait_p99_ms = wait.p99_ms;
        snapshot.dispatcher.dispatch_wait_max_ms = wait.max_ms;
        snapshot.dispatcher.block_age_ms = wait.block_age_mean_ms;

        snapshot.dispatcher.block_age_p99_ms = wait.block_age_p99_ms;
        const auto enc = dispatcher_.take_encode_timing();
        snapshot.dispatcher.encode_mean_us = enc.mean_us;
        snapshot.dispatcher.encode_p99_us = enc.p99_us;
        // ---- 延迟账本（P4）----
        // 采集块首样本 → 入队（block_age）→ 出队（dispatch_wait）→ 编码（enc）。
        // 服务端没有独立的总延迟测量，所以 total 只是各段之和：账本可读，但不是校验。
        // 端到端的校验在客户端（e2e 是独立测量值）。
        {
            auto& ledger = snapshot.ledger;
            ledger.clear();
            // 块龄没有样本时是"不知道"，不是"零延迟"：渲染成 —，且不计入求和。
            if (wait.block_age_samples > 0) {
                ledger.add("blk", snapshot.dispatcher.block_age_ms);
            } else {
                ledger.add_unknown("blk");
            }
            // 两种数据源的"等待"不是同一个量：队列模式是 enqueue→dequeue，
            // 环模式是"已写入但还没被取走"的音频时长（积压）。名字区分开，
            // 免得把两个不同定义的数放在同一栏里比较。
            if (block_ring_.has_value()) {
                ledger.add("lag", dispatcher_.ring_backlog_ms());
            } else {
                ledger.add("wait", snapshot.dispatcher.dispatch_wait_ms);
            }
            ledger.add("enc", snapshot.dispatcher.encode_mean_us / 1000.0);
            ledger.add("send", snapshot.dispatcher.send_max_ms);
        }
        snapshot.dispatcher.encode_max_us = enc.max_us;
        const auto win = dispatcher_.take_window_stats();
        snapshot.dispatcher.enq_post_p50 = win.enq_post_p50;
        snapshot.dispatcher.enq_post_p99 = win.enq_post_p99;
        snapshot.dispatcher.deq_start_p50 = win.deq_start_p50;
        snapshot.dispatcher.deq_start_p99 = win.deq_start_p99;
        snapshot.dispatcher.debt_p50_us = win.debt_p50_us;
        snapshot.dispatcher.debt_p99_us = win.debt_p99_us;
        snapshot.dispatcher.batch_max = win.batch_max;
        snapshot.dispatcher.enq_samples = win.enq_samples;
        snapshot.dispatcher.enq_pre_mean = win.enq_pre_mean;
        snapshot.dispatcher.enq_pre_p50 = win.enq_pre_p50;
        snapshot.dispatcher.enq_pre_p99 = win.enq_pre_p99;
        snapshot.dispatcher.enq_pre_peak = win.enq_pre_peak;
        snapshot.dispatcher.enq_post_mean = win.enq_post_mean;
        snapshot.dispatcher.enq_post_peak = win.enq_post_peak;
        snapshot.dispatcher.deq_start_samples = win.deq_start_samples;
        snapshot.dispatcher.deq_start_mean = win.deq_start_mean;
        snapshot.dispatcher.deq_start_peak = win.deq_start_peak;
        snapshot.dispatcher.debt_samples = win.debt_samples;
        snapshot.dispatcher.debt_mean_us = win.debt_mean_us;
        snapshot.dispatcher.debt_max_us = win.debt_max_us;
        snapshot.dispatcher.reanchor_count = win.reanchor_count;
        snapshot.dispatcher.debt_clamp_count = win.debt_clamp_count;
        snapshot.dispatcher.catchup_entries = win.catchup_entries;
        snapshot.dispatcher.pace_ahead_max_ms = win.pace_ahead_max_ms;
        snapshot.dispatcher.pace_dur_max_ms = win.pace_dur_max_ms;
        snapshot.dispatcher.pace_late_max_ms = win.pace_late_max_ms;
        snapshot.dispatcher.cv_dur_max_ms = win.cv_dur_max_ms;
        snapshot.dispatcher.send_max_ms = win.send_max_ms;

        snapshot.dispatcher.catchup_depth_slots = dispatcher_.catchup_depth_slots();
        snapshot.dispatcher.catchup_low_water_slots = dispatcher_.catchup_low_water_slots();
    }
    snapshot.dispatcher.catchup_drains = dispatcher_.catchup_drains();
    snapshot.dispatcher.catchup_active = dispatcher_.catchup_active();
    snapshot.dispatcher.pacing_interval_ns = dispatcher_.pacing_interval_ns();
    // 报实际运行水位：ServerRuntime 按 packet interval 将毫秒策略换算为槽数，
    // 编译期默认槽数不等于每种 packet interval 的生效值。
    snapshot.dispatcher.catchup_depth_slots = dispatcher_.catchup_depth_slots();
    snapshot.dispatcher.catchup_low_water_slots = dispatcher_.catchup_low_water_slots();
    snapshot.dispatcher.catchup_speedup = config::DISPATCH_PACING_CATCHUP_SPEEDUP;
    snapshot.dispatcher.max_catchup_sends = config::DISPATCH_PACING_MAX_CATCHUP_SENDS;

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
    // 活跃度年龄（2026-10-19）：SessionManager::activity_age() 早就写好了，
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
    log_debug("ServerRuntime stop requested");
    if (!enter_stopping()) {
        return;
    }

    // 停止顺序与启动相反（architecture.md §11）：先停止接受连接与信令，再停
    // 发送侧，最后停采集。反序（先停采集）会让 teardown 窗口里新连上的客户端
    // 拿到一个永远不会有音频的会话，也会让数据面比会话活得更久。
    if (control_) {
        log_debug("ServerRuntime shutting down control plane");
        control_->shutdown();
    }
    // jthread：request_stop 触发线程体内 stop_callback（shutdown 幂等）；析构仍兜底。
    control_thread_.request_stop();
    if (control_thread_.joinable()) {
        control_thread_.join();
    }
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
    log_debug("ServerRuntime stopping audio network dispatcher");
    dispatcher_.stop();
    log_debug("ServerRuntime stopping UDP transport");
    udp_.stop();
    if (capture_manager_) {
        log_debug("ServerRuntime stopping capture manager");
        capture_manager_->stop();
    }
    sessions_->clear();
    enter_stopped();
    log_info("ServerRuntime stopped");
}

void ServerRuntime::on_capture_block(const audio::AudioBlock& block) noexcept
{
    const auto state = state_.load(std::memory_order_acquire);
    // 时间线 tick 合法地没有 data（源静默）；真实块仍然必须有数据。
    const bool timeline_tick
        = has_block_flag(block.flags, audio::AudioBlockFlag::TimelineTick);
    if ((state != RuntimeState::Starting && state != RuntimeState::Running
            && state != RuntimeState::Degraded)
        || (!timeline_tick && block.data.empty())) {
#if AQUA_SERVER_RT_DEBUG_LOG
        // 静默丢弃也要留痕：停止/切换窗口期间采集仍在交付，这段“采到了但
        // 没进网络”的时长此前完全不可见。
        log_trace_fmt("ServerRT capture block dropped: state={} bytes={}",
            runtime_state_name(state), block.data.size());
#endif
        return;
    }

    // 真实数据到达 = 时间线已恢复。设备切换后新流的首个 block 也走这里，
    // 不必等 backend 的 Resumed 事件（旧流可能停在 quiescent，新流不会再发
    // 一次"进入"事件）。RT 线程只写原子。
    if (capture_quiescent_.load(std::memory_order_relaxed)) {
        capture_quiescent_.store(false, std::memory_order_release);
    }

#if AQUA_SERVER_RT_DEBUG_LOG
    // 1)+2) 包的产生与切包：本回调交付字节/帧数、本回调切出的包数、打包装不下
    // 剩下的半包字节。pending 快照必须在 push() 前后取——sink 回调里读到的
    // 永远是刚凑满的整包，不是剩余。
    const auto emitted_before = timeline_.frames_emitted();
    const auto unaligned_before = timeline_.rejected_unaligned_blocks();
    {
        const auto bytes = block.data.size();
        const auto fb = effective_format_.frame_bytes();
        log_trace_fmt("ServerRT capture block: bytes={} frames={} qpc_ns={}",
            bytes, fb != 0 ? bytes / fb : 0, block.qpc_ns);
    }
#endif
    // CaptureTimeline：块级 QPC 识别真实断流 → 媒体时间戳按墙钟推进；变长 block
    // 重切成定长帧。它不合成样本，接收端欠载由客户端 JB concealment 承担。
    // 块龄：块首样本的采集时刻。包从"被采集"到"入队"的延迟由它给出上界
    // （包首样本在块内还要再晚 offset），这是"引擎块大小"对延迟的直接贡献。
    const auto block_qpc_ns = block.qpc_ns;
    // 设备采样率 ≠ 会话采样率时先转换（P4）。转换在**采集线程**上做：流式、无分配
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
        // 剩下的会随本次回调的视图一起消失（没有任何记账 = 静默丢音频）。
        // 输出按 100 ms 预留，正常情况下永远吃得下；一旦不吃满就是配置/几何问题，
        // 必须留痕而不是当没事发生。
        if (progress.consumed_frames < block.frames) {
            const auto dropped = block.frames - progress.consumed_frames;
            resample_short_consumed_.fetch_add(dropped, std::memory_order_relaxed);
            if (resample_warn_count_.fetch_add(1, std::memory_order_relaxed) == 0) {
                log_warn_fmt("server: resampler consumed {}/{} frames ({} dropped); "
                             "output scratch may be too small for this block size",
                    progress.consumed_frames, block.frames, dropped);
            }
        }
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
    timeline_.push(converted, [this, block_qpc_ns](const audio::AudioFrame& frame) noexcept {
        deliver_timeline_frame(frame, block_qpc_ns);
    });
#if AQUA_SERVER_RT_DEBUG_LOG
    log_trace_fmt("ServerRT packetized: cut={} packets pending_leftover={}B",
        timeline_.frames_emitted() - emitted_before, timeline_.pending_size());
    // 未对齐块被整个丢弃：设备/格式几何配错时会持续丢全部音频，而 packetizer
    // 自身是静默的（只有 unal 计数器）。首条即时 + 按秒汇总，同 payload mismatch。
    if (timeline_.rejected_unaligned_blocks() != unaligned_before) {
        const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
                                .count();
        if (!unaligned_logged || now_ns - unaligned_log_ns >= 1'000'000'000) {
            log_warn_fmt("ServerRT packetizer rejected unaligned block ({}: bytes={} "
                         "frame_bytes={} rejected_total={})",
                unaligned_logged ? "throttled 1/s" : "first", block.data.size(),
                effective_format_.frame_bytes(),
                timeline_.rejected_unaligned_blocks());
            unaligned_logged = true;
            unaligned_log_ns = now_ns;
        }
    }
#endif
}

void ServerRuntime::deliver_timeline_frame(const audio::AudioFrame& frame,
    std::uint64_t block_qpc_ns) noexcept
{

    // 入队时刻（ns）：dispatcher 取帧开始处理时用它计算 handoff/pacing 等待。
    const auto enqueue_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    if (block_ring_.has_value()) {
        // 环模式：帧不进队列，dispatcher 按流自己的帧长从环里切。
        (void)block_ring_->write(frame.data);
        // 账本的 blk：块首样本被采集 → 此刻写入环。ring 路径没有"入队"这一步，
        // 但块龄仍然是"引擎块大小对延迟的直接贡献"，必须记。
        if (block_qpc_ns != 0 && enqueue_ns > block_qpc_ns) {
            dispatcher_.note_block_age(enqueue_ns - block_qpc_ns);
        }
        dispatcher_.publish_from_realtime(true);
        return;
    }
    const auto result = frame_queue_.push(frame, enqueue_ns);
#if AQUA_SERVER_RT_DEBUG_LOG
    log_trace_fmt("ServerRT enqueued: seq={} bytes={} queue_accepted={} queue_depth={}",
        frame.sequence, frame.data.size(),
        result.accepted ? 1 : 0, frame_queue_.size_slots());
    if (!result.accepted) {
        const auto now_ns = enqueue_ns;
        if (!queue_overflow_logged || now_ns - queue_overflow_log_ns >= 1'000'000'000) {
            log_warn_fmt("ServerRT handoff queue overflow ({}: seq={} queue_depth={}/{} "
                         "dropped_total={})",
                queue_overflow_logged ? "throttled 1/s" : "first", frame.sequence,
                frame_queue_.size_slots(), frame_queue_.capacity_slots(),
                frame_queue_.dropped_frames());
            queue_overflow_logged = true;
            queue_overflow_log_ns = now_ns;
        }
    }
#endif
    if (result.accepted) {
        // 入队时深度（producer 视角，push 之后的游标快照）。与出队深度分开记，
        // 两者之差就是"这一帧在队列里停留期间又被追加了多少"。
        dispatcher_.note_enqueue_depth(result.depth_before_slots, result.depth_after_slots);
        // 块龄：从块首样本被采集到此刻入队。这是"引擎块大小"对延迟的直接贡献。
        if (block_qpc_ns != 0 && enqueue_ns > block_qpc_ns) {
            dispatcher_.note_block_age(enqueue_ns - block_qpc_ns);
        }
    dispatcher_.publish_from_realtime(result.should_notify);
    }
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
    // 见 playback_switching_design.md §16.2）。新流事务窗口内的真实错误
    // 由 silent_death 兜底（Running && !is_running -> 下一 tick 恢复）。
    if (capture_manager_ != nullptr
        && capture_manager_->state() == audio::CaptureSwitchState::Switching) {
        log_debug_fmt("server runtime: capture event {} during Switching, pending flag skipped (transaction owns routing)",
            audio::audio_error_name(error));
        return;
    }

    // 触发源白名单（capture_switching_design.md §6）：仅 DeviceDisconnected
    // 驱动切换——记录待处理标志，restart 由 service_capture_switching
    // （control tick，ioc 线程）执行；本回调运行在 backend event 线程，
    // stop/join/start 不得在此执行。设备错误不再迁移 Degraded（纯 capture
    // 设备错误不误杀会话）。禁止用 silence/low energy 等音频特征推断设备
    // 失效——"活着但无声"是 loopback 合法稳态。
    if (error == audio::AudioError::DeviceDisconnected) {
        capture_device_error_pending_.store(true, std::memory_order_release);
        log_warn_fmt("server runtime: capture device error {}, switch pending",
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
                log_warn_fmt("server runtime degraded: {}", audio::audio_error_name(error));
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
        return CaptureServiceAction::None;
    }

    // 时间线状态迁移的日志落点：backend 的 state 回调运行在实时线程，只做原子
    // 写；真正的 log 在这里（控制线程，500ms 一拍）做边沿触发。
    const bool quiescent = capture_quiescent_.load(std::memory_order_acquire);
    if (quiescent != capture_quiescent_logged_) {
        capture_quiescent_logged_ = quiescent;
        if (quiescent) {
            log_info("server runtime: capture source quiescent (no real data; receiver conceals)");
        } else {
            log_info_fmt("server runtime: capture source resumed (timeline gap {} frames)",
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
        && !capture_manager_->is_running();

    if (had_error || silent_death) {
        log_info_fmt("server runtime: starting capture recovery (trigger={})",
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
            // playback_switching_design.md §16.2）。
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
    constexpr auto kSilentWarnDuration = std::chrono::milliseconds { 3000 };
    constexpr auto kSilentRepeatDuration = std::chrono::milliseconds { 5000 };
    const std::int64_t tick_ms =
        interval.count() > 0 ? static_cast<std::int64_t>(interval.count()) : 1;
    const auto ceil_div = [](std::int64_t num, std::int64_t den) { return (num + den - 1) / den; };
    std::int64_t warn_ticks = ceil_div(kSilentWarnDuration.count(), tick_ms);
    if (warn_ticks < 1) {
        warn_ticks = 1;
    }
    std::int64_t repeat_ticks = ceil_div(kSilentRepeatDuration.count(), tick_ms);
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
        // 复位即可，否则 --udp-ipv6 none 会每 10 拍刷一次屏。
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
                log_info_fmt("UDP receive health recovered on {} after {} silent tick(s): "
                             "heartbeat_received({})={}",
                    probe.label, ticks, probe.label, probe.heartbeats);
            }
            ticks = 0;
            last = probe.heartbeats;
            continue;
        }

        ++ticks;
        last = probe.heartbeats;
        if (ticks == kSilentWarnTicks || ticks % kSilentRepeatTicks == 0) {
            log_warn_fmt("UDP receive health: no heartbeat on {} for {} consecutive tick(s) while {} "
                         "session(s) of that family are waiting (heartbeat_received({}) frozen at {}, "
                         "served={}) - rx(v4)={} rx(v6)={} waiting(v4)={} waiting(v6)={}"
                         "{}; that family's receive path looks dead even though its socket is still "
                         "open. Check that the client's family is served (--udp-ipv4/--udp-ipv6) and "
                         "that UDP is not blocked by a firewall",
                probe.label, ticks, probe.waiting, probe.label, probe.heartbeats, served.to_string(),
                v4_stats.rx_packets, v6_stats.rx_packets, waiting_v4, waiting_v6,
                pending.unknown > 0
                    ? std::format(" waiting(family-undetermined)={}", pending.unknown)
                    : std::string { });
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
            // 队列深度峰值：在这里（reap strand，固定 200ms 周期）结算"上一个窗口的
            // 峰值"，而不是在快照里做——重置必须与读者无关。
            {
                const auto window_peak = self->frame_queue_.take_high_watermark_slots();
                self->queue_window_peak_slots_.store(window_peak, std::memory_order_relaxed);
                auto lifetime = self->queue_lifetime_peak_slots_.load(std::memory_order_relaxed);
                while (window_peak > lifetime
                    && !self->queue_lifetime_peak_slots_.compare_exchange_weak(
                        lifetime, window_peak, std::memory_order_relaxed,
                        std::memory_order_relaxed)) {
                }
            }
            schedule_reap(reap, weak_self, interval, timeout);
        }));
}

} // namespace aqua::runtime
