#include "control.h"
#include "impair_engine.h"
#include "relay.h"

#include <asio.hpp>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#ifdef _WIN32
#include <mmsystem.h>
#endif

#include <charconv>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using namespace aqua::impair;

void print_help()
{
    std::puts(
        "aqua_udp_impair — UDP impairment proxy (adaptive-latency testbed)\n"
        "\n"
        "TEST ONLY: this tool injects artificial loss, delay, reordering, duplication and\n"
        "rate limits into a UDP audio path. It is not part of the product data path.\n"
        "\n"
        "Topology: client --UDP--> proxy:listen-port --UDP--> server:upstream-port (up)\n"
        "          client <--UDP-- proxy:listen-port <--UDP-- server:upstream-port (down)\n"
        "Run on the server host; client uses --udp-port-override <listen-port>.\n"
        "The real client endpoint is learned from the first up packet (single client).\n"
        "NOTE: --upstream-host must equal the server UDP socket's SOURCE address (its\n"
        "bind address); down packets are classified by sender == upstream endpoint.\n"
        "\n"
        "Usage: aqua_udp_impair --listen-port <port> --upstream-port <port> [options]\n"
        "  --listen-port <port>        UDP listen port (required)\n"
        "  --upstream-host <host>      server IPv4 host or name (default 127.0.0.1)\n"
        "  --upstream-port <port>      server UDP port (required)\n"
        "  --ctl-port <port>           localhost TCP control port (default listen-port+1)\n"
        "  --seed <u64>                deterministic PRNG seed (default 42)\n"
        "  --log-file <path>           write banner/stats to file instead of stdout\n"
        "  -h, --help                  this text\n"
        "\n"
        "Initial impairments (all optional; per direction, down=server->client):\n"
        "  --down-loss <p>             --up-loss <p>            Bernoulli loss, p in [0,1]\n"
        "  --down-burst <p> <mean_ms>  --up-burst ...           GE burst: bad duty=p, drop p in bad\n"
        "  --down-delay <base> [jit]   --up-delay ...           base + U[0,jitter] ms\n"
        "  --down-reorder <n> <hold>   --up-reorder ...         hold every n-th packet hold ms\n"
        "  --down-dup <p>              --up-dup <p>             duplicate with prob p\n"
        "  --down-rate <bytes_per_sec> --up-rate ...            token bucket (1s depth)\n"
        "\n"
        "Control protocol (TCP 127.0.0.1:ctl-port, one command per line):\n"
        "  set <down|up> loss <p> | burst <p> <mean_ms> | delay <base> [jitter]\n"
        "  set <down|up> reorder <nth> <hold_ms> | dup <p> | rate <bytes_per_sec>\n"
        "  ramp <down|up> delay <from_ms> <to_ms> <dur_s>\n"
        "  clear <down|up> | stats | reset\n"
        "Replies: OK / ERR <reason> (connection stays open); stats prints one JSON\n"
        "line per direction (down first). Stats also print every 1s.\n"
        "Example: printf 'set down loss 0.01\\n' | nc 127.0.0.1 53161\n"
        "\n"
        "Exit codes: 0 = success (help or clean shutdown), 1 = startup/runtime failure,\n"
        "2 = usage error.\n");
}

bool parse_double(std::string_view tok, double& out)
{
    const auto res = std::from_chars(tok.data(), tok.data() + tok.size(), out);
    return res.ec == std::errc {} && res.ptr == tok.data() + tok.size() && std::isfinite(out);
}

bool parse_u64(std::string_view tok, std::uint64_t& out)
{
    const auto res = std::from_chars(tok.data(), tok.data() + tok.size(), out);
    return res.ec == std::errc {} && res.ptr == tok.data() + tok.size();
}

struct Options {
    std::uint16_t listen_port = 0;
    bool have_listen = false;
    std::string upstream_host = "127.0.0.1";
    std::uint16_t upstream_port = 0;
    bool have_upstream = false;
    std::uint16_t ctl_port = 0;
    bool have_ctl = false;
    std::uint64_t seed = 42;
    std::string log_file;
    DirectionConfig initial[2];
    bool initial_burst[2] = { false, false };
    bool initial_reorder[2] = { false, false };
    bool initial_rate[2] = { false, false };
};

[[noreturn]] void fail(const std::string& msg)
{
    std::fprintf(stderr, "aqua_udp_impair: %s\n(try --help)\n", msg.c_str());
    std::exit(2);
}

