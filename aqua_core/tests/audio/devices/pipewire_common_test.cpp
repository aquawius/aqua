#include "audio/devices/pipewire/pipewire_common.h"
#include "audio/devices/pipewire/pipewire_format_caps.h"

#include <gtest/gtest.h>

#include <spa/param/audio/raw.h>
#include <spa/param/format.h>
#include <spa/param/param.h>
#include <spa/pod/builder.h>
#include <spa/pod/pod.h>

#include <cstdint>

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

TEST(PipeWireCommonTest, ReverseSpaFormatMapping)
{
    EXPECT_EQ(from_spa_format(SPA_AUDIO_FORMAT_U8), AudioEncoding::PCM_U8);
    EXPECT_EQ(from_spa_format(SPA_AUDIO_FORMAT_S16_LE), AudioEncoding::PCM_S16LE);
    EXPECT_EQ(from_spa_format(SPA_AUDIO_FORMAT_S24_LE), AudioEncoding::PCM_S24LE);
    EXPECT_EQ(from_spa_format(SPA_AUDIO_FORMAT_S32_LE), AudioEncoding::PCM_S32LE);
    EXPECT_EQ(from_spa_format(SPA_AUDIO_FORMAT_F32_LE), AudioEncoding::PCM_F32LE);
    EXPECT_FALSE(from_spa_format(SPA_AUDIO_FORMAT_S24_32_LE).has_value());
}

TEST(PipeWireCommonTest, ParsesEnumFormatDefaultAndSupports)
{
    std::uint8_t storage[1024] {};
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
    spa_pod_frame frame {};
    spa_pod_builder_push_object(&builder, &frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(&builder,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_audio),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_AUDIO_format,
        SPA_POD_CHOICE_ENUM_Id(3,
            SPA_AUDIO_FORMAT_S32_LE, SPA_AUDIO_FORMAT_S32_LE, SPA_AUDIO_FORMAT_S16_LE),
        SPA_FORMAT_AUDIO_rate, SPA_POD_CHOICE_RANGE_Int(48000, 44100, 192000),
        SPA_FORMAT_AUDIO_channels, SPA_POD_Int(2),
        nullptr);
    const spa_pod* pod = static_cast<const spa_pod*>(spa_pod_builder_pop(&builder, &frame));
    ASSERT_NE(pod, nullptr);

    PipeWireFormatCaps caps;
    merge_format_caps(caps, pod);
    ASSERT_TRUE(caps.parsed);
    ASSERT_TRUE(caps.default_format.has_value());
    EXPECT_EQ(caps.default_format->encoding, AudioEncoding::PCM_S32LE);
    EXPECT_EQ(caps.default_format->channels, 2u);
    EXPECT_EQ(caps.default_format->sample_rate, 48000u);

    EXPECT_TRUE(caps.supports(AudioFormat { AudioEncoding::PCM_S32LE, 2, 48000 }));
    EXPECT_TRUE(caps.supports(AudioFormat { AudioEncoding::PCM_S16LE, 2, 44100 }));
    EXPECT_TRUE(caps.supports(AudioFormat { AudioEncoding::PCM_S32LE, 2, 192000 }));
    EXPECT_FALSE(caps.supports(AudioFormat { AudioEncoding::PCM_F32LE, 2, 48000 }));
    EXPECT_FALSE(caps.supports(AudioFormat { AudioEncoding::PCM_S32LE, 2, 40000 }));
    EXPECT_FALSE(caps.supports(AudioFormat { AudioEncoding::PCM_S32LE, 1, 48000 }));
}

TEST(PipeWireCommonTest, UnparsedCapsStayPermissive)
{
    const PipeWireFormatCaps caps;
    EXPECT_FALSE(caps.parsed);
    EXPECT_TRUE(caps.supports(AudioFormat { AudioEncoding::PCM_F32LE, 2, 48000 }));
}

