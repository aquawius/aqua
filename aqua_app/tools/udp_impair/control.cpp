#include "control.h"

#include <spdlog/spdlog.h>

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
    return res.ec == std::errc {} && res.ptr == last && std::isfinite(out);
}

bool parse_u64(const std::string& tok, std::uint64_t& out)
{
    const auto* first = tok.data();
    const auto* last = tok.data() + tok.size();
    const auto res = std::from_chars(first, last, out);
    return res.ec == std::errc {} && res.ptr == last;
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
        if (argc != 2 || !parse_double(tok[3], p) || p < 0.0 || p > 1.0 || !parse_double(tok[4], mean) || mean <= 0.0) {
            return { err("burst expects <p in [0,1]> <mean_ms > 0>") };
        }
        engine_.set_burst(dir, p, mean, now_ms);
        return { "OK" };
    }
    if (model == "delay") {
        double base = 0.0;
        double jitter = 0.0;
        if ((argc != 1 && argc != 2) || !parse_double(tok[3], base) || base < 0.0) {
            return { err("delay expects <base_ms >= 0> [jitter_ms >= 0]") };
        }
        if (argc == 2 && (!parse_double(tok[4], jitter) || jitter < 0.0)) {
            return { err("delay expects <base_ms >= 0> [jitter_ms >= 0]") };
        }
        engine_.set_delay(dir, base, jitter);
        return { "OK" };
    }
    if (model == "reorder") {
        std::uint64_t nth = 0;
        double hold = 0.0;
        if (argc != 2 || !parse_u64(tok[3], nth) || nth < 1 || !parse_double(tok[4], hold) || hold < 0.0) {
            return { err("reorder expects <every_nth >= 1> <hold_ms >= 0>") };
        }
        engine_.set_reorder(dir, nth, hold);
        return { "OK" };
    }
    if (model == "rate") {
        double bps = 0.0;
        if (argc != 1 || !parse_double(tok[3], bps) || bps <= 0.0) {
            return { err("rate expects <bytes_per_sec > 0>") };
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
        return {};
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
            || !parse_double(tok[4], to) || !parse_double(tok[5], dur) || dur <= 0.0) {
            return { err("ramp expects <down|up> delay <from_ms> <to_ms> <dur_s > 0>") };
        }
        engine_.set_ramp(dir, from, to, dur, now_ms);
        return { "OK" };
    }
    return { err("unknown command '" + cmd + "' (want set|ramp|clear|stats|reset)") };
}

ControlServer::ControlServer(asio::io_context& io, CommandHandler& handler, const Clock& clock, std::uint16_t port)
    : acceptor_(io, asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), port))
    , handler_(handler)
    , clock_(clock)
{
    accept_next();
}

std::uint16_t ControlServer::port() const
{
    return acceptor_.local_endpoint().port();
}

void ControlServer::accept_next()
{
    acceptor_.async_accept([this](const asio::error_code& ec, asio::ip::tcp::socket socket) {
        if (!ec) {
            auto session = std::make_shared<Session>(std::move(socket));
            session->start(handler_, clock_);
        }
        accept_next();
    });
}

void ControlServer::Session::start(CommandHandler& handler_ref, const Clock& clock_ref)
{
    handler = &handler_ref;
    clock = &clock_ref;
    read_next();
}

void ControlServer::Session::read_next()
{
    auto self = shared_from_this();
    asio::async_read_until(socket, buf, '\n',
        [this, self](const asio::error_code& ec, std::size_t) {
            if (ec) {
                return;
            }
            std::istream is(&buf);
            std::string line;
            std::getline(is, line);
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            auto replies = handler->handle(line, clock->now_ms());
            for (auto& r : replies) {
                out.push_back(r + "\n");
            }
            if (!writing && !out.empty()) {
                write_next();
            }
            read_next();
        });
}

void ControlServer::Session::write_next()
{
    if (out.empty()) {
        writing = false;
        return;
    }
    writing = true;
    auto self = shared_from_this();
    asio::async_write(socket, asio::buffer(out.front()),
        [this, self](const asio::error_code& ec, std::size_t) {
            if (ec) {
                return;
            }
            out.pop_front();
            write_next();
        });
}

} // namespace aqua::impair