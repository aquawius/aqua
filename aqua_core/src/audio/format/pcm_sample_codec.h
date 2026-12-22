#ifndef AQUA_AUDIO_FORMAT_PCM_SAMPLE_CODEC_H
#define AQUA_AUDIO_FORMAT_PCM_SAMPLE_CODEC_H

#include "aqua/audio/audio_format.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace aqua::audio {

[[nodiscard]] inline std::uint32_t pcm_bytes_per_sample(AudioEncoding encoding) noexcept
{
    const auto index = static_cast<std::size_t>(encoding);
    return index < kBytesPerSample.size() ? kBytesPerSample[index] : 0;
}

[[nodiscard]] inline float pcm_decode_sample(const std::byte* data, AudioEncoding encoding) noexcept
{
    switch (encoding) {
    case AudioEncoding::PCM_U8: {
        const auto value = static_cast<int>(std::to_integer<unsigned char>(data[0]));
        return static_cast<float>(value - 128) / 128.0F;
    }
    case AudioEncoding::PCM_S16LE: {
        std::int16_t value = 0;
        std::memcpy(&value, data, sizeof(value));
        return static_cast<float>(value) / 32768.0F;
    }
    case AudioEncoding::PCM_S24LE: {
        std::uint32_t raw = static_cast<std::uint32_t>(std::to_integer<unsigned char>(data[0]))
            | (static_cast<std::uint32_t>(std::to_integer<unsigned char>(data[1])) << 8)
            | (static_cast<std::uint32_t>(std::to_integer<unsigned char>(data[2])) << 16);
        if ((raw & 0x800000U) != 0) raw |= 0xFF000000U;
        const auto value = static_cast<std::int32_t>(raw);
        return static_cast<float>(value) / 8388608.0F;
    }
    case AudioEncoding::PCM_S32LE: {
        std::int32_t value = 0;
        std::memcpy(&value, data, sizeof(value));
        return static_cast<float>(static_cast<double>(value) / 2147483648.0);
    }
    case AudioEncoding::PCM_F32LE: {
        float value = 0.0F;
        std::memcpy(&value, data, sizeof(value));
        return value;
    }
    case AudioEncoding::INVALID:
        break;
    }
    return 0.0F;
}

[[nodiscard]] inline std::int32_t pcm_quantize_signed(float value, double scale) noexcept
{
    const auto clamped = std::clamp(static_cast<double>(value), -1.0, 1.0);
    constexpr auto kMin = static_cast<double>((std::numeric_limits<std::int32_t>::min)());
    constexpr auto kMax = static_cast<double>((std::numeric_limits<std::int32_t>::max)());
    const auto scaled = std::clamp(clamped * scale, kMin, kMax);
    return static_cast<std::int32_t>(std::llround(scaled));
}

inline void pcm_encode_sample(std::byte* data, AudioEncoding encoding, float value) noexcept
{
    switch (encoding) {
    case AudioEncoding::PCM_U8: {
        const auto clamped = std::clamp(value, -1.0F, 1.0F);
        const auto quantized = static_cast<int>(std::lround(clamped * 127.0F)) + 128;
        data[0] = static_cast<std::byte>(static_cast<unsigned char>(std::clamp(quantized, 0, 255)));
        return;
    }
    case AudioEncoding::PCM_S16LE: {
        const auto quantized = static_cast<std::int16_t>(pcm_quantize_signed(value, 32767.0));
        std::memcpy(data, &quantized, sizeof(quantized));
        return;
    }
    case AudioEncoding::PCM_S24LE: {
        const auto quantized = static_cast<std::uint32_t>(pcm_quantize_signed(value, 8388607.0));
        data[0] = static_cast<std::byte>(static_cast<unsigned char>(quantized & 0xFFU));
        data[1] = static_cast<std::byte>(static_cast<unsigned char>((quantized >> 8) & 0xFFU));
        data[2] = static_cast<std::byte>(static_cast<unsigned char>((quantized >> 16) & 0xFFU));
        return;
    }
    case AudioEncoding::PCM_S32LE: {
        const auto quantized = pcm_quantize_signed(value, 2147483647.0);
        std::memcpy(data, &quantized, sizeof(quantized));
        return;
    }
    case AudioEncoding::PCM_F32LE:
        std::memcpy(data, &value, sizeof(value));
        return;
    case AudioEncoding::INVALID:
        return;
    }
}

} // namespace aqua::audio

#endif // AQUA_AUDIO_FORMAT_PCM_SAMPLE_CODEC_H
