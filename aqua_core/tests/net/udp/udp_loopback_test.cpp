#include "aqua/config/network_config.h"
#include "aqua/net/udp/network_frame.h"
#include "aqua/net/udp/udp_client.h"
#include "aqua/net/udp/udp_transport.h"

#include "support/io_thread.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using aqua::net::UdpTransport;
using aqua::test::IoThread;

std::vector<std::byte> bytes(std::initializer_list<unsigned char> values)
{
    std::vector<std::byte> out;
    out.reserve(values.size());
    for (const auto value : values) {
        out.push_back(static_cast<std::byte>(value));
    }
    return out;
}

// UdpClient::stop() 返回前必须排空已进入的 FrameHandler；共享 State 只避免
// UAF，不能证明调用方的 observer/store 在 stop 后已经静止。
TEST(UdpClientStopTest, StopWaitsForAdmittedFrameHandler)
{
    asio::io_context io;
    aqua::net::UdpClient receiver(io);
    UdpTransport sender(io);
    ASSERT_TRUE(sender.bind("127.0.0.1", 0).has_value());
    ASSERT_TRUE(receiver.set_remote("127.0.0.1", sender.local_endpoint().port()).has_value());
    ASSERT_TRUE(sender.set_remote(asio::ip::udp::endpoint(
                                      asio::ip::address_v4::loopback(), receiver.local_endpoint().port()))
            .has_value());

    std::promise<void> entered;
    auto entered_future = entered.get_future();
    std::promise<void> release;
    auto release_future = release.get_future().share();
    ASSERT_TRUE(receiver.start_heartbeat(0x12345678, 1h,
        [](std::uint32_t) { }));
    // Audio 只接受已通过 HeartbeatAck 学到的 endpoint；回一个 ACK 建立关联。
    std::atomic<bool> acked { false };
    ASSERT_TRUE(sender.start_receive([&acked, &sender](const auto&, std::span<const std::byte> data) {
                          const auto frame = aqua::net::NetworkFrame::decode(data);
                          if (frame && frame->type() == aqua::net::PacketType::Heartbeat && !acked.exchange(true)) {
                              sender.send(aqua::net::NetworkFrame::heartbeat_ack(frame->session_id()).encode());
                          }
                      })
            .has_value());
    ASSERT_TRUE(receiver.start_receive(4,
                            [&entered, release_future](std::uint64_t, std::uint64_t, std::uint32_t,
                                std::uint32_t, std::span<const std::byte>) {
                                entered.set_value();
                                release_future.wait();
                            })
            .has_value());
    IoThread thread(io);
    const auto ack_deadline = std::chrono::steady_clock::now() + 3s;
    while (receiver.heartbeat_ack_count() == 0 && std::chrono::steady_clock::now() < ack_deadline) {
        std::this_thread::sleep_for(1ms);
    }
    ASSERT_GT(receiver.heartbeat_ack_count(), 0u);

    const auto wire = aqua::net::NetworkFrame::audio(0, 0, 0x12345678,
        std::span<const std::byte>(reinterpret_cast<const std::byte*>("abcd"), 4))
                          .encode();
    sender.send(std::span<const std::byte>(wire));
    ASSERT_EQ(entered_future.wait_for(3s), std::future_status::ready);

    auto stopping = std::async(std::launch::async, [&receiver] { receiver.stop(); });
    struct ReleaseGuard {
        std::promise<void>& promise;
        ~ReleaseGuard()
        {
            try {
                promise.set_value();
            } catch (...) {
            }
        }
    } release_guard { release };

    const auto gate_deadline = std::chrono::steady_clock::now() + 1s;
    while (receiver.test_receive_gate_allows_receive()
        && std::chrono::steady_clock::now() < gate_deadline) {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_FALSE(receiver.test_receive_gate_allows_receive())
        << "stop must close the receive gate before waiting for the handler";
    EXPECT_EQ(stopping.wait_for(0ms), std::future_status::timeout)
        << "an admitted blocked handler must keep stop waiting";

    release.set_value();
    const auto stopped = stopping.wait_for(3s);
    EXPECT_EQ(stopped, std::future_status::ready);
    if (stopped == std::future_status::ready) {
        stopping.get();
    }
    EXPECT_EQ(receiver.audio_frames_accepted(), 1u);

    sender.send(std::span<const std::byte>(wire));
    std::this_thread::sleep_for(30ms);
    EXPECT_EQ(receiver.audio_frames_accepted(), 1u);
}

TEST(UdpLoopbackTest, StartReceiveBeforeOpenFails)
{
    asio::io_context io;
    UdpTransport client(io);

    EXPECT_FALSE(client.start_receive([](const auto&, std::span<const std::byte>) { }));
    EXPECT_FALSE(client.is_open());
}

TEST(UdpLoopbackTest, ServerClientRoundTripIPv4)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());
    const auto server_ep = server.local_endpoint();
    ASSERT_TRUE(server_ep.address().is_v4());
    ASSERT_NE(server_ep.port(), 0);

    UdpTransport client(io);
    ASSERT_TRUE(client.set_remote(server_ep));

    const auto payload = bytes({ 0x01, 0x02, 0x7f, 0xff });
    std::promise<std::vector<std::byte>> received;
    auto future = received.get_future();
    std::atomic<bool> completed { false };

    ASSERT_TRUE(server.start_receive([&](const auto& sender, const auto data) {
        if (completed.exchange(true)) {
            return;
        }
        // 客户端绑定 0.0.0.0（通配），其本地 endpoint 地址不是真实来源地址；
        // 环回场景下 sender 一定是 loopback，端口即客户端实际使用的端口。
        EXPECT_TRUE(sender.address().is_loopback());
        EXPECT_EQ(sender.port(), client.local_endpoint().port());
        received.set_value(std::vector<std::byte>(data.begin(), data.end()));
    }));

    IoThread thread(io);
    client.send(payload);

    ASSERT_EQ(future.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(future.get(), payload);

    const auto stats = server.stats();
    EXPECT_EQ(stats.rx_packets, 1u);
    EXPECT_EQ(stats.rx_bytes, payload.size());
}

