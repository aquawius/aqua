// observe_timeline_jump 的 u64 语义（P1.0a Commit 3）：seq==prev+1 且 ts 差 != F
// 才计跳变（只观测，不触发播放动作）。u64 天然跨 wrap；相隔 65536 的序号不再
// 因 u16 截断别名成"相邻"。

#include "aqua/runtime/timeline_jump.h"

#include <gtest/gtest.h>

#include <cstdint>

namespace {

constexpr std::uint32_t kF = 96; // PCM 2ms

TEST(TimelineJumpTest, ContiguousSeqWithExactDeltaIsNotAJump)
{
    std::uint64_t jumps = 0;
    EXPECT_EQ(aqua::runtime::observe_timeline_jump(true, 100, 1000, 101, 1000 + kF, kF, jumps),
        0u);
    EXPECT_EQ(jumps, 0u);
}

TEST(TimelineJumpTest, ContiguousSeqWithWrongDeltaIsObserved)
{
    std::uint64_t jumps = 0;
    EXPECT_EQ(aqua::runtime::observe_timeline_jump(true, 100, 1000, 101, 1000 + 479, kF, jumps),
        479u);
    EXPECT_EQ(jumps, 1u);
}

TEST(TimelineJumpTest, NonContiguousSeqIsNeverAJump)
{
    std::uint64_t jumps = 0;
    EXPECT_EQ(aqua::runtime::observe_timeline_jump(true, 100, 1000, 105, 1000 + 5 * kF, kF, jumps),
        0u);
    EXPECT_EQ(jumps, 0u);
}

TEST(TimelineJumpTest, NoPrevIsNeverAJump)
{
    std::uint64_t jumps = 0;
    EXPECT_EQ(aqua::runtime::observe_timeline_jump(false, 0, 0, 1, 500, kF, jumps), 0u);
    EXPECT_EQ(jumps, 0u);
}

// 跨 65535→65536：u64 prev+1 天然连续（旧 u16 回绕算术在此也正确，口径不变）。
TEST(TimelineJumpTest, JumpAcrossU16WrapIsObserved)
{
    std::uint64_t jumps = 0;
    EXPECT_EQ(
        aqua::runtime::observe_timeline_jump(true, 65535, 1000, 65536, 1000 + 479, kF, jumps),
        479u);
    EXPECT_EQ(jumps, 1u);
}

// P1.0a 修复：u16 截断下相隔 65536 的序号别名成"相邻"（65535→131072 的 raw
// 都是 0 == u16(65535+1)），会误计跳变；u64 下这是大 gap，不得计数。
TEST(TimelineJumpTest, AliasedU16AdjacencyIsNotContiguousInU64)
{
    std::uint64_t jumps = 0;
    EXPECT_EQ(
        aqua::runtime::observe_timeline_jump(true, 65535, 1000, 131072, 1000 + 479, kF, jumps),
        0u);
    EXPECT_EQ(jumps, 0u);
}

// timestamp 回绕：无符号回绕即正确差值（u32 语义不变）。
TEST(TimelineJumpTest, TimestampWrapDeltaIsUnsigned)
{
    std::uint64_t jumps = 0;
    const std::uint32_t prev_ts = 0xFFFFFFFFu - 10;
    const std::uint32_t ts = prev_ts + kF + 5; // 回绕
    EXPECT_EQ(aqua::runtime::observe_timeline_jump(true, 100, prev_ts, 101, ts, kF, jumps),
        kF + 5);
    EXPECT_EQ(jumps, 1u);
}

} // namespace