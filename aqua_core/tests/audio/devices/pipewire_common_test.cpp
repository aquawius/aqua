#include "audio/devices/pipewire/pipewire_common.h"

#include <gtest/gtest.h>

namespace aqua::audio::pipewire {
namespace {

TEST(PipeWireCommonTest, SpaFormatMapping)
{
    const auto u8 = to_spa_format(AudioEncoding::PCM_U8);
    const auto s16 = to_spa_format(AudioEncoding::PCM_S16LE);
    const auto s24 = to_spa_format(AudioEncoding::PCM_S24LE);
    const auto s32 = to_spa_format(AudioEncoding::PCM_S32LE);
    const auto f32 = to_spa_format(AudioEncoding::PCM_F32LE);
    ASSERT_TRUE(u8.has_value());
    ASSERT_TRUE(s16.has_value());
    ASSERT_TRUE(s24.has_value());
    ASSERT_TRUE(s32.has_value());
    ASSERT_TRUE(f32.has_value());
    EXPECT_EQ(*u8, SPA_AUDIO_FORMAT_U8);
    EXPECT_EQ(*s16, SPA_AUDIO_FORMAT_S16_LE);
    EXPECT_EQ(*s24, SPA_AUDIO_FORMAT_S24_LE);
    EXPECT_EQ(*s32, SPA_AUDIO_FORMAT_S32_LE);
    EXPECT_EQ(*f32, SPA_AUDIO_FORMAT_F32_LE);
    EXPECT_FALSE(to_spa_format(AudioEncoding::INVALID).has_value());
}

TEST(PipeWireCommonTest, DefaultLatencyRoundsUpToQuantum)
{
    const AudioFormat format { AudioEncoding::PCM_F32LE, 2, 48000 };
    EXPECT_EQ(resolve_latency_frames(format, 0), 256u);

    auto other_rate = format;
    other_rate.sample_rate = 44100;
    EXPECT_EQ(resolve_latency_frames(other_rate, 0), 256u);

    other_rate.sample_rate = 96000;
    EXPECT_EQ(resolve_latency_frames(other_rate, 0), 512u);
}

TEST(PipeWireCommonTest, ExplicitLatencyIsPreservedAndClamped)
{
    const AudioFormat format { AudioEncoding::PCM_F32LE, 2, 48000 };
    EXPECT_EQ(resolve_latency_frames(format, 128), 128u);
    EXPECT_EQ(resolve_latency_frames(format, 1024), 1024u);
    EXPECT_EQ(resolve_latency_frames(format, 1), kMinLatencyFrames);
    EXPECT_EQ(resolve_latency_frames(format, 123456), format.sample_rate);
}

TEST(PipeWireCommonTest, LatencyFractionFormatting)
{
    EXPECT_EQ(latency_fraction(256, 48000), "256/48000");
    EXPECT_EQ(latency_fraction(512, 96000), "512/96000");
}

} // namespace
} // namespace aqua::audio::pipewire
