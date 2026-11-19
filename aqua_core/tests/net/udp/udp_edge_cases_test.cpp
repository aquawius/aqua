#include "aqua/net/udp/udp_config.h"
#include "aqua/net/udp/udp_transport.h"

#include "io_thread.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

// WP-1.5a（#27）：宏 AQUA_ARRIVAL_EARLY_MEASURE=ON 时 UdpTransport::ReceiveHandler
// 扩第三参数 early_ns（仅诊断）。本文件的收包 lambda 统一加变参尾 `auto...`：
// OFF（2 参）/ON（3 参）两态都可转换，OFF 行为逐位不变。
namespace {

using namespace std::chrono_literals;
using aqua::net::UdpTransport;
using aqua::test::IoThread;

std::vector<std::byte> make_payload(std::uint8_t value)
{
    return { static_cast<std::byte>(value) };
}

TEST(UdpEdgeTest, SendSharedKeepsPayloadAliveAfterCallerReset)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());

    UdpTransport client(io);
    ASSERT_TRUE(client.set_remote(server.local_endpoint()));

    const auto expected = make_payload(0x7b);
    std::promise<std::vector<std::byte>> received;
    auto future = received.get_future();
    ASSERT_TRUE(server.start_receive([&](const auto&, const auto data, auto...) {
        received.set_value(std::vector<std::byte>(data.begin(), data.end()));
    }));

    auto payload = std::make_shared<const std::vector<std::byte>>(expected);
    client.send_shared(payload);
    payload.reset();

    IoThread thread(io);
    ASSERT_EQ(future.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(future.get(), expected);
}

TEST(UdpEdgeTest, StopCancelsPendingReceive)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());

    std::atomic<unsigned> callbacks { 0 };
    ASSERT_TRUE(server.start_receive([&](const auto&, const auto, auto...) {
        callbacks.fetch_add(1, std::memory_order_relaxed);
    }));

    IoThread thread(io);
    std::this_thread::sleep_for(10ms);
    server.stop();
    const auto before = callbacks.load(std::memory_order_relaxed);
    std::this_thread::sleep_for(50ms);

    EXPECT_EQ(callbacks.load(std::memory_order_relaxed), before);
    EXPECT_FALSE(server.is_open());
    EXPECT_FALSE(server.start_receive([](const auto&, const auto, auto...) { }));
}

TEST(UdpEdgeTest, StopDuringQueuedSendDrainsWithoutCrash)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());

    UdpTransport client(io);
    ASSERT_TRUE(client.set_remote(server.local_endpoint()));

    IoThread thread(io);
    const auto payload = make_payload(0x55);
    for (int i = 0; i < 128; ++i) {
        client.send(payload);
    }
    client.stop();

    std::this_thread::sleep_for(50ms);
    EXPECT_FALSE(client.is_open());
    const auto stats = client.stats();
    EXPECT_EQ(stats.tx_queue_depth, 0u);
    EXPECT_EQ(stats.tx_errors, 0u); // 正常关闭导致的 operation_aborted 取消不算发送错误
}

TEST(UdpEdgeTest, ConcurrentSendAndStopIsSafe)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());

    UdpTransport client(io);
    ASSERT_TRUE(client.set_remote(server.local_endpoint()));

    IoThread thread(io);
    const auto payload = make_payload(0x3c);

    std::atomic<bool> running { true };
    std::jthread producer([&] {
        while (running.load(std::memory_order_relaxed)) {
            client.send(payload);
        }
    });

    std::this_thread::sleep_for(10ms);
    client.stop();
    running.store(false, std::memory_order_relaxed);
    producer.join();

    std::this_thread::sleep_for(20ms);
    EXPECT_FALSE(client.is_open());
    EXPECT_EQ(client.stats().tx_queue_depth, 0u);
}

