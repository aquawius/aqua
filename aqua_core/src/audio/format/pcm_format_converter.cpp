#include "aqua/audio/format/pcm_format_converter.h"

#include "audio/format/pcm_sample_codec.h"

#include <algorithm>
#include <cstring>

namespace aqua::audio {

PcmFormatConverter::PcmFormatConverter(const PcmFormatConverterConfig& config) noexcept
    : channels_(config.channels)
    , input_encoding_(config.input_encoding)
    , output_encoding_(config.output_encoding)
    , input_bytes_per_sample_(pcm_bytes_per_sample(config.input_encoding))
    , output_bytes_per_sample_(pcm_bytes_per_sample(config.output_encoding))
{
}

std::expected<std::unique_ptr<PcmFormatConverter>, AudioError> PcmFormatConverter::create(
    const PcmFormatConverterConfig& config)
{
    if (config.channels == 0 || config.channels > AUDIO_FORMAT_MAX_CHANNELS) {
        return std::unexpected(AudioError::InvalidArgument);
    }
    if (pcm_bytes_per_sample(config.input_encoding) == 0
        || pcm_bytes_per_sample(config.output_encoding) == 0) {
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
            const auto value = pcm_decode_sample(
                input_data + sample_index * input_bytes_per_sample_, input_encoding_);
            pcm_encode_sample(output_data + sample_index * output_bytes_per_sample_,
                output_encoding_, value);
        }
    }
    return Progress { .consumed_frames = frames, .produced_frames = frames };
}

} // namespace aqua::audio
