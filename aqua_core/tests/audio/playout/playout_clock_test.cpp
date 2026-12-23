// 播放时钟的纯函数契约：不依赖设备、不依赖线程。
// 这块是播放路径的"规则层"，行为必须能从代码直接读出来，而不是靠集成测试猜。

#include "aqua/audio/playback/playout/playout_clock.h"

#include <gtest/gtest.h>

#include <cstdint>

namespace {

using aqua::audio::PlayoutClock;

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

// ---- 精确 P ↔ 槽 k 映射（亚槽余数不丢）----

// P 落在槽中间：m_k ≠ k×F（亚槽相位 r=32），offset=P−m，P 不被量化到 k×F。
TEST(PlayoutClockTest, ExactMediaDecoupledFromSlotGrid)
{
    PlayoutClock clock;
    clock.seed(8, 96); // k=8, P=768, m 默认 768
    EXPECT_EQ(clock.media_frames(), 768u);
    clock.set_packet_start(800); // m_8=800（r=32，源亚槽跳变后）
    EXPECT_EQ(clock.packet_start(), 800u);
    EXPECT_EQ(clock.offset(), 0u); // P=768 < m=800 → 洞，offset 0
    EXPECT_EQ(clock.frames_remaining_in_packet(), 128u); // 800+96−768
    (void)clock.advance(82); // P=850，仍在包 [800,896) 内
    EXPECT_EQ(clock.media_frames(), 850u);
    EXPECT_EQ(clock.sequence(), 8u); // 未跨包尾，k 不动
    EXPECT_EQ(clock.offset(), 50u); // 850−800，精确槽内偏移
}

// 重锚 H−T 非 F 倍数：P_t=850 精确保留（不量化到 k_t×F=768），BL=H−P==T。
// F=96, H=1000（=media_frontier 904 + F，最后一包在槽中间）, T=150 → P_t=850, k_t=8。
TEST(PlayoutClockTest, ReanchorToMediaPreservesIntraSlotOffsetAndDepth)
{
    PlayoutClock clock;
    clock.seed(0, 96);
    const std::uint64_t H = 1000; // media_frontier(904) + F(96)，亚槽前沿
    const std::uint64_t T = 150;
    const std::uint64_t P_t = H - T; // 850
    const std::uint64_t k_t = P_t / 96; // 8
    clock.reanchor_to_media(P_t, k_t);
    EXPECT_EQ(clock.media_frames(), 850u) << "P_t 精确，不量化到 768";
    EXPECT_EQ(clock.sequence(), 8u);
    EXPECT_EQ(clock.epoch(), 1u);
    EXPECT_EQ(H - clock.media_frames(), T) << "depth==T 精确";
    clock.set_packet_start(800); // pull 喂 m_8
    EXPECT_EQ(clock.offset(), 50u); // 850−800 槽内偏移保留
}

// advance 跨的是包尾 m+F（不是 F 网格）：m_8=800，包尾 896，跨过后 k=9。
TEST(PlayoutClockTest, AdvanceCrossesPacketBoundaryNotGrid)
{
    PlayoutClock clock;
    clock.seed(8, 96);
    clock.set_packet_start(800); // 包 [800,896)
    (void)clock.advance(82); // P=850
    EXPECT_EQ(clock.advance(46), 1u); // P=896 >= 896 → 跨 1 包
    EXPECT_EQ(clock.media_frames(), 896u);
    EXPECT_EQ(clock.sequence(), 9u);
    // m+=F=896（连续包假设；pull 路径会喂真实 m_9）；P=896 精确。
    EXPECT_EQ(clock.packet_start(), 896u);
}

// 对齐流（m=k×F）下新 advance 与旧槽量化行为一致（回归护栏）。
TEST(PlayoutClockTest, AlignedStreamAdvanceMatchesLegacyGrid)
{
    PlayoutClock clock;
    clock.seed(100, 4);
    EXPECT_EQ(clock.advance(3), 0u);
    EXPECT_EQ(clock.offset(), 3u);
    EXPECT_EQ(clock.advance(1), 1u);
    EXPECT_EQ(clock.sequence(), 101u);
    EXPECT_EQ(clock.advance(9), 2u);
    EXPECT_EQ(clock.sequence(), 103u);
    EXPECT_EQ(clock.offset(), 1u);
    EXPECT_EQ(clock.media_frames(), 103u * 4u + 1u);
}

} // namespace
