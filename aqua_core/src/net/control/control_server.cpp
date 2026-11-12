#include "aqua/net/control/control_server.h"

#include "aqua/logger/logger.h"
#include <deque>
#include <algorithm>

#include <utility>

namespace aqua::net {

namespace {

    [[nodiscard]] bool family_matches_slot(std::size_t slot, const asio::ip::address& address) noexcept
    {
        return (slot == 0) ? address.is_v4() : address.is_v6();
    }

} // namespace

// 一条控制连接：读帧 → 交给 server 处理 → 写回复 → 再挂读。
// 只在 run() 的线程里被访问；shared_ptr 保证回调期间存活。
class ControlServer::Connection final : public std::enable_shared_from_this<Connection> {
public:
    Connection(asio::ip::tcp::socket socket, net::IpFamily family, ControlServer& owner)
        : socket_(std::move(socket))
        , family_(family)
        , owner_(owner)
    {
    }

    void start() { read_header(); }

    [[nodiscard]] net::IpFamily family() const noexcept { return family_; }

    // 最近一次 Connect 建立的会话（Disconnect 后清空；仅诊断用）。
    std::uint32_t session_id = 0;
    // 协商得到的流（0 = 未走协商）。
    std::uint32_t stream_id = 0;

    // ---- TCP 媒体推送模式（S8）----
    // MediaSubscribe 之后这条连接不再挂读，只按帧推送。状态全部由 io_context
    // 线程访问（broadcast_media 通过 post 进入）。
    static constexpr std::size_t kMaxQueuedMediaFrames = 8;

    void enter_media_mode(std::uint32_t bound_session)
    {
        media_mode_ = true;
        media_session_id_ = bound_session;
        log_debug_fmt("control server: media channel bound to session 0x{:08X}", bound_session);
    }

    [[nodiscard]] std::uint32_t media_session_id() const noexcept { return media_session_id_; }

    void push_media(const std::shared_ptr<const std::vector<std::byte>>& frame)
    {
        // 队列里**只放尚未开始写的帧**：在途帧在发起 write 之前就 pop 出去了
        // （见 write_next_media）。这样"丢最旧"丢的一定是真实待发帧，不会误碰
        // 正在写的那个——否则 write 完成的回调会再 pop 一次，把一帧从未发送的
        // 数据静默跳过，且 dropped 计数与实际丢弃不符。
        if (media_queue_.size() >= kMaxQueuedMediaFrames) {
            // 音频不能等：队列满时丢最旧的，接收端看到 seq 缺口走 concealment。
            media_queue_.pop_front();
            owner_.media_frames_dropped_.fetch_add(1, std::memory_order_relaxed);
        }
        media_queue_.push_back(frame);
        write_next_media();
    }

    void send(std::vector<std::byte> wire)
    {
        if (wire.empty()) {
            read_header();
            return;
        }
        auto self = shared_from_this();
        auto buffer = std::make_shared<std::vector<std::byte>>(std::move(wire));
        write_in_flight_ = true;
        asio::async_write(socket_, asio::buffer(buffer->data(), buffer->size()),
            [self, buffer](std::error_code ec, std::size_t) {
                self->write_in_flight_ = false;
                if (ec) {
                    self->close();
                    return;
                }
                // 回复写完才重新挂读：同一连接上永远只有一个在途写。
                // 媒体通道例外：MediaReady 写完后转为推送，不再读请求。
                if (self->media_mode_) {
                    self->write_next_media();
                } else {
                    self->read_header();
                }
            });
    }

