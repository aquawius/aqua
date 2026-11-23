#include "aqua/net/control/control_client.h"

#include "aqua/logger/logger.h"
#include "aqua/net/control/control_config.h"
#include "aqua/net/control/control_protocol.h"
#include "aqua/net/control/stream_table.h"
#include "aqua/session/stream_profile.h"

#include <array>
#include <cstring>
#include <utility>

namespace aqua::net {

namespace {

    void set_io_timeouts(asio::ip::tcp::socket& socket, std::uint32_t ms) noexcept
    {
#ifdef _WIN32
        const DWORD value = ms;
        ::setsockopt(static_cast<SOCKET>(socket.native_handle()), SOL_SOCKET, SO_RCVTIMEO,
            reinterpret_cast<const char*>(&value), sizeof(value));
        ::setsockopt(static_cast<SOCKET>(socket.native_handle()), SOL_SOCKET, SO_SNDTIMEO,
            reinterpret_cast<const char*>(&value), sizeof(value));
#else
        const timeval value { static_cast<time_t>(ms / 1000),
            static_cast<suseconds_t>((ms % 1000) * 1000) };
        ::setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVTIMEO, &value, sizeof(value));
        ::setsockopt(socket.native_handle(), SOL_SOCKET, SO_SNDTIMEO, &value, sizeof(value));
#endif
    }

} // namespace

ControlClient::~ControlClient()
{
    stop_keepalive();
}

bool ControlClient::is_connected() const noexcept
{
    std::lock_guard lock(io_mutex_);
    return socket_.has_value() && socket_->is_open();
}

std::expected<void, ControlClientError> ControlClient::connect_to_server(const std::string& ip,
    std::uint16_t port)
{
    std::error_code ec;
    const auto address = asio::ip::make_address(ip, ec);
    if (ec) {
        log_error_fmt("event=control.invalid_address address=\"{}\" err=\"{}\"", aqua::log_quote(ip), aqua::log_quote(ec.message()));
        return std::unexpected(ControlClientError::InvalidAddress);
    }
    if (port == 0) {
        return std::unexpected(ControlClientError::InvalidAddress);
    }

    std::lock_guard lock(io_mutex_);
    socket_.reset();
    socket_.emplace(ioc_);
    socket_->connect(asio::ip::tcp::endpoint(address, port), ec);
    if (ec) {
        log_error_fmt("event=control.connect_failed peer=\"{}:{}\" err=\"{}\"", aqua::log_quote(ip), port, aqua::log_quote(ec.message()));
        socket_.reset();
        return std::unexpected(ControlClientError::ConnectFailed);
    }
    // 同步 IO 的超时依赖 socket 选项（asio 的同步调用没有 deadline 参数）。
    set_io_timeouts(*socket_, static_cast<std::uint32_t>(config::CONTROL_IO_TIMEOUT.count()));
    server_ip_ = ip;
    server_port_ = port;
    log_debug_fmt("event=control.connected peer=\"{}:{}\"", aqua::log_quote(ip), port);
    return { };
}

std::expected<std::vector<std::byte>, ControlClientError> ControlClient::request(
    std::span<const std::byte> wire)
{
    if (wire.empty()) {
        return std::unexpected(ControlClientError::MalformedReply);
    }
    std::lock_guard lock(io_mutex_);
    if (!socket_ || !socket_->is_open()) {
        return std::unexpected(ControlClientError::IoFailed);
    }
    std::error_code ec;
    asio::write(*socket_, asio::buffer(wire.data(), wire.size()), ec);
    if (ec) {
        return std::unexpected(ControlClientError::IoFailed);
    }
    std::array<std::byte, kFrameHeaderBytes> header { };
    asio::read(*socket_, asio::buffer(header.data(), header.size()), ec);
    if (ec) {
        return std::unexpected(ControlClientError::IoFailed);
    }
    const auto parsed = parse_header(
        std::span<const std::byte, kFrameHeaderBytes>(header.data(), header.size()));
    if (!parsed) {
        return std::unexpected(ControlClientError::MalformedReply);
    }
    std::vector<std::byte> frame(kFrameHeaderBytes + parsed->body_len);
    std::memcpy(frame.data(), header.data(), header.size());
    if (parsed->body_len != 0) {
        asio::read(*socket_,
            asio::buffer(frame.data() + kFrameHeaderBytes, parsed->body_len), ec);
        if (ec) {
            return std::unexpected(ControlClientError::IoFailed);
        }
    }
    return frame;
}

