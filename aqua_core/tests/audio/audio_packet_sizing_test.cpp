// 包时长 → 帧数（F）的纯函数口径：帧长不是配置项，是打包时长的派生事实
// （architecture.md §7）。服务端默认值由 udp_config.h 的产品常量给出
// （PCM 2 ms / Opus 5 ms），这里锁定推导本身与默认档位的结果。

#include "aqua/audio/audio_format.h"
#include "aqua/net/udp/udp_config.h"

#include <gtest/gtest.h>

#include <cstdint>

namespace {

using aqua::audio::AudioEncoding;
using aqua::audio::AudioFormat;
using aqua::audio::frame_count_for_duration;
using aqua::config::DEFAULT_OPUS_PACKET_MS;
using aqua::config::DEFAULT_PCM_PACKET_MS;
using aqua::config::UDP_AUDIO_MIN_PACKET_MS;

AudioFormat fmt(AudioEncoding enc, std::uint32_t ch, std::uint32_t sr)
{
    return AudioFormat { enc, ch, sr };
}

double packet_ms_of(std::uint32_t frames, std::uint32_t sr)
{
    return static_cast<double>(frames) * 1000.0 / static_cast<double>(sr);
}

// ---- 产品默认档位：PCM 2 ms / Opus 5 ms @48k ----

TEST(AudioPacketSizingTest, ProductDefaultsAt48k)
{
    const auto f = fmt(AudioEncoding::PCM_F32LE, 2, 48000);
    EXPECT_EQ(frame_count_for_duration(f, DEFAULT_PCM_PACKET_MS), 96u); // 2 ms
    EXPECT_EQ(frame_count_for_duration(f, DEFAULT_OPUS_PACKET_MS), 240u); // 5 ms
    EXPECT_NEAR(packet_ms_of(96, 48000), 2.0, 1e-9);
    EXPECT_NEAR(packet_ms_of(240, 48000), 5.0, 1e-9);
}

TEST(AudioPacketSizingTest, DurationDerivationFloorsAndIsRateIndependent)
{
    // 44.1k 无法整除 2 ms：44100 × 2 / 1000 = 88.2 → 向下取整 88（= 1.995 ms）。
    // 向下取整是"不超过请求时长"的语义，实际时长由服务端从 F 反算后回传。
    EXPECT_EQ(frame_count_for_duration(fmt(AudioEncoding::PCM_F32LE, 2, 44100), 2.0), 88u);
    EXPECT_NEAR(packet_ms_of(88, 44100), 1.9954, 1e-3);
    // 5 ms：44100 × 5 / 1000 = 220.5 → 220。
    EXPECT_EQ(frame_count_for_duration(fmt(AudioEncoding::PCM_F32LE, 1, 44100), 5.0), 220u);
    EXPECT_EQ(frame_count_for_duration(fmt(AudioEncoding::PCM_S16LE, 1, 16000), 5.0), 80u);
    // 声道/位深不影响时长→帧数：F 只由采样率与时长决定。
    EXPECT_EQ(frame_count_for_duration(fmt(AudioEncoding::PCM_U8, 8, 48000), 2.0), 96u);
}

TEST(AudioPacketSizingTest, DurationRejectsNonPositiveOrInvalid)
{
    EXPECT_EQ(frame_count_for_duration(fmt(AudioEncoding::PCM_F32LE, 2, 48000), 0.0), 0u);
    EXPECT_EQ(frame_count_for_duration(fmt(AudioEncoding::PCM_F32LE, 2, 48000), -1.0), 0u);
    EXPECT_EQ(frame_count_for_duration(AudioFormat { }, 2.0), 0u);
    // 时长小于一个采样周期：0.001 ms @48k = 0.048 帧 → 0（不允许 0 帧包）。
    EXPECT_EQ(frame_count_for_duration(fmt(AudioEncoding::PCM_F32LE, 2, 48000), 0.001), 0u);
}

TEST(AudioPacketSizingTest, PacketDurationFloorRejectsTooManyPacketsPerSecond)
{
    // 显式 F 是唯一能落到包时长下界以下的入口：F=16 @192k = 0.083 ms/包
    // （约 12000 包/s），pacing 与交接队列都无法承受 → 启动期拒绝。
    EXPECT_LT(packet_ms_of(aqua::config::MIN_FRAMES_PER_SLOT, 192000), UDP_AUDIO_MIN_PACKET_MS);
    // 0.5 ms 下界允许到的边界：24 帧 @48k 恰好等于下界。
    EXPECT_DOUBLE_EQ(packet_ms_of(24, 48000), UDP_AUDIO_MIN_PACKET_MS);
}

TEST(AudioPacketSizingTest, PacketDurationMonotoneInFrames)
{
    // packet_ms = F×1000/sr 对同一格式随 F 单调递增：包率与窗口槽粒度都可按 F 推理。
    const auto sr = fmt(AudioEncoding::PCM_F32LE, 2, 48000).sample_rate;
    EXPECT_LT(packet_ms_of(96, sr), packet_ms_of(240, sr));
    EXPECT_GT(1000.0 / packet_ms_of(96, sr), 1000.0 / packet_ms_of(240, sr));
}

} // namespace
