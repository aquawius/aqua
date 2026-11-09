#include "aqua/audio/playback/playback_format_stage.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <vector>

using aqua::audio::AudioEncoding;
using aqua::audio::AudioError;
using aqua::audio::AudioFormat;
using aqua::audio::PlaybackFormatStage;

namespace {

AudioFormat make_format(AudioEncoding encoding, std::uint32_t channels)
{
    return AudioFormat { encoding, channels, 48000 };
}

std::vector<std::byte> make_frames(std::uint32_t frames, std::uint32_t frame_bytes, std::byte fill)
{
    return std::vector<std::byte>(static_cast<std::size_t>(frames) * frame_bytes, fill);
}

} // namespace

// 会话几何与端点几何相同：走 identity，不复制、不转换。
TEST(PlaybackFormatStageTest, IdentityWhenGeometriesMatch)
{
    PlaybackFormatStage stage;
    const auto session = make_format(AudioEncoding::PCM_F32LE, 2);
    ASSERT_TRUE(stage.configure(session, session, 512).has_value());
    EXPECT_TRUE(stage.identity());
    EXPECT_EQ(stage.session_frame_bytes(), session.frame_bytes());
    EXPECT_EQ(stage.endpoint_frame_bytes(), session.frame_bytes());
    // identity 下不提供 session scratch：调用方直接写后端缓冲。
    EXPECT_TRUE(stage.session_buffer(64).empty());
}

// mono f32 → stereo f32：每个样本原样复制到 L 和 R，字节级可预测。
TEST(PlaybackFormatStageTest, MonoToStereoDuplicatesEachSample)
{
    PlaybackFormatStage stage;
    const auto session = make_format(AudioEncoding::PCM_F32LE, 1);
    const auto endpoint = make_format(AudioEncoding::PCM_F32LE, 2);
    ASSERT_TRUE(stage.configure(session, endpoint, 256).has_value());
    EXPECT_FALSE(stage.identity());

    constexpr std::uint32_t kFrames = 4;
    auto session_bytes = make_frames(kFrames, session.frame_bytes(), std::byte { 0 });
    // 四个不同的样本值，便于确认顺序没有错位。
    for (std::uint32_t i = 0; i < kFrames; ++i) {
        session_bytes[i * 4] = static_cast<std::byte>(i + 1);
    }
    auto endpoint_bytes = make_frames(kFrames, endpoint.frame_bytes(), std::byte { 0 });

    ASSERT_TRUE(stage.map_mono_to_stereo(session_bytes, endpoint_bytes, kFrames));
    for (std::uint32_t i = 0; i < kFrames; ++i) {
        for (std::uint32_t ch = 0; ch < 2; ++ch) {
            const auto offset = (i * 2 + ch) * 4;
            EXPECT_EQ(endpoint_bytes[offset], session_bytes[i * 4]) << "frame " << i << " ch " << ch;
            EXPECT_EQ(endpoint_bytes[offset + 1], session_bytes[i * 4 + 1]);
        }
    }
}

// 只支持 mono→stereo：其它组合必须在 configure 期被拒绝，而不是运行期。
TEST(PlaybackFormatStageTest, UnsupportedGeometryIsRejectedAtConfigure)
{
    PlaybackFormatStage stage;
    const auto mono = make_format(AudioEncoding::PCM_F32LE, 1);
    const auto stereo = make_format(AudioEncoding::PCM_F32LE, 2);

    EXPECT_EQ(stage.configure(stereo, mono, 256).error(), AudioError::FormatUnsupported);
    // 采样率不同需要 SRC，首版不支持。
    EXPECT_EQ(stage.configure(mono, AudioFormat { AudioEncoding::PCM_F32LE, 2, 44100 }, 256).error(),
        AudioError::FormatUnsupported);
    // 编码不同需要格式转换，首版同样不支持。
    EXPECT_EQ(stage.configure(mono, AudioFormat { AudioEncoding::PCM_S16LE, 2, 48000 }, 256).error(),
        AudioError::FormatUnsupported);
    // 零帧是非法参数。
    EXPECT_EQ(stage.configure(mono, stereo, 0).error(), AudioError::InvalidArgument);
}

// session scratch 只在配置上限内提供，超界返回空 span（调用方填静音并计数）。
TEST(PlaybackFormatStageTest, SessionBufferIsBoundedByConfigureTimeCapacity)
{
    PlaybackFormatStage stage;
    const auto session = make_format(AudioEncoding::PCM_F32LE, 1);
    const auto endpoint = make_format(AudioEncoding::PCM_F32LE, 2);
    ASSERT_TRUE(stage.configure(session, endpoint, 32).has_value());

    const auto ok = stage.session_buffer(32);
    EXPECT_EQ(ok.size(), 32u * session.frame_bytes());
    EXPECT_TRUE(stage.session_buffer(33).empty());
    EXPECT_TRUE(stage.session_buffer(0).empty());
}

// 输出缓冲不够时映射必须失败而不是越界；调用方据此填静音。
TEST(PlaybackFormatStageTest, MapFailsInsteadOfOverrunning)
{
    PlaybackFormatStage stage;
    const auto session = make_format(AudioEncoding::PCM_F32LE, 1);
    const auto endpoint = make_format(AudioEncoding::PCM_F32LE, 2);
    ASSERT_TRUE(stage.configure(session, endpoint, 64).has_value());

    auto session_bytes = make_frames(8, session.frame_bytes(), std::byte { 9 });
    auto too_small = make_frames(4, endpoint.frame_bytes(), std::byte { 0 });
    EXPECT_FALSE(stage.map_mono_to_stereo(session_bytes, too_small, 8));
}
