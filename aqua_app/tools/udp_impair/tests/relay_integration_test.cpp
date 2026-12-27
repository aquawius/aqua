#include "control.h"
#include "impair_engine.h"
#include "relay.h"

#include <gtest/gtest.h>

#include <asio.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cmath>
#include <limits>
#include <cstring>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <poll.h>
#endif

namespace {

using namespace aqua::impair;
using asio::ip::tcp;
using asio::ip::udp;
using namespace std::chrono_literals;

// 与 aqua_core/tests/net/io_thread.h 同款：work_guard 保活 + stop_callback 退出。
struct IoThread {
    explicit IoThread(asio::io_context& io)
        : thread([&io](std::stop_token st) {
            std::stop_callback cb(st, [&io] { io.stop(); });
            const auto guard = asio::make_work_guard(io);
            io.run();
        })
    {
    }

    std::jthread thread;
};

std::uint64_t json_u64(const std::string& line, const std::string& key)
{
    const auto pos = line.find("\"" + key + "\":");
    if (pos == std::string::npos) {
        return 0;
    }
    return std::strtoull(line.c_str() + pos + key.size() + 3, nullptr, 10);
}

// 阻塞 recv + SO_RCVTIMEO：包到即醒。不用 non_blocking+sleep 轮询——Windows 默认定时器
// 粒度 15.6ms 会把 sleep_for(1ms) 量化成整 tick，空载延迟测量会被轮询粒度污染。
template <typename Socket>
void set_recv_timeout(Socket& s, unsigned ms)
{
#ifdef _WIN32
    const DWORD tv = ms;
    ::setsockopt(s.native_handle(), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
    const timeval tv { static_cast<long>(ms / 1000), static_cast<long>((ms % 1000) * 1000) };
    ::setsockopt(s.native_handle(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
}

#ifndef _WIN32
// Asio 在 Linux 上把阻塞 recv 的 EAGAIN 当作 would_block 并无限 poll，从而绕过
// SO_RCVTIMEO；Linux 测试用显式 poll 等可读后再做阻塞 recv，保持 Windows 路径不变。
template <typename Socket>
bool wait_socket_readable(Socket& s, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        if (remaining <= 0) {
            // Still poll once with 0 to catch data that arrived at the deadline.
            if (now > deadline) return false;
        }
        pollfd pfd { };
        pfd.fd = s.native_handle();
        pfd.events = POLLIN;
        const int timeout_ms = remaining <= 0
            ? 0
            : (remaining > INT_MAX ? INT_MAX : static_cast<int>(remaining));
        const int result = ::poll(&pfd, 1, timeout_ms);
        if (result > 0) return true;
        if (result == 0) return false;
        if (result < 0 && errno == EINTR) continue;
        return false;
    }
}
#endif

TEST(RelayTimingTest, ExtremeFiniteDurationsSaturateWithoutChronoOverflow)
{
    const double huge = std::numeric_limits<double>::max();
    EXPECT_EQ(ms_to_timer_duration(huge), kMaxTimerDuration);
    EXPECT_EQ(ms_to_timer_duration(std::numeric_limits<double>::infinity()), kMaxTimerDuration);
    EXPECT_EQ(ms_to_timer_duration(std::numeric_limits<double>::quiet_NaN()),
        std::chrono::steady_clock::duration::zero());
    EXPECT_EQ(ms_to_timer_duration(-1.0), std::chrono::steady_clock::duration::zero());
    EXPECT_EQ(ms_to_timer_duration(1.25),
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double, std::milli>(1.25)));
}

struct ProxyFixture : ::testing::Test {
    asio::io_context io;
    Clock clock;
    ImpairEngine engine { 42 };
    udp::socket client { io, udp::endpoint(asio::ip::make_address("127.0.0.1"), 0) };
    udp::socket server { io, udp::endpoint(asio::ip::make_address("127.0.0.1"), 0) };
    Relay relay { io, engine, clock, server.local_endpoint(), 0 };
    CommandHandler handler { engine,
        [this](const std::vector<std::uint64_t>& ids) { relay.discard(ids); },
        [this] { relay.clear_pending(); },
        [this](Direction dir) { relay.clear_direction(dir); } };
    ControlServer ctl { io, handler, clock, 0 };
    std::optional<tcp::socket> ctl_socket;
    IoThread thread { io };

    udp::endpoint proxy_addr() const
    {
        return udp::endpoint(asio::ip::make_address("127.0.0.1"), relay.listen_port());
    }

    void send_udp(udp::socket& s, const udp::endpoint& dest, const std::vector<std::uint8_t>& payload)
    {
        asio::error_code ec;
        s.send_to(asio::buffer(payload), dest, 0, ec);
        ASSERT_FALSE(ec) << ec.message();
    }

    std::optional<std::vector<std::uint8_t>> recv_udp(udp::socket& s, std::chrono::milliseconds timeout,
        udp::endpoint* from = nullptr)
    {
        s.non_blocking(false);
        set_recv_timeout(s, static_cast<unsigned>(timeout.count()));
#ifndef _WIN32
        if (!wait_socket_readable(s, timeout)) {
            return std::nullopt;
        }
#endif
        std::array<std::uint8_t, 65536> buf { };
        udp::endpoint sender;
        asio::error_code ec;
        const std::size_t n = s.receive_from(asio::buffer(buf), sender, 0, ec);
        if (!ec) {
            if (from != nullptr) {
                *from = sender;
            }
            return std::vector<std::uint8_t>(buf.begin(), buf.begin() + n);
        }
        return std::nullopt;
    }

    // 收包直到 quiet 静默期无包（判定一批收完），总时限兜底防挂死。
    std::uint64_t drain_count(udp::socket& s, std::chrono::milliseconds quiet = 300ms)
    {
        std::uint64_t count = 0;
        const auto hard_deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < hard_deadline) {
            if (!recv_udp(s, quiet)) {
                break;
            }
            ++count;
        }
        return count;
    }

    std::vector<std::string> ctl_cmd(const std::string& line, std::size_t expected_lines)
    {
        if (!ctl_socket) {
            ctl_socket.emplace(io);
            ctl_socket->connect(tcp::endpoint(asio::ip::make_address("127.0.0.1"), ctl.port()));
        }
        auto& s = *ctl_socket;
        asio::error_code ec;
        asio::write(s, asio::buffer(line + "\n"), ec);
        if (ec) {
            return { };
        }
        set_recv_timeout(s, 3000);
        std::string acc;
        while (std::count(acc.begin(), acc.end(), '\n') < static_cast<long long>(expected_lines)) {
#ifndef _WIN32
            if (!wait_socket_readable(s, 3000ms)) {
                break;
            }
#endif
            std::array<char, 4096> buf { };
            ec.clear();
            const std::size_t n = s.read_some(asio::buffer(buf), ec);
            if (ec) {
                break;
            }
            acc.append(buf.data(), n);
        }
        std::vector<std::string> lines;
        std::size_t start = 0;
        while (start < acc.size()) {
            const auto nl = acc.find('\n', start);
            if (nl == std::string::npos) {
                break;
            }
            lines.push_back(acc.substr(start, nl - start));
            start = nl + 1;
        }
        return lines;
    }

    std::string stats_line(const std::string& dir)
    {
        const auto lines = ctl_cmd("stats", 2);
        EXPECT_EQ(lines.size(), 2u);
        for (const auto& l : lines) {
            if (l.find("\"dir\":\"" + dir + "\"") != std::string::npos) {
                return l;
            }
        }
        return { };
    }

    bool wait_stat_ge(const std::string& dir, const std::string& key,
        std::uint64_t target, std::chrono::milliseconds timeout = 5s)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (json_u64(stats_line(dir), key) >= target) {
                return true;
            }
            std::this_thread::sleep_for(5ms);
        }
        return false;
    }

    bool wait_rx(const std::string& dir, std::uint64_t target, std::chrono::milliseconds timeout = 5s)
    {
        return wait_stat_ge(dir, "rx", target, timeout);
    }

    // 建立 client endpoint 学习：client 发一个上行包，server 收到并记住代理源地址。
    udp::endpoint learn_client()
    {
        send_udp(client, proxy_addr(), { 0xAA });
        udp::endpoint proxy_as_seen_by_server;
        const auto got = recv_udp(server, 2s, &proxy_as_seen_by_server);
        EXPECT_TRUE(got.has_value());
        return proxy_as_seen_by_server;
    }

    std::vector<std::uint8_t> payload(std::uint64_t seq)
    {
        std::vector<std::uint8_t> p(100);
        std::memcpy(p.data(), &seq, sizeof(seq));
        return p;
    }
};

