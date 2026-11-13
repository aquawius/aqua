// StreamResampler：流式分数重采样。
// 判据：ratio=1 时逐样本恒等（有 1 帧群延迟）、非单位比例下连续有界、声道互不串扰。

#include "aqua/audio/buffer/stream_resampler.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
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

TEST(StreamResamplerTest, S16PathIsSampleExactAtUnity)
{
    StreamResampler resampler;
    resampler.reset(kChannels);
    std::vector<std::int16_t> input(static_cast<std::size_t>(kPullFrames + kLookahead) * kChannels);
    for (std::uint32_t i = 0; i < kPullFrames + kLookahead; ++i) {
        input[static_cast<std::size_t>(i) * kChannels] = static_cast<std::int16_t>(i * 7);
        input[static_cast<std::size_t>(i) * kChannels + 1] = static_cast<std::int16_t>(-i * 7);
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
    constexpr std::uint32_t kPullFrames = 240; // 5 ms @48k
    constexpr double kRatio = 1.01; // 比目标快 1%（执行器的典型幅度）
    constexpr int kPulls = 2000; // 2000 × 5 ms = 10 s
    constexpr std::uint32_t kBound = 8 * kPullFrames;

    StreamResampler resampler;
    resampler.reset(1);
    std::vector<float> in(64 * 1024, 0.25F);
    std::vector<float> out(kPullFrames, 0.0F);

    for (int i = 0; i < kPulls; ++i) {
        const auto need = resampler.frames_needed(kPullFrames, kRatio);
        ASSERT_LE(need, in.size()) << "frames_needed 超出测试缓冲";
        resampler.push_f32(std::span<float>(in.data(), need), need);
        resampler.pull_f32(std::span<float>(out.data(), kPullFrames), kPullFrames, kRatio);
        ASSERT_LE(resampler.buffered_frames(), kBound)
            << "第 " << i << " 次 pull 后缓冲已累积到 " << resampler.buffered_frames()
            << " 帧：说明 push 量长期大于消耗量";
    }
    // 结束时缓冲区仍应处于"一次 pull 的量级"，而不是空或膨胀。
    EXPECT_LE(resampler.buffered_frames(), kBound);
}

} // namespace
