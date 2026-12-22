#ifndef AQUA_AUDIO_FORMAT_PCM_FORMAT_CONVERTER_H
#define AQUA_AUDIO_FORMAT_PCM_FORMAT_CONVERTER_H

// 采集侧 PCM 位深归一化：把设备原生编码转换成会话/编码器可消费的编码。
// 与 SampleRateConverter（改采样率）正交；本类不改变采样率、声道数或帧数。
// process() 在采集 RT 线程调用：无分配、无锁、无 IO。

#include "aqua/audio/audio_error.h"
#include "aqua/audio/audio_format.h"
#include "aqua/config/audio_config.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>

namespace aqua::audio {

struct PcmFormatConverterConfig {
    std::uint32_t channels = config::DEFAULT_AUDIO_CHANNELS;
    AudioEncoding input_encoding = AudioEncoding::INVALID;
    AudioEncoding output_encoding = AudioEncoding::INVALID;
};

class PcmFormatConverter final {
public:
    [[nodiscard]] static std::expected<std::unique_ptr<PcmFormatConverter>, AudioError>
    create(const PcmFormatConverterConfig& config);

    PcmFormatConverter(const PcmFormatConverter&) = delete;
    PcmFormatConverter& operator=(const PcmFormatConverter&) = delete;
    ~PcmFormatConverter() = default;

    struct Progress {
        std::uint32_t consumed_frames = 0;
        std::uint32_t produced_frames = 0;
    };

    // input/output 都是 interleaved 帧；两者是同一采样率的同声道数 PCM。
    // 输出空间不足时只转换能容纳的完整帧，剩余输入留给调用方处理。
    [[nodiscard]] Progress process(std::span<const std::byte> input,
        std::span<std::byte> output) noexcept;

    [[nodiscard]] bool identity() const noexcept { return input_encoding_ == output_encoding_; }
    [[nodiscard]] std::uint32_t channels() const noexcept { return channels_; }
    [[nodiscard]] AudioEncoding input_encoding() const noexcept { return input_encoding_; }
    [[nodiscard]] AudioEncoding output_encoding() const noexcept { return output_encoding_; }

private:
    PcmFormatConverter(const PcmFormatConverterConfig& config) noexcept;

    std::uint32_t channels_ = 0;
    AudioEncoding input_encoding_ = AudioEncoding::INVALID;
    AudioEncoding output_encoding_ = AudioEncoding::INVALID;
    std::uint32_t input_bytes_per_sample_ = 0;
    std::uint32_t output_bytes_per_sample_ = 0;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_FORMAT_PCM_FORMAT_CONVERTER_H