TEST(UdpLoopbackTest, ServerClientRoundTripIPv6)
{
    asio::io_context io;
    UdpTransport server(io);
    if (!server.bind("::1", 0).has_value()) {
        GTEST_SKIP() << "IPv6 loopback is unavailable on this host";
    }

    const auto server_ep = server.local_endpoint();
    ASSERT_TRUE(server_ep.address().is_v6());
    ASSERT_NE(server_ep.port(), 0);

    UdpTransport client(io);
    ASSERT_TRUE(client.set_remote(server_ep));
    ASSERT_TRUE(client.local_endpoint().address().is_v6());

    const auto payload = bytes({ 0x11, 0x22, 0x33, 0x44 });
    std::promise<std::vector<std::byte>> received;
    auto future = received.get_future();

    ASSERT_TRUE(server.start_receive([&](const auto&, const auto data) {
        received.set_value(std::vector<std::byte>(data.begin(), data.end()));
    }));

    IoThread thread(io);
    client.send(payload);

    ASSERT_EQ(future.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(future.get(), payload);
}

TEST(UdpLoopbackTest, SharedPayloadCanBeSentToMultipleClients)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());

    UdpTransport first(io);
    UdpTransport second(io);
    ASSERT_TRUE(first.set_remote(server.local_endpoint()));
    ASSERT_TRUE(second.set_remote(server.local_endpoint()));

    constexpr std::size_t expected = 2;
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::vector<std::byte>> received;

    ASSERT_TRUE(server.start_receive([&](const auto&, const auto data) {
        {
            std::lock_guard lock(mutex);
            received.emplace_back(data.begin(), data.end());
        }
        cv.notify_one();
    }));

    auto shared = std::make_shared<const std::vector<std::byte>>(
        bytes({ 0xaa, 0xbb, 0xcc }));

    IoThread thread(io);
    first.send_shared(shared);
    second.send_shared(shared);

    std::unique_lock lock(mutex);
    ASSERT_TRUE(cv.wait_for(lock, 2s, [&] { return received.size() >= expected; }));
    ASSERT_EQ(received.size(), expected);
    EXPECT_EQ(received[0], *shared);
    EXPECT_EQ(received[1], *shared);
}

TEST(UdpLoopbackTest, DuplicateStartReceiveIsIgnored)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());

    std::atomic<unsigned> first_calls { 0 };
    std::atomic<unsigned> second_calls { 0 };
    ASSERT_TRUE(server.start_receive([&](const auto&, const auto) { ++first_calls; }));
    ASSERT_TRUE(server.start_receive([&](const auto&, const auto) { ++second_calls; }));

    UdpTransport client(io);
    ASSERT_TRUE(client.set_remote(server.local_endpoint()));

    // 第一个 handler 独占接收；第二个 handler 永远不得替换它。
    IoThread thread(io);
    client.send(std::vector<std::byte> { std::byte { 0x01 } });
    std::this_thread::sleep_for(100ms);

    EXPECT_GE(first_calls.load(), 1u);
    EXPECT_EQ(second_calls.load(), 0u);
}