    void close() noexcept
    {
        // 摘掉媒体订阅的强引用（可能正是最后一个持有者）；之后不再被 broadcast 触达。
        owner_.detach_media(this);
        std::error_code ignored;
        socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
        socket_.close(ignored);
    }

private:
    void write_next_media()
    {
        if (write_in_flight_ || media_queue_.empty()) {
            return;
        }
        auto self = shared_from_this();
        // 先取走再写：队列从此只含"尚未开始写"的帧。帧的生命周期由本回调的
        // shared_ptr 捕获保证，缓冲在 write 完成前不会失效。
        auto frame = media_queue_.front();
        media_queue_.pop_front();
        write_in_flight_ = true;
        asio::async_write(socket_, asio::buffer(frame->data(), frame->size()),
            [self, frame](std::error_code ec, std::size_t) {
                self->write_in_flight_ = false;
                if (ec) {
                    self->close();
                    return;
                }
                self->owner_.media_frames_pushed_.fetch_add(1, std::memory_order_relaxed);
                self->write_next_media();
            });
    }

    void read_header()
    {
        auto self = shared_from_this();
        asio::async_read(socket_, asio::buffer(header_.data(), header_.size()),
            [self](std::error_code ec, std::size_t) {
                if (ec) {
                    self->close();
                    return;
                }
                const auto header = parse_header(std::span<const std::byte, kFrameHeaderBytes>(
                    self->header_.data(), kFrameHeaderBytes));
                if (!header) {
                    // 帧头非法：我们连"对端在说什么"都不知道，只能断——回 Error 反而
                    // 会把一条已经错位的流继续读下去。
                    self->close();
                    return;
                }
                if (header->body_len == 0) {
                    self->owner_.handle_frame(self, header->type, { });
                    return;
                }
                self->read_body(header->type, header->body_len);
            });
    }

    void read_body(MessageType type, std::uint32_t length)
    {
        auto self = shared_from_this();
        asio::async_read(socket_, asio::buffer(body_.data(), length),
            [self, type](std::error_code ec, std::size_t transferred) {
                if (ec) {
                    self->close();
                    return;
                }
                self->owner_.handle_frame(self, type,
                    std::span<const std::byte>(self->body_.data(), transferred));
            });
    }

    bool media_mode_ = false;
    std::uint32_t media_session_id_ = 0;
    std::deque<std::shared_ptr<const std::vector<std::byte>>> media_queue_;
    // 同一连接上永远只有一个在途 async_write：MediaReady 与媒体帧若并发写，
    // 客户端会读到交错的字节流（实测：媒体连接首帧就 malformed）。
    bool write_in_flight_ = false;

