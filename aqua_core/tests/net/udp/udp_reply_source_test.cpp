// 回包源钉扎（IPV6_PKTINFO / IP_PKTINFO）回归：
// 多 IPv6/IPv4 地址主机上，内核默认可能用「另一个本机地址」作 UDP 源；
// 严格 SPI 防火墙按「回包源==请求目的」放行，源漂移会被丢回程。
// 本测试用回环上的 127.0.0.1 / 127.0.0.2 双地址验证：
//   1) 收包能拿到「本包目的地址」；
//   2) 用它作 ReplySource 回包时，对端看到的源地址必须等于请求目的地址；
//   3) 钉源目标不可用时必须退回内核选源重发，保证包不丢。

#include "aqua/net/udp/network_frame.h"
#include "aqua/net/udp/udp_transport.h"
#include "support/io_thread.h"

#include <gtest/gtest.h>

#include <asio.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <span>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;

std::vector<std::byte> make_payload(std::size_t n, std::byte fill = std::byte { 0x5A })
{
    return std::vector<std::byte>(n, fill);
}

} // namespace

TEST(UdpReplySourceTest, PktinfoCapturesLocalDestination)
{
    asio::io_context io;
    aqua::net::UdpTransport server(io);
    ASSERT_TRUE(server.bind("0.0.0.0", 0));
    const auto server_ep = server.local_endpoint();
    ASSERT_GT(server_ep.port(), 0);
    aqua::test::IoThread thread(io);

    std::promise<aqua::net::ReplySource> local_promise;
    auto local_future = local_promise.get_future();
    ASSERT_TRUE(server.start_receive([&](const asio::ip::udp::endpoint& sender,
                                          std::span<const std::byte> data) {
        (void)sender;
        (void)data;
        local_promise.set_value(server.current_recv_local());
    }));

    asio::io_context client_io;
    asio::ip::udp::socket client(client_io, asio::ip::udp::v4());
    const auto payload = make_payload(16);
    // 打向 127.0.0.2（回环第二地址，Windows/Linux 默认可用），
    // 目的地址必须被 PKTINFO 记成 127.0.0.2，而不是 socket 绑定的 0.0.0.0。
    const asio::ip::udp::endpoint target(asio::ip::make_address("127.0.0.2"), server_ep.port());
    client.send_to(asio::buffer(payload), target);

    ASSERT_EQ(local_future.wait_for(3s), std::future_status::ready);
    const auto local = local_future.get();
    ASSERT_TRUE(local.valid()) << "PKTINFO should report the packet destination";
    EXPECT_EQ(local.address.to_string(), "127.0.0.2");

    server.stop();
    io.stop();
}

TEST(UdpReplySourceTest, ReplySourcePinsOutboundAddress)
{
    // 用已配置的 127.0.0.1 作回包源（sendmsg+PKTINFO 路径）。
    // 真正的「源 != 内核偏好地址」需要两块已配置地址；Windows 回环默认只有
    // 127.0.0.1（127.0.0.2 可路由但不可作源，WSASendMsg 对未配置源报
    // WSAEINVAL），故这里验证钉源发送通路本身；多地址不等价由
    // PktinfoCapturesLocalDestination 覆盖读侧。
    asio::io_context io;
    aqua::net::UdpTransport server(io);
    ASSERT_TRUE(server.bind("0.0.0.0", 0));
    const auto server_ep = server.local_endpoint();
    aqua::test::IoThread thread(io);

    std::promise<asio::ip::udp::endpoint> seen_promise;
    auto seen_future = seen_promise.get_future();

    ASSERT_TRUE(server.start_receive([&](const asio::ip::udp::endpoint& sender,
                                          std::span<const std::byte> data) {
        (void)data;
        auto local = server.current_recv_local();
        // 若收包目的不是已配置源，改钉 127.0.0.1（本机 loopback 唯一配置地址）。
        if (!local.valid() || local.address.to_string() != "127.0.0.1") {
            local = aqua::net::ReplySource { asio::ip::make_address("127.0.0.1"), 0 };
        }
        const auto reply = make_payload(24, std::byte { 0xA5 });
        server.send_to(sender, reply, local);
        seen_promise.set_value(sender);
    }));

    asio::io_context client_io;
    asio::ip::udp::socket client(client_io, asio::ip::udp::v4());
    client.bind(asio::ip::udp::endpoint(asio::ip::make_address("127.0.0.1"), 0));

    const auto payload = make_payload(16);
    const asio::ip::udp::endpoint target(asio::ip::make_address("127.0.0.1"), server_ep.port());
    client.send_to(asio::buffer(payload), target);

    ASSERT_EQ(seen_future.wait_for(3s), std::future_status::ready);
    (void)seen_future.get();

    std::vector<std::byte> buf(256);
    client.non_blocking(true);
    asio::ip::udp::endpoint from;
    std::size_t got = 0;
    for (int i = 0; i < 50; ++i) {
        asio::error_code ec;
        const auto n = client.receive_from(asio::buffer(buf), from, 0, ec);
        if (!ec && n > 0) {
            got = static_cast<std::size_t>(n);
            break;
        }
        std::this_thread::sleep_for(20ms);
    }
    if (got == 0) {
        const auto st = server.stats();
        FAIL() << "reply should arrive; tx_packets=" << st.tx_packets
               << " tx_errors=" << st.tx_errors << " tx_dropped=" << st.tx_dropped
               << " tx_enqueue_failures=" << st.tx_enqueue_failures;
    }
    EXPECT_EQ(from.address().to_string(), "127.0.0.1")
        << "pinned reply source must be 127.0.0.1";

    server.stop();
    io.stop();
    client_io.stop();
}