TEST(UdpEdgeTest, ServerBroadcastsSharedPayloadToMultipleClients)
{
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());

    UdpTransport first(io);
    UdpTransport second(io);
    ASSERT_TRUE(first.set_remote(server.local_endpoint()));
    ASSERT_TRUE(second.set_remote(server.local_endpoint()));

    std::promise<asio::ip::udp::endpoint> first_sender;
    std::promise<asio::ip::udp::endpoint> second_sender;
    auto first_sender_future = first_sender.get_future();
    auto second_sender_future = second_sender.get_future();

    std::promise<std::vector<std::byte>> first_reply;
    std::promise<std::vector<std::byte>> second_reply;
    auto first_reply_future = first_reply.get_future();
    auto second_reply_future = second_reply.get_future();

    std::mutex mutex;
    std::vector<asio::ip::udp::endpoint> senders;
    ASSERT_TRUE(server.start_receive([&](const auto& sender, const auto, auto...) {
        {
            std::lock_guard lock(mutex);
            senders.push_back(sender);
        }
        try {
            if (sender.port() == first.local_endpoint().port()) {
                first_sender.set_value(sender);
            } else if (sender.port() == second.local_endpoint().port()) {
                second_sender.set_value(sender);
            }
        } catch (...) {
        }
    }));

    ASSERT_TRUE(first.start_receive([&](const auto&, const auto data, auto...) {
        try {
            first_reply.set_value(std::vector<std::byte>(data.begin(), data.end()));
        } catch (...) {
        }
    }));
    ASSERT_TRUE(second.start_receive([&](const auto&, const auto data, auto...) {
        try {
            second_reply.set_value(std::vector<std::byte>(data.begin(), data.end()));
        } catch (...) {
        }
    }));

    // 每个客户端必须先发一个数据报，让 server 得知真实来源 endpoint。
    // 客户端本地地址是 0.0.0.0（通配），不能作为 server 回包的目的地址。
    first.send(make_payload(0x01));
    second.send(make_payload(0x02));

    IoThread thread(io);
    ASSERT_EQ(first_sender_future.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(second_sender_future.wait_for(2s), std::future_status::ready);

    const auto first_ep = first_sender_future.get();
    const auto second_ep = second_sender_future.get();
    const auto payload = std::make_shared<const std::vector<std::byte>>(
        std::vector<std::byte> { std::byte { 0xa1 }, std::byte { 0xb2 } });

    server.send_to_shared(first_ep, payload);
    server.send_to_shared(second_ep, payload);

    ASSERT_EQ(first_reply_future.wait_for(2s), std::future_status::ready);
    ASSERT_EQ(second_reply_future.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(first_reply_future.get(), *payload);
    EXPECT_EQ(second_reply_future.get(), *payload);

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (server.stats().tx_packets < 2 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(server.stats().tx_packets, 2u);
    EXPECT_EQ(server.stats().tx_bytes, payload->size() * 2);
}

TEST(UdpEdgeTest, QueueOverflowIsBoundedAndDropsNewest)
{
    // P1 WP-D D-i：外部生产者入队走 SPSC 环，溢出策略为 drop-newest——
    // 无锁槽位所有权约束下生产者不能淘汰消费者持有的头槽（最旧项）。
    // 断言意图不变：队列严格有界、溢出被精确计数、保留项照常发出。
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());

    UdpTransport client(io);
    ASSERT_TRUE(client.set_remote(server.local_endpoint()));

    std::atomic<unsigned> received_count { 0 };
    std::atomic<bool> saw_newest { false };
    std::atomic<std::uint8_t> first_value { 0 };
    constexpr std::uint8_t newest_value = 0xee;

    ASSERT_TRUE(server.start_receive([&](const auto&, const auto data, auto...) {
        if (data.size() != 1) {
            return;
        }
        const auto value = static_cast<std::uint8_t>(data[0]);
        if (received_count.fetch_add(1) == 0) {
            first_value.store(value);
        }
        if (value == newest_value) {
            saw_newest.store(true);
        }
    }));

    // 入队前先阻塞 transport strand：溢出行为确定化（泵一个包都发不出去），
    // 环里恰好保留最旧 64 个，其余（含最新）全部 drop-newest 并计数。
    std::promise<void> release;
    auto release_future = release.get_future().share();
    asio::post(io, [release_future] { release_future.wait(); });
    IoThread thread(io);

    const auto total = aqua::config::UDP_MAX_QUEUED_DATAGRAMS + 16;
    for (std::size_t i = 0; i < total; ++i) {
        client.send(make_payload(static_cast<std::uint8_t>((i + 1) & 0xffu)));
    }
    client.send(make_payload(newest_value));

    // 队列本身有界；队列满后，executor 的积压不得继续增长。
    EXPECT_EQ(client.stats().tx_queue_depth, aqua::config::UDP_MAX_QUEUED_DATAGRAMS);
    EXPECT_EQ(client.stats().tx_dropped,
        total + 1 - aqua::config::UDP_MAX_QUEUED_DATAGRAMS);

    release.set_value();

    // 保留的最旧 64 个全部送达；最新值在溢出时被丢弃，永远不会到达。
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (received_count.load() < aqua::config::UDP_MAX_QUEUED_DATAGRAMS
        && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(received_count.load(), aqua::config::UDP_MAX_QUEUED_DATAGRAMS);
    EXPECT_EQ(first_value.load(), 0x01);
    EXPECT_FALSE(saw_newest.load());
}

TEST(UdpEdgeTest, PerTargetOverflowDoesNotEvictOtherTarget)
{
    // P1 WP-D D-i 慢客户端隔离：同一 transport 上两个目标各自独立 lane。
    // 目标 A（慢客户端）的队列灌满溢出，只丢 A 自己的包；目标 B 的包
    // 既不被 A 的溢出淘汰，也不被 A 的在途发送队头阻塞。
    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());

    UdpTransport slow_receiver(io);
    UdpTransport fast_receiver(io);
    ASSERT_TRUE(slow_receiver.open());
    ASSERT_TRUE(fast_receiver.open());
    // receiver 本地地址是通配 0.0.0.0，回包目的地址用 loopback + 其端口。
    const auto slow_ep = asio::ip::udp::endpoint(asio::ip::address_v4::loopback(),
        slow_receiver.local_endpoint().port());
    const auto fast_ep = asio::ip::udp::endpoint(asio::ip::address_v4::loopback(),
        fast_receiver.local_endpoint().port());

    std::atomic<unsigned> slow_count { 0 };
    std::atomic<unsigned> fast_count { 0 };
    ASSERT_TRUE(slow_receiver.start_receive(
        [&](const auto&, const auto, auto...) { slow_count.fetch_add(1); }));
    ASSERT_TRUE(fast_receiver.start_receive(
        [&](const auto&, const auto, auto...) { fast_count.fetch_add(1); }));

    // 阻塞 ioc：A/B 的入队全部积压在各自 lane，溢出确定化。
    std::promise<void> release;
    auto release_future = release.get_future().share();
    asio::post(io, [release_future] { release_future.wait(); });
    IoThread thread(io);

    const auto payload = std::make_shared<const std::vector<std::byte>>(make_payload(0xa1));
    constexpr auto kSlowBurst = aqua::config::UDP_MAX_QUEUED_DATAGRAMS + 16;
    constexpr unsigned kFastBurst = 10;
    for (std::size_t i = 0; i < kSlowBurst; ++i) {
        server.send_to_shared(slow_ep, payload);
    }
    for (unsigned i = 0; i < kFastBurst; ++i) {
        server.send_to_shared(fast_ep, payload);
    }

    // 丢弃全部归属 A；B 的 10 个与 A 保留的 64 个都在队里。
    EXPECT_EQ(server.stats().tx_dropped, kSlowBurst - aqua::config::UDP_MAX_QUEUED_DATAGRAMS);
    EXPECT_EQ(server.stats().tx_queue_depth,
        aqua::config::UDP_MAX_QUEUED_DATAGRAMS + kFastBurst);

    release.set_value();

    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (fast_count.load() < kFastBurst && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(fast_count.load(), kFastBurst);

    while (slow_count.load() < aqua::config::UDP_MAX_QUEUED_DATAGRAMS
        && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(slow_count.load(), aqua::config::UDP_MAX_QUEUED_DATAGRAMS);
    EXPECT_EQ(server.stats().tx_dropped, kSlowBurst - aqua::config::UDP_MAX_QUEUED_DATAGRAMS);
}

TEST(UdpEdgeTest, SteadyStatePumpDoesNotStrandDatagrams)
{
    // P1 WP-D D-i 回归：泵空退路径 store(scheduled,false)→load(tail) 是 Dekker
    // store-load 对，消费侧缺全屏障时 TSO 允许重排，与生产者 exchange 互丢
    // 唤醒——数据滞留环内且无人泵。既有溢出/隔离测试都阻塞 strand，泵在入队
    // 期间从不退出，覆盖不到该路径。本测试不阻塞 strand：真实生产者线程逐包
    // 入队、包间留微小间隙（自旋等待，避开 Windows sleep 粒度），让泵在包间
    // 排空并退出，反复命中 store(false)+复查路径；断言每轮全部 N 包在截止期
    // 内到达——尤其最后一包（转入空闲后无后续入队解滞，旧缺陷可永久滞留）。
    constexpr unsigned kRounds = 5;
    constexpr unsigned kPacketsPerRound = 2000;

    asio::io_context io;
    UdpTransport server(io);
    ASSERT_TRUE(server.bind("127.0.0.1", 0).has_value());

    UdpTransport client(io);
    ASSERT_TRUE(client.set_remote(server.local_endpoint()));

    // seen 仅 io 线程 handler 写；主线程通过 received_count 的 release/acquire
    // 同步后读（每轮收齐后 handler 不再触碰它）。
    std::vector<unsigned> seen;
    seen.reserve(kPacketsPerRound);
    std::atomic<unsigned> received_count { 0 };
    ASSERT_TRUE(server.start_receive([&](const auto&, const auto data, auto...) {
        if (data.size() != sizeof(unsigned)) {
            return;
        }
        unsigned seq = 0;
        std::memcpy(&seq, data.data(), sizeof seq);
        seen.push_back(seq);
        received_count.store(static_cast<unsigned>(seen.size()), std::memory_order_release);
    }));

    IoThread thread(io);

    for (unsigned round = 0; round < kRounds; ++round) {
        seen.clear();
        received_count.store(0, std::memory_order_relaxed);

        std::jthread producer([&] {
            for (unsigned i = 0; i < kPacketsPerRound; ++i) {
                std::vector<std::byte> payload(sizeof i);
                std::memcpy(payload.data(), &i, sizeof i);
                client.send(payload);
                // 50/200/500µs 交替间隙：泵（loopback 完成极快）在包间排空
                // 退出，下一笔入队恰好与空退复查竞争调度标志。
                const auto gap = (i % 3 == 0) ? 50us : (i % 3 == 1) ? 200us : 500us;
                const auto until = std::chrono::steady_clock::now() + gap;
                while (std::chrono::steady_clock::now() < until) {
                }
            }
        });

        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (received_count.load(std::memory_order_acquire) < kPacketsPerRound
            && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        producer.join();

        ASSERT_EQ(received_count.load(std::memory_order_acquire), kPacketsPerRound)
            << "round " << round << ": datagram stranded in TxLane (lost wakeup)";
        auto sorted = seen;
        std::sort(sorted.begin(), sorted.end());
        for (unsigned i = 0; i < kPacketsPerRound; ++i) {
            ASSERT_EQ(sorted[i], i) << "round " << round << ": missing/duplicate seq";
        }
    }

    EXPECT_EQ(client.stats().tx_dropped, 0u);
    EXPECT_EQ(client.stats().tx_queue_depth, 0u);
}

} // namespace
