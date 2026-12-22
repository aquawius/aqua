#ifndef AQUA_AUDIO_DEVICES_PIPEWIRE_PIPEWIRE_COMMON_H
#define AQUA_AUDIO_DEVICES_PIPEWIRE_PIPEWIRE_COMMON_H

#include "aqua/audio/audio_format.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/raw.h>

#ifndef PW_KEY_TARGET_OBJECT
#define PW_KEY_TARGET_OBJECT "target.object"
#endif
#ifndef PW_KEY_NODE_DONT_RECONNECT
#define PW_KEY_NODE_DONT_RECONNECT "node.dont-reconnect"
#endif
#ifndef PW_KEY_STREAM_DONT_REMIX
#define PW_KEY_STREAM_DONT_REMIX "stream.dont-remix"
#endif

#include <algorithm>
#include <bit>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>

namespace aqua::audio::pipewire {

inline void ensure_pipewire_initialized() noexcept
{
    static std::once_flag init_once;
    std::call_once(init_once, [] { pw_init(nullptr, nullptr); });
}

[[nodiscard]] inline std::optional<spa_audio_format> to_spa_format(AudioEncoding encoding) noexcept
{
    switch (encoding) {
    case AudioEncoding::PCM_U8: return SPA_AUDIO_FORMAT_U8;
    case AudioEncoding::PCM_S16LE: return SPA_AUDIO_FORMAT_S16_LE;
    case AudioEncoding::PCM_S24LE: return SPA_AUDIO_FORMAT_S24_LE;
    case AudioEncoding::PCM_S32LE: return SPA_AUDIO_FORMAT_S32_LE;
    case AudioEncoding::PCM_F32LE: return SPA_AUDIO_FORMAT_F32_LE;
    case AudioEncoding::INVALID: return std::nullopt;
    }
    return std::nullopt;
}

[[nodiscard]] inline std::optional<AudioEncoding> from_spa_format(spa_audio_format format) noexcept
{
    switch (format) {
    case SPA_AUDIO_FORMAT_U8: return AudioEncoding::PCM_U8;
    case SPA_AUDIO_FORMAT_S16_LE: return AudioEncoding::PCM_S16LE;
    case SPA_AUDIO_FORMAT_S24_LE: return AudioEncoding::PCM_S24LE;
    case SPA_AUDIO_FORMAT_S32_LE: return AudioEncoding::PCM_S32LE;
    case SPA_AUDIO_FORMAT_F32_LE: return AudioEncoding::PCM_F32LE;
    default: return std::nullopt;
    }
}

// 0 = 由后端选择低延迟粒度：PipeWire 默认 client.conf 是 1024/48000（约 21ms），
// 这里显式请求 5ms，使回调块与 WASAPI 最小周期 / AAudio 2-burst 保持同一量级。
inline constexpr std::uint32_t kDefaultLatencyMs = 5;
inline constexpr std::uint32_t kMinLatencyFrames = 16;

[[nodiscard]] inline std::uint32_t resolve_latency_frames(
    const AudioFormat& format, std::uint32_t requested_frames) noexcept
{
    const auto rate = format.sample_rate != 0 ? format.sample_rate : 48000u;
    std::uint32_t frames = requested_frames;
    if (frames == 0) {
        const auto default_frames = (static_cast<std::uint64_t>(rate) * kDefaultLatencyMs + 999) / 1000;
        // WirePlumber quantizes the graph quantum to a power of two; asking for
        // 240/48000 is rounded down to 128 (2.67ms). Request the next power of two
        // so the default lands at or just above 5ms.
        frames = std::bit_ceil(static_cast<std::uint32_t>(std::max<std::uint64_t>(1, default_frames)));
    }
    const auto min_frames = std::min(kMinLatencyFrames, rate);
    return std::clamp(frames, min_frames, rate);
}

[[nodiscard]] inline std::string latency_fraction(std::uint32_t frames, std::uint32_t rate)
{
    return std::to_string(frames) + "/" + std::to_string(rate != 0 ? rate : 48000u);
}

} // namespace aqua::audio::pipewire

#endif // AQUA_AUDIO_DEVICES_PIPEWIRE_PIPEWIRE_COMMON_H
