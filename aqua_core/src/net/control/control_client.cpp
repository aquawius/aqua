#include "aqua/net/control/control_client.h"

#include "aqua/logger/logger.h"
#include "aqua/config/control_config.h"
#include "aqua/net/address/address_utils.h"
#include "aqua/net/control/control_protocol.h"
#include "aqua/net/control/stream_table.h"
#include "aqua/session/stream_profile.h"

#include <array>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <exception>
#include <utility>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <poll.h>
#endif

namespace aqua::net {

namespace {

    [[nodiscard]] bool wait_socket_ready(asio::ip::tcp::socket& socket, bool read,
        std::chrono::steady_clock::time_point deadline, const std::atomic<bool>& abort) noexcept
    {
        constexpr int kPollSliceMs = 50;
        for (;;) {
            if (abort.load(std::memory_order_relaxed)
                || std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now())
                                       .count();
            const int timeout = static_cast<int>(std::clamp<std::int64_t>(remaining, 1, kPollSliceMs));
#ifdef _WIN32
            WSAPOLLFD descriptor { };
            descriptor.fd = static_cast<SOCKET>(socket.native_handle());
            descriptor.events = read ? POLLIN : POLLOUT;
            const int result = ::WSAPoll(&descriptor, 1, timeout);
            if (result > 0) {
                if ((descriptor.revents & (descriptor.events | POLLERR | POLLHUP | POLLNVAL)) != 0) {
                    return true;
                }
                continue;
            }
            if (result < 0 && ::WSAGetLastError() != WSAEINTR) {
                return false;
            }
#else
            pollfd descriptor { socket.native_handle(), static_cast<short>(read ? POLLIN : POLLOUT), 0 };
            const int result = ::poll(&descriptor, 1, timeout);
            if (result > 0) {
                if ((descriptor.revents & (descriptor.events | POLLERR | POLLHUP | POLLNVAL)) != 0) {
                    return true;
                }
                continue;
            }
            if (result < 0 && errno != EINTR) {
                return false;
            }
#endif
        }
    }

    [[nodiscard]] std::expected<void, ControlClientError> read_exact_deadline(
        asio::ip::tcp::socket& socket, std::span<std::byte> out,
        std::chrono::steady_clock::time_point deadline, const std::atomic<bool>& abort) noexcept
    {
        std::size_t done = 0;
        while (done < out.size()) {
            if (abort.load(std::memory_order_relaxed)
                || std::chrono::steady_clock::now() >= deadline) {
                return std::unexpected(ControlClientError::IoFailed);
            }
            if (!wait_socket_ready(socket, true, deadline, abort)) {
                return std::unexpected(ControlClientError::IoFailed);
            }
            std::error_code ec;
            const auto n = socket.read_some(asio::buffer(out.data() + done, out.size() - done), ec);
            if (ec == asio::error::would_block || ec == asio::error::try_again) {
                continue;
            }
            if (ec) {
                return std::unexpected(ControlClientError::IoFailed);
            }
            if (n == 0) {
                return std::unexpected(ControlClientError::IoFailed);
            }
            done += n;
        }
        return { };
    }

    [[nodiscard]] std::expected<void, ControlClientError> write_all_deadline(
        asio::ip::tcp::socket& socket, std::span<const std::byte> data,
        std::chrono::steady_clock::time_point deadline, const std::atomic<bool>& abort) noexcept
    {
        std::size_t done = 0;
        while (done < data.size()) {
            if (abort.load(std::memory_order_relaxed)
                || std::chrono::steady_clock::now() >= deadline) {
                return std::unexpected(ControlClientError::IoFailed);
            }
            if (!wait_socket_ready(socket, false, deadline, abort)) {
                return std::unexpected(ControlClientError::IoFailed);
            }
            std::error_code ec;
            const auto n = socket.write_some(asio::buffer(data.data() + done, data.size() - done), ec);
            if (ec == asio::error::would_block || ec == asio::error::try_again) {
                continue;
            }
            if (ec) {
                return std::unexpected(ControlClientError::IoFailed);
            }
            if (n == 0) {
                return std::unexpected(ControlClientError::IoFailed);
            }
            done += n;
        }
        return { };
    }

