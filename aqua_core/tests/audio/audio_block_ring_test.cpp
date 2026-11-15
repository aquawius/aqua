// 共享 PCM 块环与每流切分器：多打包时长并存的基础设施。
//
// 这组用例锁的是三件事：
//   1. 环按**帧**存取的连续性（含环绕点），读出来的内容与写入完全一致；
//   2. 掉队的读者不会读到撕裂数据，而是被明确告知"你已经落后到被覆盖"；
//   3. 两条不同帧长的流读同一个环，各自切出各自的边界，样本内容不重不漏。

#include "aqua/audio/queue/audio_block_ring.h"
#include "aqua/audio/queue/stream_packetizer.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace {

using aqua::audio::AudioBlockRing;
using aqua::audio::StreamPacketizer;

constexpr std::uint32_t kBytesPerFrame = 8; // 立体声 f32

// 每帧内容 = 帧序号（放在前两字节），便于断言"读到的是哪一帧"。
std::vector<std::byte> make_frames(std::uint64_t first, std::uint32_t count)
{
    std::vector<std::byte> out(static_cast<std::size_t>(count) * kBytesPerFrame);
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto value = static_cast<std::uint16_t>(first + i);
        out[i * kBytesPerFrame] = static_cast<std::byte>(value & 0xFF);
        out[i * kBytesPerFrame + 1] = static_cast<std::byte>(value >> 8);
    }
    return out;
}

std::uint16_t frame_id(const std::vector<std::byte>& buffer, std::size_t index)
{
    const auto offset = index * kBytesPerFrame;
    return static_cast<std::uint16_t>(
        std::to_integer<std::uint8_t>(buffer[offset])
        | (std::to_integer<std::uint8_t>(buffer[offset + 1]) << 8));
}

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

// ---- 每流切分器 ----

TEST(StreamPacketizerTest, TwoStreamsSliceTheSameRingAtTheirOwnBoundaries)
{
    // 一条 2 ms 的流（96 帧）和一条 5 ms 的流（240 帧）读同一个环。
    AudioBlockRing ring(kBytesPerFrame, /*capacity_frames=*/2000);
    StreamPacketizer fast(96, kBytesPerFrame);
    StreamPacketizer slow(240, kBytesPerFrame);

    ring.write(make_frames(0, 480)); // 10 ms @48k

    std::array<std::vector<std::byte>, 2> buffers { std::vector<std::byte>(96 * kBytesPerFrame),
        std::vector<std::byte>(240 * kBytesPerFrame) };

    // 2 ms 流切 5 帧，起点 0/96/192/288/384。
    for (int i = 0; i < 5; ++i) {
        const auto slice = fast.next(ring, buffers[0]);
        ASSERT_TRUE(slice.has_value());
        EXPECT_EQ(slice->first_frame, static_cast<std::uint64_t>(i) * 96);
        EXPECT_EQ(slice->frame_count, 96u);
        EXPECT_EQ(frame_id(buffers[0], 0), static_cast<std::uint16_t>(i * 96))
            << "每帧内容必须从自己的起点开始（不重不漏）";
    }
    // 5 ms 流切 2 帧，起点 0/240。
    for (int i = 0; i < 2; ++i) {
        const auto slice = slow.next(ring, buffers[1]);
        ASSERT_TRUE(slice.has_value());
        EXPECT_EQ(slice->first_frame, static_cast<std::uint64_t>(i) * 240);
        EXPECT_EQ(frame_id(buffers[1], 0), static_cast<std::uint16_t>(i * 240));
    }
    // 两条流都取完了：再要就没有了（不伪造补零帧）。
    EXPECT_FALSE(fast.next(ring, buffers[0]).has_value());
    EXPECT_FALSE(slow.next(ring, buffers[1]).has_value());
}

TEST(StreamPacketizerTest, WaitsForAWholeFrameInsteadOfSplittingOne)
{
    AudioBlockRing ring(kBytesPerFrame, 512);
    StreamPacketizer packetizer(240, kBytesPerFrame);
    std::vector<std::byte> out(240 * kBytesPerFrame);

    ring.write(make_frames(0, 239));
    EXPECT_FALSE(packetizer.next(ring, out).has_value()) << "差一帧就不能出包";
    ring.write(make_frames(239, 1));
    ASSERT_TRUE(packetizer.next(ring, out).has_value());
    EXPECT_EQ(packetizer.cursor(), 240u);
}

