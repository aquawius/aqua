#ifndef AQUA_APP_TOOLS_UDP_IMPAIR_CONTROL_H
#define AQUA_APP_TOOLS_UDP_IMPAIR_CONTROL_H

#include "impair_engine.h"

#include <asio.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace aqua::impair {

// 控制面是 localhost 试验工具，不是并发服务：正常只保留少量连接，命令均远短于 4KiB。
// 16 个会话限制 accept 并发与 FD；每会话 4KiB 输入、32KiB 背压高水位、64KiB 硬上限，
// 即使全部客户端停止读取，协议缓冲与待发回复仍有界。低水位 8KiB 提供恢复滞回。
inline constexpr std::size_t kMaxControlSessions = 16;
inline constexpr std::size_t kMaxControlLineBytes = 4096;
inline constexpr std::size_t kControlReplyHighWaterBytes = 32 * 1024;
inline constexpr std::size_t kControlReplyLowWaterBytes = 8 * 1024;
inline constexpr std::size_t kMaxControlReplyBytes = 64 * 1024;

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
    ~ControlServer();

    std::uint16_t port() const;

private:
    struct Session : std::enable_shared_from_this<Session> {
        explicit Session(asio::ip::tcp::socket sock)
            : socket(std::move(sock))
        {
        }

        void start(CommandHandler& handler_ref, const Clock& clock_ref);

        asio::ip::tcp::socket socket;
        std::array<char, kMaxControlLineBytes + 2> input { };
        std::size_t input_size = 0;
        std::size_t input_offset = 0;
        std::string line;
        std::deque<std::string> out;
        std::size_t out_bytes = 0;
        bool writing = false;
        bool reading = false;
        bool read_paused = false;
        bool closed = false;
        CommandHandler* handler = nullptr;
        const Clock* clock = nullptr;

        void close();
        void maybe_read();
        void process_input();
        void queue_replies(const std::vector<std::string>& replies);
        void write_next();
    };

    void accept_next();

    asio::ip::tcp::acceptor acceptor_;
    CommandHandler& handler_;
    const Clock& clock_;
    // 只持弱引用：断线回调结束后自然回收，不延长会话生命周期。
    std::vector<std::weak_ptr<Session>> sessions_;
};

} // namespace aqua::impair

#endif