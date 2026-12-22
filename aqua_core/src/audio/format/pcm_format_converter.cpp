#include "aqua/audio/format/pcm_format_converter.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace aqua::audio {
namespace {

[[nodiscard]] float read_sample(const std::byte* data, AudioEncoding encoding) noexcept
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

[[nodiscard]] std::int32_t quantize_signed(float value, double scale) noexcept
{
    const auto clamped = std::clamp(static_cast<double>(value), -1.0, 1.0);
    constexpr auto kMin = static_cast<double>((std::numeric_limits<std::int32_t>::min)());
    constexpr auto kMax = static_cast<double>((std::numeric_limits<std::int32_t>::max)());
    const auto scaled = std::clamp(clamped * scale, kMin, kMax);
    return static_cast<std::int32_t>(std::llround(scaled));
}

void write_sample(std::byte* data, AudioEncoding encoding, float value) noexcept
{
    switch (encoding) {
    case AudioEncoding::PCM_U8: {
        const auto clamped = std::clamp(value, -1.0F, 1.0F);
        const auto quantized = static_cast<int>(std::lround(clamped * 127.0F)) + 128;
        data[0] = static_cast<std::byte>(static_cast<unsigned char>(std::clamp(quantized, 0, 255)));
        return;
    }
    case AudioEncoding::PCM_S16LE: {
        const auto quantized = static_cast<std::int16_t>(
            quantize_signed(value, 32767.0));
        std::memcpy(data, &quantized, sizeof(quantized));
        return;
    }
    case AudioEncoding::PCM_S24LE: {
        const auto quantized = static_cast<std::uint32_t>(quantize_signed(value, 8388607.0));
        data[0] = static_cast<std::byte>(static_cast<unsigned char>(quantized & 0xFFU));
        data[1] = static_cast<std::byte>(static_cast<unsigned char>((quantized >> 8) & 0xFFU));
        data[2] = static_cast<std::byte>(static_cast<unsigned char>((quantized >> 16) & 0xFFU));
        return;
    }
    case AudioEncoding::PCM_S32LE: {
        const auto quantized = quantize_signed(value, 2147483647.0);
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

} // namespace

PcmFormatConverter::PcmFormatConverter(const PcmFormatConverterConfig& config) noexcept
    : channels_(config.channels)
    , input_encoding_(config.input_encoding)
    , output_encoding_(config.output_encoding)
    , input_bytes_per_sample_(kBytesPerSample[
          static_cast<std::size_t>(config.input_encoding)])
    , output_bytes_per_sample_(kBytesPerSample[
          static_cast<std::size_t>(config.output_encoding)])
{
}

std::expected<std::unique_ptr<PcmFormatConverter>, AudioError> PcmFormatConverter::create(
    const PcmFormatConverterConfig& config)
{
    const auto encoding_index = [](AudioEncoding encoding) noexcept -> std::size_t {
        return static_cast<std::size_t>(encoding);
    };
    if (config.channels == 0 || config.channels > AUDIO_FORMAT_MAX_CHANNELS) {
        return std::unexpected(AudioError::InvalidArgument);
    }
    if (encoding_index(config.input_encoding) >= kBytesPerSample.size()
        || encoding_index(config.output_encoding) >= kBytesPerSample.size()) {
        return std::unexpected(AudioError::FormatUnsupported);
    }
    if (kBytesPerSample[encoding_index(config.input_encoding)] == 0
        || kBytesPerSample[encoding_index(config.output_encoding)] == 0) {
        return std::unexpected(AudioError::FormatUnsupported);
    }
    return std::unique_ptr<PcmFormatConverter> { new PcmFormatConverter(config) };
}

PcmFormatConverter::Progress PcmFormatConverter::process(
    std::span<const std::byte> input, std::span<std::byte> output) noexcept
{
    if (channels_ == 0 || input_bytes_per_sample_ == 0 || output_bytes_per_sample_ == 0) {
        return { };
    }
    const auto input_frame_bytes = static_cast<std::size_t>(input_bytes_per_sample_) * channels_;
    const auto output_frame_bytes = static_cast<std::size_t>(output_bytes_per_sample_) * channels_;
    const auto input_frames = static_cast<std::uint32_t>(input.size() / input_frame_bytes);
    const auto output_capacity = static_cast<std::uint32_t>(output.size() / output_frame_bytes);
    const auto frames = std::min(input_frames, output_capacity);
    if (frames == 0) return { };

    if (identity()) {
        std::memcpy(output.data(), input.data(),
            static_cast<std::size_t>(frames) * input_frame_bytes);
        return Progress { .consumed_frames = frames, .produced_frames = frames };
    }

    const auto* input_data = input.data();
    auto* output_data = output.data();
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        for (std::uint32_t channel = 0; channel < channels_; ++channel) {
            const auto sample_index = static_cast<std::size_t>(frame) * channels_ + channel;
            const auto value = read_sample(input_data
                    + sample_index * input_bytes_per_sample_, input_encoding_);
            write_sample(output_data + sample_index * output_bytes_per_sample_,
                output_encoding_, value);
        }
    }
    return Progress { .consumed_frames = frames, .produced_frames = frames };
}

} // namespace aqua::audio
