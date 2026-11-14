// CaptureTimeline 的验收用例（architecture.md §7 / §10）：
//   - 短断档用**静音样本**补齐，媒体时间戳不跳；
//   - 长停顿冻结媒体时钟，不填充、不推进时间戳；
//   - 源静默 tick 按墙钟节奏合成静音帧；
//   - 任何路径上，相邻帧的时间戳差必须恰好是 F（线上只有一条连续时间线）。

#include "aqua/audio/capture/capture_timeline.h"

#include "aqua/audio/audio_block.h"
#include "aqua/audio/audio_format.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace {

using aqua::audio::AudioBlock;
using aqua::audio::AudioEncoding;
using aqua::audio::AudioFormat;
using aqua::audio::AudioFrame;
using aqua::audio::CaptureTimeline;

constexpr std::uint32_t kF = 4;
constexpr std::uint64_t kRate = 48000;
constexpr std::byte kRealSample { 0x11 };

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

std::uint64_t frames_to_ns(std::uint64_t frames)
{
    return static_cast<std::uint64_t>(frames) * 1'000'000'000ULL / kRate;
}

AudioBlock block_of(std::size_t frames, std::uint64_t qpc_ns,
    std::vector<std::byte>& storage)
{
    storage.assign(frames, kRealSample);
    return AudioBlock { std::span<const std::byte>(storage.data(), storage.size()),
        0, qpc_ns, static_cast<std::uint32_t>(frames), 0 };
}

AudioBlock tick_of(std::uint64_t qpc_ns)
{
    return AudioBlock { { }, 0, qpc_ns, 0,
        static_cast<std::uint32_t>(aqua::audio::AudioBlockFlag::TimelineTick) };
}

void push(CaptureTimeline& timeline, const AudioBlock& block, std::vector<Emitted>& out)
{
    timeline.push(block, [&out](const AudioFrame& frame) noexcept {
        out.push_back(Emitted { frame.sequence, frame.timestamp,
            std::vector<std::byte>(frame.data.begin(), frame.data.end()), frame.kind });
    });
}

// 线上不变式：序列逐帧 +1，时间戳逐帧 +F（= 没有空洞、没有跳变）。
void expect_continuous(const std::vector<Emitted>& out)
{
    for (std::size_t i = 1; i < out.size(); ++i) {
        ASSERT_EQ(out[i].sequence, out[i - 1].sequence + 1) << "i=" << i;
        ASSERT_EQ(out[i].timestamp, out[i - 1].timestamp + kF)
            << "帧 " << i << " 的时间戳不连续（seq=" << out[i].sequence << "）";
        ASSERT_EQ(out[i].kind, aqua::audio::AudioFrameKind::Pcm)
            << "静音也必须是普通样本帧，不是标记帧（i=" << i << "）";
    }
}

bool is_silence(const Emitted& frame)
{
    return std::ranges::all_of(frame.pcm,
        [](std::byte b) { return b == std::byte { 0x80 }; });
}

bool is_real(const Emitted& frame)
{
    return std::ranges::all_of(frame.pcm,
        [](std::byte b) { return b == kRealSample; });
}

TEST(CaptureTimelineTest, ContinuousBlocksProduceMonotonicTimestamps)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(kF, mono_u8_48k());
    std::vector<Emitted> out;

    push(timeline, block_of(4, 0, storage), out);
    push(timeline, block_of(4, 0, storage), out);
    push(timeline, block_of(4, 0, storage), out);

    ASSERT_EQ(out.size(), 3u);
    EXPECT_EQ(out[0].timestamp, 0u);
    EXPECT_EQ(out[1].timestamp, kF);
    EXPECT_EQ(out[2].timestamp, 2 * kF);
    EXPECT_EQ(timeline.discontinuities(), 0u);
    expect_continuous(out);
}

// 短断档（≤ 填充上限）：补静音样本，媒体时间跟上墙钟，戳不跳。
TEST(CaptureTimelineTest, AShortGapIsFilledWithSilenceSamples)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(kF, mono_u8_48k(), /*max_fill_frames=*/480);
    std::vector<Emitted> out;

    const std::uint64_t qpc0 = 1'000'000;
    push(timeline, block_of(6, qpc0, storage), out); // 1 帧 + 2 帧 pending
    ASSERT_EQ(out.size(), 1u);
    EXPECT_TRUE(is_real(out[0]));

    // 墙钟空洞 480 帧（10ms）= 上限。
    const std::uint64_t next_qpc = qpc0 + frames_to_ns(6) + frames_to_ns(480);
    push(timeline, block_of(4, next_qpc, storage), out);

    // 2 帧 pending 用静音补满 → 一帧；再补 120 个整槽；最后是新块。
    ASSERT_EQ(out.size(), 1u + 1u + 120u + 1u);
    EXPECT_EQ(out[1].timestamp, kF) << "补满 pending 的那一帧从帧边界继续";
    EXPECT_FALSE(is_real(out[1])) << "补满部分必须是静音";
    EXPECT_TRUE(is_silence(out[2]));
    EXPECT_TRUE(is_silence(out[121]));
    EXPECT_TRUE(is_real(out[122]));
    EXPECT_EQ(timeline.discontinuities(), 1u);
    EXPECT_EQ(timeline.last_gap_ns(), frames_to_ns(480));
    EXPECT_EQ(timeline.capped_gaps(), 0u);
    expect_continuous(out);
}

