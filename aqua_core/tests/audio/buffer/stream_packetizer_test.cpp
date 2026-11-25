// 共享 PCM 块环的每流切分器：两条不同帧长的流读同一个环，各自切出各自的
// 边界，样本内容不重不漏；掉队后重新对齐并计数。

#include "aqua/audio/buffer/audio_block_ring.h"
#include "aqua/audio/buffer/stream_packetizer.h"

#include "audio_block_test_data.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <vector>

namespace {

using aqua::audio::AudioBlockRing;
using aqua::audio::StreamPacketizer;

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
    EXPECT_EQ(ring.media_frame_at(first->first_frame).value(), 0u);

    const auto second = packetizer.next(ring, out);
    ASSERT_TRUE(second.has_value());
    EXPECT_EQ(ring.media_frame_at(second->first_frame).value(), 96u)
        << "无跳变时媒体时钟 = 样本下标，按帧数递增";
}

} // namespace
