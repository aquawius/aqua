// WP-F F-2a（design §V6.5）：PushGate + ResyncQuiescence 静止协议。
//
// 覆盖三层：
//   1. PushGate 原子门：Running 放行 / Quiescing、Quiesced 拦截 /
//      try_mark_quiesced 只接受 Quiescing→Quiesced（迟到任务 no-op）。
//   2. ResyncQuiescence 状态机（假时钟注入，确定性）：
//      begin→WaitDrain→drain→Execute→finish 全协议；超时分支还原 Running
//      （不半活）+ 可重试；stop 取消（finish）后迟到 drain no-op；
//      超时轮的迟到 drain 落在新一轮 Quiescing 上仍健全（strand FIFO 论证）。
//   3. 真实 recv strand（UdpTransport 环回 + 受控投递）：drain 确认排在
//      在途 push handler 之后；Quiesced 期间瞬态包被门拦截、Running 恢复后
//      push 恢复；strand 停摆（handler 阻塞 / ioc 不 run）→ 超时终态不半活。
// ClientRuntime 级合成 resync e2e 回归属 F-2b（需要真实数据面注入）：
// 见 client_runtime_resync_resilience_test.cpp（真实 ControlServer/UdpServer +
// set_test_playback 注入缝，含设备切换 NO-reset 与干净死亡/起步）。

#include "aqua/runtime/client_runtime.h"
#include "aqua/net/udp/udp_client.h"
#include "aqua/net/udp/udp_transport.h"

#include "io_thread.h"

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

using aqua::runtime::PushGate;
using aqua::runtime::ResyncQuiescence;
using aqua::net::UdpTransport;
using aqua::test::IoThread;
using namespace std::chrono_literals;

std::shared_ptr<PushGate> make_gate()
{
    return std::make_shared<PushGate>();
}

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

aqua::runtime::ClientRuntimeConfig make_valid_config()
{
    aqua::runtime::ClientRuntimeConfig cfg;
    cfg.rpc_ip = "127.0.0.1";
    cfg.rpc_port = 50052;
    cfg.client_name = "test-client";
    return cfg;
}

} // namespace

// ---- PushGate：原子门语义 ----

// 初始 Running 放行；Quiescing/Quiesced 一律拦截（push 与观测 tap 共用判据）。
TEST(PushGateTest, OnlyRunningAllowsPush)
{
    PushGate gate;
    EXPECT_TRUE(gate.allows_push());
    gate.state.store(PushGate::State::Quiescing, std::memory_order_release);
    EXPECT_FALSE(gate.allows_push());
    gate.state.store(PushGate::State::Quiesced, std::memory_order_release);
    EXPECT_FALSE(gate.allows_push());
    gate.state.store(PushGate::State::Running, std::memory_order_release);
    EXPECT_TRUE(gate.allows_push());
}

// drain 确认只接受 Quiescing→Quiesced：Running（超时/stop 已还原）与
// Quiesced（重复确认）都 CAS 失败 → 迟到任务 no-op，不误 gate 新一轮。
TEST(PushGateTest, TryMarkQuiescedOnlyFromQuiescing)
{
    PushGate gate;
    EXPECT_FALSE(gate.try_mark_quiesced()); // Running → no-op
    EXPECT_EQ(gate.state.load(), PushGate::State::Running);

    gate.state.store(PushGate::State::Quiescing, std::memory_order_release);
    EXPECT_TRUE(gate.try_mark_quiesced());
    EXPECT_EQ(gate.state.load(), PushGate::State::Quiesced);
    EXPECT_FALSE(gate.try_mark_quiesced()); // 幂等：已 Quiesced
    EXPECT_EQ(gate.state.load(), PushGate::State::Quiesced);
}

// ---- ResyncQuiescence：状态机（假时钟）----

