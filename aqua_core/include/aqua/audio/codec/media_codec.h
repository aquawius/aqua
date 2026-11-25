#ifndef AQUA_AUDIO_CODEC_MEDIA_CODEC_H
#define AQUA_AUDIO_CODEC_MEDIA_CODEC_H

// 媒体编解码边界：时间轴之后、传输之前（编码）；传输之后、抖动缓冲之前（解码）。
//
// 契约：
//   - 输入/输出的媒体时长恒为 F 个 sample frame；只有 payload 的字节数是编码器
//     自己的事（PCM 定长，Opus 变长）。下游（PacketStore / PlayoutController /
//     concealment）只认识"F 帧 PCM 槽"，换成 Opus 不应改动它们。
//   - encode()/decode() 返回的 span 只在下一次调用或对象析构前有效。
//   - 空 span = 失败（几何不符 / 编码器内部错误），调用方负责计数与丢弃。
//   - 编码在 dispatcher worker 上调用，解码在 UDP receive strand 上调用；二者都
//     不是音频 RT 线程，但仍要求无阻塞、无日志、无意外分配（Opus 解码器状态
//     在构造期预分配）。
//
// 工厂对不支持的 codec / 非法几何返回 nullptr：不要静默回退到 PCM，那会把
// 配置错误伪装成合法音频。

#include "aqua/audio/audio_format.h"
#include "aqua/audio/codec/codec_timing.h"
#include "aqua/audio/audio_frame.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace aqua::audio {

enum class MediaCodecKind : std::uint8_t {
    Pcm = 0, // passthrough：payload 就是 pcm_format 的原始字节
    Opus = 1, // Opus 编码包（变长，媒体时长恒为 F）
};

// 没有指定码率时的默认值。客户端在握手前无从知道该报多少，服务端用这个补齐；
// 编码器工厂与握手协商必须引用同一个常量，否则"回传 64 kbps、实际编码 128"。
// 服务端未收到客户端码率偏好时的默认下发值。游戏音乐 48 kHz 立体声在
// 160 kbps 下瞬态/复音余量明显好于 64 kbps；客户端仍可显式请求 96/128/192 等。
inline constexpr std::uint32_t kDefaultOpusBitrateKbps = 160;

[[nodiscard]] constexpr const char* media_codec_kind_name(MediaCodecKind kind) noexcept
{
    switch (kind) {
    case MediaCodecKind::Pcm:
        return "pcm";
    case MediaCodecKind::Opus:
        return "opus";
    }
    return "unknown";
}

// Opus 只接受这几种帧长（48k 下分别是 2.5/5/10/20/40/60 ms）。
// 帧长是 codec 的合法输入，不是会话策略，所以定义在 codec 边界而不是 StreamProfile。
[[nodiscard]] constexpr bool is_valid_opus_frame_count(std::uint32_t frames) noexcept
{
    return frames == 120 || frames == 240 || frames == 480 || frames == 960
        || frames == 1920 || frames == 2880;
}

// 产品档位（doc/configuration.md §1.2）：只开放 2.5/5/10/20 ms（48k 下 120/240/480/960）。
// 40/60 ms 是编码器能力，但只能走 SILK-only、音乐高频塌陷，且对本产品的延迟
// 没有收益，因此服务端不提供。codec 层仍接受六档（is_valid_opus_frame_count）。
[[nodiscard]] constexpr bool is_product_opus_frame_count(std::uint32_t frames) noexcept
{
    return frames == 120 || frames == 240 || frames == 480 || frames == 960;
}

// 同一张产品菜单的毫秒表达（Opus 会话恒为 48 kHz，这里只判档位本身）。
// CLI 的 --default-opus-packet-duration-ms 与启动期配置复核共用这一个判据。
[[nodiscard]] constexpr bool is_product_opus_packet_duration_ms(double ms) noexcept
{
    return ms == 2.5 || ms == 5.0 || ms == 10.0 || ms == 20.0;
}

class MediaEncoder {
public:
    virtual ~MediaEncoder() = default;
    [[nodiscard]] virtual MediaCodecKind codec() const noexcept = 0;
    // frame.data 必须是 frame_count 个 sample frame 的 PCM。
    [[nodiscard]] virtual std::span<const std::byte> encode(const AudioFrame& frame) noexcept = 0;
    // 编码耗时分布（基础门槛指标：决定编码能否留在 RT 路径）。
    // 默认返回空统计——passthrough（PCM）没有编码器。
    [[nodiscard]] virtual CodecTimingStats take_encode_timing() const noexcept { return { }; }
};

class MediaDecoder {
public:
    virtual ~MediaDecoder() = default;
    [[nodiscard]] virtual MediaCodecKind codec() const noexcept = 0;
    // 输出必须恰好是 frame_count 个 sample frame 的 PCM（字节数 = F × frame_bytes）。
    [[nodiscard]] virtual std::span<const std::byte> decode(
        std::span<const std::byte> payload, std::uint32_t frame_count) noexcept = 0;
    // 解码耗时分布。基础判据：p99 与最坏值是否装得进播放 callback 的预算。
    // 丢包掩盖（PLC）：没有新 payload 时由解码器自己外推一个 F 帧单元。
    // 默认返回空（PCM 没有 PLC 概念）；Opus 用 opus_decode(nullptr, 0, ...)。
    [[nodiscard]] virtual std::span<const std::byte> decode_plc(
        std::uint32_t /*frame_count*/) noexcept
    {
        return { };
    }
    [[nodiscard]] virtual CodecTimingStats take_decode_timing() const noexcept { return { }; }
};

// pcm_format 描述编解码器两侧的 PCM 格式（Opus 侧恒为 48k 输入/输出）；
// frame_count = F，单个 payload 对应的媒体时长。
// opus_bitrate_kbps 只对 Opus 有意义：0 = kDefaultOpusBitrateKbps（按协商结果传值，
// 否则客户端请求的码率不会生效，而握手又如实回传了一个没被使用的数字）。
[[nodiscard]] std::unique_ptr<MediaEncoder> make_media_encoder(MediaCodecKind codec,
    const AudioFormat& pcm_format, std::uint32_t frame_count,
    std::uint32_t opus_bitrate_kbps = 0);
[[nodiscard]] std::unique_ptr<MediaDecoder> make_media_decoder(MediaCodecKind codec,
    const AudioFormat& pcm_format, std::uint32_t frame_count);

} // namespace aqua::audio

#endif // AQUA_AUDIO_CODEC_MEDIA_CODEC_H