TEST_F(ProxyFixture, ForwardBothDirectionsAndLearn)
{
    udp::endpoint relay_src;
    for (std::uint64_t i = 1; i <= 20; ++i) {
        send_udp(client, proxy_addr(), payload(i));
        const auto got = recv_udp(server, 2s, &relay_src);
        ASSERT_TRUE(got.has_value()) << "up packet " << i;
        EXPECT_EQ(*got, payload(i));
    }
    for (std::uint64_t i = 1; i <= 20; ++i) {
        send_udp(server, relay_src, payload(1000 + i));
        const auto got = recv_udp(client, 2s);
        ASSERT_TRUE(got.has_value()) << "down packet " << i;
        EXPECT_EQ(*got, payload(1000 + i));
    }
    const auto down = stats_line("down");
    const auto up = stats_line("up");
    EXPECT_EQ(json_u64(down, "rx"), 20u);
    EXPECT_EQ(json_u64(down, "tx"), 20u);
    EXPECT_EQ(json_u64(up, "rx"), 20u);
    EXPECT_EQ(json_u64(up, "tx"), 20u);
    EXPECT_EQ(json_u64(down, "drop_loss"), 0u);
}

TEST_F(ProxyFixture, LossAllThenClearRecovers)
{
    const auto relay_src = learn_client();
    ASSERT_EQ(ctl_cmd("set down loss 1", 1), std::vector<std::string> { "OK" });
    for (std::uint64_t i = 1; i <= 10; ++i) {
        send_udp(server, relay_src, payload(i));
    }
    EXPECT_EQ(drain_count(client), 0u);
    const auto down = stats_line("down");
    EXPECT_EQ(json_u64(down, "rx"), 10u);
    EXPECT_EQ(json_u64(down, "drop_loss"), 10u);
    EXPECT_EQ(json_u64(down, "tx"), 0u);

    ASSERT_EQ(ctl_cmd("clear down", 1), std::vector<std::string> { "OK" });
    for (std::uint64_t i = 1; i <= 10; ++i) {
        send_udp(server, relay_src, payload(i));
    }
    EXPECT_EQ(drain_count(client), 10u);
}

