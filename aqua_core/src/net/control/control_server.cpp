#include "aqua/net/control/control_server.h"

#include "aqua/audio/audio_format.h"
#include "aqua/logger/logger.h"
#include "aqua/net/address/address_utils.h"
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

    void start()
    {
        std::error_code ec;
        const auto peer = socket_.remote_endpoint(ec);
        if (!ec) {
            log_debug_fmt("event=control.accept peer=\"{}\" family={}",
                aqua::log_quote(format_host_port(peer.address().to_string(), peer.port())),
                family_ == net::IpFamily::V6 ? "v6" : "v4");
        }
        read_header();
    }

    [[nodiscard]] net::IpFamily family() const noexcept { return family_; }

    // 最近一次 Connect 建立的会话（Disconnect 后清空；仅诊断用）。
    std::uint32_t session_id = 0;
    // 协商得到的流（0 = 未走协商）。
    std::uint32_t stream_id = 0;

    void send(std::vector<std::byte> wire)
    {
        if (wire.empty()) {
            read_header();
            return;
        }
        auto self = shared_from_this();
        auto buffer = std::make_shared<std::vector<std::byte>>(std::move(wire));
        asio::async_write(socket_, asio::buffer(buffer->data(), buffer->size()),
            [self, buffer](std::error_code ec, std::size_t) {
                if (ec) {
                    self->close();
                    return;
                }
                // 回复写完才重新挂读：同一连接上永远只有一个在途写。
                self->read_header();
            });
    }

    void close() noexcept
    {
        if (!closed_) {
            closed_ = true;
            log_debug_fmt("event=control.connection_closed family={} session=0x{:08X}",
                family_ == net::IpFamily::V6 ? "v6" : "v4", session_id);
        }
        std::error_code ignored;
        socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
        socket_.close(ignored);
    }

