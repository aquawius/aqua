// 会话帧几何规则（runtime/packet_geometry.h）：显式 F > 显式时长 > codec 默认。
// 这是服务端对外承诺（默认 2/10 ms、产品档位、帧上限、包时长下限）的唯一实现，
// 不依赖设备，必须在单测里钉死；启动日志只负责把失败原因说出来。

#include "aqua/runtime/packet_geometry.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <utility>

namespace {

using aqua::audio::AudioEncoding;
using aqua::audio::AudioFormat;
using aqua::audio::MediaCodecKind;
using aqua::runtime::PacketGeometry;
using aqua::runtime::resolve_packet_geometry;

constexpr std::uint32_t k48k = 48000;
constexpr std::uint32_t kOps48 = 240; // 5 ms

AudioFormat pcm_f32(std::uint32_t channels = 2, std::uint32_t rate = k48k)
{
    return AudioFormat { AudioEncoding::PCM_F32LE, channels, rate };
}

TEST(PacketGeometryTest, PcmDefaultsToTheTwoMillisecondProductValue)
{
    const auto geometry = resolve_packet_geometry(pcm_f32(), MediaCodecKind::Pcm, 0, 0.0);
    ASSERT_TRUE(geometry.ok());
    EXPECT_EQ(geometry.frames, 96u) << "48 kHz × 2 ms";

    // 44.1k 不能整除：88 帧 = 1.995 ms（向下取整，实际时长由握手回传）。
    const auto at44 = resolve_packet_geometry(pcm_f32(2, 44100), MediaCodecKind::Pcm, 0, 0.0);
    ASSERT_TRUE(at44.ok());
    EXPECT_EQ(at44.frames, 88u);
}

TEST(PacketGeometryTest, PcmExplicitDurationFloorsAndKeepsTheFrameCeiling)
{
    const auto five = resolve_packet_geometry(pcm_f32(), MediaCodecKind::Pcm, 0, 5.0);
    ASSERT_TRUE(five.ok());
    EXPECT_EQ(five.frames, kOps48);

    // 一帧可跨多个 datagram：1600B（200 帧）允许，超过 8 KiB 才拒绝。
    const auto over_mtu = resolve_packet_geometry(pcm_f32(), MediaCodecKind::Pcm, 200, 0.0);
    ASSERT_TRUE(over_mtu.ok());
    EXPECT_EQ(over_mtu.frames, 200u);

    const auto too_large = resolve_packet_geometry(pcm_f32(), MediaCodecKind::Pcm, 1025, 0.0);
    EXPECT_FALSE(too_large.ok());
    EXPECT_EQ(too_large.error, PacketGeometry::Error::FrameTooLarge);
}

TEST(PacketGeometryTest, PcmRejectsTooFewFramesAndTooShortPackets)
{
    // MIN_FRAMES_PER_SLOT = 16：F < 16 直接拒绝。
    const auto tiny = resolve_packet_geometry(pcm_f32(), MediaCodecKind::Pcm, 8, 0.0);
    EXPECT_EQ(tiny.error, PacketGeometry::Error::InvalidFrameCount);

    // 显式 F=16 @192k = 0.083 ms/包，低于 0.5 ms 下限。
    const auto fast = resolve_packet_geometry(pcm_f32(2, 192000), MediaCodecKind::Pcm, 16, 0.0);
    EXPECT_EQ(fast.error, PacketGeometry::Error::PacketTooShort);

    // 时长过小 → 派生 0 帧。
    const auto zero = resolve_packet_geometry(pcm_f32(), MediaCodecKind::Pcm, 0, 0.001);
    EXPECT_EQ(zero.error, PacketGeometry::Error::InvalidFrameCount);
}

TEST(PacketGeometryTest, PcmExplicitFramesWinOverDuration)
{
    const auto geometry = resolve_packet_geometry(pcm_f32(), MediaCodecKind::Pcm, 120, 5.0);
    ASSERT_TRUE(geometry.ok());
    EXPECT_EQ(geometry.frames, 120u);
}

TEST(PacketGeometryTest, OpusDefaultsToFiveMilliseconds)
{
    const auto geometry = resolve_packet_geometry(pcm_f32(), MediaCodecKind::Opus, 0, 0.0);
    ASSERT_TRUE(geometry.ok());
    EXPECT_EQ(geometry.frames, 240u);

    // 产品档位 2.5 / 5 / 10 / 20 ms。
    for (const auto& [ms, frames] :
        { std::pair { 2.5, 120u }, std::pair { 5.0, 240u }, std::pair { 10.0, 480u },
            std::pair { 20.0, 960u } }) {
        const auto at = resolve_packet_geometry(pcm_f32(), MediaCodecKind::Opus, 0, ms);
        ASSERT_TRUE(at.ok()) << ms;
        EXPECT_EQ(at.frames, frames) << ms;
    }
}

TEST(PacketGeometryTest, OpusExplicitFramesWinOverDuration)
{
    // 与 PCM 同一优先级：两个输入同时非 0 时显式 F 赢（ServerRuntime 不会同时传，
    // 但纯函数的口径必须和文件头注释一致）。
    const auto geometry = resolve_packet_geometry(pcm_f32(), MediaCodecKind::Opus, 120, 5.0);
    ASSERT_TRUE(geometry.ok());
    EXPECT_EQ(geometry.frames, 120u);
}

TEST(PacketGeometryTest, OpusRejectsNonProductDurationsAndFrameCounts)
{
    // 3 ms / 40 ms / 60 ms 是 codec 能力但不在产品菜单里。
    for (const double ms : { 3.0, 40.0, 60.0 }) {
        const auto at = resolve_packet_geometry(pcm_f32(), MediaCodecKind::Opus, 0, ms);
        EXPECT_EQ(at.error, PacketGeometry::Error::InvalidFrameCount) << ms;
    }
    // 显式 F=175 不是 Opus 帧数。
    const auto explicit_f = resolve_packet_geometry(pcm_f32(), MediaCodecKind::Opus, 175, 0.0);
    EXPECT_EQ(explicit_f.error, PacketGeometry::Error::InvalidFrameCount);
    // 20 ms 是产品上限；40 ms 显式 F=1920 被拒。
    const auto long_f = resolve_packet_geometry(pcm_f32(), MediaCodecKind::Opus, 1920, 0.0);
    EXPECT_EQ(long_f.error, PacketGeometry::Error::InvalidFrameCount);
}

TEST(PacketGeometryTest, InvalidFormatIsRejectedForEveryCodec)
{
    const AudioFormat invalid { };
    EXPECT_EQ(resolve_packet_geometry(invalid, MediaCodecKind::Pcm, 0, 0.0).error,
        PacketGeometry::Error::InvalidFormat);
    EXPECT_EQ(resolve_packet_geometry(invalid, MediaCodecKind::Opus, 0, 0.0).error,
        PacketGeometry::Error::InvalidFormat);
}

} // namespace