TEST(UdpLoopbackTest, ConcurrentStartReceiveSelectsExactlyOneHandler)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());

    std::atomic<unsigned> calls { 0 };
    std::jthread first([&] {
        (void)server.start_receive([&](const auto&, const auto) { calls.fetch_add(1, std::memory_order_relaxed); });
    });
    std::jthread second([&] {
        (void)server.start_receive([&](const auto&, const auto) { calls.fetch_add(1, std::memory_order_relaxed); });
    });
    first.join();
    second.join();

    UdpTransport client(io);
    ASSERT_TRUE(client.set_remote(server.local_endpoint()));
    aqua::test::IoThread thread(io);
    client.send(std::vector<std::byte> { std::byte { 0xA5 } });

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (calls.load(std::memory_order_relaxed) == 0
        && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(calls.load(std::memory_order_relaxed), 1u);
}

TEST(UdpLoopbackTest, StatisticsTrackTransmitAndReceive)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());
    UdpTransport client(io);
    ASSERT_TRUE(client.set_remote(server.local_endpoint()));

    std::promise<void> received;
    auto future = received.get_future();
    ASSERT_TRUE(server.start_receive([&](const auto&, const auto) { received.set_value(); }));

    const auto payload = bytes({ 1, 2, 3, 4, 5 });
    IoThread thread(io);
    client.send(payload);

    ASSERT_EQ(future.wait_for(2s), std::future_status::ready);

    const auto server_stats = server.stats();
    EXPECT_EQ(server_stats.rx_packets, 1u);
    EXPECT_EQ(server_stats.rx_bytes, payload.size());

    // 发送完成回调在 strand 上异步执行，可能晚于对端收包；轮询等待统计就绪。
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (client.stats().tx_packets == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    const auto client_stats = client.stats();
    EXPECT_EQ(client_stats.tx_packets, 1u);
    EXPECT_EQ(client_stats.tx_bytes, payload.size());
}

TEST(UdpLoopbackTest, StopIsIdempotentAndPreventsFurtherWork)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());
    ASSERT_TRUE(server.is_open());

    ASSERT_TRUE(server.start_receive([](const auto&, const auto) { }));
    server.stop();
    server.stop();

    EXPECT_FALSE(server.is_open());
    EXPECT_FALSE(server.start_receive([](const auto&, const auto) { }));
}

TEST(UdpLoopbackTest, ClientRejectsZeroPortAndMissingRemote)
{
    asio::io_context io;
    UdpTransport client(io);
    EXPECT_FALSE(client.set_remote("127.0.0.1", 0));
    EXPECT_FALSE(client.has_remote());

    const std::byte value { 0x42 };
    client.send(std::span<const std::byte>(&value, 1));
    SUCCEED(); // 未设置远端时发送必须是安全的空操作。
}

TEST(UdpLoopbackTest, ClientAutomaticallySelectsIPv6Socket)
{
    asio::io_context io;
    UdpTransport client(io);
    if (!client.set_remote("::1", 9)) {
        GTEST_SKIP() << "IPv6 loopback is unavailable on this host";
    }

    ASSERT_TRUE(client.is_open());
    EXPECT_TRUE(client.local_endpoint().address().is_v6());
    EXPECT_TRUE(client.remote_endpoint().address().is_v6());
}

TEST(UdpLoopbackTest, ClientRejectsChangingAddressFamilyAfterOpen)
{
    asio::io_context io;
    UdpTransport client(io);
    ASSERT_TRUE(client.open());
    ASSERT_TRUE(client.local_endpoint().address().is_v4());

    EXPECT_FALSE(client.set_remote(asio::ip::udp::endpoint(
        asio::ip::make_address("::1"), 9999)));
}

TEST(UdpLoopbackTest, TransportRejectsV4MappedLiteralOnBind)
{
    // ::ffff:127.0.0.1 归一化后算 v4，文本形态却是 v6：原样交给套接字层会开出一条
    // AF_INET6 + v6_only 的 socket（"名义 v4 绑定、实际 v6 socket"），与"一个 socket
    // 一族 / ::ffff: 不进入系统"直接冲突。本类是最底层的公共 API，必须自己拒绝 ——
    // 只靠 effective_family 判定是不够的（它会把这里判成 V4 并放行）。
    asio::io_context io;
    UdpTransport transport(io);
    const auto bound = transport.bind("::ffff:127.0.0.1", 0);
    ASSERT_FALSE(bound.has_value());
    EXPECT_EQ(bound.error(), aqua::net::NetError::InvalidEndpoint);
    EXPECT_FALSE(transport.is_open());
}