std::expected<ConnectResult, ControlClientError> ControlClient::connect(
    const std::string& client_name, std::uint32_t capabilities,
    const StreamPreference& preference)
{
    ConnectRequest request_msg;
    request_msg.client_name = client_name;
    request_msg.capabilities = capabilities;
    // 偏好是毫秒，wire 是微秒：唯一换算点在控制面边界。0 = 不表态（wire 0）。
    const auto desired_packet_us = wire_packet_us_from_ms(preference.packet_ms);
    if (!desired_packet_us) {
        log_error_fmt("event=control.connect_rejected reason=invalid_packet_ms packet_ms={:g}",
            preference.packet_ms);
        return std::unexpected(ControlClientError::InvalidPreference);
    }
    // 只填客户端知道的字段；其余留 0 = "不指定"，由服务端补齐。
    // 线上编码 = 枚举 +1，0 留给"不指定"。
    request_msg.desired.codec = preference.codec.has_value()
        ? static_cast<std::uint8_t>(std::to_underlying(*preference.codec) + 1)
        : 0;
    request_msg.desired.packet_us = *desired_packet_us;
    request_msg.desired.opus_bitrate_kbps = preference.opus_bitrate_kbps;

    const auto reply = request(encode_message(request_msg));
    if (!reply) {
        return std::unexpected(reply.error());
    }
    const auto frame = split_frame(*reply);
    if (!frame || frame->type != MessageType::ConnectAck) {
        return std::unexpected(ControlClientError::MalformedReply);
    }
    ConnectAck ack;
    if (!decode_message(frame->body, ack)) {
        return std::unexpected(ControlClientError::MalformedReply);
    }
    if (ack.status != StatusCode::Ok) {
        // 拒绝是结构化的（doc/network.md §4.2）：原因枚举 + 人类可读说明 + 服务端实际
        // 能提供什么。三者都打出来，用户才知道该换成什么参数重试。
        std::string context = ack.detail;
        if (ack.reject_reason != 0) {
            context += std::string(context.empty() ? "" : "; ") + "reason="
                + stream_reject_name(static_cast<StreamReject>(ack.reject_reason));
        }
        std::string offered;
        for (const auto& entry : ack.server_can) {
            offered += offered.empty() ? entry : "; " + entry;
        }
        if (offered.empty()) {
            log_error_fmt("event=control.connect_rejected status={} detail=\"{}\"",
                status_code_name(ack.status), aqua::log_quote(context));
        } else {
            log_error_fmt("event=control.connect_rejected status={} detail=\"{}\" server_can=\"{}\"",
                status_code_name(ack.status), aqua::log_quote(context), aqua::log_quote(offered));
        }
        return std::unexpected(ControlClientError::Rejected);
    }

    // 数据面地址 = 控制连接的 server 地址（服务端不再下发地址）。
    std::error_code ec;
    const auto remote = socket_->remote_endpoint(ec);
    if (ec) {
        return std::unexpected(ControlClientError::IoFailed);
    }
    ConnectResult result;
    result.session_id = ack.session_id;
    result.udp_address = remote.address().to_string();
    result.udp_port = ack.udp_port;
    result.udp_family = remote.address().is_v6() ? net::IpFamily::V6 : net::IpFamily::V4;
    result.audio_format = ack.format;
    result.timeline_filler = ack.timeline_filler;
    if (ack.codec > static_cast<std::uint8_t>(audio::MediaCodecKind::Opus)) {
        log_error_fmt("event=control.handshake_failed reason=unknown_codec codec={}", ack.codec);
        return std::unexpected(ControlClientError::MalformedReply);
    }
    result.codec = static_cast<audio::MediaCodecKind>(ack.codec);
    result.frame_count = ack.frame_count;
    result.stream_id = ack.stream_id;
    result.ssrc = ack.ssrc;
    result.packet_us = ack.packet_us;
    result.opus_bitrate_kbps = ack.opus_bitrate_kbps;
    if (!result.is_valid()) {
        log_error_fmt("event=control.handshake_failed reason=unusable session=0x{:08X} udp_port={} frame_count={} format_valid={}",
            result.session_id, result.udp_port, result.frame_count, result.audio_format.is_valid());
        return std::unexpected(ControlClientError::MalformedReply);
    }
    // profile 的合法性由**一个**函数判定：PCM 看 payload 预算，Opus 看 48k 与帧长。
    const session::StreamProfile profile {
        result.audio_format, result.codec, result.frame_count, result.timeline_filler };
    if (!profile.is_valid()) {
        log_error_fmt("event=control.handshake_failed reason=invalid_profile codec={} frame_count={} channels={} sample_rate_hz={}",
            audio::media_codec_kind_name(result.codec), result.frame_count,
            result.audio_format.channels, result.audio_format.sample_rate);
        return std::unexpected(ControlClientError::MalformedReply);
    }
    log_debug_fmt("event=control.session_ready session=0x{:08X} codec={} data_plane=\"{}:{}\" family={}",
        result.session_id, audio::media_codec_kind_name(result.codec), aqua::log_quote(result.udp_address),
        result.udp_port, result.udp_family == net::IpFamily::V6 ? "v6" : "v4");
    return result;
}

