#include "aqua/net/control/tcp_media_client.h"
#include "aqua/net/udp/network_frame.h"

#include "aqua/logger/logger.h"
#include "aqua/net/udp/network_frame.h"

#include <array>
#include <chrono>
#include <optional>
#include <utility>

namespace aqua::control {

namespace {

    constexpr std::uint32_t kSubscribeTimeoutMs = 2000;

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

    // 只 shutdown，不 close：close 与阻塞读并发是未定义的，shutdown 是标准做法，
    // 阻塞中的 recv 会立刻返回 0/错误。
    void interrupt_socket(asio::ip::tcp::socket& socket) noexcept
    {
        if (!socket.is_open()) {
            return;
        }
#ifdef _WIN32
        ::shutdown(static_cast<SOCKET>(socket.native_handle()), SD_BOTH);
#else
        ::shutdown(socket.native_handle(), SHUT_RDWR);
#endif
    }

} // namespace

TcpMediaClient::~TcpMediaClient()
{
    stop();
}

std::expected<void, TcpMediaError> TcpMediaClient::subscribe(
    const std::string& host, std::uint16_t port, std::uint32_t session_id)
{
    if (socket_.is_open()) {
        log_warn("TcpMediaClient::subscribe called on an open connection");
        return std::unexpected(TcpMediaError::AlreadyStarted);
    }

    std::error_code ec;
    asio::ip::tcp::resolver resolver(ioc_);
    const auto endpoints = resolver.resolve(host, std::to_string(port), ec);
    if (ec) {
        log_error_fmt("TcpMediaClient: resolve {}:{} failed: {}", host, port, ec.message());
        return std::unexpected(TcpMediaError::ConnectFailed);
    }
    asio::connect(socket_, endpoints, ec);
    if (ec) {
        log_error_fmt("TcpMediaClient: connect {}:{} failed: {}", host, port, ec.message());
        return std::unexpected(TcpMediaError::ConnectFailed);
    }
    set_io_timeouts(socket_, kSubscribeTimeoutMs);

    const auto request = encode_message(MediaSubscribeRequest { session_id });
    asio::write(socket_, asio::buffer(request), ec);
    if (ec) {
        log_error_fmt("TcpMediaClient: send media_subscribe failed: {}", ec.message());
        socket_.close(ec);
        return std::unexpected(TcpMediaError::ConnectFailed);
    }

    std::array<std::byte, kFrameHeaderBytes> header { };
    asio::read(socket_, asio::buffer(header), ec);
    if (ec) {
        log_error_fmt("TcpMediaClient: read media_ready header failed: {}", ec.message());
        socket_.close(ec);
        return std::unexpected(TcpMediaError::ConnectFailed);
    }
    const auto parsed = parse_header(
        std::span<const std::byte, kFrameHeaderBytes>(header.data(), kFrameHeaderBytes));
    if (!parsed || parsed->type != MessageType::MediaReady || parsed->body_len > kMaxBodyBytes) {
        log_error("TcpMediaClient: malformed media_ready header");
        socket_.close(ec);
        return std::unexpected(TcpMediaError::ConnectFailed);
    }

    std::vector<std::byte> body(parsed->body_len);
    if (!body.empty()) {
        asio::read(socket_, asio::buffer(body), ec);
        if (ec) {
            log_error_fmt("TcpMediaClient: read media_ready body failed: {}", ec.message());
            socket_.close(ec);
            return std::unexpected(TcpMediaError::ConnectFailed);
        }
    }
    MediaReadyResponse ready;
    if (!decode_message(body, ready)) {
        log_error("TcpMediaClient: media_ready body rejected");
        socket_.close(ec);
        return std::unexpected(TcpMediaError::ConnectFailed);
    }
    if (ready.status != StatusCode::Ok) {
        log_error_fmt("TcpMediaClient: media channel refused (status={}) {}",
            static_cast<int>(ready.status), ready.detail);
        socket_.close(ec);
        return std::unexpected(TcpMediaError::ConnectFailed);
    }
    max_frame_bytes_ = ready.max_frame_bytes;
    frame_buffer_.resize(max_frame_bytes_);
    log_debug_fmt("TcpMediaClient: media channel ready (session=0x{:08X} max_frame_bytes={})",
        session_id, max_frame_bytes_);
    return { };
}

std::expected<void, TcpMediaError> TcpMediaClient::start(FrameHandler handler)
{
    if (!socket_.is_open()) {
        return std::unexpected(TcpMediaError::InvalidConfig);
    }
    if (reader_.joinable()) {
        return std::unexpected(TcpMediaError::AlreadyStarted);
    }
    if (!handler) {
        return std::unexpected(TcpMediaError::InvalidConfig);
    }
    handler_ = std::move(handler);
    running_.store(true, std::memory_order_release);
    reader_ = std::jthread([this](std::stop_token stoken) { read_loop(stoken); });
    return { };
}

void TcpMediaClient::stop() noexcept
{
    running_.store(false, std::memory_order_release);
    // 先打断阻塞读，再 join；最后才 close（close 与阻塞读并发是未定义的）。
    interrupt_socket(socket_);
    if (reader_.joinable()) {
        reader_.request_stop();
        reader_.join();
    }
    std::error_code ec;
    socket_.close(ec);
    handler_ = nullptr;
    frames_received_.store(0, std::memory_order_relaxed);
    malformed_frames_.store(0, std::memory_order_relaxed);
}

bool TcpMediaClient::read_exact(std::span<std::byte> dst) noexcept
{
    std::error_code ec;
    asio::read(socket_, asio::buffer(dst.data(), dst.size()), ec);
    return !ec;
}

void TcpMediaClient::read_loop(std::stop_token stoken) noexcept
{
    std::array<std::byte, kFrameHeaderBytes> header { };
    // This state belongs to one reader/session epoch. Use the maximum observed
    // extended value as the reference so TCP's in-order transport normally
    // advances it, while duplicates/old frames cannot move it backward.
    std::optional<std::uint64_t> max_extended_sequence;
    while (running_.load(std::memory_order_acquire) && !stoken.stop_requested()) {
        if (!read_exact(header)) {
            log_debug("TcpMediaClient: header read failed (peer closed or socket error)");
            break;
        }
        const auto parsed = parse_header(
            std::span<const std::byte, kFrameHeaderBytes>(header.data(), kFrameHeaderBytes));
        if (!parsed) {
            log_warn("TcpMediaClient: malformed control header on the media channel");
            break; // 流已错位，无法恢复
        }
        if (parsed->type != MessageType::Media) {
            log_warn_fmt("TcpMediaClient: unexpected message type {} on the media channel",
                static_cast<int>(parsed->type));
            break;
        }
        if (parsed->body_len == 0 || parsed->body_len > max_frame_bytes_) {
            malformed_frames_.fetch_add(1, std::memory_order_relaxed);
            break; // 长度不合法 = 流已错位
        }

        const auto frame = std::span<std::byte>(frame_buffer_.data(), parsed->body_len);
        if (!read_exact(frame)) {
            break;
        }
        const auto decoded = net::NetworkFrame::decode(frame);
        if (!decoded || decoded->type() != net::PacketType::Audio) {
            malformed_frames_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        frames_received_.fetch_add(1, std::memory_order_relaxed);
        if (handler_) {
            const auto raw_sequence = decoded->rtp_sequence();
            const auto extended_sequence
                = net::extend_rtp_sequence(max_extended_sequence, raw_sequence);
            if (!max_extended_sequence || extended_sequence > *max_extended_sequence) {
                max_extended_sequence = extended_sequence;
            }
            const FrameInfo info {
                .raw_sequence = raw_sequence,
                .extended_sequence = extended_sequence,
                .timestamp = decoded->timestamp(),
                .ssrc = decoded->ssrc(),
                .arrival_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count(),
            };
            handler_(info, decoded->payload());
        }
    }
    running_.store(false, std::memory_order_release);
}

} // namespace aqua::control