private:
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

    asio::ip::tcp::socket socket_;
    net::IpFamily family_;
    bool closed_ = false;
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
        log_error("event=control.config_rejected reason=udp_port_zero");
        return fail(ControlError::InvalidConfig);
    }
    if (!config_.profile.is_valid()) {
        log_error("event=control.config_rejected reason=stream_profile_invalid");
        return fail(ControlError::InvalidConfig);
    }
    if (config_.ipv4.empty() && config_.ipv6.empty()) {
        log_error("event=control.config_rejected reason=no_family");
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
            log_error_fmt("event=control.config_rejected reason=invalid_listen_address address=\"{}\" family=ipv{}", aqua::log_quote(ip),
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
            log_error_fmt("event=control.listen_failed address=\"{}:{}\" err=\"{}\"", aqua::log_quote(ip), port, aqua::log_quote(ec.message()));
            return fail(ControlError::BindFailed);
        }
        if (port == 0) {
            port = acceptor.local_endpoint(ec).port();
            if (ec || port == 0) {
                log_error_fmt("event=control.bind_failed stage=assigned_port err=\"{}\"", aqua::log_quote(ec.message()));
                return fail(ControlError::BindFailed);
            }
        }
        log_info_fmt("event=control.listening address=\"{}:{}\"", aqua::log_quote(ip), port);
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
                    log_warn_fmt("event=control.accept_failed err=\"{}\"", aqua::log_quote(ec.message()));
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
            ? audio::duration_us_for_frames(profile.frame_count, profile.format.sample_rate)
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
    //
    // 打包时长的补齐分两种：
    //   - 请求的 codec 与会话相同：沿用**会话实际时长**（它可能来自显式 F，
    //     不能拿 per-codec 默认值覆盖）；
    //   - 请求了另一种 codec 且没给时长：取该 codec 自己的默认时长（per-stream
    //     能力允许时）。会话仍是 default_codec/default 时长，不被这条请求改写。
    StreamKey resolve_against_session(const WireStreamKey& wire, const StreamKey& session,
        const ServerCapabilities& caps)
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
        } else if (key.codec != session.codec && caps.per_stream_packet_duration) {
            key.packet_us = caps.default_packet_us(key.codec);
        }
        if (wire.opus_bitrate_kbps != 0) {
            key.opus_bitrate_kbps = wire.opus_bitrate_kbps;
        }
        // Opus 必须有一个具体码率：0（客户端不表态）由服务端补默认值，
        // 而不是当成非法值拒绝——客户端根本无从知道该报多少。
        if (key.codec == audio::MediaCodecKind::Opus && key.opus_bitrate_kbps == 0) {
            key.opus_bitrate_kbps = audio::kDefaultOpusBitrateKbps;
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
        const auto& caps = table.capabilities();
        const bool per_stream_duration = caps.per_stream_packet_duration;
        const auto session_can_serve = [&session_key, &profile, per_stream_duration](
                                           const StreamKey& key) {
            // 帧几何按**帧数**比较，不按微秒：44.1 kHz 上请求 5 ms 与 4989 µs
            // 折算后都是 220 帧，是同一件事；按 µs 比会把它们判成两种几何。
            const auto frames = audio::frame_count_for_duration(
                audio::AudioFormat { key.encoding, key.channels, key.sample_rate },
                static_cast<double>(key.packet_us) / 1000.0);
            if (!per_stream_duration && frames != profile.frame_count) {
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
            // 校验**请求键**的帧长是否合法 Opus 帧长（块环按流切帧，各流帧长独立），
            // 不是会话帧长——否则 PCM 2ms 会话永远开不出 Opus 5ms 流。
            return session::StreamProfile::is_valid_opus_frame_count(frames);
        };

        const auto accept = [&](const StreamKey& key, std::size_t chosen) {
            NegotiationOutcome out;
            out.chosen = chosen;
            const auto join = table.join(key);
            out.reject = join.reject;
            out.entry = join.entry;
            out.reused = join.reused;
            if (!out.ok()) {
                // join 已经校验过这个键；它的 detail 比枚举名更能说明"为什么不行"
                // （例如 Opus 3 ms 的产品档位限制）。
                out.detail = join.detail.empty()
                    ? std::format("cannot add this stream: {}", stream_reject_name(out.reject))
                    : join.detail;
                out.server_can = { describe_session_key(session_key) };
            }
            return out;
        };

        // desired 先试，再按 acceptable 退让；0 字段用会话配置补齐后再判定。
        const auto try_wire = [&](const WireStreamKey& wire, std::size_t chosen)
            -> std::optional<NegotiationOutcome> {
            const StreamKey key = resolve_against_session(wire, session_key, caps);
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
        const StreamKey wanted = resolve_against_session(request.desired, session_key, caps);
        // 最具体的一种：要 Opus，但会话的帧长不是合法 Opus 帧长（例如 2 ms = 96 帧）。
        // 这不是"帧几何不能改"的策略问题，而是 Opus 本身表达不了这个时长。
        if (wanted.codec == audio::MediaCodecKind::Opus
            && !session::StreamProfile::is_valid_opus_frame_count(profile.frame_count)) {
            out.reject = StreamReject::PacketDurationUnsupported;
            out.detail = std::format(
                "opus cannot represent {:.2f} ms at {} Hz (valid: 2.5/5/10/20 ms); "
                "run the server at one of those durations",
                static_cast<double>(session_key.packet_us) / 1000.0,
                session_key.sample_rate);
            out.server_can = { describe_session_key(session_key),
                "or opus at 2.5/5/10/20 ms" };
            return out;
        }
        if (wanted.codec != session_key.codec && wanted.codec != audio::MediaCodecKind::Opus) {
            out.reject = StreamReject::CodecUnsupported;
        } else if (audio::frame_count_for_duration(
                       audio::AudioFormat { wanted.encoding, wanted.channels, wanted.sample_rate },
                       static_cast<double>(wanted.packet_us) / 1000.0)
            != profile.frame_count) {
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
    log_trace_fmt("event=control.message_received type={} session=0x{:08X}", message_type_name(type),
        connection->session_id);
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
        } else if (connection->session_id != 0
            && sessions_.get_session(connection->session_id).has_value()) {
            // 一条连接只有一个会话。允许第二次 Connect 会让旧 session 与其流引用
            // 失去唯一的释放入口（连接上只记得最后一个 id），直到超时才回收。
            ack.status = StatusCode::InvalidArgument;
            ack.detail = "this connection already has a session; disconnect first";
        } else {
            // 上一轮的会话已被 reaper 回收（流也一并释放了）：把它忘掉，允许重新握手。
            connection->session_id = 0;
            connection->stream_id = 0;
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
                        log_warn_fmt("event=control.connect_rejected peer=\"{}\" reason={} detail=\"{}\"",
                            aqua::log_quote(request.client_name), stream_reject_name(outcome.reject),
                            aqua::log_quote(outcome.detail));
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
                log_debug_fmt("event=control.session_created session=0x{:08X} family={} name=\"{}\" caps=0x{:08X} stream=0x{:08X} codec={} frame_count={} packet_us={} bitrate_kbps={}",
                    *session_id, connection->family() == net::IpFamily::V6 ? "v6" : "v4",
                    aqua::log_quote(request.client_name), request.capabilities, ack.stream_id,
                    audio::media_codec_kind_name(
                        static_cast<audio::MediaCodecKind>(ack.codec)),
                    ack.frame_count, ack.packet_us, ack.opus_bitrate_kbps);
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
            // 流引用归**被删除的那个 session** 所有，不是"这条连接记得的 id"：
            // 用 connection->stream_id 会在 Disconnect 指向别的 session 时释放错的流。
            std::uint32_t released_stream = 0;
            if (const auto info = sessions_.get_session(request.session_id)) {
                released_stream = info->stream_id;
            }
            // 幂等：session 不存在也返回 Ok（与旧 RPC 语义一致），只留一条 warning。
            if (!sessions_.remove_session(request.session_id)) {
                log_warn_fmt("event=control.disconnect_unknown session=0x{:08X}",
                    request.session_id);
            }
            if (released_stream != 0 && config_.streams != nullptr) {
                (void)config_.streams->leave(released_stream);
            }
            if (connection->session_id == request.session_id) {
                connection->session_id = 0;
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
        // TCP 媒体通道已删除：音频恒走 UDP，这条连接只承载信令。
        // 这里**明确拒绝**（而不是静默忽略），对端才能分清"功能退役"与"网络失败"。
        // 消息号保留不复用，见 control_protocol.h。
        MediaReadyResponse ready;
        ready.status = StatusCode::InvalidArgument;
        ready.detail = "tcp media transport has been removed; audio is UDP only";
        connection->send(encode_message(ready));
        return;
    }
    default: {
        ErrorMessage error;
        error.status = StatusCode::InvalidArgument;
        error.detail = "unexpected message type";
        log_warn_fmt("event=control.unexpected_message type={} family={}",
            static_cast<int>(type), connection->family() == net::IpFamily::V6 ? "v6" : "v4");
        connection->send(encode_message(error));
        return;
    }
    }
}

void ControlServer::run()
{
    if (!started_.load(std::memory_order_acquire)) {
        return;
    }
    ioc_.run();
    close_all();
    log_debug("event=control.io_stopped");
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
