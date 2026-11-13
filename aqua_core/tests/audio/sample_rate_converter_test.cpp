// speexdsp 依赖的**功能性**验证，不是"链接通过"。
//
// 为什么需要这条：speexdsp 1.2.1 的 vcpkg 端口不导出 CMake config，只能用项目自带的
// FindSpeexDSP.cmake 找到头文件与库。能找到、能链接，并不等于能正确重采样——采样率比、
// 延迟、int16/float 两条路径都要真的跑一遍。

#include "aqua/audio/audio_format.h"
#include "aqua/audio/format/sample_rate_converter.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

using aqua::audio::AudioEncoding;
using aqua::audio::AudioError;
using aqua::audio::SampleRateConverter;
using aqua::audio::SampleRateConverterConfig;

SampleRateConverterConfig make_config(std::uint32_t in_rate, std::uint32_t out_rate,
    std::uint32_t channels, AudioEncoding encoding)
{
    SampleRateConverterConfig config;
    config.input_rate = in_rate;
    config.output_rate = out_rate;
    config.channels = channels;
    config.encoding = encoding;
    return config;
}

// 44.1k → 48k：一秒钟的输入应产出约一秒钟的输出（误差只来自 speexdsp 的暂态）。
// 契约："含换算余数" = 向上取整。按向下取整分配缓冲会短一帧——44.1k 的 88 帧
// 理论产出 95.78，分配 95 就写不下那一帧（写到 span 之外或丢一帧）。
TEST(SampleRateConverterTest, OutputFramesForRoundsUpTheRemainder)
{
    auto created = SampleRateConverter::create(
        make_config(44100, 48000, 2, AudioEncoding::PCM_F32LE));
    ASSERT_TRUE(created.has_value());
    auto& converter = **created;

    EXPECT_EQ(converter.output_frames_for(88), 96u); // 95.78 → 96
    EXPECT_EQ(converter.output_frames_for(44100), 48000u); // 整除时不受影响
    // identity：一进一出，不放大也不截断。
    auto same = SampleRateConverter::create(
        make_config(48000, 48000, 2, AudioEncoding::PCM_F32LE));
    ASSERT_TRUE(same.has_value());
    EXPECT_EQ((*same)->output_frames_for(37), 37u);
}

TEST(SampleRateConverterTest, FortyFourOneToFortyEightProducesAboutOneSecond)
{
    auto created = SampleRateConverter::create(
        make_config(44100, 48000, 2, AudioEncoding::PCM_F32LE));
    ASSERT_TRUE(created.has_value());
    auto& converter = **created;

    constexpr std::uint32_t kChannels = 2;
    constexpr std::uint32_t kFrames = 44100; // 1 s
    constexpr std::uint32_t kChunk = 480; // 10 ms 一块，模拟 capture block
    std::vector<float> input(static_cast<std::size_t>(kChunk) * kChannels, 0.25f);
    std::vector<float> output(static_cast<std::size_t>(kChunk) * 2 * kChannels, 0.0f);

    std::uint32_t consumed_total = 0;
    std::uint32_t produced_total = 0;
    while (consumed_total < kFrames) {
        const auto in_span = std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(input.data()), input.size() * sizeof(float));
        const auto out_span = std::span<std::byte>(
            reinterpret_cast<std::byte*>(output.data()), output.size() * sizeof(float));
        const auto progress = converter.process(in_span, out_span);
        ASSERT_GT(progress.consumed_frames, 0u);
        consumed_total += progress.consumed_frames;
        produced_total += progress.produced_frames;
    }

    // 1 s 的 44.1k → 约 48k 输出。**期望值要加上滤波器延迟**：speexdsp 在开头会吐出
    // 自己的初始暂态，所以 produced 略多于 48000；这不是误差，是群延迟的可观测形态。
    const double latency_frames = converter.latency_ms() * 48.0;
    EXPECT_NEAR(static_cast<double>(produced_total), 48000.0 + latency_frames, 50.0);
    EXPECT_GT(converter.latency_ms(), 0.0);
    std::printf("resample 44.1k->48k frames=%u latency=%.3fms\n", produced_total,
        converter.latency_ms());
}

// int16 路径：Opus 也接受 s16，不能只测 float。
TEST(SampleRateConverterTest, S16PathAlsoConverts)
{
    auto created = SampleRateConverter::create(
        make_config(44100, 48000, 1, AudioEncoding::PCM_S16LE));
    ASSERT_TRUE(created.has_value());
    auto& converter = **created;

    constexpr std::uint32_t kChunk = 441; // 10 ms @44.1k
    std::vector<std::int16_t> input(kChunk, 3277);
    std::vector<std::int16_t> output(kChunk * 2, 0);
    const auto progress = converter.process(
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(input.data()),
            input.size() * sizeof(std::int16_t)),
        std::span<std::byte>(reinterpret_cast<std::byte*>(output.data()),
            output.size() * sizeof(std::int16_t)));
    EXPECT_GT(progress.produced_frames, 0u);
    // 首样本可能是 0（滤波器还在填），所以看整块的最大幅度，而不是 output[0]。
    int peak = 0;
    for (std::uint32_t i = 0; i < progress.produced_frames; ++i) {
        peak = std::max(peak, std::abs(static_cast<int>(output[i])));
    }
    EXPECT_GT(peak, 0);
}

// 同采样率：identity 路径，逐字节拷贝，不需要 speexdsp 状态。
TEST(SampleRateConverterTest, IdentityIsByteExactAndHasNoLatency)
{
    auto created = SampleRateConverter::create(
        make_config(48000, 48000, 2, AudioEncoding::PCM_F32LE));
    ASSERT_TRUE(created.has_value());
    auto& converter = **created;
    EXPECT_TRUE(converter.identity());
    EXPECT_DOUBLE_EQ(converter.latency_ms(), 0.0);

    std::vector<float> input { 1.0f, -1.0f, 0.5f, -0.5f };
    std::vector<float> output(input.size(), 0.0f);
    const auto progress = converter.process(
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(input.data()),
            input.size() * sizeof(float)),
        std::span<std::byte>(reinterpret_cast<std::byte*>(output.data()),
            output.size() * sizeof(float)));
    EXPECT_EQ(progress.consumed_frames, 2u); // 2 帧 × 2 声道
    EXPECT_EQ(progress.produced_frames, 2u);
    EXPECT_EQ(std::memcmp(input.data(), output.data(), input.size() * sizeof(float)), 0);
}

// 不支持的编码必须在 create() 就被拒绝：这条转换只服务"Opus 要 48k"，
// 不是通用的格式转换器（PCM 永远直通，见 architecture_v4 §7）。
TEST(SampleRateConverterTest, NonFloatOrS16EncodingIsRejected)
{
    auto created = SampleRateConverter::create(
        make_config(44100, 48000, 2, AudioEncoding::PCM_S24LE));
    ASSERT_FALSE(created.has_value());
    EXPECT_EQ(created.error(), AudioError::FormatUnsupported);
}

TEST(SampleRateConverterTest, ZeroRateIsRejected)
{
    auto created = SampleRateConverter::create(
        make_config(0, 48000, 2, AudioEncoding::PCM_F32LE));
    ASSERT_FALSE(created.has_value());
    EXPECT_EQ(created.error(), AudioError::InvalidArgument);
}

} // namespace