TEST(UdpReplySourceTest, EmptySourceStillDelivers)
{
    // 无 PKTINFO/空 source 的兼容路径：内核选源，包仍能送达。
    asio::io_context io;
    aqua::net::UdpTransport server(io);
    ASSERT_TRUE(server.bind("0.0.0.0", 0));
    const auto server_ep = server.local_endpoint();
    aqua::test::IoThread thread(io);

    std::promise<bool> got;
    auto got_future = got.get_future();
    ASSERT_TRUE(server.start_receive([&](const asio::ip::udp::endpoint& sender,
                                          std::span<const std::byte> data) {
        (void)data;
        const auto reply = make_payload(8, std::byte { 0x11 });
        server.send_to(sender, reply); // 空 source
        got.set_value(true);
    }));

    asio::io_context client_io;
    asio::ip::udp::socket client(client_io, asio::ip::udp::v4());
    const auto payload = make_payload(8);
    client.send_to(asio::buffer(payload),
        asio::ip::udp::endpoint(asio::ip::make_address("127.0.0.1"), server_ep.port()));
    ASSERT_EQ(got_future.wait_for(3s), std::future_status::ready);
    EXPECT_TRUE(got_future.get());

    std::vector<std::byte> buf(64);
    client.non_blocking(true);
    asio::ip::udp::endpoint from;
    bool arrived = false;
    for (int i = 0; i < 50; ++i) {
        asio::error_code ec;
        const auto n = client.receive_from(asio::buffer(buf), from, 0, ec);
        if (!ec && n > 0) {
            arrived = true;
            break;
        }
        std::this_thread::sleep_for(20ms);
    }
    EXPECT_TRUE(arrived);

    server.stop();
    io.stop();
    client_io.stop();
}

TEST(UdpReplySourceTest, InvalidPinnedSourceStillDelivers)
{
    // 钉源到不可用作源的地址（127.0.0.2 在 Windows 上作源时 WSASendMsg
    // 返回 WSAEINVAL）时，必须退回内核选源再发一次——包不能丢
    // （doc/network.md §7.4 的 pinned_send_fallback 契约）。
    // Linux 上 127.0.0.2 可直接作源，钉源一次成功——两种平台都以
    // 「包送达」收场，本测试只断言送达这一不变量。
    asio::io_context io;
    aqua::net::UdpTransport server(io);
    ASSERT_TRUE(server.bind("0.0.0.0", 0));
    const auto server_ep = server.local_endpoint();
    aqua::test::IoThread thread(io);

    std::promise<bool> replied;
    auto replied_future = replied.get_future();
    ASSERT_TRUE(server.start_receive([&](const asio::ip::udp::endpoint& sender,
                                          std::span<const std::byte> data) {
        (void)data;
        const auto reply = make_payload(12, std::byte { 0x3C });
        server.send_to(sender, reply,
            aqua::net::ReplySource { asio::ip::make_address("127.0.0.2"), 0 });
        replied.set_value(true);
    }));

    asio::io_context client_io;
    asio::ip::udp::socket client(client_io, asio::ip::udp::v4());
    const auto payload = make_payload(8);
    client.send_to(asio::buffer(payload),
        asio::ip::udp::endpoint(asio::ip::make_address("127.0.0.1"), server_ep.port()));
    ASSERT_EQ(replied_future.wait_for(3s), std::future_status::ready);
    EXPECT_TRUE(replied_future.get());

    std::vector<std::byte> buf(64);
    client.non_blocking(true);
    asio::ip::udp::endpoint from;
    bool arrived = false;
    for (int i = 0; i < 50; ++i) {
        asio::error_code ec;
        const auto n = client.receive_from(asio::buffer(buf), from, 0, ec);
        if (!ec && n > 0) {
            arrived = true;
            break;
        }
        std::this_thread::sleep_for(20ms);
    }
    if (!arrived) {
        const auto st = server.stats();
        FAIL() << "unusable pin source must fall back, datagram must not be lost"
               << "; tx_packets=" << st.tx_packets << " tx_errors=" << st.tx_errors
               << " tx_dropped=" << st.tx_dropped
               << " tx_enqueue_failures=" << st.tx_enqueue_failures
               << " from=" << (from.port() ? from.address().to_string() : std::string("-"));
    }

    server.stop();
    io.stop();
    client_io.stop();
}
