#ifndef AQUA_RUNTIME_PACKET_GEOMETRY_H
#define AQUA_RUNTIME_PACKET_GEOMETRY_H

// 会话帧几何的**唯一决策规则**：显式 F > 打包时长 > codec 产品默认。
// 服务端把 per-codec 默认时长（--default-pcm/opus-packet-duration-ms）作为
// requested_ms 传进来；requested_ms == 0 时这里才回落到产品常量
// （doc/configuration.md §1.2：PCM 2 ms / Opus 10 ms）。
//
// 从 ServerRuntime 的匿名函数提取出来，是为了让"默认值、产品档位、帧上限、
// 包时长下限"这几条对外承诺可以被单测直接钉住——它们不依赖设备，也不该只在
// 启动日志里验证。

#include "aqua/audio/audio_format.h"
#include "aqua/audio/codec/media_codec.h"
#include "aqua/config/network.config.h"

#include <cstdint>

namespace aqua::runtime {

struct PacketGeometry {
    enum class Error : std::uint8_t {
        None = 0,
        InvalidFormat, // 格式本身非法（声道/采样率/编码）
        InvalidFrameCount, // 显式 F 过小、派生为 0，或 Opus 帧数不是产品档位
        FrameTooLarge, // 一帧超过 8 KiB 帧上限（分片前的硬约束）
        PacketTooShort, // 包时长低于 UDP_AUDIO_MIN_PACKET_MS
    };

    std::uint32_t frames = 0;
    Error error = Error::None;

    [[nodiscard]] constexpr bool ok() const noexcept { return error == Error::None; }
};

// requested_frames 与 requested_ms 都为 0 时取 codec 产品默认。
// requested_frames 非 0 时优先（显式 F 覆盖会话默认时长）。
[[nodiscard]] constexpr PacketGeometry resolve_packet_geometry(
    const audio::AudioFormat& format, audio::MediaCodecKind codec,
    std::uint32_t requested_frames, double requested_ms) noexcept
{
    if (!format.is_valid()) {
        return { 0, PacketGeometry::Error::InvalidFormat };
    }
    if (codec == audio::MediaCodecKind::Opus) {
        // Opus 的 F 只由产品档位决定（doc/configuration.md §1.2），与 MTU/帧字节上限无关。
        // 优先级与 PCM 相同：显式 F > 打包时长 > codec 产品默认。两个输入同时非 0
        // 只是调用方的编程错误（ServerRuntime 不会这样传），这里仍按显式 F 赢，
        // 避免同一份注释在两个分支里各说一套。
        std::uint32_t frames = requested_frames;
        if (frames == 0) {
            frames = requested_ms > 0.0
                ? audio::frame_count_for_duration(format, requested_ms)
                : audio::frame_count_for_duration(format, config::DEFAULT_OPUS_PACKET_MS);
        }
        return audio::is_product_opus_frame_count(frames)
            ? PacketGeometry { frames, PacketGeometry::Error::None }
            : PacketGeometry { 0, PacketGeometry::Error::InvalidFrameCount };
    }

    std::uint32_t frames = 0;
    if (requested_frames != 0) {
        if (requested_frames < config::MIN_FRAMES_PER_SLOT) {
            return { 0, PacketGeometry::Error::InvalidFrameCount };
        }
        frames = requested_frames;
    } else {
        const double ms
            = requested_ms > 0.0 ? requested_ms : config::DEFAULT_PCM_PACKET_MS;
        frames = audio::frame_count_for_duration(format, ms);
        if (frames == 0 || frames < config::MIN_FRAMES_PER_SLOT) {
            return { 0, PacketGeometry::Error::InvalidFrameCount };
        }
    }
    // 一帧可跨多个 datagram：判**帧上限**，不判单包预算。
    const auto bytes = format.bytes_for_frames(frames);
    if (bytes == 0 || bytes > config::UDP_AUDIO_MAX_FRAME_BYTES) {
        return { 0, PacketGeometry::Error::FrameTooLarge };
    }
    const double packet_ms
        = static_cast<double>(frames) * 1000.0 / static_cast<double>(format.sample_rate);
    if (packet_ms < config::UDP_AUDIO_MIN_PACKET_MS) {
        return { 0, PacketGeometry::Error::PacketTooShort };
    }
    return { frames, PacketGeometry::Error::None };
}

} // namespace aqua::runtime

#endif // AQUA_RUNTIME_PACKET_GEOMETRY_H