TEST(UdpLoopbackTest, TransportRejectsV4MappedLiteralAsRemote)
{
    // 同一规则的另一条入口：set_remote 在未打开时会"按远端族选 socket"，
    // v4-mapped 会让它选出 v6，之后所有基于 is_v4() 的一致性与回包判断都会错位。
    asio::io_context io;
    UdpTransport transport(io);
    const auto remote = transport.set_remote("::ffff:127.0.0.1", 5000);
    ASSERT_FALSE(remote.has_value());
    EXPECT_EQ(remote.error(), aqua::net::NetError::InvalidEndpoint);
    // 被拒的请求不得留下"已按 v6 打开"的副产物。
    EXPECT_FALSE(transport.is_open());
}

TEST(UdpLoopbackTest, SharedSendQueueDropsNewestWhenIoIsDelayed)
{
    // 队列按目标独立（SPSC 环），溢出策略为 drop-newest——
    // 无锁槽位所有权约束下生产者不能淘汰消费者持有的最旧项。断言意图不变：
    // ioc 停摆时队列严格有界、溢出被计数，不形成无界积压。
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());

    UdpTransport client(io);
    ASSERT_TRUE(client.set_remote(server.local_endpoint()));

    // 在已排队的 transport handler 运行前先阻塞 io_context，
    // 让 transport 的用户态有界队列行为确定化，不再依赖调度器时序。
    std::promise<void> release;
    auto release_future = release.get_future().share();
    asio::post(io, [release_future] { release_future.wait(); });

    IoThread thread(io);

    const auto payload = std::make_shared<const std::vector<std::byte>>(bytes({ 0x5a }));
    for (std::size_t i = 0; i < aqua::config::UDP_MAX_QUEUED_AUDIO_DATAGRAMS + 8; ++i) {
        client.send_shared(payload);
    }

    // 放行被阻塞的 io_context，让它排空已投递的发送操作。
    release.set_value();
    std::this_thread::sleep_for(50ms);

    const auto stats = client.stats();
    EXPECT_GE(stats.tx_dropped, 1u);
}

} // namespace

// 补充用例：server->client 方向、边界 no-op 与生命周期安全。
// 既有用例只覆盖了 client->server 方向；server 的发送路径（send_copy/send_shared）
// 与 client 的接收路径需要成对验证（对应 heartbeat 建连回包与音频广播的逆向链路）。
namespace {

TEST(UdpLoopbackTest, ServerRepliesToClientSenderEndpoint)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());

    UdpTransport client(io);
    ASSERT_TRUE(client.set_remote(server.local_endpoint()));

    // 与真实协议一致：客户端先发 heartbeat，server 记录数据包的来源 endpoint
    // （NAT 映射后的地址），再向该 endpoint 回发 ACK。客户端绑定 0.0.0.0，
    // 其本地 endpoint 地址（通配）不能作为目的地址，必须用来源 endpoint。
    std::promise<asio::ip::udp::endpoint> got_beat;
    auto beat_future = got_beat.get_future();
    ASSERT_TRUE(server.start_receive([&](const auto& sender, const auto) {
        got_beat.set_value(sender);
    }));

    std::promise<std::vector<std::byte>> received;
    auto reply_future = received.get_future();
    ASSERT_TRUE(client.start_receive([&](const auto&, const auto data) {
        received.set_value(std::vector<std::byte>(data.begin(), data.end()));
    }));

    IoThread thread(io);
    const auto heartbeat = bytes({ 0x01 });
    client.send(heartbeat);

    ASSERT_EQ(beat_future.wait_for(2s), std::future_status::ready);
    const auto client_ep = beat_future.get();
    EXPECT_TRUE(client_ep.address().is_loopback());

    // server 向 heartbeat 的来源 endpoint 回发 ACK（拷贝语义，server->client 方向）。
    const auto ack = bytes({ 0xde, 0xad, 0xbe, 0xef });
    server.send_to(client_ep, ack);

    ASSERT_EQ(reply_future.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(reply_future.get(), ack);

    // server 发送统计也在 strand 上异步累加，轮询等待。
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (server.stats().tx_packets == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    const auto server_stats = server.stats();
    EXPECT_EQ(server_stats.tx_packets, 1u);
    EXPECT_EQ(server_stats.tx_bytes, ack.size());
    EXPECT_EQ(client.stats().rx_packets, 1u);
}

TEST(UdpLoopbackTest, SendSharedNullIsNoOp)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());
    UdpTransport client(io);
    ASSERT_TRUE(client.set_remote(server.local_endpoint()));

    IoThread thread(io);
    // 空缓冲必须安全无操作（send_to_shared 对 !data 直接返回）。
    client.send_shared(nullptr);
    std::this_thread::sleep_for(50ms);

    const auto stats = client.stats();
    EXPECT_EQ(stats.tx_packets, 0u);
    EXPECT_EQ(stats.tx_queue_depth, 0u);
}

