#include "aqua/audio/codec/media_codec.h"

namespace aqua::audio {

namespace {

    // PCM passthrough：payload 就是 PCM 字节，不做拷贝。
    // 只校验几何（F 帧 × frame_bytes），把"这一帧是不是我能解释的媒体单元"
    // 变成编解码层的统一约束——Opus 实现也必须先过同一道门。
    class PcmMediaEncoder final : public MediaEncoder {
    public:
        PcmMediaEncoder(const AudioFormat& format, std::uint32_t frame_count)
            : frame_count_(frame_count)
            , frame_bytes_(format.bytes_for_frames(frame_count))
        {
        }

        [[nodiscard]] MediaCodecKind codec() const noexcept override
        {
            return MediaCodecKind::Pcm;
        }

        [[nodiscard]] std::span<const std::byte> encode(const AudioFrame& frame) noexcept override
        {
            if (frame_bytes_ == 0 || frame.frame_count != frame_count_
                || frame.data.size() != frame_bytes_) {
                return { };
            }
            return frame.data;
        }

    private:
        std::uint32_t frame_count_ = 0;
        std::size_t frame_bytes_ = 0;
    };

    class PcmMediaDecoder final : public MediaDecoder {
    public:
        PcmMediaDecoder(const AudioFormat& format, std::uint32_t frame_count)
            : frame_count_(frame_count)
            , frame_bytes_(format.bytes_for_frames(frame_count))
        {
        }

        [[nodiscard]] MediaCodecKind codec() const noexcept override
        {
            return MediaCodecKind::Pcm;
        }

        [[nodiscard]] std::span<const std::byte> decode(
            std::span<const std::byte> payload, std::uint32_t frame_count) noexcept override
        {
            if (frame_bytes_ == 0 || frame_count != frame_count_
                || payload.size() != frame_bytes_) {
                return { };
            }
            return payload;
        }

    private:
        std::uint32_t frame_count_ = 0;
        std::size_t frame_bytes_ = 0;
    };

} // namespace

std::unique_ptr<MediaEncoder> make_media_encoder(MediaCodecKind codec,
    const AudioFormat& pcm_format, std::uint32_t frame_count)
{
    if (!pcm_format.is_valid() || frame_count == 0
        || pcm_format.bytes_for_frames(frame_count) == 0) {
        return nullptr;
    }
    switch (codec) {
    case MediaCodecKind::Pcm:
        return std::make_unique<PcmMediaEncoder>(pcm_format, frame_count);
    case MediaCodecKind::Opus:
        return nullptr; // 预留：编码器接入前不允许伪装成 PCM
    }
    return nullptr;
}

std::unique_ptr<MediaDecoder> make_media_decoder(MediaCodecKind codec,
    const AudioFormat& pcm_format, std::uint32_t frame_count)
{
    if (!pcm_format.is_valid() || frame_count == 0
        || pcm_format.bytes_for_frames(frame_count) == 0) {
        return nullptr;
    }
    switch (codec) {
    case MediaCodecKind::Pcm:
        return std::make_unique<PcmMediaDecoder>(pcm_format, frame_count);
    case MediaCodecKind::Opus:
        return nullptr;
    }
    return nullptr;
}

} // namespace aqua::audio
