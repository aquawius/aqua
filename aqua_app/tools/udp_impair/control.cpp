#include "control.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <istream>
#include <sstream>
#include <system_error>
#include <utility>

namespace aqua::impair {

namespace {

    bool parse_double(const std::string& tok, double& out)
    {
        const auto* first = tok.data();
        const auto* last = tok.data() + tok.size();
        const auto res = std::from_chars(first, last, out);
        return res.ec == std::errc { } && res.ptr == last && std::isfinite(out);
    }

    bool parse_u64(const std::string& tok, std::uint64_t& out)
    {
        const auto* first = tok.data();
        const auto* last = tok.data() + tok.size();
        const auto res = std::from_chars(first, last, out);
        return res.ec == std::errc { } && res.ptr == last;
    }

    bool parse_dir(const std::string& tok, Direction& dir)
    {
        if (tok == "down") {
            dir = Direction::Down;
            return true;
        }
        if (tok == "up") {
            dir = Direction::Up;
            return true;
        }
        return false;
    }

    std::vector<std::string> tokenize(const std::string& line)
    {
        std::istringstream is(line);
        std::vector<std::string> tok;
        std::string word;
        while (is >> word) {
            tok.push_back(word);
        }
        return tok;
    }

    std::string err(const std::string& reason)
    {
        return "ERR " + reason;
    }

} // namespace

CommandHandler::CommandHandler(ImpairEngine& engine, DiscardHook discard, ResetHook on_reset,
    ClearHook on_clear)
    : engine_(engine)
    , discard_(std::move(discard))
    , on_reset_(std::move(on_reset))
    , on_clear_(std::move(on_clear))
{
}

std::vector<std::string> CommandHandler::handle_set(const std::vector<std::string>& tok, double now_ms)
{
    // tok: set <dir> <model> [args...]
    if (tok.size() < 3) {
        return { err("set expects <down|up> <model> [args]") };
    }
    Direction dir;
    if (!parse_dir(tok[1], dir)) {
        return { err("bad direction '" + tok[1] + "' (want down|up)") };
    }
    const std::string& model = tok[2];
    const std::size_t argc = tok.size() - 3;

    if (model == "loss" || model == "dup") {
        double p = 0.0;
        if (argc != 1 || !parse_double(tok[3], p) || p < 0.0 || p > 1.0) {
            return { err(model + " expects <p in [0,1]>") };
        }
        if (model == "loss") {
            engine_.set_loss(dir, p);
        } else {
            engine_.set_dup(dir, p);
        }
        return { "OK" };
    }
    if (model == "burst") {
        double p = 0.0;
        double mean = 0.0;
        if (argc != 2 || !parse_double(tok[3], p) || p < 0.0 || p > 1.0 || !parse_double(tok[4], mean)
            || mean <= 0.0 || mean > kMaxDelayMs) {
            return { err("burst expects <p in [0,1]> <mean_ms within supported range>") };
        }
        engine_.set_burst(dir, p, mean, now_ms);
        return { "OK" };
    }
    if (model == "delay") {
        double base = 0.0;
        double jitter = 0.0;
        if ((argc != 1 && argc != 2) || !parse_double(tok[3], base) || base < 0.0 || base > kMaxDelayMs) {
            return { err("delay expects <base_ms within supported range> [jitter_ms >= 0]") };
        }
        if (argc == 2 && (!parse_double(tok[4], jitter) || jitter < 0.0 || jitter > kMaxDelayMs - base)) {
            return { err("delay base + jitter exceeds supported range") };
        }
        engine_.set_delay(dir, base, jitter);
        return { "OK" };
    }
    if (model == "reorder") {
        std::uint64_t nth = 0;
        double hold = 0.0;
        if (argc != 2 || !parse_u64(tok[3], nth) || nth < 1 || !parse_double(tok[4], hold)
            || hold < 0.0 || hold > kMaxDelayMs) {
            return { err("reorder expects <every_nth >= 1> <hold_ms within supported range>") };
        }
        engine_.set_reorder(dir, nth, hold);
        return { "OK" };
    }
    if (model == "rate") {
        double bps = 0.0;
        if (argc != 1 || !parse_double(tok[3], bps) || bps < kMinRateBytesPerSec || bps > kMaxRateBytesPerSec) {
            return { err("rate expects <bytes_per_sec within supported range>") };
        }
        const auto discarded = engine_.set_rate(dir, bps, now_ms);
        if (discard_ && !discarded.empty()) {
            discard_(discarded);
        }
        return { "OK" };
    }
    return { err("unknown model '" + model + "' (want loss|burst|delay|reorder|dup|rate)") };
}

std::vector<std::string> CommandHandler::handle(const std::string& line, double now_ms)
{
    if (!std::isfinite(now_ms)) {
        return { err("now_ms must be finite") };
    }
    const auto tok = tokenize(line);
    if (tok.empty()) {
        return { };
    }
    const std::string& cmd = tok[0];

    if (cmd == "stats" && tok.size() == 1) {
        return { engine_.stats_json(Direction::Down, now_ms), engine_.stats_json(Direction::Up, now_ms) };
    }
    if (cmd == "reset" && tok.size() == 1) {
        const auto discarded = engine_.reset();
        if (discard_ && !discarded.empty()) {
            discard_(discarded);
        }
        if (on_reset_) {
            on_reset_();
        }
        return { "OK" };
    }
    if (cmd == "clear") {
        Direction dir;
        if (tok.size() != 2 || !parse_dir(tok[1], dir)) {
            return { err("clear expects <down|up>") };
        }
        const auto discarded = engine_.clear(dir);
        if (discard_ && !discarded.empty()) {
            discard_(discarded);
        }
        if (on_clear_) {
            on_clear_(dir);
        }
        return { "OK" };
    }
    if (cmd == "set") {
        return handle_set(tok, now_ms);
    }
    if (cmd == "ramp") {
        // ramp <dir> delay <from_ms> <to_ms> <dur_s>
        Direction dir;
        double from = 0.0;
        double to = 0.0;
        double dur = 0.0;
        if (tok.size() != 6 || !parse_dir(tok[1], dir) || tok[2] != "delay" || !parse_double(tok[3], from)
            || !parse_double(tok[4], to) || !parse_double(tok[5], dur) || from < 0.0 || from > kMaxDelayMs
            || to < 0.0 || to > kMaxDelayMs || dur <= 0.0 || dur > kMaxRampDurationS) {
            return { err("ramp expects <down|up> delay <from_ms> <to_ms> <dur_s within supported ranges>") };
        }
        engine_.set_ramp(dir, from, to, dur, now_ms);
        return { "OK" };
    }
    return { err("unknown command '" + cmd + "' (want set|ramp|clear|stats|reset)") };
}

ControlServer::ControlServer(asio::io_context& io, CommandHandler& handler, const Clock& clock, std::uint16_t port)
    : acceptor_(io)
    , handler_(handler)
    , clock_(clock)
{
    acceptor_.open(asio::ip::tcp::v4());
    acceptor_.set_option(asio::socket_base::reuse_address(true));
    acceptor_.bind(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
    // listen backlog 也采用会话上限，避免 accept 不及时的连接在内核里无限排队。
    acceptor_.listen(static_cast<int>(kMaxControlSessions));
    accept_next();
}

std::uint16_t ControlServer::port() const
{
    return acceptor_.local_endpoint().port();
}

ControlServer::~ControlServer()
{
    for (const auto& weak : sessions_) {
        if (auto session = weak.lock()) {
            session->close();
        }
    }
}

void ControlServer::accept_next()
{
    acceptor_.async_accept([this](const asio::error_code& ec, asio::ip::tcp::socket socket) {
        if (ec) {
            return; // acceptor 析构/关闭时不再继续 accept
        }
        std::erase_if(sessions_, [](const std::weak_ptr<Session>& session) { return session.expired(); });
        if (sessions_.size() >= kMaxControlSessions) {
            // 不把拒绝回复也放入异步队列；直接关闭本次 socket，避免反向造成资源堆积。
            spdlog::debug("control session limit reached, rejecting connection");
            accept_next();
            return;
        }
        auto session = std::make_shared<Session>(std::move(socket));
        sessions_.push_back(session);
        session->start(handler_, clock_);
        accept_next();
    });
}

void ControlServer::Session::start(CommandHandler& handler_ref, const Clock& clock_ref)
{
    handler = &handler_ref;
    clock = &clock_ref;
    maybe_read();
}

void ControlServer::Session::close()
{
    if (closed) {
        return;
    }
    closed = true;
    asio::error_code ignored;
    socket.close(ignored);
    if (!writing) {
        out.clear();
        out_bytes = 0;
    }
    // writing 时 async_write 仍引用 out.front()；保留到完成/取消 handler 返回后再析构。
    input_size = 0;
    input_offset = 0;
    line.clear();
}

void ControlServer::Session::maybe_read()
{
    if (closed || reading) {
        return;
    }
    if (out_bytes >= kControlReplyHighWaterBytes) {
        read_paused = true; // 慢读者暂停命令处理；write 完成排空到低水位后再恢复
        return;
    }
    if (read_paused && out_bytes > kControlReplyLowWaterBytes) {
        return;
    }
    read_paused = false;
    if (input_offset < input_size) {
        process_input();
        return;
    }
    reading = true;
    auto self = shared_from_this();
    socket.async_read_some(asio::buffer(input),
        [this, self](const asio::error_code& ec, std::size_t n) {
            reading = false;
            if (ec || closed) {
                close();
                return;
            }
            input_size = n;
            input_offset = 0;
            process_input();
        });
}

void ControlServer::Session::process_input()
{
    while (input_offset < input_size && !closed) {
        const char ch = input[input_offset++];
        if (ch == '\n') {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.size() > kMaxControlLineBytes) {
                close();
                return;
            }
            auto command = std::move(line);
            line.clear();
            queue_replies(handler->handle(command, clock->now_ms()));
            if (closed) {
                return;
            }
            if (!writing && !out.empty()) {
                write_next();
            }
            if (out_bytes >= kControlReplyHighWaterBytes) {
                read_paused = true;
                return;
            }
        } else {
            // 正文最多 4096B；只额外容纳行尾的一个 CR，随后必须遇到 LF。
            if (line.size() > kMaxControlLineBytes) {
                close();
                return;
            }
            line.push_back(ch);
        }
    }
    input_size = 0;
    input_offset = 0;
    maybe_read();
}

void ControlServer::Session::queue_replies(const std::vector<std::string>& replies)
{
    for (const auto& reply : replies) {
        const std::size_t bytes = reply.size() + 1;
        if (bytes > kMaxControlReplyBytes - std::min(out_bytes, kMaxControlReplyBytes)) {
            close(); // 单条异常回复或防御性硬上限：拒绝而不是继续积累
            return;
        }
        out.push_back(reply + "\n");
        out_bytes += bytes;
    }
}

void ControlServer::Session::write_next()
{
    if (closed || out.empty()) {
        writing = false;
        return;
    }
    writing = true;
    auto self = shared_from_this();
    asio::async_write(socket, asio::buffer(out.front()),
        [this, self](const asio::error_code& ec, std::size_t) {
            if (ec || closed) {
                close();
                return;
            }
            out_bytes -= out.front().size();
            out.pop_front();
            if (!out.empty()) {
                write_next();
            } else {
                writing = false;
            }
            maybe_read(); // 每次写完成都检查低水位，不必等整批回复清空
        });
}

} // namespace aqua::impair