TEST(PipeWireCommonTest, KeepsEnumFormatProfilesIndependent)
{
    std::uint8_t first_storage[1024] {};
    spa_pod_builder first_builder = SPA_POD_BUILDER_INIT(first_storage, sizeof(first_storage));
    spa_pod_frame first_frame {};
    spa_pod_builder_push_object(&first_builder, &first_frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(&first_builder,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_audio),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_AUDIO_format, SPA_POD_Id(SPA_AUDIO_FORMAT_S16_LE),
        SPA_FORMAT_AUDIO_rate, SPA_POD_Int(44100),
        SPA_FORMAT_AUDIO_channels, SPA_POD_Int(1),
        nullptr);
    const spa_pod* first = static_cast<const spa_pod*>(spa_pod_builder_pop(&first_builder, &first_frame));
    ASSERT_NE(first, nullptr);

    std::uint8_t second_storage[1024] {};
    spa_pod_builder second_builder = SPA_POD_BUILDER_INIT(second_storage, sizeof(second_storage));
    spa_pod_frame second_frame {};
    spa_pod_builder_push_object(&second_builder, &second_frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(&second_builder,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_audio),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_AUDIO_format, SPA_POD_Id(SPA_AUDIO_FORMAT_F32_LE),
        SPA_FORMAT_AUDIO_rate, SPA_POD_CHOICE_RANGE_Int(48000, 48000, 96000),
        SPA_FORMAT_AUDIO_channels, SPA_POD_Int(2),
        nullptr);
    const spa_pod* second = static_cast<const spa_pod*>(spa_pod_builder_pop(&second_builder, &second_frame));
    ASSERT_NE(second, nullptr);

    PipeWireFormatCaps caps;
    merge_format_caps(caps, first);
    merge_format_caps(caps, second);
    ASSERT_TRUE(caps.parsed);
    ASSERT_TRUE(caps.default_format.has_value());
    EXPECT_EQ(caps.default_format->encoding, AudioEncoding::PCM_S16LE);
    EXPECT_EQ(caps.default_format->channels, 1u);
    EXPECT_EQ(caps.default_format->sample_rate, 44100u);
    EXPECT_EQ(caps.profiles.size(), 2u);

    EXPECT_TRUE(caps.supports(AudioFormat { AudioEncoding::PCM_S16LE, 1, 44100 }));
    EXPECT_TRUE(caps.supports(AudioFormat { AudioEncoding::PCM_F32LE, 2, 48000 }));
    EXPECT_TRUE(caps.supports(AudioFormat { AudioEncoding::PCM_F32LE, 2, 96000 }));
    // Profiles must not be mixed across dimensions.
    EXPECT_FALSE(caps.supports(AudioFormat { AudioEncoding::PCM_S16LE, 2, 44100 }));
    EXPECT_FALSE(caps.supports(AudioFormat { AudioEncoding::PCM_F32LE, 1, 44100 }));
    EXPECT_FALSE(caps.supports(AudioFormat { AudioEncoding::PCM_S32LE, 1, 44100 }));
}

TEST(PipeWireCommonTest, ParsesEnumChoicesForChannelsAndRate)
{
    std::uint8_t storage[1024] {};
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof(storage));
    spa_pod_frame frame {};
    spa_pod_builder_push_object(&builder, &frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(&builder,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_audio),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_AUDIO_format,
        SPA_POD_CHOICE_ENUM_Id(3, SPA_AUDIO_FORMAT_S32_LE, SPA_AUDIO_FORMAT_S32_LE, SPA_AUDIO_FORMAT_F32_LE),
        SPA_FORMAT_AUDIO_rate, SPA_POD_CHOICE_ENUM_Int(3, 48000, 44100, 48000),
        SPA_FORMAT_AUDIO_channels, SPA_POD_CHOICE_ENUM_Int(3, 2, 1, 2),
        nullptr);
    const spa_pod* pod = static_cast<const spa_pod*>(spa_pod_builder_pop(&builder, &frame));
    ASSERT_NE(pod, nullptr);

    PipeWireFormatCaps caps;
    merge_format_caps(caps, pod);
    ASSERT_TRUE(caps.parsed);
    ASSERT_TRUE(caps.default_format.has_value());
    EXPECT_EQ(caps.default_format->encoding, AudioEncoding::PCM_S32LE);
    EXPECT_EQ(caps.default_format->channels, 2u);
    EXPECT_EQ(caps.default_format->sample_rate, 48000u);
    EXPECT_TRUE(caps.supports(AudioFormat { AudioEncoding::PCM_S32LE, 2, 48000 }));
    EXPECT_TRUE(caps.supports(AudioFormat { AudioEncoding::PCM_S32LE, 1, 44100 }));
    EXPECT_TRUE(caps.supports(AudioFormat { AudioEncoding::PCM_F32LE, 2, 44100 }));
    EXPECT_FALSE(caps.supports(AudioFormat { AudioEncoding::PCM_S32LE, 2, 96000 }));
    EXPECT_FALSE(caps.supports(AudioFormat { AudioEncoding::PCM_S32LE, 3, 48000 }));
    EXPECT_FALSE(caps.supports(AudioFormat { AudioEncoding::PCM_F32LE, 2, 96000 }));
}

TEST(PipeWireCommonTest, LatencyFractionFormatting)
{
    EXPECT_EQ(latency_fraction(256, 48000), "256/48000");
    EXPECT_EQ(latency_fraction(512, 96000), "512/96000");
}

} // namespace
} // namespace aqua::audio::pipewire
