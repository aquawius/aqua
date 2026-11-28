#ifndef AQUA_APP_TOOLS_UDP_IMPAIR_CONTROL_H
#define AQUA_APP_TOOLS_UDP_IMPAIR_CONTROL_H

#include "impair_engine.h"

#include <asio.hpp>

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace aqua::impair {

// 行协议命令处理（与 TCP 解耦，可单测）。每条命令回若干行（OK / ERR <reason> / stats JSON）。
class CommandHandler {
public:
    using DiscardHook = std::function<void(const std::vector<std::uint64_t>&)>;
    using ResetHook = std::function<void()>;
    using ClearHook = std::function<void(Direction)>;

    CommandHandler(ImpairEngine& engine, DiscardHook discard, ResetHook on_reset,
        ClearHook on_clear = { });

    std::vector<std::string> handle(const std::string& line, double now_ms);

private:
    std::vector<std::string> handle_set(const std::vector<std::string>& tok, double now_ms);

    ImpairEngine& engine_;
    DiscardHook discard_;
    ResetHook on_reset_;
    ClearHook on_clear_;
};

// localhost-only TCP 控制端口；每行一条命令，ERR 不断连接。
class ControlServer {
public:
    ControlServer(asio::io_context& io, CommandHandler& handler, const Clock& clock, std::uint16_t port);

    std::uint16_t port() const;

private:
    struct Session : std::enable_shared_from_this<Session> {
        explicit Session(asio::ip::tcp::socket sock)
            : socket(std::move(sock))
        {
        }

        void start(CommandHandler& handler_ref, const Clock& clock_ref);

        asio::ip::tcp::socket socket;
        asio::streambuf buf;
        std::deque<std::string> out;
        bool writing = false;
        CommandHandler* handler = nullptr;
        const Clock* clock = nullptr;

        void read_next();
        void write_next();
    };

    void accept_next();

    asio::ip::tcp::acceptor acceptor_;
    CommandHandler& handler_;
    const Clock& clock_;
};

} // namespace aqua::impair

#endif