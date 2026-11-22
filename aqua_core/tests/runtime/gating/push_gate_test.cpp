// PushGate 原子门语义：Running 放行 / Quiescing、Quiesced 拦截 /
// try_mark_quiesced 只接受 Quiescing→Quiesced（迟到任务 no-op）。

#include "aqua/runtime/gating/push_gate.h"

#include <gtest/gtest.h>

#include <atomic>

namespace {

using aqua::runtime::PushGate;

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
