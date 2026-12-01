// 真实 recv strand（UdpTransport 环回 + 受控投递）：drain 确认排在在途
// push handler 之后；Quiesced 期间瞬态包被门拦截、Running 恢复后 push 恢复；
// strand 停摆（handler 阻塞 / ioc 不 run）→ 超时终态不半活。
// 另含 UdpClient::post_on_receive_strand 透传。

#include "aqua/net/udp/udp_client.h"
#include "aqua/net/udp/udp_transport.h"
#include "aqua/runtime/gating/push_gate.h"
#include "aqua/runtime/gating/resync_quiescence.h"

#include "gating_test_support.h"
#include "support/io_thread.h"

#include <asio.hpp>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <future>
#include <memory>
#include <span>
#include <thread>
#include <vector>

namespace {

using aqua::net::UdpTransport;
using aqua::runtime::make_gate;
using aqua::runtime::PushGate;
using aqua::runtime::ResyncQuiescence;
using aqua::test::IoThread;
using namespace std::chrono_literals;

class PromiseReleaseGuard {
public:
    explicit PromiseReleaseGuard(std::promise<void>& promise) noexcept
        : promise_(promise)
    {
    }

    ~PromiseReleaseGuard() { release(); }
    PromiseReleaseGuard(const PromiseReleaseGuard&) = delete;
    PromiseReleaseGuard& operator=(const PromiseReleaseGuard&) = delete;

    void release() noexcept
    {
        if (active_) {
            promise_.set_value();
            active_ = false;
        }
    }

private:
    std::promise<void>& promise_;
    bool active_ = true;
};

std::vector<std::byte> payload_bytes()
{
    return { std::byte { 0x01 }, std::byte { 0x02 }, std::byte { 0x03 }, std::byte { 0x04 } };
}

// 有界轮询等待（测试用；生产路径不 sleep）。
template <typename Pred>
bool wait_for(Pred pred, std::chrono::milliseconds timeout = 3000ms)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return pred();
}

} // namespace

// ---- 真实 recv strand：drain 排序 + 门拦截 + 恢复 ----

// 环回数据面：drain 确认排在在途 push handler 之后（先发的包全部落 store）；
// Quiesced 期间到达的瞬态包被门拦截（handler 跑但不 push）；finish 恢复
// Running 后 push 恢复。确定性：每批先等 handler 计数到位再推进协议。
TEST(PushGateStrandTest, DrainOrdersAfterInFlightPushAndGatesTransient)
{
    asio::io_context io;
    UdpTransport receiver(io);
    ASSERT_TRUE(receiver.bind("127.0.0.1", 0).has_value());
    UdpTransport sender(io);
    ASSERT_TRUE(sender.set_remote(receiver.local_endpoint()).has_value());

    auto gate = make_gate();
    ResyncQuiescence quiescence(gate);
    std::atomic<int> received { 0 };
    std::atomic<int> pushed { 0 };
    ASSERT_TRUE(receiver.start_receive(
                            [&received, &pushed, gate](const auto&, std::span<const std::byte>) {
                                received.fetch_add(1, std::memory_order_release);
                                if (gate->allows_push()) {
                                    pushed.fetch_add(1, std::memory_order_release);
                                }
                            })
            .has_value());
    IoThread thread(io);

    const auto payload = payload_bytes();
    const auto send_batch = [&sender, &payload](int n) {
        for (int i = 0; i < n; ++i) {
            sender.send(payload);
        }
    };

    // 第 1 批：Running，全部 push。
    send_batch(16);
    ASSERT_TRUE(wait_for([&received] { return received.load() >= 16; }));
    EXPECT_EQ(pushed.load(), 16);

    // 静止：begin + drain 确认。drain 执行时第 1 批 handler 已全部排空。
    quiescence.begin();
    ASSERT_TRUE(receiver.post_on_strand([gate] { gate->try_mark_quiesced(); }));
    ASSERT_TRUE(wait_for([&gate] {
        return gate->state.load() == PushGate::State::Quiesced;
    }));
    EXPECT_EQ(quiescence.advance(), ResyncQuiescence::Step::Execute);
    EXPECT_EQ(pushed.load(), 16);

    // 第 2 批：Quiesced 期间到达——handler 照跑（received 增长）但被门拦截。
    send_batch(16);
    ASSERT_TRUE(wait_for([&received] { return received.load() >= 32; }));
    EXPECT_EQ(pushed.load(), 16);

    // 事务完成 → Running：第 3 批恢复 push。
    quiescence.finish();
    send_batch(16);
    ASSERT_TRUE(wait_for([&received, &pushed] {
        return received.load() >= 48 && pushed.load() >= 32;
    }));
    EXPECT_EQ(pushed.load(), 32);
}

