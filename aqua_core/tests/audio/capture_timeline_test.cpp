#include "aqua/audio/capture/capture_timeline.h"

#include "aqua/audio/audio_block.h"
#include "aqua/audio/audio_format.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace {

using aqua::audio::AudioBlock;
using aqua::audio::AudioEncoding;
using aqua::audio::AudioFormat;
using aqua::audio::AudioFrame;
using aqua::audio::CaptureTimeline;

struct Emitted {
    std::uint64_t sequence = 0;
    std::uint64_t timestamp = 0;
    std::vector<std::byte> pcm;
};

AudioFormat mono_u8_48k()
{
    return AudioFormat { AudioEncoding::PCM_U8, 1, 48000 };
}

// 48k 下 n 帧的时长（ns）。整数除法在测试里只用于构造 QPC，不参与实现。
std::uint64_t frames_to_ns(std::uint32_t frames)
{
    return static_cast<std::uint64_t>(frames) * 1'000'000'000ULL / 48000ULL;
}

AudioBlock block_of(std::size_t frames, std::uint64_t qpc_ns,
    std::vector<std::byte>& storage)
{
    storage.assign(frames, std::byte { 0x80 });
    return AudioBlock { std::span<const std::byte>(storage.data(), storage.size()),
        0, qpc_ns, static_cast<std::uint32_t>(frames), 0 };
}

void push(CaptureTimeline& timeline, const AudioBlock& block, std::vector<Emitted>& out)
{
    timeline.push(block, [&out](const AudioFrame& frame) noexcept {
        out.push_back(Emitted { frame.sequence, frame.timestamp,
            std::vector<std::byte>(frame.data.begin(), frame.data.end()) });
    });
}

TEST(CaptureTimelineTest, ContinuousBlocksProduceMonotonicTimestamps)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(4, mono_u8_48k());
    std::vector<Emitted> out;

    // 无 QPC：时间线按样本连续推进。
    push(timeline, block_of(4, 0, storage), out);
    push(timeline, block_of(4, 0, storage), out);
    push(timeline, block_of(4, 0, storage), out);

    ASSERT_EQ(out.size(), 3u);
    EXPECT_EQ(out[0].timestamp, 0u);
    EXPECT_EQ(out[1].timestamp, 4u);
    EXPECT_EQ(out[2].timestamp, 8u);
    EXPECT_EQ(timeline.discontinuities(), 0u);
}

TEST(CaptureTimelineTest, QpcGapAdvancesTimestampAndDropsPartialFrame)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(4, mono_u8_48k());
    std::vector<Emitted> out;

    const std::uint64_t first_qpc = 1'000'000; // 任意非零起点
    push(timeline, block_of(6, first_qpc, storage), out);
    ASSERT_EQ(out.size(), 1u); // 6 帧 → 1 整帧 + pending 2 帧
    EXPECT_EQ(out[0].timestamp, 0u);

    // 上一块最后样本 = first_qpc + 6 帧；下一块在 10ms 后到达。
    const std::uint64_t next_qpc = first_qpc + frames_to_ns(6) + frames_to_ns(480);
    push(timeline, block_of(4, next_qpc, storage), out);

    // pending 2 帧被丢弃（属于旧时间线）；新块时间戳 = 6 + 480。
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[1].timestamp, 486u);
    EXPECT_EQ(timeline.discontinuities(), 1u);
    EXPECT_EQ(timeline.last_gap_ns(), frames_to_ns(480));
}

TEST(CaptureTimelineTest, SubMillisecondQpcJitterDoesNotAdvanceTimestamp)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(4, mono_u8_48k());
    std::vector<Emitted> out;

    const std::uint64_t first_qpc = 1'000'000;
    push(timeline, block_of(4, first_qpc, storage), out);

    // 0.5ms 的 QPC 抖动（低于 1ms 阈值）不应被当成断流。
    push(timeline, block_of(4, first_qpc + frames_to_ns(4) + 500'000, storage), out);

    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[1].timestamp, 4u);
    EXPECT_EQ(timeline.discontinuities(), 0u);
}

TEST(CaptureTimelineTest, UnalignedBlockDoesNotAdvanceTimeline)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(4, mono_u8_48k());
    std::vector<Emitted> out;

    push(timeline, block_of(3, 1'000'000, storage), out); // 3 帧：pending，无输出
    EXPECT_TRUE(out.empty());

    // 未对齐块（2 字节，frame_bytes=1 时其实对齐……用多字节格式构造）
    AudioFormat stereo_u8 { AudioEncoding::PCM_U8, 2, 48000 }; // frame_bytes=2，F=4 → 8 字节
    CaptureTimeline stereo(4, stereo_u8);
    std::vector<std::byte> bad(3, std::byte { 0x80 }); // 3 字节，未对齐
    stereo.push(AudioBlock { std::span<const std::byte>(bad.data(), bad.size()),
                   0, 1'000'000, 0, 0 },
        [&out](const AudioFrame& frame) noexcept {
            out.push_back(Emitted { frame.sequence, frame.timestamp, { } });
        });
    EXPECT_EQ(stereo.rejected_unaligned_blocks(), 1u);
    EXPECT_EQ(stereo.next_timestamp(), 0u);
}

TEST(CaptureTimelineTest, ResetClearsTimelineAndSequence)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(4, mono_u8_48k());
    std::vector<Emitted> out;

    push(timeline, block_of(4, 1'000'000, storage), out);
    ASSERT_EQ(out.size(), 1u);

    timeline.reset();
    EXPECT_EQ(timeline.next_timestamp(), 0u);
    EXPECT_EQ(timeline.frames_emitted(), 0u);

    push(timeline, block_of(4, 0, storage), out);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[1].sequence, 0u);
    EXPECT_EQ(out[1].timestamp, 0u);
}

} // namespace
