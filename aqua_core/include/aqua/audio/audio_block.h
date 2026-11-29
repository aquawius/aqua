#ifndef AQUA_AUDIO_AUDIO_BLOCK_H
#define AQUA_AUDIO_AUDIO_BLOCK_H

// AudioBlock：采集后端产出的原始 PCM 数据块（变长）。
//
// 采集后端一次回调给出的块大小不固定（如 WASAPI 一次事件含多个 packet），
// 由 CaptureTimeline 攒块并重切为定长 AudioFrame（见 audio_frame.h）。
// data 为非拥有视图，仅在产生该 block 的回调生命周期内有效。
//
// 采集契约（2026-11 重划）：backend 只交付**真实**样本 + 时间线元数据；
// 不合成静音、不重采样、不打包。时间轴连续性由 CaptureTimeline 负责，
// 接收端欠载由播放窗口的掩盖负责——backend 不替任何一方做决定。

#include <cstddef>
#include <cstdint>
#include <span>

namespace aqua::audio {

// 块级标志（AudioBlock::flags）。
enum class AudioBlockFlag : std::uint32_t {
    Silent = 1U << 0, // 内容为数字静音（WASAPI AUDCLNT_BUFFERFLAGS_SILENT）
    DataDiscontinuity = 1U << 1, // 引擎告知后续音频与之前不连续（切歌等）
    // 源静默 tick：data 为空，只有 qpc_ns 有意义。语义是"这段时间源没有产生样本"，
    // 由 CaptureTimeline 按墙钟节奏做虚拟跳变（seq+ts 跳过整槽，不合成静音）。backend 不合成样本。
    TimelineTick = 1U << 2,
    TimestampError = 1U << 3, // 样本有效，但墙钟/QPC 时间戳不可信
};

[[nodiscard]] constexpr bool has_block_flag(std::uint32_t flags, AudioBlockFlag flag) noexcept
{
    return (flags & static_cast<std::uint32_t>(flag)) != 0;
}

struct AudioBlock {
    std::span<const std::byte> data; // 变长 PCM，仅回调内有效
    // 设备时间线：该块首帧的设备位置（帧）与 QPC 墙钟（ns）。
    // qpc_ns == 0 表示后端不提供墙钟（时间线层退化为连续假设）。
    std::uint64_t device_position = 0;
    std::uint64_t qpc_ns = 0;
    std::uint32_t frames = 0; // 冗余元数据（sample frame 数）；消费方以 data.size()/frame_bytes 为准
    std::uint32_t flags = 0;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_AUDIO_BLOCK_H
