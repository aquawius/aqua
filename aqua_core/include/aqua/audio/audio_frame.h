#ifndef AQUA_AUDIO_AUDIO_FRAME_H
#define AQUA_AUDIO_AUDIO_FRAME_H

// AudioFrame：由 AudioBlock 重切而成的定长帧（网络 / JitterBuffer 的基本单位）。
//
// - frame_count 在单个 session 内固定（= F，由 server 经控制面下发，见
//   doc/buffer_design.md），data.size() == F × format.frame_bytes()。
// - sequence 是 audio 层的单调序号，由 AudioPacketizer 唯一产生；
//   网络乱序重排 / 丢包检测由 JitterBuffer 按 sequence 完成。
// - timestamp 是该帧首样本的**媒体时间**（会话采样率下的采样帧计数），
//   由 CaptureTimeline 产生；允许在真实断流后跳变（sequence 仍然连续）。
//   上层不得再用 sequence × F 推导时间戳——源停顿不是丢包。
// - kind 区分"真实样本"与"时间线标记"：后者代表"这段时间源没有产生样本"，
//   线上是零负载包（PT 98），接收端据此写静音而不是欠载掩盖（S6）。
// - data 为非拥有视图，仅在产生该帧的回调生命周期内有效。

#include "aqua/audio/audio_format.h"

#include <cstdint>
#include <span>

namespace aqua::audio {

enum class AudioFrameKind : std::uint8_t {
    Pcm = 0, // data 是 F 帧真实 PCM
    SilenceMarker = 1, // data 同样是 F 帧（客户端/队列内部用零填充），但线上零负载
};

struct AudioFrame {
    std::uint64_t sequence = 0;
    std::uint32_t frame_count = 0; // 定长 F
    std::span<const std::byte> data; // F × frame_bytes 的 PCM，仅回调内有效
    std::uint64_t timestamp = 0; // 首样本媒体时间（采样帧）；见文件头
    AudioFrameKind kind = AudioFrameKind::Pcm;

    [[nodiscard]] bool is_well_formed(const AudioFormat& format) const noexcept
    {
        const auto expected = format.bytes_for_frames(frame_count);
        return format.is_valid() && frame_count > 0 && expected != 0 && data.size() == expected;
    }
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_AUDIO_FRAME_H
