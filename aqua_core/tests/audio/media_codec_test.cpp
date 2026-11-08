// MediaEncoder / MediaDecoder 的几何契约：
//   - 输入/输出恒为 F 个 sample frame；
//   - PCM passthrough 零拷贝（返回的 span 就是输入）；
//   - 几何不符 = 空 span（失败），工厂对非法几何/未实现 codec 返回 nullptr。

#include "aqua/audio/codec/media_codec.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace {

using aqua::audio::AudioEncoding;
using aqua::audio::AudioFormat;
using aqua::audio::AudioFrame;
using aqua::audio::make_media_decoder;
using aqua::audio::make_media_encoder;
using aqua::audio::MediaCodecKind;

constexpr std::uint32_t kFrames = 4;
const AudioFormat kFormat { AudioEncoding::PCM_F32LE, 2, 48000 }; // 8B / frame

TEST(MediaCodecTest, PcmEncoderIsZeroCopyPassthrough)
{
    const auto encoder = make_media_encoder(MediaCodecKind::Pcm, kFormat, kFrames);
    ASSERT_NE(encoder, nullptr);
    EXPECT_EQ(encoder->codec(), MediaCodecKind::Pcm);

    std::array<std::byte, kFrames * 8> pcm { };
    pcm.fill(std::byte { 0x3C });
    const AudioFrame frame { .sequence = 7, .frame_count = kFrames,
        .data = pcm, .timestamp = 1234 };

    const auto payload = encoder->encode(frame);
    ASSERT_EQ(payload.size(), pcm.size());
    EXPECT_EQ(payload.data(), pcm.data()) << "PCM 编码不应发生拷贝";
    EXPECT_TRUE(std::ranges::equal(payload, pcm));
}

TEST(MediaCodecTest, PcmEncoderRejectsGeometryMismatch)
{
    const auto encoder = make_media_encoder(MediaCodecKind::Pcm, kFormat, kFrames);
    ASSERT_NE(encoder, nullptr);

    std::array<std::byte, kFrames * 8> pcm { };
    EXPECT_TRUE(encoder->encode(AudioFrame { 1, kFrames - 1, pcm }).empty())
        << "frame_count 与构造期 F 不符";
    EXPECT_TRUE(encoder->encode(AudioFrame { 1, kFrames,
                                   std::span<const std::byte>(pcm).first(pcm.size() - 1) })
                    .empty())
        << "字节数不是 F × frame_bytes";
}

TEST(MediaCodecTest, PcmDecoderIsZeroCopyAndEnforcesFrameCount)
{
    const auto decoder = make_media_decoder(MediaCodecKind::Pcm, kFormat, kFrames);
    ASSERT_NE(decoder, nullptr);
    EXPECT_EQ(decoder->codec(), MediaCodecKind::Pcm);

    std::array<std::byte, kFrames * 8> payload { };
    payload.fill(std::byte { 0x11 });

    const auto pcm = decoder->decode(payload, kFrames);
    ASSERT_EQ(pcm.size(), payload.size());
    EXPECT_EQ(pcm.data(), payload.data());
    EXPECT_TRUE(std::ranges::equal(pcm, payload));

    EXPECT_TRUE(decoder->decode(payload, kFrames - 1).empty())
        << "请求帧数与解码器几何不符";
    EXPECT_TRUE(decoder->decode(std::span<const std::byte>(payload).first(8), kFrames).empty())
        << "payload 字节数不是 F × frame_bytes";
}

TEST(MediaCodecTest, FactoryRejectsInvalidGeometryAndUnimplementedCodec)
{
    EXPECT_EQ(make_media_encoder(MediaCodecKind::Pcm, AudioFormat { }, kFrames), nullptr);
    EXPECT_EQ(make_media_decoder(MediaCodecKind::Pcm, AudioFormat { }, kFrames), nullptr);
    EXPECT_EQ(make_media_encoder(MediaCodecKind::Pcm, kFormat, 0), nullptr);

    // Opus 尚未接入：必须明确失败，不能静默回退成 PCM。
    EXPECT_EQ(make_media_encoder(MediaCodecKind::Opus, kFormat, kFrames), nullptr);
    EXPECT_EQ(make_media_decoder(MediaCodecKind::Opus, kFormat, kFrames), nullptr);
}

} // namespace
