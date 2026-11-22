#ifndef AQUA_AUDIO_AUDIO_FRAME_H
#define AQUA_AUDIO_AUDIO_FRAME_H

// AudioFrame：从共享 PCM 环切出的定长帧（网络与播放窗口的基本单位）。
//
// - frame_count 在单条流内固定（= F，按流协商，见 net/control/stream_table.h），
//   data.size() == F × format.frame_bytes()。
// - sequence 是媒体时钟的整除量化：媒体帧 / F（dispatcher 的每流切分器产生）；
//   网络乱序重排 / 丢包检测由 PacketStore 按 sequence 完成。
// - timestamp 是该帧首样本的**媒体时间**（会话采样率下的采样帧计数），来自环的
//   媒体时钟（样本下标 + 累计源跳变）。真实断流处 sequence 与 timestamp **一起跳变**
//   （虚拟跳变，跳过空洞整槽数，不合成静音）。上层不得再用 sequence × F 推导
//   时间戳——源停顿不是丢包。
// - data 为非拥有视图，仅在产生该帧的回调生命周期内有效。

#include "aqua/audio/audio_format.h"

#include <cstddef>
#include <cstdint>
#include <span>

namespace aqua::audio {

struct AudioFrame {
    std::uint64_t sequence = 0;
    std::uint32_t frame_count = 0; // 定长 F
    std::span<const std::byte> data; // F × frame_bytes 的 PCM，仅回调内有效
    std::uint64_t timestamp = 0; // 首样本媒体时间（采样帧）；见文件头

    [[nodiscard]] bool is_well_formed(const AudioFormat& format) const noexcept
    {
        const auto expected = format.bytes_for_frames(frame_count);
        return format.is_valid() && frame_count > 0 && expected != 0 && data.size() == expected;
    }
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_AUDIO_FRAME_H