TEST(UdpLoopbackTest, SendAfterStopIsNoOp)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());
    UdpTransport client(io);
    ASSERT_TRUE(client.set_remote(server.local_endpoint()));

    client.stop();
    IoThread thread(io);
    // 已停止的 transport 不应投递发送，也不能崩溃（stopped 标志短路）。
    client.send(bytes({ 0x01 }));
    std::this_thread::sleep_for(50ms);

    const auto stats = client.stats();
    EXPECT_EQ(stats.tx_packets, 0u);
    EXPECT_EQ(stats.tx_queue_depth, 0u);
}

TEST(UdpLoopbackTest, SetRemoteAcceptsBracketedIPv6String)
{
    asio::io_context io;
    UdpTransport client(io);
    // 字符串版支持方括号 IPv6（parse_ip_address 会剥括号再解析）。
    if (!client.set_remote("[::1]", 9)) {
        GTEST_SKIP() << "IPv6 loopback is unavailable on this host";
    }

    EXPECT_TRUE(client.is_open());
    EXPECT_TRUE(client.remote_endpoint().address().is_v6());
    EXPECT_EQ(client.remote_endpoint().address().to_string(), "::1");
}

} // namespace

// 额外的生命周期/边界用例，与上面的往返用例分开存放。
namespace {

TEST(UdpLoopbackTest, ClientOpenIsIdempotent)
{
    asio::io_context io;
    UdpTransport client(io);
    ASSERT_TRUE(client.open());
    const auto first = client.local_endpoint();
    ASSERT_TRUE(client.open());
    const auto second = client.local_endpoint();
    EXPECT_EQ(first, second);
}

TEST(UdpLoopbackTest, ServerBindIsIdempotentForSameEndpoint)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());
    const auto endpoint = server.local_endpoint();
    ASSERT_TRUE(server.bind("127.0.0.1", endpoint.port()).has_value());
    EXPECT_EQ(server.local_endpoint(), endpoint);
}

TEST(UdpLoopbackTest, ServerRejectsDifferentEndpointAfterBind)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());
    const auto endpoint = server.local_endpoint();
    EXPECT_FALSE(server.bind("127.0.0.1", static_cast<std::uint16_t>(endpoint.port() + 1)).has_value());
}

TEST(UdpLoopbackTest, StopPreventsReopen)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());
    server.stop();
    EXPECT_FALSE(server.bind("127.0.0.1", 0).has_value());
}

TEST(UdpLoopbackTest, SendCopyOwnsItsPayloadBeforeIoRuns)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());
    UdpTransport client(io);
    ASSERT_TRUE(client.set_remote(server.local_endpoint()));

    const auto expected = bytes({ 9, 8, 7, 6 });
    std::promise<std::vector<std::byte>> received;
    auto future = received.get_future();
    ASSERT_TRUE(server.start_receive([&](const auto&, const auto data) {
        received.set_value(std::vector<std::byte>(data.begin(), data.end()));
    }));

    std::vector<std::byte> mutable_payload = expected;
    client.send(mutable_payload);
    std::fill(mutable_payload.begin(), mutable_payload.end(), std::byte { 0 });

    IoThread thread(io);
    ASSERT_EQ(future.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(future.get(), expected);
}

TEST(UdpLoopbackTest, ReceiveHandlerExceptionDoesNotStopReceiveLoop)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());
    UdpTransport client(io);
    ASSERT_TRUE(client.set_remote(server.local_endpoint()));

    std::atomic<unsigned> calls { 0 };
    std::promise<void> second_packet;
    auto future = second_packet.get_future();
    ASSERT_TRUE(server.start_receive([&](const auto&, const auto) {
        if (calls.fetch_add(1) == 0) {
            throw std::runtime_error("test exception");
        }
        second_packet.set_value();
    }));

    IoThread thread(io);
    const auto payload = bytes({ 0x01 });
    client.send(payload);
    client.send(payload);

    ASSERT_EQ(future.wait_for(2s), std::future_status::ready);
    EXPECT_GE(calls.load(), 2u);
}

} // namespace