    asio::ip::tcp::socket socket_;
    net::IpFamily family_;
    ControlServer& owner_;
    std::array<std::byte, kFrameHeaderBytes> header_ { };
    std::array<std::byte, kMaxBodyBytes> body_ { };
};

ControlServer::ControlServer(session::SessionManager& sessions, ControlServerConfig config)
    : sessions_(sessions)
    , config_(std::move(config))
{
}

ControlServer::~ControlServer()
{
    shutdown();
    close_all();
}

bool ControlServer::serves(net::IpFamily family) const noexcept
{
    if (family == net::IpFamily::V4) {
        return serving_[0];
    }
    if (family == net::IpFamily::V6) {
        return serving_[1];
    }
    return false;
}

std::expected<void, ControlError> ControlServer::start()
{
    if (started_.exchange(true, std::memory_order_acq_rel)) {
        return std::unexpected(ControlError::AlreadyStarted);
    }
    const auto fail = [this](ControlError error) {
        close_all();
        started_.store(false, std::memory_order_release);
        return std::unexpected(error);
    };

    if (config_.udp_port == 0) {
        log_error("control server: udp_port must be non-zero (it is what the handshake advertises)");
        return fail(ControlError::InvalidConfig);
    }
    if (!config_.profile.is_valid()) {
        log_error("control server: stream profile invalid (format / codec / frame_count)");
        return fail(ControlError::InvalidConfig);
    }
    if (config_.ipv4.empty() && config_.ipv6.empty()) {
        log_error("control server: no address family enabled (both --ipv4 and --ipv6 are none)");
        return fail(ControlError::InvalidConfig);
    }

    std::uint16_t port = config_.tcp_port;
    for (std::size_t slot = 0; slot < 2; ++slot) {
        const std::string& ip = (slot == 0) ? config_.ipv4 : config_.ipv6;
        if (ip.empty()) {
            continue;
        }
        std::error_code ec;
        const auto address = asio::ip::make_address(ip, ec);
        if (ec || !family_matches_slot(slot, address)) {
            log_error_fmt("control server: listen address '{}' is not a valid IPv{} literal", ip,
                slot == 0 ? 4 : 6);
            return fail(ControlError::InvalidConfig);
        }
        const asio::ip::tcp::endpoint endpoint(address, port);
        asio::ip::tcp::acceptor acceptor(ioc_);
        acceptor.open(endpoint.protocol(), ec);
        if (!ec && slot == 1) {
            // INV-A 的对应物：v6 监听器只服务 v6，::ffff: 映射地址永不进入系统。
            acceptor.set_option(asio::ip::v6_only(true), ec);
        }
        if (!ec) {
            acceptor.set_option(asio::ip::tcp::acceptor::reuse_address(true), ec);
        }
        if (!ec) {
            acceptor.bind(endpoint, ec);
        }
        if (!ec) {
            acceptor.listen(asio::socket_base::max_listen_connections, ec);
        }
        if (ec) {
            log_error_fmt("control server: failed to listen on {}:{}: {}", ip, port, ec.message());
            return fail(ControlError::BindFailed);
        }
        if (port == 0) {
            port = acceptor.local_endpoint(ec).port();
            if (ec || port == 0) {
                log_error_fmt("control server: failed to read the assigned port: {}", ec.message());
                return fail(ControlError::BindFailed);
            }
        }
        log_info_fmt("control server: listening on {}:{}", ip, port);
        acceptors_[slot].emplace(std::move(acceptor));
        serving_[slot] = true;
        accept_on(slot);
    }

    bound_port_.store(port, std::memory_order_release);
    stopping_.store(false, std::memory_order_release);
    return { };
}

void ControlServer::accept_on(std::size_t slot)
{
    if (stopping_.load(std::memory_order_acquire) || !acceptors_[slot]) {
        return;
    }
    acceptors_[slot]->async_accept(
        [this, slot](std::error_code ec, asio::ip::tcp::socket socket) {
            if (stopping_.load(std::memory_order_acquire)) {
                return;
            }
            if (ec) {
                if (ec != asio::error::operation_aborted) {
                    log_warn_fmt("control server: accept failed: {}", ec.message());
                    accept_on(slot); // 单次失败不终止 listener
                }
                return;
            }
            // 族由监听器决定：不接受任何地址解析。
            const auto family = (slot == 0) ? net::IpFamily::V4 : net::IpFamily::V6;
            std::make_shared<Connection>(std::move(socket), family, *this)->start();
            accept_on(slot);
        });
}

namespace {

    constexpr bool is_no_preference(const WireStreamKey& key) noexcept
    {
        return key.codec == 0 && key.encoding == 0 && key.sample_rate == 0
            && key.channels == 0 && key.packet_us == 0 && key.opus_bitrate_kbps == 0;
    }

    StreamKey stream_key_from(const WireStreamKey& wire) noexcept
    {
        StreamKey key;
        key.codec = static_cast<audio::MediaCodecKind>(wire.codec - 1);
        key.encoding = static_cast<audio::AudioEncoding>(wire.encoding);
        key.sample_rate = wire.sample_rate;
        key.channels = wire.channels;
        key.packet_us = wire.packet_us;
        key.opus_bitrate_kbps = wire.opus_bitrate_kbps;
        return key;
    }