TEST_F(ProxyFixture, LossHalfMatchesStats)
{
    const auto relay_src = learn_client();
    ASSERT_EQ(ctl_cmd("set down loss 0.5", 1), std::vector<std::string> { "OK" });
    for (std::uint64_t i = 1; i <= 200; ++i) {
        send_udp(server, relay_src, payload(i));
    }
    const std::uint64_t received = drain_count(client);
    const auto down = stats_line("down");
    const auto drops = json_u64(down, "drop_loss");
    const auto tx = json_u64(down, "tx");
    EXPECT_EQ(json_u64(down, "rx"), 200u);
    EXPECT_EQ(drops + tx, 200u);
    EXPECT_EQ(received, tx);
    EXPECT_GE(received, 70u);
    EXPECT_LE(received, 130u);
}

TEST_F(ProxyFixture, DelayAppliedToDownstream)
{
    const auto relay_src = learn_client();
    ASSERT_EQ(ctl_cmd("set down delay 30", 1), std::vector<std::string> { "OK" });
    const auto t0 = std::chrono::steady_clock::now();
    send_udp(server, relay_src, payload(1));
    const auto got = recv_udp(client, 2s);
    const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    ASSERT_TRUE(got.has_value());
    EXPECT_GE(elapsed, 25.0);
    EXPECT_LE(elapsed, 1000.0);
}

TEST_F(ProxyFixture, IdleLatencyUnderOneMs)
{
    const auto relay_src = learn_client();
    for (int i = 0; i < 10; ++i) {
        send_udp(server, relay_src, payload(static_cast<std::uint64_t>(i)));
        ASSERT_TRUE(recv_udp(client, 2s).has_value());
    }
    std::vector<double> samples;
    for (int i = 0; i < 50; ++i) {
        const auto t0 = std::chrono::steady_clock::now().time_since_epoch().count();
        std::vector<std::uint8_t> p(8);
        std::memcpy(p.data(), &t0, sizeof(t0));
        send_udp(server, relay_src, p);
        const auto got = recv_udp(client, 2s);
        ASSERT_TRUE(got.has_value());
        ASSERT_EQ(got->size(), 8u);
        std::int64_t sent_ns = 0;
        std::memcpy(&sent_ns, got->data(), sizeof(sent_ns));
        const double delta_ms = static_cast<double>(std::chrono::steady_clock::now().time_since_epoch().count() - sent_ns) / 1e6;
        samples.push_back(delta_ms);
        std::this_thread::sleep_for(2ms);
    }
    std::sort(samples.begin(), samples.end());
    EXPECT_LT(samples[samples.size() / 2], 1.0);
}