TEST(StreamPacketizerTest, AStreamThatFellBehindResyncsAndCountsTheSkip)
{
    AudioBlockRing ring(kBytesPerFrame, /*capacity_frames=*/240);
    StreamPacketizer packetizer(240, kBytesPerFrame);
    std::vector<std::byte> out(240 * kBytesPerFrame);

    // 读者一帧都没取，写者写满两圈：游标 0 已经落后到被覆盖。
    ring.write(make_frames(0, 480));
    const auto slice = packetizer.next(ring, out);
    ASSERT_TRUE(slice.has_value()) << "掉队后必须重新对齐，而不是永远返回空";
    EXPECT_EQ(slice->first_frame, 240u) << "对齐到最旧仍可读的帧";
    EXPECT_EQ(packetizer.skipped_frames(), 240u);
    EXPECT_EQ(packetizer.resyncs(), 1u);
}

TEST(StreamPacketizerTest, MediaClockIsSampleIndexWithoutSkips)
{
    AudioBlockRing ring(kBytesPerFrame, 512);
    StreamPacketizer packetizer(96, kBytesPerFrame);
    std::vector<std::byte> out(96 * kBytesPerFrame);

    ring.write(make_frames(0, 192));
    const auto first = packetizer.next(ring, out);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(ring.media_frame_at(first->first_frame), 0u);

    const auto second = packetizer.next(ring, out);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(ring.media_frame_at(second->first_frame), 96u)
        << "无跳变时媒体时钟 = 样本下标，按帧数递增";
}

// 跳变只推进媒体时钟、不推进样本下标;作用于跳变点及之后，之前的下标不受影响。
TEST(AudioBlockRingTest, SkipAdvancesMediaClockNotSampleIndex)
{
    AudioBlockRing ring(kBytesPerFrame, 4096);
    ring.write(make_frames(0, 192));
    EXPECT_EQ(ring.written_frames(), 192u);
    EXPECT_EQ(ring.media_frame_at(0), 0u);

    ring.skip(480);
    EXPECT_EQ(ring.written_frames(), 192u) << "skip 不写 PCM";
    EXPECT_EQ(ring.media_frame_at(0), 0u) << "跳变点之前不受影响";
    EXPECT_EQ(ring.media_frame_at(192), 192u + 480u) << "跳变点及之后 +480";

    ring.write(make_frames(192, 96));
    EXPECT_EQ(ring.written_frames(), 288u);
    EXPECT_EQ(ring.media_frame_at(288), 288u + 480u);
    EXPECT_EQ(ring.total_skipped_frames(), 480u);

    ring.skip(240);
    EXPECT_EQ(ring.media_frame_at(288), 288u + 480u + 240u) << "多次跳变累计";
    EXPECT_EQ(ring.total_skipped_frames(), 720u);
}

// ---- 跳变事件流（P1：把"源确切跳了多少"显式暴露给下游）----

using aqua::audio::RingSkipEvent;

TEST(AudioBlockRingTest, NoSkipYieldsNoEvents)
{
    AudioBlockRing ring(kBytesPerFrame, 512);
    ring.write(make_frames(0, 192));
    std::array<RingSkipEvent, 8> events { };
    EXPECT_EQ(ring.read_skip_events(0, events), 0u);
}

TEST(AudioBlockRingTest, SkipEventCarriesPerEventFramesAndMediaPosition)
{
    AudioBlockRing ring(kBytesPerFrame, 4096);
    ring.write(make_frames(0, 192));
    ring.skip(480);
    ring.write(make_frames(192, 96)); // written = 288

    std::array<RingSkipEvent, 8> events { };
    ASSERT_EQ(ring.read_skip_events(0, events), 1u);
    EXPECT_EQ(events[0].sample_index, 192u) << "跳变发生在写下一块之前的样本下标";
    EXPECT_EQ(events[0].frames, 480u);
    EXPECT_EQ(events[0].media_frame, 192u + 480u) << "= sample_index + 累计跳变";
}