    // 会话 profile → 流身份。打包时长由 F 反算（微秒，四舍五入）。
    StreamKey stream_key_from_profile(const session::StreamProfile& profile) noexcept
    {
        StreamKey key;
        key.codec = profile.codec;
        key.encoding = profile.format.encoding;
        key.sample_rate = profile.format.sample_rate;
        key.channels = profile.format.channels;
        key.packet_us = profile.format.sample_rate > 0
            ? static_cast<std::uint32_t>(
                (static_cast<std::uint64_t>(profile.frame_count) * 1'000'000u
                    + profile.format.sample_rate / 2)
                / profile.format.sample_rate)
            : 0;
        return key;
    }

    std::string describe_session_key(const StreamKey& key)
    {
        return std::format("{} {} Hz {}ch {} ms", key.codec == audio::MediaCodecKind::Opus
                ? "opus"
                : "pcm",
            key.sample_rate, key.channels, static_cast<double>(key.packet_us) / 1000.0);
    }

    // 请求里的 0 = "不指定"。客户端在握手前并不知道服务端的采样率/声道/帧数，
    // 它只能表达"我想要 Opus"这类意图；具体几何由服务端用会话配置补齐。
    StreamKey resolve_against_session(const WireStreamKey& wire, const StreamKey& session)
    {
        StreamKey key = session;
        if (wire.codec != 0) {
            key.codec = static_cast<audio::MediaCodecKind>(wire.codec - 1);
        }
        if (wire.encoding != 0) {
            key.encoding = static_cast<audio::AudioEncoding>(wire.encoding);
        }
        if (wire.sample_rate != 0) {
            key.sample_rate = wire.sample_rate;
        }
        if (wire.channels != 0) {
            key.channels = wire.channels;
        }
        if (wire.packet_us != 0) {
            key.packet_us = wire.packet_us;
        }
        if (wire.opus_bitrate_kbps != 0) {
            key.opus_bitrate_kbps = wire.opus_bitrate_kbps;
        }
        // Opus 必须有一个具体码率：0（客户端不表态）由服务端补默认值，
        // 而不是当成非法值拒绝——客户端根本无从知道该报多少。
        if (key.codec == audio::MediaCodecKind::Opus && key.opus_bitrate_kbps == 0) {
            key.opus_bitrate_kbps = 64;
        }
        return key;
    }

