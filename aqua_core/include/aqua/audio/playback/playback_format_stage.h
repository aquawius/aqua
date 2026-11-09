#ifndef AQUA_AUDIO_PLAYBACK_PLAYBACK_FORMAT_STAGE_H
#define AQUA_AUDIO_PLAYBACK_PLAYBACK_FORMAT_STAGE_H

// PlaybackFormatStage: 将 session PCM 帧映射到已选定的 endpoint PCM 几何。
// 当前首轮只支持 identity 与 mono -> stereo；不做 SRC、sample-format conversion
// 或排队。非 identity 路径使用 configure() 时预分配的 scratch。

#include "aqua/audio/audio_error.h"
#include "aqua/audio/audio_format.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <span>
#include <vector>

namespace aqua::audio {

// 三种失败信号是刻意的，都对应调用方不同的处理方式：
//   configure()        配置期，失败要带原因写进日志 → std::expected<..., AudioError>；
//   session_buffer()   RT 路径上"这次请求超出配置上限"，返回空 span，调用方填静音并计数；
//   map_mono_to_stereo() RT 路径上的契约违例（尺寸不符），bool 足够且无分支惊喜。
// 调用方在 RT 路径上不应再构造错误对象或格式化字符串。
class PlaybackFormatStage final {
public:
    [[nodiscard]] std::expected<void, AudioError> configure(
        const AudioFormat& session_format,
        const AudioFormat& endpoint_format,
        std::size_t max_frames)
    {
        if (!session_format.is_valid() || !endpoint_format.is_valid() || max_frames == 0) {
            return std::unexpected(AudioError::InvalidArgument);
        }
        if (session_format == endpoint_format) {
            session_format_ = session_format;
            endpoint_format_ = endpoint_format;
            identity_ = true;
            scratch_.clear();
            return { };
        }

        if (session_format.sample_rate != endpoint_format.sample_rate
            || session_format.encoding != endpoint_format.encoding
            || session_format.channels != 1
            || endpoint_format.channels != 2) {
            return std::unexpected(AudioError::FormatUnsupported);
        }
        const auto session_frame_bytes = session_format.frame_bytes();
        if (session_frame_bytes == 0
            || max_frames > std::numeric_limits<std::size_t>::max() / session_frame_bytes) {
            return std::unexpected(AudioError::InvalidArgument);
        }

        try {
            scratch_.assign(max_frames * session_frame_bytes, session_format.silence_byte());
        } catch (...) {
            scratch_.clear();
            return std::unexpected(AudioError::BackendFailed);
        }
        session_format_ = session_format;
        endpoint_format_ = endpoint_format;
        identity_ = false;
        return { };
    }

    [[nodiscard]] bool identity() const noexcept { return identity_; }
    [[nodiscard]] std::uint32_t session_frame_bytes() const noexcept
    {
        return session_format_.frame_bytes();
    }
    [[nodiscard]] std::uint32_t endpoint_frame_bytes() const noexcept
    {
        return endpoint_format_.frame_bytes();
    }
    [[nodiscard]] std::byte endpoint_silence_byte() const noexcept
    {
        return endpoint_format_.silence_byte();
    }

    // Returns an exact-sized preallocated session span, or empty on contract overflow.
    [[nodiscard]] std::span<std::byte> session_buffer(std::size_t frames) noexcept
    {
        const auto bytes_per_frame = session_frame_bytes();
        if (identity_ || bytes_per_frame == 0
            || frames > scratch_.size() / bytes_per_frame) {
            return { };
        }
        const auto bytes = frames * bytes_per_frame;
        auto result = std::span<std::byte>(scratch_.data(), bytes);
        std::fill(result.begin(), result.end(), session_format_.silence_byte());
        return result;
    }

    // Byte-copy each mono sample to L and R. Supported formats have identical
    // sample encoding/rate, so this performs channel mapping only.
    [[nodiscard]] bool map_mono_to_stereo(
        std::span<const std::byte> session,
        std::span<std::byte> endpoint,
        std::size_t frames) const noexcept
    {
        if (identity_ || session_format_.channels != 1 || endpoint_format_.channels != 2) {
            return false;
        }
        const auto sample_bytes = session_format_.bytes_per_sample();
        const auto in_bytes = frames * session_format_.frame_bytes();
        const auto out_bytes = frames * endpoint_format_.frame_bytes();
        if (sample_bytes == 0 || session.size() < in_bytes || endpoint.size() < out_bytes) {
            return false;
        }
        for (std::size_t frame = 0; frame < frames; ++frame) {
            const auto* src = session.data() + frame * sample_bytes;
            auto* dst = endpoint.data() + frame * 2u * sample_bytes;
            std::copy_n(src, sample_bytes, dst);
            std::copy_n(src, sample_bytes, dst + sample_bytes);
        }
        return true;
    }

    void fill_endpoint_silence(std::span<std::byte> output) const noexcept
    {
        std::fill(output.begin(), output.end(), endpoint_silence_byte());
    }

private:
    AudioFormat session_format_ { };
    AudioFormat endpoint_format_ { };
    std::vector<std::byte> scratch_;
    bool identity_ = true;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_PLAYBACK_FORMAT_STAGE_H