Options parse_args(int argc, char** argv)
{
    Options opt;
    int i = 1;
    auto value = [&]() -> std::string_view {
        if (i + 1 >= argc) {
            fail(std::string("missing value for ") + argv[i]);
        }
        return argv[++i];
    };
    auto num = [&](std::string_view tok) -> double {
        double v = 0.0;
        if (!parse_double(tok, v)) {
            fail(std::string("bad number '") + std::string(tok) + "'");
        }
        return v;
    };
    auto port = [&](std::string_view tok) -> std::uint16_t {
        std::uint64_t v = 0;
        if (!parse_u64(tok, v) || v > 65535) {
            fail(std::string("bad port '") + std::string(tok) + "'");
        }
        return static_cast<std::uint16_t>(v);
    };
    auto prob = [&](std::string_view tok) -> double {
        const double v = num(tok);
        if (v < 0.0 || v > 1.0) {
            fail(std::string("probability out of [0,1]: '") + std::string(tok) + "'");
        }
        return v;
    };
    auto peek_num = [&](double& out) -> bool {
        if (i + 1 >= argc) {
            return false;
        }
        const std::string_view next = argv[i + 1];
        if (next.starts_with("-")) {
            return false;
        }
        if (!parse_double(next, out)) {
            return false;
        }
        ++i;
        return true;
    };

    for (; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "--help" || a == "-h") {
            print_help();
            std::exit(0);
        } else if (a == "--listen-port") {
            opt.listen_port = port(value());
            opt.have_listen = true;
        } else if (a == "--upstream-host") {
            opt.upstream_host = std::string(value());
        } else if (a == "--upstream-port") {
            opt.upstream_port = port(value());
            opt.have_upstream = true;
        } else if (a == "--ctl-port") {
            opt.ctl_port = port(value());
            opt.have_ctl = true;
        } else if (a == "--seed") {
            if (!parse_u64(value(), opt.seed)) {
                fail("bad --seed (want u64)");
            }
        } else if (a == "--log-file") {
            opt.log_file = std::string(value());
        } else if (a == "--down-loss" || a == "--up-loss") {
            const auto d = a == "--down-loss" ? 0 : 1;
            opt.initial[d].loss_p = prob(value());
        } else if (a == "--down-dup" || a == "--up-dup") {
            const auto d = a == "--down-dup" ? 0 : 1;
            opt.initial[d].dup_p = prob(value());
        } else if (a == "--down-burst" || a == "--up-burst") {
            const auto d = a == "--down-burst" ? 0 : 1;
            opt.initial[d].burst_p = prob(value());
            opt.initial[d].burst_mean_ms = num(value());
            if (opt.initial[d].burst_mean_ms <= 0.0 || opt.initial[d].burst_mean_ms > kMaxDelayMs) {
                fail("burst mean_ms outside supported range");
            }
            opt.initial_burst[d] = true;
        } else if (a == "--down-delay" || a == "--up-delay") {
            const auto d = a == "--down-delay" ? 0 : 1;
            opt.initial[d].delay_base_ms = num(value());
            double jitter = 0.0;
            if (peek_num(jitter)) {
                opt.initial[d].delay_jitter_ms = jitter;
            }
            if (opt.initial[d].delay_base_ms < 0.0 || opt.initial[d].delay_base_ms > kMaxDelayMs
                || opt.initial[d].delay_jitter_ms < 0.0
                || opt.initial[d].delay_jitter_ms > kMaxDelayMs - opt.initial[d].delay_base_ms) {
                fail("delay base + jitter outside supported range");
            }
        } else if (a == "--down-reorder" || a == "--up-reorder") {
            const auto d = a == "--down-reorder" ? 0 : 1;
            std::uint64_t nth = 0;
            if (!parse_u64(value(), nth) || nth < 1) {
                fail("reorder every_nth must be >= 1");
            }
            opt.initial[d].reorder_every_nth = nth;
            opt.initial[d].reorder_hold_ms = num(value());
            if (opt.initial[d].reorder_hold_ms < 0.0 || opt.initial[d].reorder_hold_ms > kMaxDelayMs) {
                fail("reorder hold_ms outside supported range");
            }
            opt.initial_reorder[d] = true;
        } else if (a == "--down-rate" || a == "--up-rate") {
            const auto d = a == "--down-rate" ? 0 : 1;
            opt.initial[d].rate_bytes_per_sec = num(value());
            if (opt.initial[d].rate_bytes_per_sec < kMinRateBytesPerSec
                || opt.initial[d].rate_bytes_per_sec > kMaxRateBytesPerSec) {
                fail("rate bytes_per_sec outside supported range");
            }
            opt.initial_rate[d] = true;
        } else {
            fail(std::string("unknown option '") + std::string(a) + "'");
        }
    }
    if (!opt.have_listen) {
        fail("--listen-port is required");
    }
    if (!opt.have_upstream) {
        fail("--upstream-port is required");
    }
    if (!opt.have_ctl) {
        if (opt.listen_port == 65535) {
            fail("--ctl-port required when --listen-port is 65535");
        }
        opt.ctl_port = static_cast<std::uint16_t>(opt.listen_port + 1);
    }
    return opt;
}

