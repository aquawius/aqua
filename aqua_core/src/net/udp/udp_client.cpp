#include "aqua/net/udp/udp_client.h"

#include "aqua/config/diagnostics_config.h"
#include "aqua/logger/logger.h"
#include "aqua/net/address/address_utils.h"
#include "aqua/net/address/ip_family.h"
#include "aqua/net/udp/network_frame.h"

#include <algorithm>

namespace aqua::net {

UdpClient::State::State(asio::io_context& ioc)
    : strand(asio::make_strand(ioc))
    , transport(std::make_shared<UdpTransport>(ioc))
{
}

UdpClient::UdpClient(asio::io_context& ioc)
    : state_(std::make_shared<State>(ioc))
{
    log_debug("event=udp.client_created");
}

UdpClient::~UdpClient()
{
    stop();
}

std::expected<void, NetError> UdpClient::set_remote(const std::string& remote_ip,
    std::uint16_t port)
{
    const auto st = state_;
    if (st->receive_started.load(std::memory_order_acquire)
        || st->heartbeat_started.load(std::memory_order_acquire)) {
        log_warn("event=udp.remote_set_ignored reason=data_plane_started");
        return std::unexpected(NetError::AlreadyStarted);
    }
    return st->transport->set_remote(remote_ip, port);
}

void UdpClient::configure_assembly(std::uint32_t frame_count,
    std::uint32_t max_frame_bytes, std::uint64_t timeout_ns) noexcept
{
    // 组装器在收包 strand 上每包读它；进入运行期后再换会与收包路径竞争。
    // 与 set_arrival_observer 同一条纪律：启动前配置。
    if (state_->receive_started.load(std::memory_order_acquire)) {
        log_warn("event=udp.assembly_config_ignored reason=receive_started");
        return;
    }
    FrameAssemblerConfig config;
    config.frame_count = frame_count;
    config.max_frame_bytes = max_frame_bytes;
    config.timeout_ns = timeout_ns;
    state_->assembler.emplace(config);
}

std::expected<void, NetError> UdpClient::start_receive(std::size_t expected_payload_bytes,
    FrameHandler on_frame, bool exact_payload, std::uint32_t expected_ssrc,
    std::uint8_t expected_payload_type)
{
    if (expected_payload_bytes == 0 || !on_frame
        || (expected_payload_type != 0 && expected_payload_type != kRtpPayloadTypePcm
            && expected_payload_type != kRtpPayloadTypeOpus)) {
        log_error("event=udp.receive_start_rejected reason=invalid_payload_or_handler");
        return std::unexpected(NetError::InvalidArgument);
    }
    const auto st = state_;

    // 在打开 socket 前先校验远端 endpoint。若先打开，即便本次调用即将失败，
    // 也会固定 socket 地址族（IPv4/IPv6），可能导致之后合法的 set_remote()
    // 选择到不兼容的地址族。
    const auto remote = st->transport->remote_endpoint();
    if (remote.port() == 0) {
        log_error("event=udp.receive_start_rejected reason=remote_not_set");
        return std::unexpected(NetError::InvalidEndpoint);
    }

    if (!st->transport->is_open()) {
        // 正常调用序下这里不可达：remote 只能由 set_remote() 写入，而它一定会按远端
        // 地址族打开 socket。**绝不**退回 UdpTransport::open()——它硬编码 0.0.0.0，
        // 会把 v6 客户端锁死在 AF_INET（已知问题中的那个死分支）。
        // 调用序被破坏（例如先 stop 再 start_receive）时响亮失败，而不是静默开一个
        // 错误地址族的 socket。
        log_error("event=udp.receive_start_rejected reason=socket_not_open");
        return std::unexpected(NetError::NotOpen);
    }

    bool expected = false;
    if (!st->receive_started.compare_exchange_strong(expected, true,
            std::memory_order_acq_rel, std::memory_order_acquire)) {
        log_warn("event=udp.receive_start_ignored reason=already_started");
        return std::unexpected(NetError::AlreadyStarted);
    }
    // 协商 SSRC 在收包开始前钉住：错误首包不能抢先成为流身份。0 保留旧服务端回退。
    if (expected_ssrc != 0) {
        st->expected_rtp_ssrc.store(expected_ssrc, std::memory_order_relaxed);
        st->rtp_ssrc_valid.store(true, std::memory_order_relaxed);
    }
    auto handler = std::make_shared<FrameHandler>(std::move(on_frame));
    const std::weak_ptr<State> weak_st = st;
    const auto local_endpoint = st->transport->local_endpoint();
    log_debug_fmt("event=udp.receive_config local={} expected_payload_bytes={} remote={}",
        format_host_port(local_endpoint.address().to_string(), local_endpoint.port()),
        expected_payload_bytes,
        format_host_port(remote.address().to_string(), remote.port()));
    const auto started = st->transport->start_receive(
        [weak_st, expected_payload_bytes, exact_payload, expected_payload_type, handler,
            drop_logged = false, last_drop_log_ns = std::int64_t { 0 },
            ssrc_logged = false, last_ssrc_log_ns = std::int64_t { 0 }](
            const asio::ip::udp::endpoint& sender, std::span<const std::byte> data) mutable {
            const auto st = weak_st.lock();
            if (!st) {
                return;
            }
            auto lifetime = st->receive_gate.try_acquire();
            if (!lifetime) {
                return;
            }
            const auto frame = NetworkFrame::decode(data);
            if (!frame) {
                st->malformed_datagrams.fetch_add(1, std::memory_order_relaxed);
                log_trace_fmt("event=udp.malformed_dropped bytes={}", data.size());
                return;
            }
            if (frame->type() == PacketType::HeartbeatAck) {
                // HeartbeatAck 是 UDP endpoint discovery：只校验 session_id，不校验来源
                // 地址（IPv6 隐私扩展/多地址下，ACK 源可与控制面通告的地址不同）。
                // 通过即学习/刷新实际对端 endpoint，同时标记 association 建立。
                if (frame->session_id() == st->heartbeat_session_id.load(std::memory_order_acquire)
                    && frame->session_id() != 0) {
                    {
                        std::lock_guard lock(st->learned_mutex);
                        st->learned_peer_endpoint = sender;
                    }
                    {
                        // 与 account_ack_miss() 同一把锁：ACK 到达与清零/失败提交
                        // 不能交错，否则陈旧的无 ACK 判断会制造假 miss。
                        //
                        // 这里**只递增 generation**，不写 generation_seen：seen 是
                        // tick 侧的"上次已观测到哪一代"游标，由 account_ack_miss
                        // 独占推进。若 ACK 自己把 seen 推到当前代，下一拍 tick 看到
                        // generation == seen 就会把"本周期收到过 ACK"记成一次 miss
                        // （健康链路每周期虚增一次，判死阈值实际少算一拍）。
                        std::lock_guard lock(st->ack_mutex);
                        st->heartbeat_ack_generation.fetch_add(1, std::memory_order_acq_rel);
                        st->heartbeat_ack_misses = 0;
                    }
                    st->heartbeat_ack_count.fetch_add(1, std::memory_order_relaxed);
                    if (aqua::log_level_enabled(aqua::LogLevel::Debug)) {
                        log_debug_fmt("event=udp.heartbeat_ack session=0x{:08X} peer={}",
                            frame->session_id(),
                            format_host_port(sender.address().to_string(), sender.port()));
                    }
                    // 首个有效 ACK = association 建立：定时器自动转稳态节奏
                    // （HEARTBEAT_INTERVAL 发 heartbeat + ACK 跟踪）；两阶段
                    // miss 记账同模型，阈值按 phase 取。
                    if (!st->associated.exchange(true, std::memory_order_acq_rel)) {
                        log_info_fmt(
                            "event=udp.association_established session=0x{:08X} peer={} family={}",
                            frame->session_id(),
                            format_host_port(sender.address().to_string(), sender.port()),
                            aqua::net::ip_family_name(
                                sender.address().is_v6() ? aqua::net::IpFamily::V6
                                                         : aqua::net::IpFamily::V4));
                    }
                    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                                            .count();
                    st->last_heartbeat_ack_ms.store(now_ms, std::memory_order_release);
                } else {
                    st->wrong_session_acks.fetch_add(1, std::memory_order_relaxed);
                }
                return;
            }
            if (frame->type() != PacketType::Audio) {
                st->non_audio_datagrams.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            // Audio 帧携带 SSRC 流身份 + RTP 序号，但不携带 session_id。
            // 两道约束（缺一即丢）：
            //   1. payload 尺寸（格式级，最先检查）；
            //   2. 来源 learned endpoint，或 SSRC 命中已钉住流（server 上游重定向：
            //      IPv6 临时地址轮换/网卡/VPN 抖动时源地址会变，重锁后继续接受）。
            // 分片包的 payload 必然小于整帧，尺寸校验交给组装器（它按总长判）。
            // 时钟 marker 零负载、单分片（decode 已保证），不适用内容 PT/音频尺寸门，
            // 直接放行到下方 SSRC 校验后再分流。
            if (!frame->is_clock_marker() && expected_payload_type != 0
                && frame->payload_type() != expected_payload_type) {
                st->unexpected_sender_datagrams.fetch_add(1, std::memory_order_relaxed);
                log_trace_fmt("event=udp.audio_ignored reason=unexpected_payload_type pt={} expected_pt={}",
                    frame->payload_type(), expected_payload_type);
                return;
            }
            const bool payload_ok = frame->is_clock_marker()
                || frame->fragment_count() > 1
                || (exact_payload
                        ? frame->payload().size() == expected_payload_bytes
                        : !frame->payload().empty()
                            && frame->payload().size() <= expected_payload_bytes);
            if (!payload_ok) {
                st->audio_payload_mismatches.fetch_add(1, std::memory_order_relaxed);
                // 尺寸 mismatch 是配置错误（一旦错则每包都错）：首条即时，
                // 之后按秒汇总，否则 274Hz 刷屏把真正的第一现场淹没。
                const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                                        .count();
                if (!drop_logged || now_ns - last_drop_log_ns >= config::LOG_THROTTLE_INTERVAL_NS) {
                    log_debug_fmt(
                        "event=udp.audio_dropped reason=payload_mismatch throttle={} seq={} payload_bytes={} drops={}",
                        drop_logged ? "throttled" : "first",
                        frame->rtp_sequence(), frame->payload().size(),
                        st->audio_payload_mismatches.load(std::memory_order_relaxed));
                    drop_logged = true;
                    last_drop_log_ns = now_ns;
                }
                return;
            }
            // arrival 观测：上报能通过 SSRC 钉住、且**尺寸合法**的 Audio 包。
            //
            // 观测单位必须是**媒体单元（帧）**，不是 datagram：
            //   - 分片下 seq 逐 datagram 递增，估计器会把一帧数成 N 个包、每个都"缺 N-1"；
            //   - 时间戳连续性检查要求"seq 相邻 ⇒ Δts == frame_count"，分片之间
            //     Δts == 0，会被判成时间线跳变并触发一次 reanchor（8ch f32 等需要
            //     分片的格式每帧都跳）。
            // 因此观测点移到组装之后，喂 frame_index（媒体帧序号）。没有组装器的旧
            // 路径没有分片语义，seq 就是帧边界。
            const auto arrival_ns = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
            {
                std::lock_guard lock(st->learned_mutex);
                const bool endpoint_ok = st->learned_peer_endpoint && sender == *st->learned_peer_endpoint;
                if (!endpoint_ok) {
                    const auto pkt_ssrc = frame->ssrc();
                    const bool stream_match = st->rtp_ssrc_valid.load(std::memory_order_relaxed)
                        && pkt_ssrc != 0
                        && pkt_ssrc
                            == st->expected_rtp_ssrc.load(std::memory_order_relaxed);
                    if (!stream_match) {
                        st->unexpected_sender_datagrams.fetch_add(1, std::memory_order_relaxed);
                        if (aqua::log_level_enabled(aqua::LogLevel::Debug)) {
                            log_debug_fmt("event=udp.audio_ignored reason=unlearned_sender sender={}",
                                format_host_port(sender.address().to_string(), sender.port()));
                        }
                        return;
                    }
                    // 同一流换了上游地址：重锁 learned_peer_endpoint（建连时的
                    // endpoint 发现只做一次，这里是运行期续命）。
                    st->learned_peer_endpoint = sender;
                    if (aqua::log_level_enabled(aqua::LogLevel::Info)) {
                        log_info_fmt("event=udp.peer_relearned peer={} ssrc=0x{:08X}",
                            format_host_port(sender.address().to_string(), sender.port()),
                            pkt_ssrc);
                    }
                }
            }
            // SSRC 流身份：首包钉住，之后不等即丢（与 learned_peer_endpoint 同模型；
            // timestamp 本阶段只解析不判定，不影响 JB）。
            const auto pkt_ssrc = frame->ssrc();
            const bool ssrc_pinned = st->rtp_ssrc_valid.load(std::memory_order_relaxed);
            if (pkt_ssrc == 0) {
                st->malformed_datagrams.fetch_add(1, std::memory_order_relaxed);
                log_trace_fmt("event=udp.audio_ignored reason=zero_ssrc");
                return;
            }
            if (ssrc_pinned && pkt_ssrc != st->expected_rtp_ssrc.load(std::memory_order_relaxed)) {
                // 不是"畸形包"：它是另一条流/另一台服务端的音频。计入
                // unexpected-sender，并按秒节流——SSRC 不匹配若持续发生，
                // 原始写法会按包频率刷屏（2ms 槽下 500 行/s）。
                const auto mismatches = st->unexpected_sender_datagrams.fetch_add(
                                            1, std::memory_order_relaxed)
                    + 1;
                const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                                        .count();
                if (!ssrc_logged || now_ns - last_ssrc_log_ns >= config::LOG_THROTTLE_INTERVAL_NS) {
                    log_debug_fmt(
                        "event=udp.audio_ignored reason=unexpected_ssrc ssrc=0x{:08X} expected_ssrc=0x{:08X} mismatches={} throttle={}",
                        pkt_ssrc, st->expected_rtp_ssrc.load(std::memory_order_relaxed),
                        mismatches, ssrc_logged ? "throttled" : "first");
                    ssrc_logged = true;
                    last_ssrc_log_ns = now_ns;
                }
                return;
            }
            if (!st->rtp_ssrc_valid.load(std::memory_order_relaxed)) {
                st->expected_rtp_ssrc.store(pkt_ssrc, std::memory_order_relaxed);
                st->rtp_ssrc_valid.store(true, std::memory_order_relaxed);
            }
            // 时钟 marker：源媒体时钟注解，不是内容。已通过 endpoint/SSRC 校验，
            // 在此分流——不展开 ext_seq、不进组装器/估计器/PacketStore，也不触碰
            // 内容序号基准（marker 不占内容 seq 空间）。计数后交给 marker 观测 tap
            // 做时钟跟踪/跳变判别;无观测者时安全收下即丢。
            if (frame->is_clock_marker()) {
                st->markers_received.fetch_add(1, std::memory_order_relaxed);
                if (st->marker_observer) {
                    try {
                        st->marker_observer(frame->timestamp(), pkt_ssrc, arrival_ns);
                    } catch (const std::exception& e) {
                        log_error_fmt("event=udp.marker_observer_failed err=\"{}\"",
                            aqua::log_quote(format_exception_message(e)));
                    } catch (...) {
                        log_error("event=udp.marker_observer_failed reason=unknown_exception");
                    }
                }
                return;
            }
            // wire 16-bit → u64 extended sequence；下游（缺口统计/JB）语义不变。
            // 基准用"已见最大"而非"上次到达"：乱序/迟到包不得把基准写小，
            // 否则后到的正常包会被误判出 gap（100,99,101 会把 101 算成跳过 100）。
            const std::optional<std::uint64_t> last_ext = st->rtp_seq_valid.load(
                                                              std::memory_order_relaxed)
                ? std::optional<std::uint64_t> { st->last_rtp_ext_seq.load(std::memory_order_relaxed) }
                : std::nullopt;
            const auto ext_seq = extend_rtp_sequence(last_ext, frame->rtp_sequence());
            const bool is_new_max = !st->rtp_seq_valid.load(std::memory_order_relaxed)
                || ext_seq > st->last_rtp_ext_seq.load(std::memory_order_relaxed);
            if (is_new_max) {
                st->last_rtp_ext_seq.store(ext_seq, std::memory_order_relaxed);
                st->rtp_seq_valid.store(true, std::memory_order_relaxed);
            }
            // 分片：只有整帧凑齐才上交，且**帧身份用 timestamp 派生的 frame_index**
            // （seq 是逐 datagram 的，丢一帧会让它跳 N）。未配置组装器时退回旧行为。
            std::uint64_t frame_sequence = 0;
            std::uint64_t frame_media_frame = 0; // 无组装器 = 无 exact media（旧路径）
            std::uint32_t frame_timestamp = 0;
            std::span<const std::byte> frame_payload;
            std::uint64_t frame_arrival_ns = arrival_ns;
            bool have_frame = false;
            if (st->assembler.has_value()) {
                if (const auto assembled = st->assembler->push(*frame, arrival_ns)) {
                    // 重组后的总长同时受 expected 上限约束；PCM 还必须精确相等。
                    if (assembled->payload.size() > expected_payload_bytes
                        || (exact_payload && assembled->payload.size() != expected_payload_bytes)) {
                        st->audio_payload_mismatches.fetch_add(1, std::memory_order_relaxed);
                        log_debug_fmt("event=udp.audio_dropped reason=assembled_payload_mismatch expected={} actual={}",
                            expected_payload_bytes, assembled->payload.size());
                        return;
                    }
                    frame_sequence = assembled->frame_index;
                    frame_media_frame = assembled->media_frame;
                    frame_timestamp = assembled->timestamp;
                    frame_payload = assembled->payload;
                    frame_arrival_ns = assembled->arrival_ns;
                    have_frame = true;
                }
                (void)st->assembler->expire(arrival_ns);
            } else {
                frame_sequence = ext_seq;
                frame_timestamp = frame->timestamp();
                frame_payload = frame->payload();
                have_frame = true;
            }
            if (!have_frame) {
                return;
            }

            // 观测单位是帧（见上方注释）：seq 直接使用 u64 frame_sequence
            // （estimator 不再截 u16 重扩展）；分片不再被数成 N 个包。
            if (st->arrival_observer) {
                try {
                    st->arrival_observer(frame_sequence,
                        frame_timestamp, pkt_ssrc, static_cast<std::int64_t>(frame_arrival_ns));
                } catch (const std::exception& e) {
                    log_error_fmt("event=udp.arrival_observer_failed err=\"{}\"",
                        aqua::log_quote(format_exception_message(e)));
                } catch (...) {
                    log_error("event=udp.arrival_observer_failed reason=unknown_exception");
                }
            }

            // 音频**帧**序列缺口统计（诊断）：只在"刷新已见最大"时判定 gap，
            // 乱序/重复包不触碰基准（与上面的 ext 基准同模型），否则诊断
            // gap 与 JB 实际缺口口径对不上（虚增）。口径是帧，不是 datagram。
            const auto rx_seq = frame_sequence;
            if (!st->rx_audio_seq_valid.load(std::memory_order_relaxed)) {
                st->rx_audio_seq_valid.store(true, std::memory_order_relaxed);
                st->last_rx_audio_seq.store(rx_seq, std::memory_order_relaxed);
            } else {
                const auto rx_last = st->last_rx_audio_seq.load(std::memory_order_relaxed);
                if (rx_seq > rx_last) {
                    if (rx_seq > rx_last + 1) {
                        st->rx_audio_gap_events.fetch_add(1, std::memory_order_relaxed);
                        st->rx_audio_missing_frames.fetch_add(
                            rx_seq - rx_last - 1, std::memory_order_relaxed);
                    }
                    st->last_rx_audio_seq.store(rx_seq, std::memory_order_relaxed);
                }
            }
            // 注：接受即静默。observer 侧的 POT 行已含 seq（POT ⟹ 本帧进了观测；
            // 被尺寸/endpoint/SSRC 门丢掉的包各有 debug 行），再打一行 accepted
            // 只是把"包到了"说三遍。
            if (*handler) {
                (*handler)(frame_sequence, frame_media_frame, frame_timestamp, pkt_ssrc,
                    frame_payload);
                st->audio_frames_accepted.fetch_add(1, std::memory_order_relaxed);
            }
        });
    if (!started) {
        st->receive_started.store(false, std::memory_order_release);
    }
    return started;
}

void UdpClient::set_test_heartbeat_initialization_failure(bool fail) noexcept
{
    if (state_->heartbeat_started.load(std::memory_order_acquire)) {
        return;
    }
    state_->test_heartbeat_initialization_failure = fail;
}

bool UdpClient::start_heartbeat(std::uint32_t session_id, std::chrono::milliseconds handshake_interval,
    LivenessHandler on_liveness_failure)
{
    const auto st = state_;
    if (session_id == 0) {
        log_error("event=udp.heartbeat_start_rejected reason=session_id_zero");
        return false;
    }
    if (handshake_interval <= std::chrono::milliseconds(0)) {
        log_error("event=udp.heartbeat_start_rejected reason=interval_not_positive");
        return false;
    }
    if (st->heartbeat_stopped.load(std::memory_order_acquire)) {
        return false;
    }
    if (!st->transport->has_remote()) {
        log_error("event=udp.heartbeat_start_rejected reason=remote_not_set");
        return false;
    }
    bool expected_heartbeat_started = false;
    if (!st->heartbeat_started.compare_exchange_strong(expected_heartbeat_started, true,
            std::memory_order_acq_rel, std::memory_order_acquire)) {
        log_warn("event=udp.heartbeat_start_ignored reason=already_started");
        return false;
    }
    try {
        asio::post(st->strand, [st, session_id, handshake_interval, on_liveness_failure = std::move(on_liveness_failure)]() mutable {
            try {
                if (st->heartbeat_stopped.load(std::memory_order_acquire)
                    || st->heartbeat_timer != nullptr) {
                    return;
                }
                if (!st->transport->has_remote()) {
                    log_error("event=udp.heartbeat_start_rejected reason=remote_not_set");
                    return;
                }
                if (st->test_heartbeat_initialization_failure) {
                    throw std::runtime_error("injected heartbeat initialization failure");
                }
                st->heartbeat_session_id.store(session_id, std::memory_order_release);
                st->handshake_interval = handshake_interval;
                {
                    std::lock_guard lock(st->ack_mutex);
                    st->heartbeat_ack_generation_seen = st->heartbeat_ack_generation.load(std::memory_order_acquire);
                    st->heartbeat_ack_misses = 0;
                    st->liveness_failed = false;
                }
                st->on_liveness_failure = std::move(on_liveness_failure);
                st->last_heartbeat_ack_ms.store(0, std::memory_order_release);
                st->heartbeat_timer = std::make_unique<asio::steady_timer>(st->strand);
                const auto local_endpoint = st->transport->local_endpoint();
                const auto remote_endpoint = st->transport->remote_endpoint();
                log_debug_fmt("event=udp.heartbeat_config session=0x{:08X} local={} remote={} handshake_interval_ms={} handshake_miss_threshold={} steady_miss_threshold={}",
                    session_id,
                    format_host_port(local_endpoint.address().to_string(), local_endpoint.port()),
                    format_host_port(remote_endpoint.address().to_string(), remote_endpoint.port()),
                    handshake_interval.count(), config::HEARTBEAT_HANDSHAKE_ACK_MISS_THRESHOLD,
                    config::HEARTBEAT_ACK_MISS_THRESHOLD);
                const auto hb = NetworkFrame::heartbeat(
                    st->heartbeat_session_id.load(std::memory_order_acquire))
                                    .encode();
                st->transport->send(hb);
                st->last_tx_ms.store(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count(),
                    std::memory_order_release);
                st->heartbeat_handshake_send_attempts.fetch_add(1, std::memory_order_relaxed);
                log_debug_fmt("event=udp.heartbeat_sent initial=true session=0x{:08X}", session_id);
                log_trace_fmt("event=udp.heartbeat_sent session=0x{:08X}", session_id);
                schedule_beat(st);
            } catch (const std::exception& e) {
                log_error_fmt("event=udp.heartbeat_start_failed err=\"{}\"", aqua::log_quote(format_exception_message(e)));
                st->heartbeat_failed.store(true, std::memory_order_release);
                st->heartbeat_stopped.store(true, std::memory_order_release);
                st->heartbeat_timer.reset();
            } catch (...) {
                log_error("event=udp.heartbeat_start_failed reason=unknown_exception");
                st->heartbeat_failed.store(true, std::memory_order_release);
                st->heartbeat_stopped.store(true, std::memory_order_release);
                st->heartbeat_timer.reset();
            }
        });
        return true;
    } catch (const std::exception& e) {
        st->heartbeat_started.store(false, std::memory_order_release);
        log_error_fmt("event=udp.heartbeat_schedule_failed err=\"{}\"", aqua::log_quote(format_exception_message(e)));
        return false;
    } catch (...) {
        st->heartbeat_started.store(false, std::memory_order_release);
        log_error("event=udp.heartbeat_schedule_failed reason=unknown_exception");
        return false;
    }
}

void UdpClient::stop() noexcept
{
    const auto st = state_;
    // 先永久禁止新 handler，再排空已进入的 handler。若只 post 异步 close，
    // stop 返回后 in-flight observer 仍可能更新 estimator/tracker/store。
    st->receive_gate.stop_and_wait();
    log_debug("event=udp.stop_requested component=client");
    // 重组器的丢弃/淘汰/在途计数（relaxed 原子，任意线程可读）。低频一次，
    // 用来回答"帧有没有在重组阶段丢、缓冲够不够"。
    if (st->assembler.has_value()) {
        log_info_fmt("event=udp.fragment_stats timeout_dropped={} evicted={} in_flight={}",
            st->assembler->timeout_dropped(), st->assembler->evicted(),
            st->assembler->in_flight());
    }
    if (st->heartbeat_stopped.exchange(true, std::memory_order_acq_rel)) {
        st->transport->stop();
        return;
    }
    try {
        asio::post(st->strand, [st] {
            if (st->heartbeat_timer != nullptr) {
                asio::error_code ec;
                st->heartbeat_timer->cancel(ec);
                st->heartbeat_timer.reset();
            }
            log_debug("event=udp.heartbeat_scheduler_stopped");
        });
    } catch (...) {
        // 若已无法再 post，State 会保活定时器直到所有待处理 handler/引用消失；
        // transport 的 stop 仍照常执行。
    }
    st->transport->stop();
}

bool UdpClient::post_on_receive_strand(std::function<void()> task)
{
    // 收包 handler 运行在 transport strand（不是本类 State 的 heartbeat strand）；
    // drain 确认必须投到同一串行执行域才能排在在途 push handler 之后。
    return state_->transport->post_on_strand(std::move(task));
}

bool UdpClient::post_on_receive_strand_after_stop(std::function<void()> task)
{
    return state_->transport->post_on_strand_after_stop(std::move(task));
}

void UdpClient::account_ack_miss(const std::shared_ptr<State>& state, std::uint32_t threshold)
{
    std::uint32_t misses = 0;
    bool notify_failure = false;
    {
        // ACK handler 与 heartbeat tick 分属两个 strand。generation 检查、miss
        // 提交、liveness 锁存必须是一个事务，不能靠二次检查后回滚。
        std::lock_guard lock(state->ack_mutex);
        const auto generation = state->heartbeat_ack_generation.load(std::memory_order_acquire);
        if (generation == state->heartbeat_ack_generation_seen) {
            misses = ++state->heartbeat_ack_misses;
            state->heartbeat_ack_miss_events.fetch_add(1, std::memory_order_relaxed);
            log_trace_fmt("event=udp.heartbeat_miss consecutive={} threshold={}", misses, threshold);
            if (!state->liveness_failed && misses >= threshold) {
                state->liveness_failed = true;
                state->heartbeat_failed.store(true, std::memory_order_release);
                notify_failure = true;
            }
        } else {
            state->heartbeat_ack_generation_seen = generation;
            state->heartbeat_ack_misses = 0;
            log_trace("event=udp.heartbeat_ack_observed misses_reset=true");
        }
    }
    // 上层回调可能重入/阻塞，且只能触发一次；释放 ACK 锁后调用。
    if (notify_failure && state->on_liveness_failure) {
        try {
            state->on_liveness_failure(misses);
        } catch (const std::exception& e) {
            log_error_fmt("event=udp.liveness_handler_failed err=\"{}\"", aqua::log_quote(format_exception_message(e)));
        } catch (...) {
            log_error("event=udp.liveness_handler_failed reason=unknown_exception");
        }
    }
}

void UdpClient::schedule_beat(const std::shared_ptr<State>& state)
{
    if (state->heartbeat_timer == nullptr
        || state->heartbeat_stopped.load(std::memory_order_acquire)) {
        return;
    }
    // 单一定时器、节奏按 phase 定：未 association 用握手间隔发 heartbeat
    // （等 ACK 建连），已 association 用 HEARTBEAT_INTERVAL 发 heartbeat
    // 并做 ACK 跟踪。切换单向（association 建立后不再回握手期）。
    const bool associated_now = state->associated.load(std::memory_order_acquire);
    state->heartbeat_timer->expires_after(
        associated_now ? config::HEARTBEAT_INTERVAL : state->handshake_interval);
    const std::weak_ptr<State> weak_state = state;
    state->heartbeat_timer->async_wait(asio::bind_executor(state->strand,
        [weak_state](const asio::error_code& ec) {
            const auto state = weak_state.lock();
            if (!state || ec || state->heartbeat_stopped.load(std::memory_order_acquire)) {
                return;
            }

            // association 已建立：heartbeat 续命 + 路径探活。server 对每个合法
            // heartbeat 都回 ACK，本分支与握手期同模型记账：连续
            // HEARTBEAT_ACK_MISS_THRESHOLD 个周期无 ACK 即路径死亡。
            // 下面这个守卫写的是 activity-aware 语义（距上次 client→server 发包不足
            // 一周期则跳过本拍；跳过的拍不发包也不计 miss，避免自证死亡）。**当前它
            // 恒成立、不会真的跳过任何一拍**：client→server 只有 heartbeat 一种包，
            // last_tx_ms 只被 heartbeat 自己更新，且 steady_timer 不会早于 interval
            // 触发。保留它是为了给"将来出现第二种上行包"留下明确语义——那时才需要
            // "有其它上行活动就少发一拍"（下游音频永远不算：下行包维持不了上行 NAT 映射）。
            if (state->associated.load(std::memory_order_acquire)) {
                const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                                        .count();
                if (now_ms - state->last_tx_ms.load(std::memory_order_acquire)
                    >= config::HEARTBEAT_INTERVAL.count()) {
                    account_ack_miss(state, config::HEARTBEAT_ACK_MISS_THRESHOLD);
                    try {
                        const auto hb = NetworkFrame::heartbeat(
                            state->heartbeat_session_id.load(std::memory_order_acquire))
                                            .encode();
                        state->transport->send(hb);
                        state->last_tx_ms.store(now_ms, std::memory_order_release);
                        log_trace_fmt("event=udp.heartbeat_sent session=0x{:08X}",
                            state->heartbeat_session_id.load(std::memory_order_relaxed));
                    } catch (const std::exception& e) {
                        // 发送失败不停止定时器：下周期重试（server 侧 5s 超时
                        // 才清理 session，本侧连续 miss 照常累积）。
                        log_debug_fmt("event=udp.heartbeat_send_failed err=\"{}\"",
                            aqua::log_quote(format_exception_message(e)));
                    } catch (...) {
                        log_debug("event=udp.heartbeat_send_failed reason=unknown_exception");
                    }
                }
                schedule_beat(state);
                return;
            }

            account_ack_miss(state, config::HEARTBEAT_HANDSHAKE_ACK_MISS_THRESHOLD);

            try {
                const auto hb = NetworkFrame::heartbeat(
                    state->heartbeat_session_id.load(std::memory_order_acquire))
                                    .encode();
                state->transport->send(hb);
                state->last_tx_ms.store(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count(),
                    std::memory_order_release);
                // 握手期每次发送都计数（heartbeat 期不经此处，不计数）。
                state->heartbeat_handshake_send_attempts.fetch_add(1, std::memory_order_relaxed);
                log_trace_fmt("event=udp.heartbeat_sent session=0x{:08X}",
                    state->heartbeat_session_id.load(std::memory_order_relaxed));
                schedule_beat(state);
            } catch (const std::exception& e) {
                log_error_fmt("event=udp.heartbeat_schedule_failed err=\"{}\"", aqua::log_quote(format_exception_message(e)));
                state->heartbeat_failed.store(true, std::memory_order_release);
                state->heartbeat_stopped.store(true, std::memory_order_release);
                state->heartbeat_timer.reset();
            } catch (...) {
                log_error("event=udp.heartbeat_schedule_failed reason=unknown_exception");
                state->heartbeat_failed.store(true, std::memory_order_release);
                state->heartbeat_stopped.store(true, std::memory_order_release);
                state->heartbeat_timer.reset();
            }
        }));
}

bool UdpClient::has_remote() const noexcept
{
    return state_->transport->has_remote();
}

void UdpClient::set_arrival_observer(ArrivalObserver observer)
{
    const auto st = state_;
    if (st->receive_started.load(std::memory_order_acquire)
        || st->heartbeat_started.load(std::memory_order_acquire)) {
        log_warn("event=udp.arrival_observer_set_ignored reason=data_plane_started");
        return;
    }
    st->arrival_observer = std::move(observer);
}

void UdpClient::set_marker_observer(MarkerObserver observer)
{
    const auto st = state_;
    if (st->receive_started.load(std::memory_order_acquire)
        || st->heartbeat_started.load(std::memory_order_acquire)) {
        log_warn("event=udp.marker_observer_set_ignored reason=data_plane_started");
        return;
    }
    st->marker_observer = std::move(observer);
}
asio::ip::udp::endpoint UdpClient::remote_endpoint() const noexcept
{
    return state_->transport->remote_endpoint();
}

bool UdpClient::is_open() const noexcept
{
    return state_->transport->is_open();
}

asio::ip::udp::endpoint UdpClient::local_endpoint() const noexcept
{
    return state_->transport->local_endpoint();
}

UdpTransportStats UdpClient::stats() const noexcept
{
    return state_->transport->stats();
}

std::uint64_t UdpClient::heartbeat_ack_count() const noexcept
{
    return state_->heartbeat_ack_count.load(std::memory_order_relaxed);
}

std::uint32_t UdpClient::consecutive_heartbeat_ack_misses() const noexcept
{
    std::lock_guard lock(state_->ack_mutex);
    return state_->heartbeat_ack_misses;
}

std::int64_t UdpClient::heartbeat_ack_age_ms() const noexcept
{
    const auto last = state_->last_heartbeat_ack_ms.load(std::memory_order_acquire);
    if (last == 0) {
        return -1;
    }
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch())
                         .count();
    return std::max<std::int64_t>(0, now - last);
}

bool UdpClient::heartbeat_failed() const noexcept
{
    return state_->heartbeat_failed.load(std::memory_order_acquire);
}

std::uint64_t UdpClient::audio_frames_accepted() const noexcept { return state_->audio_frames_accepted.load(std::memory_order_relaxed); }
std::uint64_t UdpClient::malformed_datagrams() const noexcept { return state_->malformed_datagrams.load(std::memory_order_relaxed); }
std::uint64_t UdpClient::unexpected_sender_datagrams() const noexcept { return state_->unexpected_sender_datagrams.load(std::memory_order_relaxed); }
std::optional<asio::ip::udp::endpoint> UdpClient::learned_peer_endpoint() const noexcept
{
    const auto st = state_;
    std::lock_guard lock(st->learned_mutex);
    return st->learned_peer_endpoint;
}
std::uint64_t UdpClient::wrong_session_acks() const noexcept { return state_->wrong_session_acks.load(std::memory_order_relaxed); }
std::uint64_t UdpClient::audio_payload_mismatches() const noexcept { return state_->audio_payload_mismatches.load(std::memory_order_relaxed); }
std::uint64_t UdpClient::non_audio_datagrams() const noexcept { return state_->non_audio_datagrams.load(std::memory_order_relaxed); }
std::uint64_t UdpClient::markers_received() const noexcept { return state_->markers_received.load(std::memory_order_relaxed); }
std::uint64_t UdpClient::rx_audio_sequence_gap_events() const noexcept { return state_->rx_audio_gap_events.load(std::memory_order_relaxed); }
std::uint64_t UdpClient::rx_audio_sequence_missing_frames() const noexcept { return state_->rx_audio_missing_frames.load(std::memory_order_relaxed); }
std::uint64_t UdpClient::heartbeat_handshake_send_attempts() const noexcept { return state_->heartbeat_handshake_send_attempts.load(std::memory_order_relaxed); }
std::uint64_t UdpClient::heartbeat_ack_miss_events() const noexcept { return state_->heartbeat_ack_miss_events.load(std::memory_order_relaxed); }

} // namespace aqua::net
