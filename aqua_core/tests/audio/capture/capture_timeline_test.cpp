// CaptureTimeline 验收用例（重构后：写环 + 报告跳变，不打包/不合成静音）：
//   - 真实 PCM 原样 write 进媒体环;QPC 缺口以帧为单位 skip（丢失内容）;
//   - 源静默 tick 只 skip 不 write（线上安静）;
//   - DATA_DISCONTINUITY 不抑制 QPC 缺口;close_stream 解除墙钟锚点;
//   - 亚帧缺口/抖动不 skip。打包/seq/ts 由各流切分器负责，不在本层。

#include "aqua/audio/capture/capture_timeline.h"

#include "aqua/audio/audio_block.h"
#include "aqua/audio/audio_format.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace {

using aqua::audio::AudioBlock;
using aqua::audio::AudioBlockFlag;
using aqua::audio::AudioEncoding;
using aqua::audio::AudioFormat;
using aqua::audio::CaptureTimeline;

constexpr std::uint64_t kRate = 48000;
constexpr std::byte kRealSample { 0x11 };

// 媒体环替身：记录 write/skip 调用（u8 单声道，字节数 = 帧数）。
struct MockSink {
    std::uint64_t written_frames = 0;
    std::uint64_t skipped_frames = 0;
    std::vector<std::uint64_t> skips;
    std::vector<std::uint64_t> writes;
    void write(std::span<const std::byte> bytes) noexcept
    {
        written_frames += bytes.size();
        writes.push_back(bytes.size());
    }
    void skip(std::uint64_t frames) noexcept
    {
        skipped_frames += frames;
        skips.push_back(frames);
    }
};

AudioFormat mono_u8_48k()
{
    return AudioFormat { AudioEncoding::PCM_U8, 1, 48000 };
}

std::uint64_t frames_to_ns(std::uint64_t frames)
{
    return frames * 1'000'000'000ULL / kRate;
}

AudioBlock block_of(std::size_t frames, std::uint64_t qpc_ns,
    std::vector<std::byte>& storage, std::uint32_t flags = 0)
{
    storage.assign(frames, kRealSample);
    return AudioBlock { std::span<const std::byte>(storage.data(), storage.size()),
        0, qpc_ns, static_cast<std::uint32_t>(frames), flags };
}

AudioBlock tick_of(std::uint64_t qpc_ns)
{
    return AudioBlock { { }, 0, qpc_ns, 0,
        static_cast<std::uint32_t>(AudioBlockFlag::TimelineTick) };
}

TEST(CaptureTimelineTest, ContinuousBlocksWritePcmWithoutSkip)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(mono_u8_48k());
    MockSink sink;

    timeline.push(block_of(4, 0, storage), sink);
    timeline.push(block_of(4, frames_to_ns(4), storage), sink);
    timeline.push(block_of(4, frames_to_ns(8), storage), sink);

    EXPECT_EQ(sink.writes.size(), 3u);
    EXPECT_EQ(sink.written_frames, 12u);
    EXPECT_EQ(sink.skipped_frames, 0u);
    EXPECT_EQ(timeline.discontinuities(), 0u);
}

// 真实块 QPC 缺口 = 丢失内容 → skip 缺口帧数，再 write 本块。
TEST(CaptureTimelineTest, RealBlockQpcGapIsSkipped)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(mono_u8_48k());
    MockSink sink;

    const std::uint64_t qpc0 = 1'000'000;
    timeline.push(block_of(6, qpc0, storage), sink);
    // 10ms 缺口 = 480 帧。
    const std::uint64_t next_qpc = qpc0 + frames_to_ns(6) + frames_to_ns(480);
    timeline.push(block_of(4, next_qpc, storage), sink);

    ASSERT_EQ(sink.skips.size(), 1u);
    EXPECT_EQ(sink.skips[0], 480u);
    EXPECT_EQ(sink.skipped_frames, 480u);
    EXPECT_EQ(sink.written_frames, 10u); // 6 + 4，不合成静音
    EXPECT_EQ(timeline.skipped_gaps(), 1u);
    EXPECT_EQ(timeline.discontinuities(), 1u);
}

TEST(CaptureTimelineTest, DiscontinuityFlagDoesNotSuppressQpcGap)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(mono_u8_48k());
    MockSink sink;

    const std::uint64_t qpc0 = 1'000'000;
    timeline.push(block_of(4, qpc0, storage), sink);
    const std::uint64_t next_qpc = qpc0 + frames_to_ns(4) + frames_to_ns(480);
    timeline.push(block_of(4, next_qpc, storage,
                      static_cast<std::uint32_t>(AudioBlockFlag::DataDiscontinuity)),
        sink);

    EXPECT_EQ(timeline.discontinuities(), 1u);
    EXPECT_EQ(sink.skipped_frames, 480u);
    EXPECT_EQ(sink.written_frames, 8u);
}