// 长停顿（> 填充上限）：不填充、不推进媒体时钟；恢复后的样本接着原时间线。
// 接收端靠窗口外重锚恢复——发送端不制造时间戳跳变。
TEST(CaptureTimelineTest, ALongPauseFreezesTheMediaClockInsteadOfJumping)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(kF, mono_u8_48k(), /*max_fill_frames=*/40);
    std::vector<Emitted> out;

    const std::uint64_t qpc0 = 9'000'000;
    push(timeline, block_of(6, qpc0, storage), out);
    ASSERT_EQ(out.size(), 1u);

    // 500ms 停顿：远超 10ms 上限。
    const std::uint64_t next_qpc = qpc0 + frames_to_ns(6) + frames_to_ns(24'000);
    push(timeline, block_of(4, next_qpc, storage), out);

    // 只补满 pending 的那一帧（保持时间线连续），不为停顿合成样本。
    ASSERT_EQ(out.size(), 3u);
    EXPECT_EQ(out[1].timestamp, kF);
    EXPECT_EQ(out[2].timestamp, 2 * kF);
    EXPECT_TRUE(is_real(out[2]));
    EXPECT_EQ(timeline.discontinuities(), 1u);
    EXPECT_EQ(timeline.capped_gaps(), 1u);
    EXPECT_EQ(timeline.silence_slots(), 0u) << "长停顿不填充";
    expect_continuous(out);

    // 后续正常块继续从冻结的媒体时钟走。
    push(timeline, block_of(4, next_qpc + frames_to_ns(4), storage), out);
    ASSERT_EQ(out.size(), 4u);
    EXPECT_EQ(out[3].timestamp, 3 * kF);
    expect_continuous(out);
}

TEST(CaptureTimelineTest, SubMillisecondQpcJitterDoesNotFillOrAdvance)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(kF, mono_u8_48k());
    std::vector<Emitted> out;

    const std::uint64_t qpc0 = 1'000'000;
    push(timeline, block_of(4, qpc0, storage), out);
    push(timeline, block_of(4, qpc0 + frames_to_ns(4) + 500'000, storage), out);

    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[1].timestamp, kF);
    EXPECT_EQ(timeline.discontinuities(), 0u);
    expect_continuous(out);
}

TEST(CaptureTimelineTest, UnalignedBlockDoesNotAdvanceTimeline)
{
    std::vector<Emitted> out;
    AudioFormat stereo_u8 { AudioEncoding::PCM_U8, 2, 48000 };
    CaptureTimeline stereo(kF, stereo_u8);
    std::vector<std::byte> bad(3, std::byte { 0x80 });
    stereo.push(AudioBlock { std::span<const std::byte>(bad.data(), bad.size()), 0,
                    1'000'000, 0, 0 },
        [&out](const AudioFrame& frame) noexcept {
            out.push_back(Emitted { frame.sequence, frame.timestamp, { } });
        });
    EXPECT_EQ(stereo.rejected_unaligned_blocks(), 1u);
    EXPECT_EQ(stereo.next_timestamp(), 0u);
}