TEST_F(ProxyFixture, ResetZeroesCountersAndRelearns)
{
    auto relay_src = learn_client();
    send_udp(server, relay_src, payload(1));
    ASSERT_TRUE(recv_udp(client, 2s).has_value());
    ASSERT_EQ(ctl_cmd("reset", 1), std::vector<std::string> { "OK" });
    const auto down = stats_line("down");
    EXPECT_EQ(json_u64(down, "rx"), 0u);
    EXPECT_EQ(json_u64(down, "tx"), 0u);

    // reset 后 client endpoint 需重新学习：下行先到会被丢，上行触发重学。
    send_udp(server, relay_src, payload(2));
    EXPECT_FALSE(recv_udp(client, 200ms).has_value());
    relay_src = learn_client();
    send_udp(server, relay_src, payload(3));
    EXPECT_TRUE(recv_udp(client, 2s).has_value());
}

TEST_F(ProxyFixture, NonFiniteControlParametersReturnErrAndKeepConnectionUsable)
{
    const auto relay_src = learn_client();
    const std::vector<std::string> commands {
        "set down loss nan", "set up dup -inf", "set down burst inf 10",
        "set down burst 0.5 nan", "set down delay nan", "set down delay 10 -inf",
        "set down reorder 2 inf", "set up rate nan", "ramp down delay nan 10 1",
        "ramp down delay 0 inf 1", "ramp down delay 0 10 nan"
    };
    for (const auto& command : commands) {
        SCOPED_TRACE(command);
        const auto reply = ctl_cmd(command, 1);
        ASSERT_EQ(reply.size(), 1u);
        EXPECT_EQ(reply[0].rfind("ERR ", 0), 0u);
    }
    EXPECT_EQ(ctl_cmd("set down loss 0", 1), std::vector<std::string> { "OK" });
    send_udp(server, relay_src, payload(1));
    EXPECT_TRUE(recv_udp(client, 2s).has_value());
}

TEST_F(ProxyFixture, ClearCancelsDelayedSendAndKeepsOtherDirectionAlive)
{
    auto relay_src = learn_client();
    ASSERT_EQ(ctl_cmd("set down delay 200", 1), std::vector<std::string> { "OK" });
    send_udp(server, relay_src, payload(1));
    // UDP 收包与 TCP stats 查询是 io 线程上的两个独立事件：必须等 relay 真正
    // 处理完该包（delayed 计数更新）再 clear，否则 ASan/慢机下会先读到 0。
    ASSERT_TRUE(wait_stat_ge("down", "delayed", 1u)) << stats_line("down");
    ASSERT_EQ(ctl_cmd("clear down", 1), std::vector<std::string> { "OK" });

    // 等过原 due time；clear 后旧下行包既不能到达，也不能增加 tx。
    EXPECT_FALSE(recv_udp(client, 350ms).has_value());
    const auto down = stats_line("down");
    EXPECT_EQ(json_u64(down, "rx"), 1u);
    EXPECT_EQ(json_u64(down, "tx"), 0u);

    // clear down 不应取消上行延迟发送。
    ASSERT_EQ(ctl_cmd("set up delay 30", 1), std::vector<std::string> { "OK" });
    send_udp(client, proxy_addr(), payload(2));
    EXPECT_TRUE(recv_udp(server, 2s).has_value());
}