TEST(CaptureTimelineTest, TimestampErrorWritesPcmWithoutInventingGap)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(mono_u8_48k());
    MockSink sink;
    const std::uint64_t qpc0 = 1'000'000;
    timeline.push(block_of(4, qpc0, storage), sink);

    const auto invalid = static_cast<std::uint32_t>(AudioBlockFlag::TimestampError);
    timeline.push(block_of(480, qpc0 + 10'000'000'000ULL, storage, invalid), sink);
    timeline.push(block_of(4, qpc0 + frames_to_ns(4 + 480), storage), sink);

    EXPECT_EQ(sink.written_frames, 488u);
    EXPECT_EQ(sink.skipped_frames, 0u);
    EXPECT_EQ(timeline.discontinuities(), 0u);
    EXPECT_EQ(timeline.skipped_gaps(), 0u);
}

TEST(CaptureTimelineTest, TimestampErrorDoesNotHideFollowingRealGap)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(mono_u8_48k());
    MockSink sink;
    const std::uint64_t qpc0 = 1'000'000;
    timeline.push(block_of(4, qpc0, storage), sink);

    const auto invalid = static_cast<std::uint32_t>(AudioBlockFlag::TimestampError);
    timeline.push(block_of(480, qpc0 + 10'000'000'000ULL, storage, invalid), sink);
    timeline.push(block_of(4, qpc0 + frames_to_ns(4 + 480 + 480), storage), sink);

    EXPECT_EQ(sink.written_frames, 488u);
    EXPECT_EQ(sink.skipped_frames, 480u);
    EXPECT_EQ(timeline.skipped_gaps(), 1u);
}

TEST(CaptureTimelineTest, WallClockAnchorSaturatesInsteadOfWrapping)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(mono_u8_48k());
    MockSink sink;
    const auto max = std::numeric_limits<std::uint64_t>::max();
    timeline.push(block_of(480, max - 1'000, storage), sink);
    timeline.push(block_of(4, max - 100, storage), sink);

    EXPECT_EQ(sink.written_frames, 484u);
    EXPECT_EQ(sink.skipped_frames, 0u);
    EXPECT_EQ(timeline.discontinuities(), 0u);
}

TEST(CaptureTimelineTest, TickAtSaturatedAnchorDoesNotWrap)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(mono_u8_48k());
    MockSink sink;
    const auto max = std::numeric_limits<std::uint64_t>::max();
    timeline.push(block_of(4, max - 98'333, storage), sink); // 锚点距 max 约 15us
    timeline.push(tick_of(max), sink);
    timeline.push(block_of(4, max, storage), sink);

    EXPECT_EQ(sink.written_frames, 8u);
    EXPECT_EQ(sink.skipped_frames, 1u);
    EXPECT_EQ(timeline.skip_ticks(), 1u);
}

TEST(CaptureTimelineTest, SubMillisecondQpcJitterDoesNotSkip)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(mono_u8_48k());
    MockSink sink;

    const std::uint64_t qpc0 = 1'000'000;
    timeline.push(block_of(4, qpc0, storage), sink);
    timeline.push(block_of(4, qpc0 + frames_to_ns(4) + 500'000, storage), sink);

    EXPECT_EQ(sink.skipped_frames, 0u);
    EXPECT_EQ(timeline.discontinuities(), 0u);
    EXPECT_EQ(sink.written_frames, 8u);
}

// 源静默 tick：只 skip 不 write（线上安静，省带宽）。
TEST(CaptureTimelineTest, TicksSkipWithoutWriting)
{
    CaptureTimeline timeline(mono_u8_48k());
    MockSink sink;
    std::vector<std::byte> storage;
    const std::uint64_t qpc0 = 5'000'000;
    timeline.push(block_of(4, qpc0, storage), sink);
    const std::uint64_t end = qpc0 + frames_to_ns(4);

    timeline.push(tick_of(end + frames_to_ns(96)), sink); // 2ms = 96 帧
    EXPECT_EQ(sink.skips.size(), 1u);
    EXPECT_EQ(sink.skips[0], 96u);
    EXPECT_EQ(sink.writes.size(), 1u) << "tick 不写 PCM";
    EXPECT_EQ(timeline.skip_ticks(), 1u);

    timeline.push(tick_of(end + frames_to_ns(192)), sink); // 再 96 帧
    EXPECT_EQ(sink.skipped_frames, 192u);
    EXPECT_EQ(sink.writes.size(), 1u);
}

TEST(CaptureTimelineTest, SubFrameTickIsHeldAsDebt)
{
    CaptureTimeline timeline(mono_u8_48k());
    MockSink sink;
    std::vector<std::byte> storage;
    const std::uint64_t qpc0 = 7'000'000;
    timeline.push(block_of(4, qpc0, storage), sink);
    const std::uint64_t end = qpc0 + frames_to_ns(4);

    timeline.push(tick_of(end + 10'000), sink); // ~0.48 帧 < 1 帧
    EXPECT_EQ(sink.skips.size(), 0u);
    EXPECT_EQ(timeline.skip_ticks(), 0u);

    timeline.push(tick_of(end + frames_to_ns(48)), sink); // 累计 1 帧
    EXPECT_EQ(sink.skips.size(), 1u);
    EXPECT_EQ(sink.skips[0], 48u);
}

TEST(CaptureTimelineTest, ResumeAfterTickContinues)
{
    CaptureTimeline timeline(mono_u8_48k());
    MockSink sink;
    std::vector<std::byte> storage;
    const std::uint64_t qpc0 = 9'000'000;
    timeline.push(block_of(4, qpc0, storage), sink);
    const std::uint64_t end = qpc0 + frames_to_ns(4);

    timeline.push(tick_of(end + frames_to_ns(96)), sink); // skip 96
    ASSERT_EQ(sink.skips.size(), 1u);

    // 恢复块紧接 tick 表达的墙钟终点：无新缺口。
    timeline.push(block_of(4, end + frames_to_ns(96), storage), sink);
    EXPECT_EQ(sink.skips.size(), 1u) << "恢复不重复 skip";
    EXPECT_EQ(sink.written_frames, 8u);
}

TEST(CaptureTimelineTest, TickWithoutWallClockIsIgnored)
{
    CaptureTimeline timeline(mono_u8_48k());
    MockSink sink;
    timeline.push(tick_of(1'000'000), sink);
    EXPECT_EQ(sink.skips.size(), 0u);
    EXPECT_EQ(sink.writes.size(), 0u);
}

TEST(CaptureTimelineTest, CloseStreamReanchorsWall)
{
    CaptureTimeline timeline(mono_u8_48k());
    MockSink sink;
    std::vector<std::byte> storage;
    timeline.push(block_of(6, 1'000'000, storage), sink);
    timeline.close_stream();

    // 新设备首块：锚点已解除，不算缺口。
    timeline.push(block_of(4, 9'000'000'000ULL, storage), sink);
    EXPECT_EQ(sink.skips.size(), 0u);
    EXPECT_EQ(sink.written_frames, 10u);
}

TEST(CaptureTimelineTest, ManyGapsAccumulateSkippedFrames)
{
    CaptureTimeline timeline(mono_u8_48k());
    MockSink sink;
    std::vector<std::byte> storage;
    std::uint64_t qpc = 1'000'000;
    for (int i = 0; i < 5; ++i) {
        timeline.push(block_of(6, qpc, storage), sink);
        qpc += frames_to_ns(6) + frames_to_ns(480);
        timeline.push(block_of(4, qpc, storage), sink);
        qpc += frames_to_ns(4);
    }
    EXPECT_EQ(timeline.skipped_gaps(), 5u);
    EXPECT_EQ(sink.skipped_frames, 5u * 480u);
    EXPECT_EQ(sink.written_frames, 5u * 10u);
}

// 未对齐块（非整帧倍数）：丢弃且计数，不写环。
TEST(CaptureTimelineTest, UnalignedBlockIsRejectedAndCounted)
{
    MockSink sink;
    std::vector<std::byte> storage;
    const AudioFormat stereo_u8 { AudioEncoding::PCM_U8, 2, 48000 };
    CaptureTimeline timeline(stereo_u8);

    storage.assign(5, kRealSample); // 5 字节 / 2 字节每帧 = 2.5 帧
    const AudioBlock unaligned { std::span<const std::byte>(storage.data(), storage.size()),
        0, 2'000'000, 2, 0 };
    timeline.push(unaligned, sink);
    EXPECT_EQ(timeline.rejected_unaligned_blocks(), 1u);
    EXPECT_EQ(sink.writes.size(), 0u);

    // 对齐块照常写入，计数不再增长。
    timeline.push(block_of(4, 3'000'000, storage), sink);
    EXPECT_EQ(timeline.rejected_unaligned_blocks(), 1u);
    EXPECT_EQ(sink.written_frames, 4u);
}

} // namespace