bool ControlClient::disconnect(std::uint32_t session_id)
{
    DisconnectRequest request_msg;
    request_msg.session_id = session_id;
    const auto reply = request(encode_message(request_msg));
    if (!reply) {
        log_debug("event=control.disconnect_failed reason=connection_gone");
        return false;
    }
    const auto frame = split_frame(*reply);
    if (!frame || frame->type != MessageType::DisconnectAck) {
        return false;
    }
    DisconnectAck ack;
    if (!decode_message(frame->body, ack)) {
        return false;
    }
    return ack.status == StatusCode::Ok;
}

void ControlClient::start_keepalive(std::uint32_t session_id, std::chrono::milliseconds interval,
    KeepaliveHandler on_failure)
{
    stop_keepalive();
    if (interval.count() <= 0) {
        interval = std::chrono::milliseconds { 1000 };
    }
    keepalive_thread_ = std::jthread(
        [this, session_id, interval, on_failure = std::move(on_failure)](
            std::stop_token stop) mutable {
            std::uint32_t misses = 0;
            while (!stop.stop_requested()) {
                // 可中断等待：stop 最多延迟一个 50ms 切片被观察到。
                const auto deadline = std::chrono::steady_clock::now() + interval;
                while (!stop.stop_requested() && std::chrono::steady_clock::now() < deadline) {
                    std::this_thread::sleep_for(std::chrono::milliseconds { 50 });
                }
                if (stop.stop_requested()) {
                    return;
                }
                KeepaliveRequest request_msg;
                request_msg.session_id = session_id;
                const auto reply = request(encode_message(request_msg));
                if (!reply) {
                    if (++misses >= config::CONTROL_KEEPALIVE_MISS_THRESHOLD) {
                        log_warn_fmt("event=control.keepalive_dead misses={}",
                            misses);
                        on_failure(KeepaliveStatus::TransportDead);
                        return;
                    }
                    continue;
                }
                misses = 0;
                const auto frame = split_frame(*reply);
                KeepaliveAck ack;
                if (!frame || frame->type != MessageType::KeepaliveAck
                    || !decode_message(frame->body, ack)) {
                    continue; // 畸形回复不判死：下个周期重试
                }
                if (ack.status == StatusCode::Ok && !ack.session_valid) {
                    log_warn("event=control.keepalive_session_gone");
                    on_failure(KeepaliveStatus::SessionGone);
                    return;
                }
                log_trace_fmt("event=control.keepalive_ok session=0x{:08X}", session_id);
            }
        });
}

void ControlClient::stop_keepalive() noexcept
{
    const std::lock_guard lock(keepalive_mutex_);
    if (!keepalive_thread_.joinable()) {
        return;
    }
    keepalive_thread_.request_stop();
    if (keepalive_thread_.get_id() == std::this_thread::get_id()) {
        return; // 自 join 守卫：由外部 stop/析构回收
    }
    keepalive_thread_.join();
}

} // namespace aqua::net