TEST_F(ProxyFixture, ExtremeFiniteControlDurationsAreRejected)
{
    const auto relay_src = learn_client();
    for (const auto& command : { "set down delay 1e308", "set down delay 60000 1",
             "set down reorder 2 1e308", "set down rate 1e308", "set down rate 5e-324",
             "ramp down delay 0 1e308 1", "ramp down delay 0 60000 1e308" }) {
        const auto reply = ctl_cmd(command, 1);
        ASSERT_EQ(reply.size(), 1u) << command;
        EXPECT_EQ(reply[0].rfind("ERR ", 0), 0u) << command;
    }
    ASSERT_EQ(ctl_cmd("set down delay 60000", 1), std::vector<std::string> { "OK" });
    send_udp(server, relay_src, payload(1));
    ASSERT_TRUE(wait_stat_ge("down", "delayed", 1u)) << stats_line("down");
    const auto down = stats_line("down");
    EXPECT_EQ(json_u64(down, "delayed"), 1u);
    EXPECT_NE(down.find(R"("delay_cur_ms":60000.000)"), std::string::npos);
    EXPECT_FALSE(recv_udp(client, 50ms).has_value());
    ASSERT_EQ(ctl_cmd("clear down", 1), std::vector<std::string> { "OK" });
}

TEST_F(ProxyFixture, DelayedPacketCountIsBoundedAndOverflowIsCounted)
{
    const auto relay_src = learn_client();
    ASSERT_EQ(ctl_cmd("set down delay 60000", 1), std::vector<std::string> { "OK" });
    constexpr std::uint64_t count = kMaxPendingPacketsPerDirection + 1;
    constexpr std::uint64_t batch = 64;
    for (std::uint64_t first = 1; first <= count; first += batch) {
        const std::uint64_t last = std::min(count, first + batch - 1);
        for (std::uint64_t i = first; i <= last; ++i) {
            send_udp(server, relay_src, payload(i));
        }
        ASSERT_TRUE(wait_rx("down", last));
    }
    const auto down = stats_line("down");
    EXPECT_EQ(json_u64(down, "rx"), count);
    EXPECT_EQ(json_u64(down, "delayed"), count);
    EXPECT_EQ(json_u64(down, "drop_rate"), 1u);
    EXPECT_EQ(json_u64(down, "tx"), 0u);
    ASSERT_EQ(ctl_cmd("clear down", 1), std::vector<std::string> { "OK" });
    send_udp(server, relay_src, payload(count + 1));
    ASSERT_TRUE(wait_rx("down", count + 1));
    EXPECT_EQ(json_u64(stats_line("down"), "drop_rate"), 1u); // 容量记账已释放
}

TEST_F(ProxyFixture, DelayedPayloadBytesAreBounded)
{
    const auto relay_src = learn_client();
    ASSERT_EQ(ctl_cmd("set down delay 60000", 1), std::vector<std::string> { "OK" });
    constexpr std::size_t packet_size = 65507; // IPv4 UDP payload 上界
    constexpr std::size_t accepted = kMaxPendingBytesPerDirection / packet_size;
    const std::vector<std::uint8_t> large(packet_size, 0xA5);
    for (std::size_t i = 1; i <= accepted + 1; ++i) {
        send_udp(server, relay_src, large);
        ASSERT_TRUE(wait_rx("down", i));
    }
    const auto down = stats_line("down");
    EXPECT_EQ(json_u64(down, "rx"), accepted + 1);
    EXPECT_EQ(json_u64(down, "delayed"), accepted + 1);
    EXPECT_EQ(json_u64(down, "drop_rate"), 1u);
    EXPECT_EQ(json_u64(down, "tx"), 0u);
    ASSERT_EQ(ctl_cmd("clear down", 1), std::vector<std::string> { "OK" });
}

TEST_F(ProxyFixture, ResetCancelsDelayedSendAcrossRelearn)
{
    auto relay_src = learn_client();
    ASSERT_EQ(ctl_cmd("set down delay 200", 1), std::vector<std::string> { "OK" });
    send_udp(server, relay_src, payload(1));
    ASSERT_TRUE(wait_stat_ge("down", "delayed", 1u)) << stats_line("down");
    EXPECT_EQ(json_u64(stats_line("down"), "delayed"), 1u);
    ASSERT_EQ(ctl_cmd("reset", 1), std::vector<std::string> { "OK" });

    // 在旧 timer due 前重新学习 client，排除“未学习 client 天然丢弃”的假阳性。
    relay_src = learn_client();
    send_udp(server, relay_src, payload(2));
    const auto got = recv_udp(client, 2s);
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(*got, payload(2));
    EXPECT_FALSE(recv_udp(client, 350ms).has_value());
    const auto down = stats_line("down");
    EXPECT_EQ(json_u64(down, "rx"), 1u);
    EXPECT_EQ(json_u64(down, "tx"), 1u);
}

} // namespace