// 全协议：begin→Quiescing（拦截）→drain→Quiesced→advance=Execute→
// finish→Running（恢复）。WaitDrain 期间 advance 不提前给 Execute。
TEST(ResyncQuiescenceTest, FullQuiescenceProtocol)
{
    auto gate = make_gate();
    ResyncQuiescence quiescence(gate);
    const auto t0 = std::chrono::steady_clock::now();

    EXPECT_EQ(quiescence.advance(t0), ResyncQuiescence::Step::Idle);
    quiescence.begin(t0);
    EXPECT_EQ(gate->state.load(), PushGate::State::Quiescing);
    EXPECT_FALSE(gate->allows_push());
    // drain 未到：本 tick 无事，不提前执行事务。
    EXPECT_EQ(quiescence.advance(t0 + 10ms), ResyncQuiescence::Step::WaitDrain);

    ASSERT_TRUE(gate->try_mark_quiesced()); // recv strand drain 确认
    EXPECT_FALSE(gate->allows_push()); // Quiesced 仍拦截
    EXPECT_EQ(quiescence.advance(t0 + 11ms), ResyncQuiescence::Step::Execute);

    quiescence.finish(); // 事务完成 → 恢复 push
    EXPECT_EQ(gate->state.load(), PushGate::State::Running);
    EXPECT_TRUE(gate->allows_push());
    EXPECT_EQ(quiescence.advance(t0 + 12ms), ResyncQuiescence::Step::Idle);
}

// 超时分支（不半活）：deadline 前 WaitDrain；到期 Timeout 且 gate 已还原
// Running（WaitDrain 期间 playback 从未 stop，push 恢复流动）；状态机回
// Idle 可重试（resync_pending 由调用方保留）。
TEST(ResyncQuiescenceTest, TimeoutRestoresRunningAndIsRetryable)
{
    auto gate = make_gate();
    ResyncQuiescence quiescence(gate);
    const auto t0 = std::chrono::steady_clock::now();

    quiescence.begin(t0);
    EXPECT_EQ(quiescence.advance(t0 + ResyncQuiescence::kQuiesceTimeout - 1ms),
        ResyncQuiescence::Step::WaitDrain);
    EXPECT_EQ(gate->state.load(), PushGate::State::Quiescing);

    EXPECT_EQ(quiescence.advance(t0 + ResyncQuiescence::kQuiesceTimeout),
        ResyncQuiescence::Step::Timeout);
    EXPECT_EQ(gate->state.load(), PushGate::State::Running); // 不半活
    EXPECT_TRUE(gate->allows_push());
    EXPECT_EQ(quiescence.advance(t0 + ResyncQuiescence::kQuiesceTimeout + 1ms),
        ResyncQuiescence::Step::Idle);

    // 下一 tick 重试：重新 begin 进入新一轮静止。
    quiescence.begin(t0 + ResyncQuiescence::kQuiesceTimeout + 1ms);
    EXPECT_EQ(gate->state.load(), PushGate::State::Quiescing);
    ASSERT_TRUE(gate->try_mark_quiesced());
    EXPECT_EQ(quiescence.advance(t0 + ResyncQuiescence::kQuiesceTimeout + 2ms),
        ResyncQuiescence::Step::Execute);
    quiescence.finish();
    EXPECT_TRUE(gate->allows_push());
}

// 超时还原 Running 后，上一轮迟到的 drain 确认 CAS 失败 → no-op，
// 绝不把恢复后的 push 门重新 gate 住。
TEST(ResyncQuiescenceTest, LateDrainAfterTimeoutIsNoOp)
{
    auto gate = make_gate();
    ResyncQuiescence quiescence(gate);
    const auto t0 = std::chrono::steady_clock::now();

    quiescence.begin(t0);
    EXPECT_EQ(quiescence.advance(t0 + ResyncQuiescence::kQuiesceTimeout),
        ResyncQuiescence::Step::Timeout);
    EXPECT_FALSE(gate->try_mark_quiesced()); // 迟到 drain
    EXPECT_EQ(gate->state.load(), PushGate::State::Running);
    EXPECT_TRUE(gate->allows_push());
}

