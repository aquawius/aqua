#ifndef AQUA_SESSION_STREAM_PROFILE_H
#define AQUA_SESSION_STREAM_PROFILE_H

// StreamProfile：一次会话里**所有**与"媒体长什么样"有关的决定，由控制面协商后下发。
//
// 它存在的原因：PCM 与 Opus、不同的 F、不同的 payload 预算，这些差异必须在**一个**
// 地方被解析成确定值，而不是让 server / client / dispatcher / JB 各自推导一遍。
// 两端只读这个结构，不再有第二处"F 是多少 / 这个编码能不能收"的判断。
//
// 不变量：
//   - 一个会话 = 一个 profile，运行期不变（设备可换，profile 不可换）；
//   - `packet_frames` 是**媒体量子**（一个媒体单元的 PCM 帧数），不是 MTU 上限；
//   - PCM 的 payload 受 UDP 预算约束，Opus 不受（编码器自己决定字节数）。

#include "aqua/audio/audio_format.h"
#include "aqua/audio/codec/media_codec.h"
#include "aqua/config/audio.config.h"
#include "aqua/config/network.config.h"

#include <cstdint>

namespace aqua::session {

struct StreamProfile {
    // 会话 PCM 几何。Opus 会话恒为 48k（codec 的输入时钟就是 48k）。
    audio::AudioFormat format;
    audio::MediaCodecKind codec { audio::MediaCodecKind::Pcm };
    // 每个媒体单元的 PCM 帧数（= F）。PCM 由 MTU/时长推导，Opus 由帧长决定。
    std::uint32_t packet_frames = 0;
    // 源静默是否用零负载时间线标记表达。未实现前恒 false。
    bool timeline_filler = false;

    [[nodiscard]] bool is_valid() const noexcept
    {
        if (!format.is_valid() || packet_frames == 0) {
            return false;
        }
        switch (codec) {
        case audio::MediaCodecKind::Pcm: {
            // PCM：一个媒体单元的字节数必须落在**帧上限**内（可以跨多个 datagram，
            // 单 datagram 预算由分片器按 UDP_AUDIO_PAYLOAD_BYTES 负责）。
            const auto bytes = format.bytes_for_frames(packet_frames);
            // 一帧可以跨多个 datagram（分片），所以这里判的是**帧上限**而不是 MTU 预算；
            // 单包不超预算是分片器的职责（它按 UDP_AUDIO_PAYLOAD_BYTES 切片）。
            if (bytes == 0 || bytes > config::UDP_AUDIO_MAX_FRAME_BYTES) {
                return false;
            }
            return true;
        }
        case audio::MediaCodecKind::Opus:
            // Opus 的 payload 是变长的，MTU 不构成约束；约束来自 codec 本身。
            if (format.sample_rate != config::DEFAULT_AUDIO_SAMPLE_RATE) {
                return false; // 不做隐式重采样：Opus 会话必须原生 48k
            }
            // Opus 原生输入/输出只有 s16 与 f32；其它 PCM 编码会在编解码器内部
            // 变成一次隐式转换，直接拒绝。
            if (format.encoding != audio::AudioEncoding::PCM_S16LE
                && format.encoding != audio::AudioEncoding::PCM_F32LE) {
                return false;
            }
            return is_valid_opus_frame_count(packet_frames);
        }
        return false;
    }

    // 合法帧长由 codec 边界定义；这里只做转发，避免两处清单漂移。
    [[nodiscard]] static constexpr bool is_valid_opus_frame_count(std::uint32_t frames) noexcept
    {
        return audio::is_valid_opus_frame_count(frames);
    }

    // 一个媒体单元的时长（ms）。延迟预算与 JB 阈值都按 ms 表达。
    [[nodiscard]] double unit_ms() const noexcept
    {
        return format.duration_ms(packet_frames);
    }

    [[nodiscard]] bool operator==(const StreamProfile&) const noexcept = default;
};

} // namespace aqua::session

#endif // AQUA_SESSION_STREAM_PROFILE_H
