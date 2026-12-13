// 共享 PCM 块环：多打包时长并存的基础设施（每流切分器见 stream_packetizer_test.cpp）。
//
// 这组用例锁的是：
//   1. 环按**帧**存取的连续性（含环绕点），读出来的内容与写入完全一致；
//   2. 掉队的读者不会读到撕裂数据，而是被明确告知"你已经落后到被覆盖"；
//   3. skip 与环绕裁剪之后，媒体时钟（sample index / media frame）仍然可查。

#include "aqua/audio/buffer/audio_block_ring.h"

#include "audio_block_test_data.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <span>
#include <vector>

namespace {

using aqua::audio::AudioBlockRing;

TEST(AudioBlockRingTest, ReadsBackWhatItWroteAcrossTheWrap)
{
    AudioBlockRing ring(kBytesPerFrame, /*capacity_frames=*/8);
    // 写 20 帧（超过两圈），逐段读回。
    ring.write(make_frames(0, 20));
    EXPECT_EQ(ring.written_frames(), 20u);

    std::vector<std::byte> out(8 * kBytesPerFrame);
    const auto copied = ring.read(12, out);
    ASSERT_EQ(copied, 8u);
    for (std::size_t i = 0; i < 8; ++i) {
        EXPECT_EQ(frame_id(out, i), 12 + i) << "环绕点之后的内容仍必须连续";
    }
}

TEST(AudioBlockRingTest, RejectsPartialFrames)
{
    AudioBlockRing ring(kBytesPerFrame, 8);
    const auto whole = make_frames(0, 1);
    const std::span<const std::byte> partial { whole.data(), 3 }; // 半帧
    EXPECT_EQ(ring.write(partial), 0u) << "半帧写入必须拒绝";
    EXPECT_EQ(ring.written_frames(), 0u);
}

TEST(AudioBlockRingTest, OverwrittenDataIsNotServedAsIfFresh)
{
    AudioBlockRing ring(kBytesPerFrame, /*capacity_frames=*/4);
    ring.write(make_frames(0, 10));
    // 只有最后 4 帧还在。
    EXPECT_EQ(ring.readable_from_frame(), 6u);

    std::vector<std::byte> out(4 * kBytesPerFrame);
    EXPECT_EQ(ring.read(0, out), 0u) << "落后到被覆盖时必须返回 0，不能给撕裂数据";
    EXPECT_EQ(ring.read(6, out), 4u);
    EXPECT_EQ(frame_id(out, 0), 6);
}

TEST(AudioBlockRingTest, AvailableCountsOnlyTheUncoveredTail)
{
    AudioBlockRing ring(kBytesPerFrame, 4);
    ring.write(make_frames(0, 4));
    EXPECT_EQ(ring.available(0), 4u);
    EXPECT_EQ(ring.available(4), 0u) << "读到写者位置就没有数据了";
    ring.write(make_frames(4, 1));
    EXPECT_EQ(ring.available(3), 2u);
}

// 跳变只推进媒体时钟、不推进样本下标;作用于跳变点及之后，之前的下标不受影响。
TEST(AudioBlockRingTest, SkipAdvancesMediaClockNotSampleIndex)
{
    AudioBlockRing ring(kBytesPerFrame, 4096);
    ring.write(make_frames(0, 192));
    EXPECT_EQ(ring.written_frames(), 192u);
    EXPECT_EQ(ring.media_frame_at(0).value(), 0u);

    ring.skip(480);
    EXPECT_EQ(ring.written_frames(), 192u) << "skip 不写 PCM";
    EXPECT_EQ(ring.media_frame_at(0).value(), 0u) << "跳变点之前不受影响";
    EXPECT_EQ(ring.media_frame_at(192).value(), 192u + 480u) << "跳变点及之后 +480";

    ring.write(make_frames(192, 96));
    EXPECT_EQ(ring.written_frames(), 288u);
    EXPECT_EQ(ring.media_frame_at(288).value(), 288u + 480u);
    EXPECT_EQ(ring.total_skipped_frames(), 480u);

    ring.skip(240);
    EXPECT_EQ(ring.media_frame_at(288).value(), 288u + 480u + 240u) << "多次跳变累计";
    EXPECT_EQ(ring.total_skipped_frames(), 720u);
}

// 跳变历史被裁剪后，媒体时钟仍须 = 样本下标 + 全部累计跳变
// （base_cum 兜底被折叠掉那部分事件的累计）。
//
// 裁剪口径：`skip()` 折叠的是"已落到 PCM 可读窗口之前"的事件
// （`readable_floor = at - capacity_frames_`，见 audio_block_ring.cpp），
// 历史环的**存储**容量是 `next_power_of_two(capacity_frames + 1)`。
// 所以 4096 帧环大约在 4096 次跳变之后开始折叠；旧版本只跑 1100 次，
// 名字叫 Pruned 却从未进入裁剪路径。这里跑 8300 次，确保 base_cum/base_at
// 的兜底被真正执行。
TEST(AudioBlockRingTest, PrunedHistoryStillServesMediaClock)
{
    constexpr int kFrames = 4096;
    constexpr int kSkips = 8300;
    AudioBlockRing ring(kBytesPerFrame, /*capacity_frames=*/kFrames);
    // 第 i 次（i 从 1 起）：write 使 written=i，skip 落在 at=i、累计=i。
    for (int i = 0; i < kSkips; ++i) {
        ring.write(make_frames(static_cast<std::uint64_t>(i), 1));
        ring.skip(1);
    }
    EXPECT_EQ(ring.total_skipped_frames(), static_cast<std::uint64_t>(kSkips));
    EXPECT_EQ(ring.media_frame_at(static_cast<std::uint64_t>(kSkips)).value(),
        static_cast<std::uint64_t>(kSkips) * 2)
        << "裁剪后媒体时钟仍 = 样本 + 全部累计";
}

// 回归：长时间静默发生在当前样本下标之后，早于所有 skip 的残帧不能被
// 套用这些 skip 的累计偏移。旧实现把 190 映射成 266。
TEST(AudioBlockRingTest, SkipAfterResidualFramesDoesNotShiftEarlierSamples)
{
    AudioBlockRing ring(kBytesPerFrame, /*capacity_frames=*/4096);
    ring.write(make_frames(0, 192));
    for (int i = 0; i < 1100; ++i) {
        ring.skip(1);
    }
    EXPECT_EQ(ring.total_skipped_frames(), 1100u);
    EXPECT_EQ(ring.media_frame_at(190).value(), 190u)
        << "190 帧在静默开始前已写入，不能被 192 处的 skip 推走";
    EXPECT_EQ(ring.media_frame_at(192).value(), 192u + 1100u);
}

// 样本已经低于 media 历史 base 时，不能再返回一个猜出来的时间戳。
TEST(AudioBlockRingTest, SampleBelowMediaFloorHasNoMapping)
{
    AudioBlockRing ring(kBytesPerFrame, /*capacity_frames=*/4);
    ring.write(make_frames(0, 8));
    // 写入推进后 readable floor = 4；base 同步推进到 4。
    for (int i = 0; i < 8; ++i) {
        ring.skip(1);
    }
    EXPECT_FALSE(ring.media_frame_at(0).has_value());
    EXPECT_TRUE(ring.media_frame_at(ring.readable_from_frame()).has_value());
}

} // namespace