TEST(CaptureTimelineTest, ResetClearsTimelineAndSequence)
{
    std::vector<std::byte> storage;
    CaptureTimeline timeline(kF, mono_u8_48k());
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

// ---- 源静默 tick：按墙钟节奏合成静音**样本** ----

TEST(CaptureTimelineTest, TicksFillSilenceSamplesAtWallClockRate)
{
    CaptureTimeline timeline(kF, mono_u8_48k());
    std::vector<Emitted> out;
    std::vector<std::byte> storage;
    const std::uint64_t qpc0 = 5'000'000;
    push(timeline, block_of(kF, qpc0, storage), out);
    const std::uint64_t end = qpc0 + frames_to_ns(kF);

    push(timeline, tick_of(end + frames_to_ns(2 * kF)), out); // 2 个整槽
    ASSERT_EQ(out.size(), 3u);
    EXPECT_TRUE(is_silence(out[1]));
    EXPECT_TRUE(is_silence(out[2]));
    EXPECT_EQ(out[1].timestamp, kF);
    EXPECT_EQ(out[2].timestamp, 2 * kF);
    EXPECT_EQ(timeline.silence_ticks(), 1u);
    EXPECT_EQ(timeline.silence_slots(), 2u);

    // 下一个 tick 再隔 1 个槽：继续补。
    push(timeline, tick_of(end + frames_to_ns(3 * kF)), out);
    ASSERT_EQ(out.size(), 4u);
    EXPECT_EQ(out[3].timestamp, 3 * kF);
    EXPECT_EQ(timeline.silence_slots(), 3u);
    expect_continuous(out);
}

TEST(CaptureTimelineTest, SubFrameTickIsHeldAsDebt)
{
    CaptureTimeline timeline(kF, mono_u8_48k());
    std::vector<Emitted> out;
    std::vector<std::byte> storage;
    const std::uint64_t qpc0 = 7'000'000;
    push(timeline, block_of(kF, qpc0, storage), out);
    const std::uint64_t end = qpc0 + frames_to_ns(kF);

    push(timeline, tick_of(end + frames_to_ns(kF / 2)), out); // 半槽
    EXPECT_EQ(out.size(), 1u);
    EXPECT_EQ(timeline.silence_ticks(), 0u);

    push(timeline, tick_of(end + frames_to_ns(kF)), out); // 累计一个槽
    ASSERT_EQ(out.size(), 2u);
    EXPECT_TRUE(is_silence(out.back()));
    EXPECT_EQ(out.back().timestamp, kF);
}

TEST(CaptureTimelineTest, ResumeAfterSilenceContinuesTheSameTimeline)
{
    CaptureTimeline timeline(kF, mono_u8_48k());
    std::vector<Emitted> out;
    std::vector<std::byte> storage;
    const std::uint64_t qpc0 = 9'000'000;
    push(timeline, block_of(kF, qpc0, storage), out);
    const std::uint64_t end = qpc0 + frames_to_ns(kF);

    push(timeline, tick_of(end + frames_to_ns(2 * kF)), out); // 补 2 槽静音
    ASSERT_EQ(out.size(), 3u);

    // 恢复的块紧接着 tick 表达的墙钟终点：媒体时间继续，不重复补、不跳。
    push(timeline, block_of(kF, end + frames_to_ns(2 * kF), storage), out);
    ASSERT_EQ(out.size(), 4u);
    EXPECT_EQ(out.back().timestamp, 3 * kF);
    EXPECT_TRUE(is_real(out.back()));
    expect_continuous(out);
}

TEST(CaptureTimelineTest, TickWithoutWallClockIsIgnored)
{
    CaptureTimeline timeline(kF, mono_u8_48k());
    std::vector<Emitted> out;
    push(timeline, tick_of(1'000'000), out);
    EXPECT_TRUE(out.empty());
    EXPECT_EQ(timeline.silence_ticks(), 0u);
}

// 设备切换：旧流半帧用静音补满（时间线不断），但新流首块重新锚定墙钟，
// 不把切换间隔算成一次网络断档。
TEST(CaptureTimelineTest, CloseStreamCompletesThePartialFrameAndReanchorsWall)
{
    CaptureTimeline timeline(kF, mono_u8_48k());
    std::vector<Emitted> out;
    std::vector<std::byte> storage;
    push(timeline, block_of(6, 1'000'000, storage), out); // 1 帧 + 2 帧 pending
    ASSERT_EQ(out.size(), 1u);

    timeline.close_stream([&out](const AudioFrame& frame) noexcept {
        out.push_back(Emitted { frame.sequence, frame.timestamp,
            std::vector<std::byte>(frame.data.begin(), frame.data.end()), frame.kind });
    });
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[1].timestamp, kF);

    // 新设备首块：墙钟锚点已解除，不产生断档计数。
    push(timeline, block_of(4, 9'000'000'000ULL, storage), out);
    ASSERT_EQ(out.size(), 3u);
    EXPECT_EQ(out[2].timestamp, 2 * kF);
    EXPECT_EQ(timeline.discontinuities(), 0u);
    expect_continuous(out);
}

TEST(CaptureTimelineTest, DefaultFillCapIsTensOfMilliseconds)
{
    CaptureTimeline timeline(kF, mono_u8_48k());
    EXPECT_EQ(timeline.max_fill_frames(), static_cast<std::uint32_t>(48000.0 * 0.05));
}

} // namespace