    // 裁决：请求可以是"会话自己那条"，也可以是**只换 codec、帧几何不变**的第二条。
    //
    // 为什么限制在"帧几何不变"：packetizer 产出的帧只有一种大小。同一帧可以喂给 Opus
    // 编码器，也可以原样发出去，但要让一条流用 2 ms、另一条用 5 ms，就得为每条流重新
    // 分帧——那是 packetizer 层的工作，不在这一步。所以帧时长与采样率/声道必须与会话
    // 一致；codec 可以不同（PCM 低延迟 + Opus 省带宽并存正是这么用的）。
    NegotiationOutcome negotiate_session_stream(StreamTable& table,
        const session::StreamProfile& profile, const ConnectRequest& request)
    {
        const StreamKey session_key = stream_key_from_profile(profile);
        const bool per_stream_duration = table.capabilities().per_stream_packet_duration;
        const auto session_can_serve = [&session_key, &profile, per_stream_duration](
                                           const StreamKey& key) {
            // 帧时长不同：只有在服务端能按流切帧时才允许（块环数据源）。
            if (key.packet_us != session_key.packet_us && !per_stream_duration) {
                return false;
            }
            if (key.sample_rate != session_key.sample_rate
                || key.channels != session_key.channels) {
                return false;
            }
            if (key.codec == session_key.codec) {
                return key.encoding == session_key.encoding;
            }
            // 换 codec 有两种方向，都要支持，否则规则是单行道：
            //   PCM 流 ← Opus 会话：直通，但位深必须与会话一致（不做位深转换）；
            //   Opus 流 ← PCM 会话：编码器接受 s16/f32，且帧长必须是合法 Opus 帧长。
            if (key.codec == audio::MediaCodecKind::Pcm) {
                return key.encoding == session_key.encoding;
            }
            if (key.codec != audio::MediaCodecKind::Opus) {
                return false;
            }
            if (session_key.encoding != audio::AudioEncoding::PCM_S16LE
                && session_key.encoding != audio::AudioEncoding::PCM_F32LE) {
                return false;
            }
            return session::StreamProfile::is_valid_opus_frame_count(profile.frame_count);
        };

        const auto accept = [&](const StreamKey& key, std::size_t chosen) {
            NegotiationOutcome out;
            out.chosen = chosen;
            const auto join = table.join(key);
            out.reject = join.reject;
            out.entry = join.entry;
            out.reused = join.reused;
            if (!out.ok()) {
                out.detail = std::format(
                    "cannot add this stream: {}", stream_reject_name(out.reject));
            }
            return out;
        };

        // desired 先试，再按 acceptable 退让；0 字段用会话配置补齐后再判定。
        const auto try_wire = [&](const WireStreamKey& wire, std::size_t chosen)
            -> std::optional<NegotiationOutcome> {
            const StreamKey key = resolve_against_session(wire, session_key);
            if (session_can_serve(key)) {
                return accept(key, chosen);
            }
            return std::nullopt;
        };
        if (const auto outcome = try_wire(request.desired, 0)) {
            return *outcome;
        }
        for (std::size_t i = 0; i < request.acceptable.size(); ++i) {
            if (const auto outcome = try_wire(request.acceptable[i], i + 1)) {
                return *outcome;
            }
        }

        NegotiationOutcome out;
        // 报"desired 为什么不行"：按最具体的成因给原因，而不是一律 codec。
        const StreamKey wanted = resolve_against_session(request.desired, session_key);
        // 最具体的一种：要 Opus，但会话的帧长不是合法 Opus 帧长（例如 2 ms = 96 帧）。
        // 这不是"帧几何不能改"的策略问题，而是 Opus 本身表达不了这个时长。
        if (wanted.codec == audio::MediaCodecKind::Opus
            && !session::StreamProfile::is_valid_opus_frame_count(profile.frame_count)) {
            out.reject = StreamReject::PacketDurationUnsupported;
            out.detail = std::format(
                "opus cannot represent {:.2f} ms at {} Hz (valid: 2.5/5/10/20/40/60 ms); "
                "run the server at one of those durations",
                static_cast<double>(session_key.packet_us) / 1000.0,
                session_key.sample_rate);
            out.server_can = { describe_session_key(session_key),
                "or opus at 2.5/5/10/20/40/60 ms" };
            return out;
        }
        if (wanted.codec != session_key.codec && wanted.codec != audio::MediaCodecKind::Opus) {
            out.reject = StreamReject::CodecUnsupported;
        } else if (wanted.packet_us != session_key.packet_us) {
            out.reject = StreamReject::PacketDurationUnsupported;
        } else if (wanted.sample_rate != session_key.sample_rate) {
            out.reject = StreamReject::RateUnsupported;
        } else if (wanted.channels != session_key.channels) {
            out.reject = StreamReject::ChannelsUnsupported;
        } else {
            out.reject = StreamReject::CodecUnsupported;
        }
        out.detail = std::format("this server runs {} at {} ms; a second stream may change "
                                 "codec but not the frame geometry",
            profile.codec == audio::MediaCodecKind::Opus ? "opus" : "pcm",
            static_cast<double>(session_key.packet_us) / 1000.0);
        out.server_can = { describe_session_key(session_key),
            "or the same frame geometry with opus instead" };
        return out;
    }

} // namespace

void ControlServer::handle_frame(const std::shared_ptr<Connection>& connection, MessageType type,
    std::span<const std::byte> body)
{
    switch (type) {
    case MessageType::Connect: {
        ConnectRequest request;
        ConnectAck ack;
        if (!decode_message(body, request)) {
            ack.status = StatusCode::InvalidArgument;
            ack.detail = "malformed connect";
        } else if (request.client_name.empty()) {
            ack.status = StatusCode::InvalidArgument;
            ack.detail = "client_name required";
        } else {
            const auto session_id = sessions_.create_session(connection->family(), request.client_name);
            if (!session_id) {
                ack.status = StatusCode::Internal;
                ack.detail = "session id space exhausted";
            } else {
                ack.status = StatusCode::Ok;
                ack.session_id = *session_id;
                ack.udp_port = config_.udp_port;
                ack.format = config_.profile.format;
                ack.frame_count = config_.profile.frame_count;
                ack.codec = static_cast<std::uint8_t>(std::to_underlying(config_.profile.codec));
                ack.timeline_filler = config_.profile.timeline_filler;
                connection->session_id = *session_id;
                // 协商（可选）：单流阶段只有"与会话配置完全相同"的请求可被接受。
                // 请求不匹配时给出结构化原因，而不是连上之后播一段错的音频。
                if (config_.streams != nullptr) {
                    const auto outcome = negotiate_session_stream(*config_.streams,
                        config_.profile, request);
                    if (!outcome.ok()) {
                        ack.status = StatusCode::InvalidArgument;
                        ack.reject_reason = static_cast<std::uint8_t>(outcome.reject);
                        ack.detail = outcome.detail;
                        ack.server_can = outcome.server_can;
                        sessions_.remove_session(*session_id);
                        connection->session_id = 0;
                        connection->send(encode_message(ack));
                        return;
                    }
                    ack.stream_id = outcome.entry.stream_id;
                    ack.ssrc = outcome.entry.ssrc;
                    // **这条流的** codec，不是会话的：Opus 流的载荷是变长的，客户端要据此
                    // 选解码器并放宽 payload 校验。报错会让它按 PCM 期待定长帧，把每个
                    // Opus 包都当成尺寸不符丢掉（症状：rx 正常、af=0、一直播静音）。
                    ack.codec = static_cast<std::uint8_t>(
                        std::to_underlying(outcome.entry.key.codec));
                    // 帧数也必须报**这条流**的：2 ms 流是 96 帧，不是会话的 240。
                    // 报错会让客户端的播放在错误的帧长上跑（欠载/丢帧全错位）。
                    ack.frame_count = outcome.entry.frame_count;
                    ack.packet_us = outcome.entry.key.packet_us;
                    ack.opus_bitrate_kbps = outcome.entry.key.opus_bitrate_kbps;
                    connection->stream_id = outcome.entry.stream_id;
                    // 数据面按它筛选：不绑定的话，这条流的声音会发给所有客户端。
                    (void)sessions_.set_session_stream(*session_id, outcome.entry.stream_id);
                }
                log_debug_fmt("control server: session 0x{:08X} created (family={} name='{}' caps=0x{:08X})",
                    *session_id, connection->family() == net::IpFamily::V6 ? "v6" : "v4",
                    request.client_name, request.capabilities);
            }
        }
        connection->send(encode_message(ack));
        return;
    }
    case MessageType::Disconnect: {
        DisconnectRequest request;
        DisconnectAck ack;
        if (!decode_message(body, request)) {
            ack.status = StatusCode::InvalidArgument;
        } else {
            // 幂等：session 不存在也返回 Ok（与旧 RPC 语义一致），只留一条 warning。
            if (!sessions_.remove_session(request.session_id)) {
                log_warn_fmt("control server: disconnect for unknown session 0x{:08X}",
                    request.session_id);
            }
            if (connection->session_id == request.session_id) {
                connection->session_id = 0;
            }
            if (connection->stream_id != 0 && config_.streams != nullptr) {
                (void)config_.streams->leave(connection->stream_id);
                connection->stream_id = 0;
            }
            ack.status = StatusCode::Ok;
        }
        connection->send(encode_message(ack));
        return;
    }
    case MessageType::Keepalive: {
        KeepaliveRequest request;
        KeepaliveAck ack;
        if (!decode_message(body, request)) {
            ack.status = StatusCode::InvalidArgument;
        } else {
            ack.status = StatusCode::Ok;
            // false = 会话已被 reaper 清理，客户端应停止而不是重试。
            ack.session_valid = sessions_.touch_session_liveness(request.session_id);
        }
        connection->send(encode_message(ack));
        return;
    }
    case MessageType::MediaSubscribe: {
        MediaSubscribeRequest request;
        MediaReadyResponse ready;
        if (!decode_message(body, request)) {
            ready.status = StatusCode::InvalidArgument;
            ready.detail = "malformed media_subscribe";
        } else if (!sessions_.touch_session_liveness(request.session_id)) {
            // 会话已被 reaper 清理：拒绝订阅，客户端应重新 Connect 而不是重试。
            ready.status = StatusCode::SessionNotFound;
            ready.detail = "unknown or expired session";
        } else {
            ready.status = StatusCode::Ok;
            ready.max_frame_bytes = config_.max_media_frame_bytes;
            // 先切模式再发 ready：send() 的完成回调据此改为推送而不是继续读。
            connection->enter_media_mode(request.session_id);
            attach_media(connection, request.session_id);
        }
        connection->send(encode_message(ready));
        return;
    }
    default: {
        ErrorMessage error;
        error.status = StatusCode::InvalidArgument;
        error.detail = "unexpected message type";
        log_warn_fmt("control server: unexpected message type {} from {} client",
            static_cast<int>(type), connection->family() == net::IpFamily::V6 ? "v6" : "v4");
        connection->send(encode_message(error));
        return;
    }
    }
}

void ControlServer::attach_media(const std::shared_ptr<Connection>& connection, std::uint32_t)
{
    // 只在 io_context 线程里调用。
    media_connections_.push_back(connection);
    media_subscribers_.store(media_connections_.size(), std::memory_order_relaxed);
}

void ControlServer::detach_media(const Connection* connection) noexcept
{
    // 连接在自己的 close() 里调用（io_context 线程）：把强引用摘掉，让它能析构。
    std::erase_if(media_connections_, [connection](const std::shared_ptr<Connection>& c) {
        return c.get() == connection;
    });
    media_subscribers_.store(media_connections_.size(), std::memory_order_relaxed);
}


std::size_t ControlServer::broadcast_media(std::shared_ptr<const std::vector<std::byte>> frame)
{
    if (!frame || frame->empty()) {
        return 0;
    }
    // 快速路径：没有订阅者时连 post 都不做（UDP 客户端的常态，零开销）。
    const auto subscribers = media_subscribers_.load(std::memory_order_relaxed);
    if (subscribers == 0) {
        return 0;
    }
    // 传进来的只是 RTP 帧（与 UDP datagram 逐字节相同）。媒体连接上要按控制帧
    // 发（8 字节头 + 裸帧），这里包一次；帧本身在订阅者之间共享。
    auto wire = std::make_shared<const std::vector<std::byte>>(
        encode_message(MediaFrame { std::vector<std::byte>(frame->begin(), frame->end()) }));
    asio::post(ioc_, [this, wire = std::move(wire)] {
        for (const auto& connection : media_connections_) {
            connection->push_media(wire);
        }
    });
    return subscribers;
}

void ControlServer::run()
{
    if (!started_.load(std::memory_order_acquire)) {
        return;
    }
    ioc_.run();
    close_all();
    log_debug("control server: io_context stopped");
}

void ControlServer::shutdown() noexcept
{
    stopping_.store(true, std::memory_order_release);
    // stop() 让 run() 立刻返回；socket 在 close_all()/析构里关闭。
    ioc_.stop();
}

void ControlServer::close_all() noexcept
{
    for (std::size_t slot = 0; slot < acceptors_.size(); ++slot) {
        if (acceptors_[slot]) {
            std::error_code ignored;
            acceptors_[slot]->close(ignored);
            acceptors_[slot].reset();
        }
        serving_[slot] = false;
    }
    bound_port_.store(0, std::memory_order_release);
}

} // namespace aqua::net