TEST(AudioBlockRingTest, MultipleSkipsDifferencedNotCumulative)
{
    AudioBlockRing ring(kBytesPerFrame, 4096);
    ring.write(make_frames(0, 192));
    ring.skip(480);
    ring.write(make_frames(192, 96)); // written = 288
    ring.skip(240);

    std::array<RingSkipEvent, 8> events { };
    ASSERT_EQ(ring.read_skip_events(0, events), 2u);
    EXPECT_EQ(events[0].sample_index, 192u);
    EXPECT_EQ(events[0].frames, 480u);
    EXPECT_EQ(events[0].media_frame, 672u);
    EXPECT_EQ(events[1].sample_index, 288u);
    EXPECT_EQ(events[1].frames, 240u) << "必须是单次帧数，不是累计 720";
    EXPECT_EQ(events[1].media_frame, 288u + 720u);
}

TEST(AudioBlockRingTest, EventsAreConsumedIncrementallyBySampleIndex)
{
    AudioBlockRing ring(kBytesPerFrame, 4096);
    ring.write(make_frames(0, 192));
    ring.skip(480);
    ring.write(make_frames(192, 96));
    ring.skip(240);

    std::array<RingSkipEvent, 8> events { };
    ASSERT_EQ(ring.read_skip_events(0, events), 2u);
    // 以最后一条的 sample_index 作为下次 after：严格大于，不重复消费。
    EXPECT_EQ(ring.read_skip_events(events[1].sample_index, events), 0u);
    // 只取第一条之后的：得到第二条。
    ASSERT_EQ(ring.read_skip_events(events[0].sample_index, events), 1u);
    EXPECT_EQ(events[0].sample_index, 288u);
}

TEST(AudioBlockRingTest, SmallBufferYieldsPrefixThenResumes)
{
    AudioBlockRing ring(kBytesPerFrame, 4096);
    ring.write(make_frames(0, 192));
    ring.skip(480);
    ring.write(make_frames(192, 96));
    ring.skip(240);

    std::array<RingSkipEvent, 1> events { };
    ASSERT_EQ(ring.read_skip_events(0, events), 1u) << "缓冲不足只给前缀";
    EXPECT_EQ(events[0].sample_index, 192u);
    ASSERT_EQ(ring.read_skip_events(events[0].sample_index, events), 1u);
    EXPECT_EQ(events[0].sample_index, 288u);
    EXPECT_EQ(events[0].frames, 240u) << "续读时单次帧数仍正确（prev 从 base 重算）";
}

TEST(AudioBlockRingTest, PrunedHistoryStillServesRecentEventsWithCorrectFrames)
{
    AudioBlockRing ring(kBytesPerFrame, /*capacity_frames=*/4096);
    // 1100 次"写 1 帧 + 跳 1 帧"，超过 kMaxSkipHistory(1024) 触发裁剪。
    // 第 i 次（i 从 1 起）：written=i，skip 落在 at=i、累计=i。
    for (int i = 0; i < 1100; ++i) {
        ring.write(make_frames(static_cast<std::uint64_t>(i), 1));
        ring.skip(1);
    }
    EXPECT_EQ(ring.total_skipped_frames(), 1100u);
    EXPECT_EQ(ring.media_frame_at(1100), 2200u) << "裁剪后媒体时钟仍 = 样本 + 全部累计";

    std::array<RingSkipEvent, 16> events { };
    const auto n = ring.read_skip_events(1090, events);
    ASSERT_EQ(n, 10u) << "at=1091..1100 共 10 条仍在窗口内";
    for (std::size_t i = 0; i < n; ++i) {
        const auto at = 1091u + i;
        EXPECT_EQ(events[i].sample_index, at);
        EXPECT_EQ(events[i].frames, 1u) << "裁剪兜底后单次帧数仍须正确";
        EXPECT_EQ(events[i].media_frame, at + at);
    }
}


} // namespace
