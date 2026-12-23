// StreamResampler：流式分数重采样。
// 判据：ratio=1 时逐样本恒等（有 1 帧群延迟）、非单位比例下连续有界、声道互不串扰。

#include "aqua/audio/playback/playout/stream_resampler.h"

#include "aqua/audio/audio_format.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

namespace {

using aqua::audio::StreamResampler;

constexpr std::uint32_t kChannels = 2;
constexpr std::uint32_t kPullFrames = 336;
// cubic 需要 p1 之前的 p0 与 p2/p3 前瞻：一次推入要比输出多 4 帧。
constexpr std::uint32_t kLookahead = 4;

std::vector<float> make_ramp(std::uint32_t frames)
{
    std::vector<float> out(static_cast<std::size_t>(frames) * kChannels);
    for (std::uint32_t i = 0; i < frames; ++i) {
        const auto v = static_cast<float>(i) / static_cast<float>(frames);
        out[static_cast<std::size_t>(i) * kChannels] = v;
        out[static_cast<std::size_t>(i) * kChannels + 1] = -v;
    }
    return out;
}

// 优化前的 cubic 路径逐位参考。只复刻测试所需的 push/pull/compact 状态机，
// 用来区分“整数头直拷 p1”与“非整数头仍走原插值”的输出和缓冲状态。
struct LegacyCubicResampler {
    std::vector<float> buffer;
    std::uint32_t channels = 0;
    std::uint32_t size = 0;
    double head = 0.0;
    bool primed = false;

    static float cubic(float p0, float p1, float p2, float p3, float t) noexcept
    {
        const float a = -0.5F * p0 + 1.5F * p1 - 1.5F * p2 + 0.5F * p3;
        const float b = p0 - 2.5F * p1 + 2.0F * p2 - 0.5F * p3;
        const float c = -0.5F * p0 + 0.5F * p2;
        return ((a * t + b) * t + c) * t + p1;
    }

    void reset(std::uint32_t channel_count)
    {
        channels = channel_count;
        buffer.clear();
        size = 0;
        head = 0.0;
        primed = false;
    }

    void push(std::span<const float> in, std::uint32_t frames)
    {
        const auto offset = static_cast<std::size_t>(size) * channels;
        buffer.resize(offset + static_cast<std::size_t>(frames) * channels);
        std::copy_n(in.begin(), static_cast<std::size_t>(frames) * channels,
            buffer.begin() + static_cast<std::ptrdiff_t>(offset));
        size += frames;
    }

    std::uint32_t frames_needed(std::uint32_t out_frames, double ratio) const
    {
        const double speed = ratio > 0.0 ? ratio : 1.0;
        const auto consumed = static_cast<std::uint32_t>(head);
        const auto have = consumed >= size ? 0 : size - consumed;
        const auto wanted = static_cast<std::uint32_t>(
                                std::ceil(static_cast<double>(out_frames) / speed))
            + 3u;
        return wanted > have ? wanted - have : 0;
    }

    void pull(std::span<float> out, std::uint32_t out_frames, double ratio)
    {
        const double speed = ratio > 0.0 ? ratio : 1.0;
        if (!primed) {
            if (size < 3) {
                std::fill_n(out.begin(), out_frames * channels, 0.0F);
                return;
            }
            head = 1.0;
            primed = true;
        }
        std::uint32_t produced = 0;
        while (produced < out_frames) {
            const auto i = static_cast<std::uint32_t>(head);
            if (i + 2 >= size) {
                break;
            }
            const auto t = static_cast<float>(head - static_cast<double>(i));
            const auto base = static_cast<std::size_t>(i) * channels;
            for (std::uint32_t ch = 0; ch < channels; ++ch) {
                const float p0 = buffer[base - channels + ch];
                const float p1 = buffer[base + ch];
                const float p2 = buffer[base + channels + ch];
                const float p3 = buffer[base + 2 * channels + ch];
                out[static_cast<std::size_t>(produced) * channels + ch]
                    = cubic(p0, p1, p2, p3, t);
            }
            head += speed;
            ++produced;
        }
        if (produced < out_frames && size != 0) {
            const auto last = static_cast<std::size_t>(size - 1) * channels;
            for (auto i = produced; i < out_frames; ++i) {
                for (std::uint32_t ch = 0; ch < channels; ++ch) {
                    out[static_cast<std::size_t>(i) * channels + ch] = buffer[last + ch];
                }
            }
        }
        compact();
    }

