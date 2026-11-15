// 播放时钟与播放策略的纯函数契约：不依赖设备、不依赖线程。
// 这两块是播放路径的"规则层"，行为必须能从代码直接读出来，而不是靠集成测试猜。

#include "aqua/audio/playback/playout_clock.h"
#include "aqua/audio/playback/playout_policy.h"

#include <gtest/gtest.h>

#include <limits>

namespace {

using aqua::audio::geometric_floor_slots;
using aqua::audio::PlayoutClock;
using aqua::audio::PlayoutPolicyConfig;
using aqua::audio::PlayoutReanchorReason;

TEST(PlayoutClockTest, SeedAndAdvanceKeepSequenceAndOffsetConsistent)
{
    PlayoutClock clock;
    EXPECT_FALSE(clock.seeded());
    EXPECT_EQ(clock.frames_remaining_in_slot(), 0u);
    EXPECT_EQ(clock.advance(10), 0u); // 未锚定：不推进

    clock.seed(100, 4);
    EXPECT_TRUE(clock.seeded());
    EXPECT_EQ(clock.sequence(), 100u);
    EXPECT_EQ(clock.offset(), 0u);
    EXPECT_EQ(clock.media_frames(), 400u);
    EXPECT_EQ(clock.frames_remaining_in_slot(), 4u);

    EXPECT_EQ(clock.advance(3), 0u);
    EXPECT_EQ(clock.sequence(), 100u);
    EXPECT_EQ(clock.offset(), 3u);
    EXPECT_EQ(clock.frames_remaining_in_slot(), 1u);

    EXPECT_EQ(clock.advance(1), 1u);
    EXPECT_EQ(clock.sequence(), 101u);
    EXPECT_EQ(clock.offset(), 0u);

    // 一次跨多个槽：序号按整槽数递增，余数留在 offset。
    EXPECT_EQ(clock.advance(9), 2u);
    EXPECT_EQ(clock.sequence(), 103u);
    EXPECT_EQ(clock.offset(), 1u);
    EXPECT_EQ(clock.media_frames(), 103u * 4u + 1u);
}

TEST(PlayoutClockTest, JumpDoesNotChangeEpochButReanchorAndInvalidateDo)
{
    PlayoutClock clock;
    clock.seed(10, 8);
    EXPECT_EQ(clock.epoch(), 0u);

    // 开播选槽不是时间线断裂：epoch 不变。
    clock.jump_to(20);
    EXPECT_EQ(clock.sequence(), 20u);
    EXPECT_EQ(clock.offset(), 0u);
    EXPECT_EQ(clock.epoch(), 0u);

    // 重锚 = 时间线断过：epoch +1。
    clock.reanchor_to(5);
    EXPECT_EQ(clock.sequence(), 5u);
    EXPECT_EQ(clock.epoch(), 1u);

    // 失锚同样是一次断裂。
    clock.invalidate();
    EXPECT_FALSE(clock.seeded());
    EXPECT_EQ(clock.epoch(), 2u);

    clock.reset_epoch();
    EXPECT_EQ(clock.epoch(), 0u);
}

TEST(PlayoutPolicyTest, TargetPacketsDeriveFromMillisecondsWithACeiling)
{
    PlayoutPolicyConfig cfg;
    cfg.initial_target_ms = 0.0;
    EXPECT_EQ(cfg.target_packets(5.0), 0u); // 0 = 不预填充（立即开播）

    cfg.initial_target_ms = 30.0;
    EXPECT_EQ(cfg.target_packets(2.0), 15u);
    EXPECT_EQ(cfg.target_packets(10.0), 3u);
    EXPECT_EQ(cfg.target_packets(100.0), 1u); // ceil(0.3) 至少一包
    EXPECT_EQ(cfg.target_packets(0.0), 1u); // 非法包时长不产生 0 除
}

TEST(PlayoutPolicyTest, TargetFormulaClampsBetweenFloorAndWindowEdge)
{
    PlayoutPolicyConfig cfg;
    cfg.stall_cap_ms = 44.0;
    // 下限 = block + packet = 15；上限 = capacity - 2×packet = 90。
    EXPECT_DOUBLE_EQ(cfg.target_ms_for(0.0, 0.0, 10.0, 5.0, 100.0, cfg.target_floor_ms), 15.0);
    EXPECT_DOUBLE_EQ(cfg.target_ms_for(40.0, 0.0, 10.0, 5.0, 100.0, cfg.target_floor_ms), 55.0);
    EXPECT_DOUBLE_EQ(cfg.target_ms_for(40.0, 20.0, 10.0, 5.0, 100.0, cfg.target_floor_ms), 55.0)
        << "tail 与 stall 取 max，不相加";
    // stall 项被 stall_cap 截断：44 + 10 + 5 = 59，而不是 1000+15。
    EXPECT_DOUBLE_EQ(cfg.target_ms_for(0.0, 1000.0, 10.0, 5.0, 100.0, cfg.target_floor_ms), 59.0);
    // 尾部极大：先被窗口上沿夹住。
    EXPECT_DOUBLE_EQ(cfg.target_ms_for(10'000.0, 0.0, 10.0, 5.0, 100.0, cfg.target_floor_ms), 90.0);

    cfg.target_floor_ms = 50.0;
    EXPECT_DOUBLE_EQ(cfg.target_ms_for(0.0, 0.0, 10.0, 5.0, 100.0, cfg.target_floor_ms), 50.0)
        << "显式下限优先于公式下限";
    // 窗口比下限还小时，不能把下限压到上限之下。
    EXPECT_DOUBLE_EQ(cfg.target_ms_for(0.0, 0.0, 10.0, 5.0, 30.0, cfg.target_floor_ms), 50.0);
}

TEST(PlayoutPolicyTest, ReadyGateOnlyConstrainsTheStart)
{
    const aqua::audio::PlayoutPolicy policy { PlayoutPolicyConfig { } };
    EXPECT_FALSE(policy.ready_to_play(false, false, 100, 10))
        << "未锚定不开始";
    EXPECT_FALSE(policy.ready_to_play(true, false, 9, 10));
    EXPECT_TRUE(policy.ready_to_play(true, false, 10, 10));
    // 已经开始之后不再有停止条件：播放头越过最高已收包也必须继续出静音。
    EXPECT_TRUE(policy.ready_to_play(true, true, 0, 10));
    EXPECT_TRUE(policy.ready_to_play(true, true, 0, 100000));
}

TEST(PlayoutPolicyTest, ReanchorThresholdsAreSeparateForWindowAndLate)
{
    PlayoutPolicyConfig cfg;
    cfg.reanchor_after_rejects = 3;
    cfg.late_reanchor_ms = 100.0;
    aqua::audio::PlayoutPolicy policy { cfg };

    EXPECT_EQ(policy.reanchor_reason(2), PlayoutReanchorReason::None);
    EXPECT_EQ(policy.reanchor_reason(3), PlayoutReanchorReason::OutOfWindowBurst);

    // Late 的门限按毫秒折算成包数：5 ms 包 → 20 包；20 ms 包 → 5 包。
    EXPECT_EQ(policy.late_reanchor_packets(5.0), 20u);
    EXPECT_EQ(policy.late_reanchor_packets(20.0), 5u);
    EXPECT_EQ(policy.late_reanchor_reason(19, 5.0), PlayoutReanchorReason::None);
    EXPECT_EQ(policy.late_reanchor_reason(20, 5.0), PlayoutReanchorReason::LateBurst);

    cfg.late_reanchor_ms = 0.0; // 关闭
    aqua::audio::PlayoutPolicy no_late { cfg };
    EXPECT_EQ(no_late.late_reanchor_packets(5.0), 0u);
    EXPECT_EQ(no_late.late_reanchor_reason(1000, 5.0), PlayoutReanchorReason::None);

    // 0 的语义是"每次越窗都算一次 burst"（不是关闭）：该字段没有 disable 语义。
    cfg.reanchor_after_rejects = 0;
    aqua::audio::PlayoutPolicy immediate { cfg };
    EXPECT_EQ(immediate.reanchor_reason(1), PlayoutReanchorReason::OutOfWindowBurst);
}

TEST(PlayoutPolicyTest, CooldownFollowsTheCallbackPeriod)
{
    PlayoutPolicyConfig cfg;
    cfg.reanchor_cooldown_ms = 56.0;
    EXPECT_DOUBLE_EQ(cfg.effective_cooldown_ms(0.0), 56.0)
        << "EWMA 未建立时退回固定下限";
    EXPECT_DOUBLE_EQ(cfg.effective_cooldown_ms(10.0), 56.0);
    // 100 ms 的设备：一次 pull 就跨过 56 ms，冷却必须按两个真实周期算。
    EXPECT_DOUBLE_EQ(cfg.effective_cooldown_ms(100.0), 200.0);
}

TEST(PlayoutPolicyTest, ConcealmentCapIsTimeBasedNotPacketBased)
{
    PlayoutPolicyConfig cfg;
    cfg.max_plc_ms = 50.0;
    EXPECT_EQ(cfg.max_plc_packets(5.0), 10u);
    EXPECT_EQ(cfg.max_plc_packets(10.0), 5u);
    EXPECT_EQ(cfg.max_plc_packets(20.0), 2u);
    cfg.max_plc_ms = 0.0;
    EXPECT_EQ(cfg.max_plc_packets(5.0), 0u) << "0 = 关闭掩盖（不是允许 1 包）";
}

TEST(PlayoutPolicyTest, GeometricFloorCoversOneCallbackPlusOneCaptureBlock)
{
    // PCM 细槽：336 帧回调 + 10 ms 采集块 = 816 帧 / 175 = 4.66 → 5 槽。
    EXPECT_EQ(geometric_floor_slots(336, 175, 48000), 5u);
    // Opus 粗槽（10 ms）：2 槽 + 一槽粗槽余量 = 3 槽。
    EXPECT_EQ(geometric_floor_slots(336, 480, 48000), 3u);
    EXPECT_EQ(geometric_floor_slots(0, 175, 48000), 0u);
    EXPECT_EQ(geometric_floor_slots(336, 0, 48000), 0u);
}

// P0.4：几何地板的采集块可用实测值替代写死 10ms。PCM 2ms 槽（F=96）、336 帧回调：
// 默认 10ms 块 → 9 槽；实测 7ms 块（336 帧）→ 7 槽。地板下降，target 随之下降。
TEST(PlayoutPolicyTest, GeometricFloorUsesMeasuredCaptureBlock)
{
    EXPECT_EQ(geometric_floor_slots(336, 96, 48000), 9u) << "默认 10ms 采集块";
    EXPECT_EQ(geometric_floor_slots(336, 96, 48000, 336), 7u) << "实测 7ms 采集块";
    EXPECT_EQ(geometric_floor_slots(336, 96, 48000, 0), 9u) << "0 = 退回默认 10ms";
}

} // namespace
