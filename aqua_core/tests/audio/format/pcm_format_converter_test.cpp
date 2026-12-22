#include "aqua/audio/format/pcm_format_converter.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace {

using aqua::audio::AudioEncoding;
using aqua::audio::PcmFormatConverter;
using aqua::audio::PcmFormatConverterConfig;

float read_f32(const std::byte* data)
{
    float value = 0.0F;
    std::memcpy(&value, data, sizeof(value));
    return value;
}

void write_f32(std::byte* data, float value)
{
    std::memcpy(data, &value, sizeof(value));
}

TEST(PcmFormatConverterTest, RejectsInvalidConfig)
{
    EXPECT_FALSE(PcmFormatConverter::create(PcmFormatConverterConfig {
        .channels = 0,
        .input_encoding = AudioEncoding::PCM_F32LE,
        .output_encoding = AudioEncoding::PCM_S16LE,
    }).has_value());
    EXPECT_FALSE(PcmFormatConverter::create(PcmFormatConverterConfig {
        .channels = 2,
        .input_encoding = AudioEncoding::INVALID,
        .output_encoding = AudioEncoding::PCM_F32LE,
    }).has_value());
    EXPECT_FALSE(PcmFormatConverter::create(PcmFormatConverterConfig {
        .channels = 2,
        .input_encoding = AudioEncoding::PCM_F32LE,
        .output_encoding = AudioEncoding::INVALID,
    }).has_value());
}

TEST(PcmFormatConverterTest, IdentityIsByteExact)
{
    auto converter = PcmFormatConverter::create(PcmFormatConverterConfig {
        .channels = 2,
        .input_encoding = AudioEncoding::PCM_S32LE,
        .output_encoding = AudioEncoding::PCM_S32LE,
    });
    ASSERT_TRUE(converter.has_value());
    std::array<std::byte, 16> input {};
    for (std::size_t i = 0; i < input.size(); ++i) {
        input[i] = static_cast<std::byte>(static_cast<unsigned char>(i + 1));
    }
    std::array<std::byte, 16> output {};
    const auto progress = (*converter)->process(input, output);
    EXPECT_EQ(progress.consumed_frames, 2u);
    EXPECT_EQ(progress.produced_frames, 2u);
    EXPECT_EQ(output, input);
}

TEST(PcmFormatConverterTest, S32ToF32ConvertsInterleavedChannels)
{
    auto converter = PcmFormatConverter::create(PcmFormatConverterConfig {
        .channels = 2,
        .input_encoding = AudioEncoding::PCM_S32LE,
        .output_encoding = AudioEncoding::PCM_F32LE,
    });
    ASSERT_TRUE(converter.has_value());

    const std::array<std::int32_t, 4> samples {
        0x40000000, // +0.5
        -0x40000000, // -0.5
        0x7FFFFFFF, // ~+1.0
        0,
    };
    std::array<std::byte, 16> input {};
    std::memcpy(input.data(), samples.data(), input.size());
    std::array<std::byte, 16> output {};
    const auto progress = (*converter)->process(input, output);
    ASSERT_EQ(progress.consumed_frames, 2u);
    ASSERT_EQ(progress.produced_frames, 2u);
    EXPECT_NEAR(read_f32(output.data()), 0.5F, 1e-6F);
    EXPECT_NEAR(read_f32(output.data() + 4), -0.5F, 1e-6F);
    EXPECT_NEAR(read_f32(output.data() + 8), 1.0F, 1e-6F);
    EXPECT_FLOAT_EQ(read_f32(output.data() + 12), 0.0F);
}

