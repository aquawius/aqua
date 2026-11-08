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
    aqua::audio::AudioFrameKind kind = aqua::audio::AudioFrameKind::Pcm;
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
            std::vector<std::byte>(frame.data.begin(), frame.data.end()), frame.kind });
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

// ---- 源静默 tick（S6）----

namespace {

AudioBlock tick_of(std::uint64_t qpc_ns)
{
    return AudioBlock { { }, 0, qpc_ns, 0,
        static_cast<std::uint32_t>(aqua::audio::AudioBlockFlag::TimelineTick) };
}

constexpr std::uint32_t kFrames = 4;
constexpr std::uint32_t kRate = 48000;

std::uint64_t ns_for(std::uint32_t frames)
{
    return static_cast<std::uint64_t>(frames) * 1'000'000'000ULL / kRate;
}

} // namespace

TEST(CaptureTimelineTest, FirstTickSkipsTheUndetectedHoleAndEmitsOneMarker)
{
    CaptureTimeline timeline(kFrames, mono_u8_48k());
    std::vector<Emitted> out;
    std::vector<std::byte> storage;
    const std::uint64_t qpc0 = 1'000'000;
    push(timeline, block_of(2 * kFrames, qpc0, storage), out); // 2 个槽
    ASSERT_EQ(out.size(), 2u);

    // 静默 8 帧（2 个槽）后才发出第一个 tick。
    push(timeline, tick_of(qpc0 + ns_for(2 * kFrames) + ns_for(2 * kFrames)), out);

    // 只补发 1 个槽：前一个槽属于"静默还没被发现"的那段，用时间戳跳变表达。
    ASSERT_EQ(out.size(), 3u);
    EXPECT_EQ(out.back().kind, aqua::audio::AudioFrameKind::SilenceMarker);
    EXPECT_EQ(out.back().timestamp, 2 * kFrames + kFrames); // 跳过 1 个槽
    EXPECT_EQ(timeline.silence_slots(), 1u);
    EXPECT_EQ(timeline.silence_ticks(), 1u);
    // 媒体时间已经追上墙钟：2 槽真实 + 1 槽跳过 + 1 槽标记 = 4 槽。
    EXPECT_EQ(timeline.next_timestamp(), 4 * kFrames);
}

TEST(CaptureTimelineTest, SubsequentTicksEmitAllDueSlots)
{
    CaptureTimeline timeline(kFrames, mono_u8_48k());
    std::vector<Emitted> out;
    std::vector<std::byte> storage;
    const std::uint64_t qpc0 = 5'000'000;
    push(timeline, block_of(kFrames, qpc0, storage), out);
    const std::uint64_t end = qpc0 + ns_for(kFrames);

    push(timeline, tick_of(end + ns_for(kFrames)), out); // 第一个 tick：1 槽
    ASSERT_EQ(out.size(), 2u);
    // 第二个 tick 隔了 2 个槽的墙钟：两个槽都要发（不再跳过）。
    push(timeline, tick_of(end + ns_for(3 * kFrames)), out);
    ASSERT_EQ(out.size(), 4u);
    EXPECT_EQ(out[2].kind, aqua::audio::AudioFrameKind::SilenceMarker);
    EXPECT_EQ(out[3].kind, aqua::audio::AudioFrameKind::SilenceMarker);
    EXPECT_EQ(out[2].timestamp, 2 * kFrames);
    EXPECT_EQ(out[3].timestamp, 3 * kFrames);
}

TEST(CaptureTimelineTest, SubFrameTickIsHeldAsDebt)
{
    CaptureTimeline timeline(kFrames, mono_u8_48k());
    std::vector<Emitted> out;
    std::vector<std::byte> storage;
    const std::uint64_t qpc0 = 7'000'000;
    push(timeline, block_of(kFrames, qpc0, storage), out);
    const std::uint64_t end = qpc0 + ns_for(kFrames);

    // 只过了半帧：不足一个槽，不产生标记，anchor 不动。
    push(timeline, tick_of(end + ns_for(kFrames / 2)), out);
    EXPECT_EQ(out.size(), 1u);
    EXPECT_EQ(timeline.silence_ticks(), 0u);

    // 再过半帧：累计够一个槽，补上。
    push(timeline, tick_of(end + ns_for(kFrames)), out);
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out.back().kind, aqua::audio::AudioFrameKind::SilenceMarker);
}

TEST(CaptureTimelineTest, ResumeAfterSilenceAppliesTheResidualExactly)
{
    CaptureTimeline timeline(kFrames, mono_u8_48k());
    std::vector<Emitted> out;
    std::vector<std::byte> storage;
    const std::uint64_t qpc0 = 9'000'000;
    push(timeline, block_of(kFrames, qpc0, storage), out);
    const std::uint64_t end = qpc0 + ns_for(kFrames);

    push(timeline, tick_of(end + ns_for(2 * kFrames)), out); // 静默 2 槽
    const auto after_silence = out.back().timestamp + kFrames; // 已表达的媒体时间

    // 恢复：距离上个 tick 只过了 1 帧多（低于 1ms 的 gap 阈值），但静默期
    // 必须精确结算——否则每次暂停都会丢几帧媒体时间。
    push(timeline, block_of(kFrames, end + ns_for(2 * kFrames) + ns_for(1), storage), out);
    EXPECT_EQ(out.back().kind, aqua::audio::AudioFrameKind::Pcm);
    EXPECT_GE(out.back().timestamp, after_silence + 1);
}

TEST(CaptureTimelineTest, TickWithoutWallClockIsIgnored)
{
    CaptureTimeline timeline(kFrames, mono_u8_48k());
    std::vector<Emitted> out;
    push(timeline, tick_of(1'000'000), out); // 还没有真实块 ⇒ 没有 anchor
    EXPECT_TRUE(out.empty());
    EXPECT_EQ(timeline.silence_ticks(), 0u);
}