    void compact()
    {
        if (size == 0) {
            return;
        }
        const auto consumed = static_cast<std::uint32_t>(head);
        if (consumed <= 3) {
            return;
        }
        const auto drop = consumed - 3;
        if (drop >= size) {
            size = 0;
            head = 0.0;
            return;
        }
        const auto drop_samples = static_cast<std::size_t>(drop) * channels;
        const auto remain_samples = static_cast<std::size_t>(size - drop) * channels;
        std::copy(buffer.begin() + static_cast<std::ptrdiff_t>(drop_samples),
            buffer.begin() + static_cast<std::ptrdiff_t>(drop_samples + remain_samples),
            buffer.begin());
        size -= drop;
        head -= static_cast<double>(drop);
    }
};

void expect_unity_stream_matches_legacy(double ratio)
{
    StreamResampler resampler;
    LegacyCubicResampler reference;
    resampler.reset(kChannels);
    reference.reset(kChannels);

    constexpr std::uint32_t kInputFrames = 4 + 200 * 53;
    std::vector<float> input(static_cast<std::size_t>(kInputFrames) * kChannels);
    std::uint32_t random = 0x12345678u;
    for (auto& sample : input) {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        sample = static_cast<float>(random & 0xFFFFu) / 32768.0F - 1.0F;
    }

    std::uint32_t cursor = 0;
    const auto push = [&](std::uint32_t frames) {
        resampler.push_f32(std::span<const float>(input).subspan(
                               static_cast<std::size_t>(cursor) * kChannels,
                               static_cast<std::size_t>(frames) * kChannels),
            frames);
        reference.push(std::span<const float>(input).subspan(
                           static_cast<std::size_t>(cursor) * kChannels,
                           static_cast<std::size_t>(frames) * kChannels),
            frames);
        cursor += frames;
    };
    const auto pull_and_compare = [&](std::uint32_t frames) {
        std::vector<float> actual(static_cast<std::size_t>(frames) * kChannels, 0.5F);
        std::vector<float> expected(actual.size(), 0.5F);
        EXPECT_EQ(resampler.frames_needed(frames, ratio), reference.frames_needed(frames, ratio));
        resampler.pull_f32(actual, frames, ratio);
        reference.pull(expected, frames, ratio);
        ASSERT_EQ(resampler.buffered_frames(), reference.size)
            << "ratio=" << ratio << " input_cursor=" << cursor;
        if (std::memcmp(actual.data(), expected.data(), actual.size() * sizeof(float)) != 0) {
            for (std::size_t i = 0; i < actual.size(); ++i) {
                EXPECT_EQ(std::bit_cast<std::uint32_t>(actual[i]),
                    std::bit_cast<std::uint32_t>(expected[i]))
                    << "ratio=" << ratio << " input_cursor=" << cursor << " sample=" << i;
            }
        }
    };

    pull_and_compare(8); // 未 primed 且输入不足：整段静音
    push(2);
    pull_and_compare(8); // 仍不足 3 帧：不改变 primed/head
    push(2);
    pull_and_compare(8); // 只有一帧可插值，其余保持末样本直流
    for (int round = 0; round < 200; ++round) {
        push(53); // 跨多次 compact；1.0003 会逐步进入非整数头
        pull_and_compare(48);
    }
    ASSERT_EQ(cursor, kInputFrames);
    for (int round = 0; round < 10; ++round) {
        pull_and_compare(48); // 不再补输入：锁定尾帧直流与耗尽后的状态
    }
}

TEST(StreamResamplerTest, UnityRatioIsSampleExactWithOneFrameDelay)
{
    StreamResampler resampler;
    resampler.reset(kChannels);
    const auto input = make_ramp(kPullFrames + kLookahead);
    resampler.push_f32(input, kPullFrames + kLookahead);

    std::vector<float> out(static_cast<std::size_t>(kPullFrames) * kChannels);
    resampler.pull_f32(out, kPullFrames, 1.0);

    // 分数重采样器有 1 帧群延迟（插值需要 p1 之前的 p0）：out[i] == input[i+1]。
    for (std::size_t i = 0; i < out.size(); ++i) {
        EXPECT_NEAR(out[i], input[i + kChannels], 1e-6F) << "sample " << i;
    }
}

TEST(StreamResamplerTest, SlightlyFasterStaysContinuous)
{
    StreamResampler resampler;
    resampler.reset(kChannels);
    constexpr std::uint32_t kTotal = 4800; // 100ms 的源内容
    const auto input = make_ramp(kTotal);
    resampler.push_f32(input, kTotal);

    const double ratio = 1.001; // 0.1% 更快
    std::vector<float> out(static_cast<std::size_t>(kPullFrames) * kChannels);
    float previous = 0.0F;
    float max_jump = 0.0F;
    std::uint32_t produced = 0;
    for (int pull = 0; pull < 10; ++pull) {
        resampler.pull_f32(out, kPullFrames, ratio);
        for (std::uint32_t i = 0; i < kPullFrames; ++i) {
            const float v = out[static_cast<std::size_t>(i) * kChannels];
            ASSERT_TRUE(std::isfinite(v));
            if (produced != 0) {
                max_jump = std::max(max_jump, std::abs(v - previous));
            }
            previous = v;
            ++produced;
        }
    }
    // 斜坡每帧固有增量 1/kTotal；允许 3 倍以覆盖插值的局部斜率（无台阶/无咔哒）。
    EXPECT_LT(max_jump, 3.0F / static_cast<float>(kTotal));
    // 更快 ⇒ 消耗更多源帧：剩余量应接近 kTotal - produced×ratio。
    EXPECT_NEAR(static_cast<double>(resampler.buffered_frames()),
        static_cast<double>(kTotal) - static_cast<double>(produced) * ratio, 4.0);
    // (旧断言方向已废弃)
}

TEST(StreamResamplerTest, ChannelsDoNotBleed)
{
    StreamResampler resampler;
    resampler.reset(kChannels);
    // 左声道恒定 0.5、右声道恒定 -0.25：插值后仍应各自恒定。
    std::vector<float> input(static_cast<std::size_t>(kPullFrames + kLookahead) * kChannels);
    for (std::uint32_t i = 0; i < kPullFrames + kLookahead; ++i) {
        input[static_cast<std::size_t>(i) * kChannels] = 0.5F;
        input[static_cast<std::size_t>(i) * kChannels + 1] = -0.25F;
    }
    resampler.push_f32(input, kPullFrames + kLookahead);
    std::vector<float> out(static_cast<std::size_t>(kPullFrames) * kChannels);
    resampler.pull_f32(out, kPullFrames, 1.002);

    for (std::uint32_t i = 0; i < kPullFrames; ++i) {
        EXPECT_NEAR(out[static_cast<std::size_t>(i) * kChannels], 0.5F, 1e-5F);
        EXPECT_NEAR(out[static_cast<std::size_t>(i) * kChannels + 1], -0.25F, 1e-5F);
    }
}

// Core 格式允许最多 64 声道；速率链不能沿用旧的 8 声道钳制，
// 否则高声道 PCM 会话会永久输出空声道（表现为多声道播放缺音/静音）。
TEST(StreamResamplerTest, SupportsCoreMaximumChannelsWithoutDroppingAudio)
{
    constexpr std::uint32_t kMaxChannels = aqua::audio::AUDIO_FORMAT_MAX_CHANNELS;
    constexpr std::uint32_t kFrames = kPullFrames + kLookahead;
    StreamResampler resampler;
    resampler.configure(kMaxChannels, kPullFrames, 0.01);
    ASSERT_EQ(resampler.channels(), kMaxChannels);

    std::vector<float> input(static_cast<std::size_t>(kFrames) * kMaxChannels);
    for (std::uint32_t frame = 0; frame < kFrames; ++frame) {
        for (std::uint32_t channel = 0; channel < kMaxChannels; ++channel) {
            input[static_cast<std::size_t>(frame) * kMaxChannels + channel]
                = static_cast<float>(channel + 1) / 128.0F;
        }
    }
    resampler.push_f32(input, kFrames);

    std::vector<float> output(static_cast<std::size_t>(kPullFrames) * kMaxChannels, 0.0F);
    resampler.pull_f32(output, kPullFrames, 1.001);
    for (std::size_t i = 0; i < output.size(); ++i) {
        const auto expected = static_cast<float>((i % kMaxChannels) + 1) / 128.0F;
        EXPECT_NEAR(output[i], expected, 1e-6F) << "sample " << i;
    }
    EXPECT_EQ(resampler.capacity_overflows(), 0u);
}

TEST(StreamResamplerTest, S16PathIsSampleExactAtUnity)
{
    StreamResampler resampler;
    resampler.reset(kChannels);
    std::vector<std::int16_t> input(static_cast<std::size_t>(kPullFrames + kLookahead) * kChannels);
    for (std::uint32_t i = 0; i < kPullFrames + kLookahead; ++i) {
        input[static_cast<std::size_t>(i) * kChannels] = static_cast<std::int16_t>(i * 7);
        input[static_cast<std::size_t>(i) * kChannels + 1]
            = static_cast<std::int16_t>(-static_cast<int>(i * 7));
    }
    resampler.push_s16(input, kPullFrames + kLookahead);
    std::vector<std::int16_t> out(static_cast<std::size_t>(kPullFrames) * kChannels);
    resampler.pull_s16(out, kPullFrames, 1.0);

    // 同上：1 帧群延迟；量化误差 ≤1 LSB。
    for (std::size_t i = 0; i + kChannels < out.size(); ++i) {
        EXPECT_NEAR(static_cast<int>(out[i]), static_cast<int>(input[i + kChannels]), 1) << "sample " << i;
    }
}

TEST(StreamResamplerTest, FramesNeededAccountsForBufferedRemainder)
{
    StreamResampler resampler;
    resampler.reset(kChannels);
    const auto want = resampler.frames_needed(kPullFrames, 1.0);
    EXPECT_GE(want, kPullFrames);
    EXPECT_LE(want, kPullFrames + kLookahead);

    const auto input = make_ramp(want);
    resampler.push_f32(input, want);
    std::vector<float> out(static_cast<std::size_t>(kPullFrames) * kChannels);
    resampler.pull_f32(out, kPullFrames, 1.0);
    // 拉完之后缓冲里只应剩历史（≤3 帧）+ 少量余量。
    EXPECT_LE(resampler.buffered_frames(), 6u);
    const auto next = resampler.frames_needed(kPullFrames, 1.0);
    EXPECT_GE(next, kPullFrames);
    EXPECT_LE(next, kPullFrames + kLookahead);
}

// 长时间稳态：ratio 偏离 1 时，缓冲既不能累积（越跑越迟）也不能被抽干（每拍都缺帧）。
// 这条用例的意义在于：稳态守恒是"速率执行器能不能长期开着"的唯一判据，
// 单次 pull 的样本正确性证明不了它。
TEST(StreamResamplerTest, SteadyRatioKeepsBufferBoundedOverTenSeconds)
{
    constexpr std::uint32_t kSteadyPullFrames = 240; // 5 ms @48k
    constexpr double kRatio = 1.01; // 比目标快 1%（执行器的典型幅度）
    constexpr int kPulls = 2000; // 2000 × 5 ms = 10 s
    constexpr std::uint32_t kBound = 8 * kSteadyPullFrames;

    StreamResampler resampler;
    resampler.reset(1);
    std::vector<float> in(64 * 1024, 0.25F);
    std::vector<float> out(kSteadyPullFrames, 0.0F);

    for (int i = 0; i < kPulls; ++i) {
        const auto need = resampler.frames_needed(kSteadyPullFrames, kRatio);
        ASSERT_LE(need, in.size()) << "frames_needed 超出测试缓冲";
        resampler.push_f32(std::span<float>(in.data(), need), need);
        resampler.pull_f32(
            std::span<float>(out.data(), kSteadyPullFrames), kSteadyPullFrames, kRatio);
        ASSERT_LE(resampler.buffered_frames(), kBound)
            << "第 " << i << " 次 pull 后缓冲已累积到 " << resampler.buffered_frames()
            << " 帧：说明 push 量长期大于消耗量";
    }
    // 结束时缓冲区仍应处于"一次 pull 的量级"，而不是空或膨胀。
    EXPECT_LE(resampler.buffered_frames(), kBound);
}

// configure 预分配后，稳态运行与 legacy 行为一致且不触发容量兜底；
// reset（含 no_content 切换那种 RT reset）保留 capacity，之后仍正常工作。
TEST(StreamResamplerTest, PreallocatedModeIsSteadyAndResetKeepsCapacity)
{
    constexpr std::uint32_t kPull = 240;
    constexpr double kRatio = 1.01;
    constexpr int kPulls = 500;

    StreamResampler resampler;
    resampler.configure(kChannels, kPull + kLookahead, 0.01);
    std::vector<float> in(64 * 1024, 0.25F);
    std::vector<float> out(static_cast<std::size_t>(kPull) * kChannels, 0.0F);

    for (int i = 0; i < kPulls; ++i) {
        const auto need = resampler.frames_needed(kPull, kRatio);
        ASSERT_LE(need, in.size());
        resampler.push_f32(std::span<float>(in.data(), need), need);
        resampler.pull_f32(std::span<float>(out.data(), out.size()), kPull, kRatio);
        ASSERT_LE(resampler.buffered_frames(), 8u * kPull);
    }
    EXPECT_EQ(resampler.capacity_overflows(), 0u) << "正确配置下不应触发容量兜底";

    // RT 上的 reset（no_content 切换）只清内容，不丢 capacity。
    resampler.reset(kChannels);
    EXPECT_EQ(resampler.buffered_frames(), 0u);
    for (int i = 0; i < 50; ++i) {
        const auto need = resampler.frames_needed(kPull, kRatio);
        resampler.push_f32(std::span<float>(in.data(), need), need);
        resampler.pull_f32(std::span<float>(out.data(), out.size()), kPull, kRatio);
    }
    EXPECT_EQ(resampler.capacity_overflows(), 0u) << "reset 后仍走预分配容量，不再分配";
}

// 预分配容量不足 = 配置错误 → RT 兜底（push 丢弃 / pull_s16 静音）
// + 计数，绝不扩容、绝不崩溃。
TEST(StreamResamplerTest, PreallocatedOverflowFallsBackWithoutGrowing)
{
    StreamResampler resampler;
    resampler.configure(kChannels, 8, 0.01); // 容量上界 ≈ ceil(8×1.01)+8 = 17 帧

    // 远超容量的 push：整批丢弃并计数，缓冲不落任何样本。
    const std::vector<float> big(2000, 0.5F);
    resampler.push_f32(big, 1000);
    EXPECT_EQ(resampler.capacity_overflows(), 1u);
    EXPECT_EQ(resampler.buffered_frames(), 0u);

    // 容量内的 push 仍然正常。
    const auto small = make_ramp(16);
    resampler.push_f32(small, 16);
    EXPECT_EQ(resampler.buffered_frames(), 16u);

    // 远超容量的 pull_s16：兜底静音 + 计数（float_scratch 不扩容）。
    std::vector<std::int16_t> out(2000, 0x7F);
    resampler.pull_s16(out, 1000, 1.0);
    EXPECT_EQ(resampler.capacity_overflows(), 2u);
    EXPECT_TRUE(std::all_of(out.begin(), out.end(),
        [](std::int16_t v) { return v == 0; }))
        << "容量不足必须输出静音";
}

// 逐位对照优化前的 cubic 实现，覆盖 primed、compact、输入不足、末样本直流和
// 完全耗尽。ratio=1 锁定整数头；1.0003 必须继续走通用分数路径。
TEST(StreamResamplerTest, UnityAndNearUnityMatchLegacyBitwiseAcrossStreamState)
{
    expect_unity_stream_matches_legacy(1.0);
    expect_unity_stream_matches_legacy(1.0003);
}

TEST(StreamResamplerTest, SwitchingBackToUnityWithFractionalHeadKeepsCubicSemantics)
{
    StreamResampler actual;
    LegacyCubicResampler reference;
    actual.reset(kChannels);
    reference.reset(kChannels);

    std::vector<float> input(static_cast<std::size_t>(4096) * kChannels);
    for (std::size_t i = 0; i < input.size(); ++i) {
        input[i] = static_cast<float>(static_cast<int>(i % 251) - 125) / 128.0F;
    }
    actual.push_f32(input, 4096);
    reference.push(input, 4096);

    std::vector<float> got(static_cast<std::size_t>(kPullFrames) * kChannels);
    std::vector<float> expected(got.size());
    actual.pull_f32(got, kPullFrames, 1.0003);
    reference.pull(expected, kPullFrames, 1.0003);
    ASSERT_EQ(actual.buffered_frames(), reference.size);

    actual.pull_f32(got, kPullFrames, 1.0);
    reference.pull(expected, kPullFrames, 1.0);
    EXPECT_EQ(std::memcmp(got.data(), expected.data(), got.size() * sizeof(float)), 0);
    EXPECT_EQ(actual.buffered_frames(), reference.size);
}

// 微基准只记录，不设性能门。每拍先按 frames_needed 补入小批量输入，使 compact
// 保持生产中的“3 帧历史+少量余量”；计时仅包含 pull+compact，补输入不计入。
// 两种比例使用相同输入、输出几何、预热和样本数。
TEST(StreamResamplerBenchmark, UnityAndNearUnityPull)
{
    constexpr std::uint32_t kSourceFrames = kPullFrames + kLookahead;
    constexpr std::uint32_t kIterations = 5000;
    constexpr int kSamples = 11;
    std::vector<float> input(static_cast<std::size_t>(kSourceFrames) * kChannels);
    for (std::size_t i = 0; i < input.size(); ++i) {
        input[i] = static_cast<float>(static_cast<int>(i % 997) - 498) / 512.0F;
    }
    std::vector<float> output(static_cast<std::size_t>(kPullFrames) * kChannels);

    for (const double ratio : { 1.0, 1.0003 }) {
        StreamResampler resampler;
        resampler.configure(kChannels, kSourceFrames, 0.001);
        double checksum = 0.0;
        for (int warmup = 0; warmup < 1000; ++warmup) {
            const auto need = resampler.frames_needed(kPullFrames, ratio);
            ASSERT_LE(need, kSourceFrames);
            resampler.push_f32(input, need);
            resampler.pull_f32(output, kPullFrames, ratio);
        }
        std::vector<double> samples;
        samples.reserve(kSamples);
        for (int sample = 0; sample < kSamples; ++sample) {
            std::uint64_t elapsed_ns = 0;
            for (std::uint32_t i = 0; i < kIterations; ++i) {
                const auto need = resampler.frames_needed(kPullFrames, ratio);
                ASSERT_LE(need, kSourceFrames);
                resampler.push_f32(input, need);
                const auto start = std::chrono::steady_clock::now();
                resampler.pull_f32(output, kPullFrames, ratio);
                elapsed_ns += static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count());
                checksum += output[(static_cast<std::size_t>(i) * 2) % output.size()];
            }
            samples.push_back(static_cast<double>(elapsed_ns)
                / static_cast<double>(kIterations));
        }
        ASSERT_LE(resampler.buffered_frames(), kSourceFrames + 3);
        ASSERT_EQ(resampler.capacity_overflows(), 0u);
        ASSERT_TRUE(std::isfinite(checksum));
        std::ranges::sort(samples);
        const auto median = samples[samples.size() / 2];
        std::cout << "BENCH StreamResampler.pull_f32 ratio=" << ratio
                  << " frames=" << kPullFrames << " channels=" << kChannels
                  << " median_ns=" << median << " min_ns=" << samples.front()
                  << " max_ns=" << samples.back() << " iterations=" << kIterations
                  << " samples=" << kSamples << '\n';
    }
}

} // namespace