TEST(PcmFormatConverterTest, PackedS24SignExtends)
{
    auto converter = PcmFormatConverter::create(PcmFormatConverterConfig {
        .channels = 1,
        .input_encoding = AudioEncoding::PCM_S24LE,
        .output_encoding = AudioEncoding::PCM_F32LE,
    });
    ASSERT_TRUE(converter.has_value());

    const std::array<std::byte, 6> input {
        std::byte { 0x00 }, std::byte { 0x00 }, std::byte { 0x40 }, // +0.5
        std::byte { 0x00 }, std::byte { 0x00 }, std::byte { 0xC0 }, // -0.5
    };
    std::array<std::byte, 8> output {};
    const auto progress = (*converter)->process(input, output);
    ASSERT_EQ(progress.produced_frames, 2u);
    EXPECT_NEAR(read_f32(output.data()), 0.5F, 1e-6F);
    EXPECT_NEAR(read_f32(output.data() + 4), -0.5F, 1e-6F);
}

TEST(PcmFormatConverterTest, U8DecodesAndEncodesMidpointAsSilence)
{
    auto to_float = PcmFormatConverter::create(PcmFormatConverterConfig {
        .channels = 1,
        .input_encoding = AudioEncoding::PCM_U8,
        .output_encoding = AudioEncoding::PCM_F32LE,
    });
    auto to_u8 = PcmFormatConverter::create(PcmFormatConverterConfig {
        .channels = 1,
        .input_encoding = AudioEncoding::PCM_F32LE,
        .output_encoding = AudioEncoding::PCM_U8,
    });
    ASSERT_TRUE(to_float.has_value());
    ASSERT_TRUE(to_u8.has_value());

    const std::array<std::byte, 3> u8 {
        std::byte { 0x40 }, // -0.5
        std::byte { 0x80 }, // 0
        std::byte { 0xC0 }, // +0.5
    };
    std::array<std::byte, 12> floats {};
    ASSERT_EQ((*to_float)->process(u8, floats).produced_frames, 3u);
    EXPECT_NEAR(read_f32(floats.data()), -0.5F, 1e-6F);
    EXPECT_FLOAT_EQ(read_f32(floats.data() + 4), 0.0F);
    EXPECT_NEAR(read_f32(floats.data() + 8), 0.5F, 1e-6F);

    std::array<std::byte, 3> roundtrip {};
    ASSERT_EQ((*to_u8)->process(floats, roundtrip).produced_frames, 3u);
    EXPECT_EQ(roundtrip[0], std::byte { 0x40 });
    EXPECT_EQ(roundtrip[1], std::byte { 0x80 });
    EXPECT_EQ(roundtrip[2], std::byte { 0xC0 });
}

TEST(PcmFormatConverterTest, S16ClampsAndRounds)
{
    auto converter = PcmFormatConverter::create(PcmFormatConverterConfig {
        .channels = 1,
        .input_encoding = AudioEncoding::PCM_F32LE,
        .output_encoding = AudioEncoding::PCM_S16LE,
    });
    ASSERT_TRUE(converter.has_value());

    const std::array<float, 3> samples { 0.5F, 2.0F, -2.0F };
    std::array<std::byte, 12> input {};
    std::memcpy(input.data(), samples.data(), input.size());
    std::array<std::byte, 6> output {};
    ASSERT_EQ((*converter)->process(input, output).produced_frames, 3u);
    std::array<std::int16_t, 3> converted {};
    std::memcpy(converted.data(), output.data(), output.size());
    EXPECT_EQ(converted[0], 16384);
    EXPECT_EQ(converted[1], 32767);
    EXPECT_EQ(converted[2], -32767);
}

TEST(PcmFormatConverterTest, ConsumesOnlyWhatOutputCanHold)
{
    auto converter = PcmFormatConverter::create(PcmFormatConverterConfig {
        .channels = 1,
        .input_encoding = AudioEncoding::PCM_S32LE,
        .output_encoding = AudioEncoding::PCM_F32LE,
    });
    ASSERT_TRUE(converter.has_value());
    std::array<std::byte, 16> input {}; // 4 frames
    std::array<std::byte, 8> output {}; // 2 frames capacity
    const auto progress = (*converter)->process(input, output);
    EXPECT_EQ(progress.consumed_frames, 2u);
    EXPECT_EQ(progress.produced_frames, 2u);
}

} // namespace
