// ResyncQuiescence 静止协议状态机（假时钟注入，确定性）：
// begin→WaitDrain→drain→Execute→finish 全协议；超时分支还原 Running
// （不半活）+ 可重试；stop 取消（finish）后迟到 drain no-op；
// 超时轮的迟到 drain 落在新一轮 Quiescing 上仍健全（strand FIFO 论证）。

#include "aqua/runtime/gating/push_gate.h"
#include "aqua/runtime/gating/resync_quiescence.h"

#include "gating_test_support.h"

#include <gtest/gtest.h>

#include <chrono>

namespace {

using aqua::runtime::PushGate;
using aqua::runtime::ResyncQuiescence;
using aqua::runtime::make_gate;
using namespace std::chrono_literals;

} // namespace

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