    void invoke_keepalive_handler(ControlClient::KeepaliveHandler& handler,
        ControlClient::KeepaliveStatus status, std::atomic<bool>& handler_active,
        std::mutex& handler_mutex, std::thread::id& handler_thread) noexcept
    {
        {
            std::lock_guard lock(handler_mutex);
            handler_thread = std::this_thread::get_id();
        }
        handler_active.store(true, std::memory_order_release);
        try {
            handler(status);
        } catch (const std::exception& error) {
            log_error_fmt("event=control.keepalive_handler_failed err=\"{}\"", aqua::log_quote(aqua::format_exception_message(error)));
        } catch (...) {
            log_error_fmt("event=control.keepalive_handler_failed err=\"unknown\"");
        }
        handler_active.store(false, std::memory_order_release);
        std::lock_guard lock(handler_mutex);
        handler_thread = { };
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
    asio::ip::address address { };
    try {
        // 与 UDP 侧 set_remote 同源：parse_ip_address 会剥掉可选的 IPv6 方括号。
        // 校验入口（validate_client_endpoint）用的就是它，这里若改回 make_address，
        // 用户输入的 "[::1]" 会通过校验却在连接期报"服务器地址无效"——报错与输入
        // 自相矛盾，且 CLI/GUI/C API 三条入口都受影响。
        address = ::aqua::net::parse_ip_address(ip);
    } catch (const std::exception& e) {
        log_error_fmt("event=control.invalid_address address=\"{}\" err=\"{}\"", aqua::log_quote(ip), aqua::log_quote(format_exception_message(e)));
        return std::unexpected(ControlClientError::InvalidAddress);
    }
    if (port == 0) {
        return std::unexpected(ControlClientError::InvalidAddress);
    }

    std::lock_guard lock(io_mutex_);
    abort_request_.store(false, std::memory_order_relaxed);
    socket_.reset();
    socket_.emplace(ioc_);

    // 同步 connect 没有 deadline；用 asio 自己的异步连接 + steady_timer 包一层。
    // 该 ioc_ 只服务这一条控制连接，connect_to_server 在 runtime start 前调用。
    bool finished = false;
    std::error_code connect_ec;
    asio::steady_timer deadline_timer(ioc_);
    deadline_timer.expires_after(config::CONTROL_IO_TIMEOUT);
    deadline_timer.async_wait([&](const std::error_code& timer_ec) {
        if (!timer_ec && !finished) {
            finished = true;
            connect_ec = asio::error::timed_out;
            std::error_code ignored;
            socket_->close(ignored);
        }
    });
    const std::array<asio::ip::tcp::endpoint, 1> endpoints {
        asio::ip::tcp::endpoint(address, port)
    };
    asio::async_connect(*socket_, endpoints,
        [&](const std::error_code& async_ec, const asio::ip::tcp::endpoint&) {
            if (finished) {
                return;
            }
            finished = true;
            connect_ec = async_ec;
            std::error_code ignored;
            deadline_timer.cancel(ignored);
        });
    ioc_.restart();
    ioc_.run();
    if (!finished || connect_ec) {
        log_error_fmt("event=control.connect_failed peer=\"{}:{}\" err=\"{}\"", aqua::log_quote(ip),
            port, aqua::log_quote(aqua::format_system_error_message(connect_ec)));
        socket_.reset();
        return std::unexpected(ControlClientError::ConnectFailed);
    }
    // 同步请求改用非阻塞 IO + 可中断 poll；deadline/abort 最多延迟一个 50ms 切片。
    std::error_code ec;
    socket_->non_blocking(true, ec);
    if (ec) {
        socket_.reset();
        return std::unexpected(ControlClientError::ConnectFailed);
    }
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
    const auto deadline = std::chrono::steady_clock::now() + config::CONTROL_IO_TIMEOUT;
    if (auto written = write_all_deadline(*socket_, wire, deadline, abort_request_); !written) {
        return std::unexpected(ControlClientError::IoFailed);
    }
    std::array<std::byte, kFrameHeaderBytes> header { };
    if (auto read = read_exact_deadline(*socket_, header, deadline, abort_request_); !read) {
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
        if (auto read = read_exact_deadline(*socket_,
                std::span<std::byte>(frame.data() + kFrameHeaderBytes, parsed->body_len),
                deadline, abort_request_);
            !read) {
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
    last_rejection_ = RejectionInfo { };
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
        last_rejection_.reason = static_cast<StreamReject>(ack.reject_reason);
        last_rejection_.detail = ack.detail;
        last_rejection_.server_can = ack.server_can;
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
    // profile 与 packet_us 的一致性由 ConnectResult 单一判定：PCM 看 payload
    // 预算，Opus 看 48k 与帧长；协商回复的时长必须能从 F/rate 重新推导。
    if (!result.is_valid()) {
        log_error_fmt("event=control.handshake_failed reason=invalid_profile session=0x{:08X} udp_port={} codec={} frame_count={} channels={} sample_rate_hz={} packet_us={}",
            result.session_id, result.udp_port, audio::media_codec_kind_name(result.codec),
            result.frame_count, result.audio_format.channels, result.audio_format.sample_rate,
            result.packet_us);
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

void ControlClient::close() noexcept
{
    abort_request_.store(true, std::memory_order_relaxed);
    std::lock_guard lock(io_mutex_);
    if (socket_.has_value()) {
        std::error_code ec;
        socket_->close(ec);
        socket_.reset();
    }
}

void ControlClient::start_keepalive(std::uint32_t session_id, std::chrono::milliseconds interval,
    KeepaliveHandler on_failure)
{
    if (keepalive_handler_active_.load(std::memory_order_acquire)) {
        log_warn("event=control.keepalive_restart_rejected reason=handler_active");
        return;
    }
    if (interval.count() <= 0) {
        interval = std::chrono::milliseconds { 1000 };
    }
    // 旧线程的停止、新线程的构造与成员交换全程持锁。先构造临时 jthread，
    // 避免把新线程直接赋给仍 joinable 的成员而触发 std::terminate。
    const std::lock_guard lock(keepalive_mutex_);
    if (keepalive_thread_.joinable()) {
        abort_request_.store(true, std::memory_order_relaxed);
        keepalive_thread_.request_stop();
        if (keepalive_thread_.get_id() == std::this_thread::get_id()) {
            // 回调内重启：不能 join 自身，交给当前线程返回后自然结束。
            keepalive_thread_.detach();
        } else {
            keepalive_thread_.join();
        }
    }
    abort_request_.store(false, std::memory_order_relaxed);
    std::jthread replacement(
        [this, session_id, interval, on_failure = std::move(on_failure)](
            std::stop_token stop) mutable {
            try {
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
                    if (stop.stop_requested()) {
                        return;
                    }
                    const auto fail_transport = [&]() {
                        if (++misses >= config::CONTROL_KEEPALIVE_MISS_THRESHOLD) {
                            log_warn_fmt("event=control.keepalive_dead misses={}", misses);
                            invoke_keepalive_handler(on_failure, KeepaliveStatus::TransportDead,
                                keepalive_handler_active_, keepalive_handler_mutex_,
                                keepalive_handler_thread_);
                            return true;
                        }
                        return false;
                    };
                    if (!reply) {
                        if (fail_transport()) {
                            return;
                        }
                        continue;
                    }
                    const auto frame = split_frame(*reply);
                    KeepaliveAck ack;
                    if (!frame || frame->type != MessageType::KeepaliveAck
                        || !decode_message(frame->body, ack)) {
                        // 畸形/错误类型的成功 IO 仍是控制面失败证据，不能清零 misses。
                        if (fail_transport()) {
                            return;
                        }
                        continue;
                    }
                    if (ack.status != StatusCode::Ok) {
                        if (fail_transport()) {
                            return;
                        }
                        continue;
                    }
                    if (!ack.session_valid) {
                        log_warn("event=control.keepalive_session_gone");
                        invoke_keepalive_handler(on_failure, KeepaliveStatus::SessionGone,
                            keepalive_handler_active_, keepalive_handler_mutex_,
                            keepalive_handler_thread_);
                        return;
                    }
                    misses = 0;
                    log_trace_fmt("event=control.keepalive_ok session=0x{:08X}", session_id);
                }
            } catch (const std::exception& error) {
                log_error_fmt("event=control.keepalive_failed err=\"{}\"", aqua::log_quote(aqua::format_exception_message(error)));
            } catch (...) {
                log_error_fmt("event=control.keepalive_failed err=\"unknown\"");
            }
        });
    keepalive_thread_.swap(replacement);
}

void ControlClient::stop_keepalive() noexcept
{
    // handler 自身不能 join 自己；外部调用则必须等待 handler 与线程退出。
    {
        std::lock_guard handler_lock(keepalive_handler_mutex_);
        if (keepalive_handler_thread_ == std::this_thread::get_id()) {
            return;
        }
    }
    const std::lock_guard lock(keepalive_mutex_);
    if (!keepalive_thread_.joinable()) {
        return;
    }
    abort_request_.store(true, std::memory_order_relaxed);
    keepalive_thread_.request_stop();
    if (keepalive_thread_.get_id() == std::this_thread::get_id()) {
        // 自 join 会抛 system_error；detach 后由当前线程自然退出，成员不再 joinable。
        // abort 保持置位：当前线程可能仍卡在自己的 request() 里，需要它退出。
        keepalive_thread_.detach();
        return;
    }
    keepalive_thread_.join();
    // join 之后已没有调用方需要 abort 打断：复位，否则同一实例上的后续请求
    // （典型是 ClientRuntime::stop() 的 best-effort Disconnect）会在进入
    // write_all_deadline/read_exact_deadline 时立刻看到 abort 而直接失败，
    // 服务端只能等 reaper 超时才回收会话。abort 是"打断在途等待"的瞬时信号，
    // 不是"连接已废弃"的锁存位；连接废弃由 close() 负责（它会重新置位）。
    abort_request_.store(false, std::memory_order_relaxed);
}

} // namespace aqua::net
