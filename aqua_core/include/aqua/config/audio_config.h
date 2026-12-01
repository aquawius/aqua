#ifndef AQUA_CONFIG_AUDIO_CONFIG_H
#define AQUA_CONFIG_AUDIO_CONFIG_H

// 音频/Opus 的产品默认值集中入口。
//
// 这里只放**用户可见的产品默认值**和跨模块共享的编码边界；RTP 头长度、
// payload type、协议版本等 wire 常量仍留在各自协议头里，避免把“默认配置”
// 和“协议契约”混成一张表。
//
// 已经存在的相邻默认值仍在各自 feature 配置头：
//   - 打包时长 / UDP 端口 / 会话超时：aqua/config/network_config.h
//   - 控制面端口 / keepalive：aqua/config/control_config.h
//   - playout 容量 / target / 事件评估：aqua/config/playout_config.h

#include "aqua/audio/audio_format.h"

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace aqua::config {

// 服务端未从采集设备拿到显式格式时的会话默认。
inline constexpr std::uint32_t DEFAULT_AUDIO_CHANNELS = 2;
inline constexpr std::uint32_t DEFAULT_AUDIO_SAMPLE_RATE = 48000;
inline constexpr audio::AudioEncoding DEFAULT_AUDIO_ENCODING
    = audio::AudioEncoding::PCM_F32LE;

// Opus 协商/编码默认码率。0 请求 = 用本值；服务端编码器工厂也用它兜底，
// 保证“握手回传的码率”和“真正编码的码率”是同一个数。
inline constexpr std::uint32_t DEFAULT_OPUS_BITRATE_KBPS = 160;

// Opus 码率的合法边界。stream capability 与协商拒绝原因共用这一组，
// 不要在 stream_table 里再写一份 6/512。
inline constexpr std::uint32_t OPUS_MIN_BITRATE_KBPS = 6;
inline constexpr std::uint32_t OPUS_MAX_BITRATE_KBPS = 512;

// UI/CLI 展示的 Opus 码率档位（不含 0 = 自动）。这是产品档位，不是合法范围——
// 合法范围是上面的 MIN/MAX。客户端"请求码率"下拉在此之上前置 0；服务端
// 默认码率与 CLI 校验直接用本表。Android 的 StreamSettings.OPUS_BITRATES 同组。
// 历史上有 5 份 C++ 拷贝 + 1 份 Kotlin，类型还分 int/long/uint32_t。
inline constexpr std::uint32_t OPUS_BITRATE_MENU[]
    = { 32, 64, 80, 96, 128, 160, 192, 256, 320 };
inline constexpr int OPUS_BITRATE_MENU_COUNT = static_cast<int>(std::size(OPUS_BITRATE_MENU));

// libopus 编码复杂度（0..10）。5 是质量/CPU 的默认平衡点。
inline constexpr int DEFAULT_OPUS_COMPLEXITY = 5;
// 固定包契约下不能开 DTX；FEC 暂不启用（见 doc/configuration.md §1.2）。
inline constexpr bool DEFAULT_OPUS_DTX = false;
inline constexpr bool DEFAULT_OPUS_INBAND_FEC = false;

// speexdsp 采样率转换质量（0..10）。5 是音乐可接受、CPU 很低的默认。
inline constexpr int DEFAULT_RESAMPLER_QUALITY = 5;

// 音频后端默认：0 = 由后端决定帧数；默认不高延迟；端点 padding 1.5 周期。
inline constexpr std::uint32_t DEFAULT_AUDIO_FRAMES_PER_BUFFER = 0;
inline constexpr bool DEFAULT_PLAYBACK_LOW_LATENCY = false;
inline constexpr double DEFAULT_ENDPOINT_PADDING_PERIODS = 1.5;

// WASAPI 采集事件探测超时（ms）与播放/采集启动握手等待。
inline constexpr std::uint32_t WASAPI_CAPTURE_EVENT_TIMEOUT_MS = 20;
inline constexpr std::chrono::milliseconds WASAPI_START_HANDSHAKE_TIMEOUT { 5000 };

static_assert(DEFAULT_OPUS_BITRATE_KBPS >= OPUS_MIN_BITRATE_KBPS);
static_assert(DEFAULT_OPUS_BITRATE_KBPS <= OPUS_MAX_BITRATE_KBPS);
static_assert(DEFAULT_OPUS_COMPLEXITY >= 0 && DEFAULT_OPUS_COMPLEXITY <= 10);

} // namespace aqua::config

#endif // AQUA_CONFIG_AUDIO_CONFIG_H