// strand 停摆（handler 阻塞在业务条件上）：Quiesced 永不达成 → 假时钟推进
// 到 deadline → Timeout 终态：gate 还原 Running、状态机 Idle、迟到 drain
// CAS 失败 no-op。释放 handler 后 push 路径恢复（不半活）。
TEST(PushGateStrandTest, StalledStrandTimesOutWithoutHalfAlive)
{
    asio::io_context io;
    UdpTransport receiver(io);
    ASSERT_TRUE(receiver.bind("127.0.0.1", 0).has_value());
    UdpTransport sender(io);
    ASSERT_TRUE(sender.set_remote(receiver.local_endpoint()).has_value());

    auto gate = make_gate();
    ResyncQuiescence quiescence(gate);
    std::promise<void> release;
    auto release_future = release.get_future().share();
    std::atomic<bool> entered { false };
    std::atomic<int> pushed { 0 };
    ASSERT_TRUE(receiver.start_receive(
                            [&entered, &pushed, gate, release_future](const auto&, std::span<const std::byte>) {
                                entered.store(true, std::memory_order_release);
                                release_future.wait(); // 模拟病态停摆的 push handler
                                if (gate->allows_push()) {
                                    pushed.fetch_add(1, std::memory_order_release);
                                }
                            })
            .has_value());
    IoThread thread(io);
    PromiseReleaseGuard release_guard(release);

    sender.send(payload_bytes());
    ASSERT_TRUE(wait_for([&entered] { return entered.load(); }));

    // begin + drain 投递：drain 排在阻塞 handler 之后，永远跑不到。
    const auto t0 = std::chrono::steady_clock::now();
    quiescence.begin(t0);
    ASSERT_TRUE(receiver.post_on_strand([gate] { gate->try_mark_quiesced(); }));
    EXPECT_EQ(quiescence.advance(t0 + ResyncQuiescence::kQuiesceTimeout - 1ms),
        ResyncQuiescence::Step::WaitDrain);
    EXPECT_EQ(quiescence.advance(t0 + ResyncQuiescence::kQuiesceTimeout),
        ResyncQuiescence::Step::Timeout);
    EXPECT_EQ(gate->state.load(), PushGate::State::Running); // 不半活
    EXPECT_EQ(quiescence.advance(t0 + ResyncQuiescence::kQuiesceTimeout + 1ms),
        ResyncQuiescence::Step::Idle);

    // 释放停摆 handler：它随后读 gate（Running）正常 push；迟到的 drain
    // CAS 失败 no-op。用 FIFO 哨兵任务确认 drain 已执行完。
    release_guard.release();
    auto sentinel = std::make_shared<std::promise<void>>();
    auto sentinel_future = sentinel->get_future();
    ASSERT_TRUE(receiver.post_on_strand([sentinel] { sentinel->set_value(); }));
    ASSERT_EQ(sentinel_future.wait_for(3s), std::future_status::ready);
    EXPECT_EQ(gate->state.load(), PushGate::State::Running);
    EXPECT_TRUE(gate->allows_push());
    EXPECT_EQ(pushed.load(), 1);
}

// ioc 完全不 run（drain 任务入队但永不执行）：超时分支同样成立，
// 且不依赖任何线程调度（纯确定性）。
TEST(PushGateStrandTest, TimeoutWhenIocNeverRuns)
{
    asio::io_context io; // 有意不 run()
    UdpTransport receiver(io);
    ASSERT_TRUE(receiver.bind("127.0.0.1", 0).has_value());

    auto gate = make_gate();
    ResyncQuiescence quiescence(gate);
    const auto t0 = std::chrono::steady_clock::now();
    quiescence.begin(t0);
    ASSERT_TRUE(receiver.post_on_strand([gate] { gate->try_mark_quiesced(); }));
    EXPECT_EQ(quiescence.advance(t0 + ResyncQuiescence::kQuiesceTimeout),
        ResyncQuiescence::Step::Timeout);
    EXPECT_EQ(gate->state.load(), PushGate::State::Running);
    EXPECT_TRUE(gate->allows_push());
}

// ---- UdpClient::post_on_receive_strand 透传 ----

// 任务在收包 strand 上执行；stop 后拒绝投递；空任务拒绝。
TEST(UdpClientStrandPostTest, PostsToReceiveStrandAndRejectsAfterStop)
{
    asio::io_context io;
    aqua::net::UdpClient udp(io);
    ASSERT_TRUE(udp.set_remote("127.0.0.1", 9).has_value());
    IoThread thread(io);

    auto ran = std::make_shared<std::promise<void>>();
    auto ran_future = ran->get_future();
    EXPECT_TRUE(udp.post_on_receive_strand([ran] { ran->set_value(); }));
    ASSERT_EQ(ran_future.wait_for(3s), std::future_status::ready);

    EXPECT_FALSE(udp.post_on_receive_strand({ })); // 空任务
    udp.stop();
    EXPECT_FALSE(udp.post_on_receive_strand([] { })); // 已 stop
}