std::string config_summary(const DirectionConfig& c)
{
    std::string s;
    auto add = [&s](const std::string& part) {
        if (!s.empty()) {
            s += " ";
        }
        s += part;
    };
    if (c.loss_p > 0.0) {
        add(std::format("loss={}", c.loss_p));
    }
    if (c.burst) {
        add(std::format("burst(p={},mean_ms={})", c.burst_p, c.burst_mean_ms));
    }
    if (c.delay_base_ms > 0.0 || c.delay_jitter_ms > 0.0) {
        add(std::format("delay(base={},jitter={})", c.delay_base_ms, c.delay_jitter_ms));
    }
    if (c.reorder) {
        add(std::format("reorder(nth={},hold_ms={})", c.reorder_every_nth, c.reorder_hold_ms));
    }
    if (c.dup_p > 0.0) {
        add(std::format("dup={}", c.dup_p));
    }
    if (c.rate) {
        add(std::format("rate={}", c.rate_bytes_per_sec));
    }
    return s.empty() ? "none" : s;
}

} // namespace

int main(int argc, char** argv)
{
    const Options opt = parse_args(argc, argv);

#ifdef _WIN32
    // Windows 默认定时器 tick 15.6ms 会把 steady_timer 到期量化到整 tick（delay/ramp
    // 最多偏 15.6ms）；提到 1ms 分辨率保证损伤时延精度。进程退出时恢复。
    struct TimerResolution {
        TimerResolution() { ::timeBeginPeriod(1); }
        ~TimerResolution() { ::timeEndPeriod(1); }
    } timer_resolution;
#endif

    std::shared_ptr<spdlog::logger> logger;
    try {
        if (opt.log_file.empty()) {
            logger = spdlog::stdout_color_mt("impair");
        } else {
            logger = spdlog::basic_logger_mt("impair", opt.log_file);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "aqua_udp_impair: logger init failed: %s\n", e.what());
        return 1;
    }
    logger->set_pattern("%v");
    logger->flush_on(spdlog::level::info);
    spdlog::set_default_logger(logger);

    try {
        asio::io_context io;
        const Clock clock;

        asio::ip::udp::resolver resolver(io);
        const auto results = resolver.resolve(asio::ip::udp::v4(), opt.upstream_host,
            std::to_string(opt.upstream_port));
        const asio::ip::udp::endpoint upstream = *results.begin();

        ImpairEngine engine(opt.seed);
        const double now = clock.now_ms();
        for (std::size_t d = 0; d < 2; ++d) {
            const auto dir = static_cast<Direction>(d);
            const auto& c = opt.initial[d];
            engine.set_loss(dir, c.loss_p);
            engine.set_dup(dir, c.dup_p);
            if (opt.initial_burst[d]) {
                engine.set_burst(dir, c.burst_p, c.burst_mean_ms, now);
            }
            if (c.delay_base_ms > 0.0 || c.delay_jitter_ms > 0.0) {
                engine.set_delay(dir, c.delay_base_ms, c.delay_jitter_ms);
            }
            if (opt.initial_reorder[d]) {
                engine.set_reorder(dir, c.reorder_every_nth, c.reorder_hold_ms);
            }
            if (opt.initial_rate[d]) {
                engine.set_rate(dir, c.rate_bytes_per_sec, now);
            }
        }

        Relay relay(io, engine, clock, upstream, opt.listen_port);
        CommandHandler handler(engine,
            [&relay](const std::vector<std::uint64_t>& ids) { relay.discard(ids); },
            [&relay] { relay.clear_pending(); },
            [&relay](Direction dir) { relay.clear_direction(dir); });
        ControlServer control(io, handler, clock, opt.ctl_port);

        spdlog::info("aqua_udp_impair listen=0.0.0.0:{} upstream={}:{} ctl=127.0.0.1:{} seed={}",
            relay.listen_port(), upstream.address().to_string(), upstream.port(), control.port(), opt.seed);
        spdlog::info("initial down: {}", config_summary(engine.config(Direction::Down)));
        spdlog::info("initial up:   {}", config_summary(engine.config(Direction::Up)));

        auto stats_timer = std::make_shared<asio::steady_timer>(io);
        auto tick = std::make_shared<std::function<void(const asio::error_code&)>>();
        *tick = [&engine, &clock, stats_timer, tick](const asio::error_code& ec) {
            if (ec) {
                return;
            }
            spdlog::info("{}", engine.stats_json(Direction::Down, clock.now_ms()));
            spdlog::info("{}", engine.stats_json(Direction::Up, clock.now_ms()));
            stats_timer->expires_after(std::chrono::seconds(1));
            stats_timer->async_wait(*tick);
        };
        stats_timer->expires_after(std::chrono::seconds(1));
        stats_timer->async_wait(*tick);

        asio::signal_set signals(io, SIGINT, SIGTERM);
        signals.async_wait([&io](const asio::error_code&, int) { io.stop(); });

        io.run();
        spdlog::info("aqua_udp_impair stopped");
    } catch (const std::exception& e) {
        spdlog::error("fatal: {}", e.what());
        return 1;
    }
    return 0;
}