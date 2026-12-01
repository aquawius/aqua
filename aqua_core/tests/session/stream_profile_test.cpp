#include "aqua/session/stream_profile.h"

#include <gtest/gtest.h>

namespace {

using aqua::audio::AudioEncoding;
using aqua::audio::AudioFormat;
using aqua::audio::MediaCodecKind;
using aqua::session::StreamProfile;

constexpr AudioFormat kStereo48F32 { AudioEncoding::PCM_F32LE, 2, 48000 };

} // namespace

TEST(StreamProfileTest, PcmAcceptsAPacketThatFitsTheUdpBudget)
{
    // f32 stereo @48k：frame_bytes = 8 ⇒ 175 帧正好 1400 字节。
    const StreamProfile profile {
        kStereo48F32,
        MediaCodecKind::Pcm,
        175,
    };
    EXPECT_TRUE(profile.is_valid());
    EXPECT_NEAR(profile.unit_ms(), 3.646, 0.01);
}

// 分片落地后，"一帧是否超过一个 datagram"不再是 profile 的判据：帧可以跨多个
// datagram，切片是分片器的职责。profile 只管"这一帧是否落在帧上限内"。
TEST(StreamProfileTest, PcmAcceptsAFrameOverTheDatagramBudget)
{
    // 176 帧 = 1408 字节 > 1400：合法（会被切成两个 datagram），不是错误。
    const StreamProfile profile {
        kStereo48F32,
        MediaCodecKind::Pcm,
        176,
    };
    EXPECT_TRUE(profile.is_valid());
}

TEST(StreamProfileTest, PcmRejectsAFrameOverTheFrameBudget)
{
    // 8 KB 是帧上限（store 每槽按它分配）。1025 帧 = 8200 字节 > 8192：不得上线。
    const StreamProfile profile {
        kStereo48F32,
        MediaCodecKind::Pcm,
        1025,
    };
    EXPECT_FALSE(profile.is_valid());
}

TEST(StreamProfileTest, InvalidGeometryIsRejectedForEveryCodec)
{
    EXPECT_FALSE((StreamProfile {
                      AudioFormat { },
                      MediaCodecKind::Pcm,
                      175,
                  })
            .is_valid());
    EXPECT_FALSE((StreamProfile {
                      kStereo48F32,
                      MediaCodecKind::Pcm,
                      0,
                  })
            .is_valid());
    EXPECT_FALSE((StreamProfile {
                      kStereo48F32,
                      MediaCodecKind::Opus,
                      0,
                  })
            .is_valid());
}

TEST(StreamProfileTest, OpusRequiresNative48k)
{
    // 44.1k 不在 Opus 的原生采样率里：会话必须是 48k，不做隐式重采样。
    const StreamProfile profile {
        AudioFormat { AudioEncoding::PCM_F32LE, 2, 44100 },
        MediaCodecKind::Opus,
        480,
    };
    EXPECT_FALSE(profile.is_valid());

    const StreamProfile native {
        kStereo48F32,
        MediaCodecKind::Opus,
        480,
    };
    EXPECT_TRUE(native.is_valid());
    EXPECT_NEAR(native.unit_ms(), 10.0, 0.001);
}

TEST(StreamProfileTest, OpusAcceptsOnlyLegalFrameDurations)
{
    for (const std::uint32_t frames : { 120u, 240u, 480u, 960u, 1920u, 2880u }) {
        EXPECT_TRUE((StreamProfile {
                         kStereo48F32,
                         MediaCodecKind::Opus,
                         frames,
                     })
                .is_valid())
            << frames;
    }
    for (const std::uint32_t frames : { 100u, 175u, 481u, 5000u }) {
        EXPECT_FALSE((StreamProfile {
                          kStereo48F32,
                          MediaCodecKind::Opus,
                          frames,
                      })
                .is_valid())
            << frames;
    }
}

TEST(StreamProfileTest, OpusIsNotConstrainedByThePcmBudget)
{
    // 60ms 的 Opus 帧在 PCM 口径下远超 1400 字节，但编码后只有几十~几百字节。
    const StreamProfile profile {
        kStereo48F32,
        MediaCodecKind::Opus,
        2880,
    };
    EXPECT_TRUE(profile.is_valid());
}

TEST(StreamProfileTest, OpusRejectsNonNativeEncodings)
{
    // Opus 原生只有 s16 / f32：其它 PCM 编码会在编解码器里变成隐式转换。
    for (const auto encoding : { AudioEncoding::PCM_S24LE, AudioEncoding::PCM_S32LE,
             AudioEncoding::PCM_U8 }) {
        const StreamProfile profile {
            AudioFormat { encoding, 2, 48000 },
            MediaCodecKind::Opus,
            480,
        };
        EXPECT_FALSE(profile.is_valid()) << static_cast<int>(encoding);
    }
    EXPECT_TRUE((StreamProfile {
                     AudioFormat { AudioEncoding::PCM_S16LE, 2, 48000 },
                     MediaCodecKind::Opus,
                     480,
                 })
            .is_valid());
}