// 超时轮的迟到 drain 落在**新一轮** Quiescing 上：CAS 成功并推进新一轮。
// 健全性论证（strand FIFO）：任何 drain 任务都排在某个 Quiescing 置位之后
// 投递；先于它入队的 handler 全部排空，后入队的 handler 见非 Running 跳过
// ——与它是哪一轮投递的无关。
TEST(ResyncQuiescenceTest, LateDrainFromTimedOutRoundCompletesNewRound)
{
    auto gate = make_gate();
    ResyncQuiescence quiescence(gate);
    const auto t0 = std::chrono::steady_clock::now();

    quiescence.begin(t0); // 第 1 轮（drain 任务在 strand 积压里迟到）
    EXPECT_EQ(quiescence.advance(t0 + ResyncQuiescence::kQuiesceTimeout),
        ResyncQuiescence::Step::Timeout);
    quiescence.begin(t0 + ResyncQuiescence::kQuiesceTimeout); // 第 2 轮
    EXPECT_TRUE(gate->try_mark_quiesced()); // 第 1 轮迟到 drain 到达
    EXPECT_EQ(quiescence.advance(t0 + ResyncQuiescence::kQuiesceTimeout + 1ms),
        ResyncQuiescence::Step::Execute);
    quiescence.finish();
    EXPECT_TRUE(gate->allows_push());
}

// stop 取消（finish）：WaitDrain 中途还原 Running；迟到 drain no-op。
TEST(ResyncQuiescenceTest, FinishCancelsPendingQuiescence)
{
    auto gate = make_gate();
    ResyncQuiescence quiescence(gate);
    const auto t0 = std::chrono::steady_clock::now();

    quiescence.begin(t0);
    quiescence.finish(); // stop_locked 路径
    EXPECT_EQ(gate->state.load(), PushGate::State::Running);
    EXPECT_EQ(quiescence.advance(t0 + 1ms), ResyncQuiescence::Step::Idle);
    EXPECT_FALSE(gate->try_mark_quiesced());
    EXPECT_TRUE(gate->allows_push());
}

// 超时契约：2s（> 单 push handler 最坏执行时间 + strand 积压排空两个数量级；
// > GUI 500ms control tick，control==ioc 时 drain 必然有机会在窗口内运行）。
TEST(ResyncQuiescenceTest, TimeoutContract)
{
    EXPECT_EQ(ResyncQuiescence::kQuiesceTimeout, 2000ms);
    EXPECT_GT(ResyncQuiescence::kQuiesceTimeout, 500ms);
}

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
        [&received, &pushed, gate](const auto&, std::span<const std::byte>, auto...) {
            received.fetch_add(1, std::memory_order_release);
            if (gate->allows_push()) {
                pushed.fetch_add(1, std::memory_order_release);
            }
        }).has_value());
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
        [&entered, &pushed, gate, release_future](const auto&, std::span<const std::byte>, auto...) {
            entered.store(true, std::memory_order_release);
            release_future.wait(); // 模拟病态停摆的 push handler
            if (gate->allows_push()) {
                pushed.fetch_add(1, std::memory_order_release);
            }
        }).has_value());
    IoThread thread(io);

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
    release.set_value();
    std::promise<void> sentinel;
    auto sentinel_future = sentinel.get_future();
    ASSERT_TRUE(receiver.post_on_strand([&sentinel] { sentinel.set_value(); }));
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

    std::promise<void> ran;
    auto ran_future = ran.get_future();
    EXPECT_TRUE(udp.post_on_receive_strand([&ran] { ran.set_value(); }));
    ASSERT_EQ(ran_future.wait_for(3s), std::future_status::ready);

    EXPECT_FALSE(udp.post_on_receive_strand({})); // 空任务
    udp.stop();
    EXPECT_FALSE(udp.post_on_receive_strand([] { })); // 已 stop
}

// ---- ClientRuntime：非 Running 态安全性（C-2b 范式）----

// Created 态（未连接、无 playout_store_）：poll_control 的 resync 状态机
// 分支安全 no-op；stop 取消静止后仍安全（幂等 teardown 路径）。
TEST(ClientRuntimePushGateTest, PollControlSafeWhenNotRunning)
{
    asio::io_context io;
    aqua::runtime::ClientRuntime runtime(io, make_valid_config());

    EXPECT_EQ(runtime.poll_control(), aqua::runtime::ClientRuntime::ControlPoll::Continue);
    EXPECT_EQ(runtime.state(), aqua::runtime::RuntimeState::Created);
    runtime.stop();
    EXPECT_EQ(runtime.poll_control(), aqua::runtime::ClientRuntime::ControlPoll::Continue);
}