#include "aqua/net/control/control_server.h"

#include "aqua/logger/logger.h"

#include <utility>

namespace aqua::control {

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

} // namespace aqua::control
