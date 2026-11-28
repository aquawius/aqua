#include "aqua/audio/codec/media_codec.h"

#include "aqua/logger/logger.h"

#include <opus.h>

#include <chrono>
#include <cstring>
#include <vector>

namespace aqua::audio {

namespace {

    // ---- PCM passthrough ----
    // payload 就是 PCM 字节，不做拷贝。只校验几何（F 帧 × frame_bytes），把"这一帧
    // 是不是我能解释的媒体单元"变成编解码层的统一约束——Opus 实现也要过同一道门。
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

    // ---- Opus ----
    //
    // 编码器/解码器状态在**构造期**分配；encode()/decode() 不分配、不加锁、不打日志
    // ——它们分别跑在 dispatcher worker 与 UDP receive strand 上。
    //
    // 会话 PCM 格式只允许 s16 或 f32（Opus 原生输入/输出），由 StreamProfile 保证；
    // 这里再拒一次，避免工厂被直接调用时绕过约束。
    [[nodiscard]] bool opus_supported_encoding(AudioEncoding encoding) noexcept
    {
        return encoding == AudioEncoding::PCM_S16LE || encoding == AudioEncoding::PCM_F32LE;
    }

    // opus_encode 的输出上界：官方保证单帧不超过 1275 字节/声道（20ms），
    // 按 60ms 帧与多头开销留足余量。
    constexpr std::size_t kMaxOpusPayloadBytes = 4096;

    class OpusMediaEncoder final : public MediaEncoder {
    public:
        OpusMediaEncoder(const AudioFormat& format, std::uint32_t frame_count,
            std::uint32_t bitrate_kbps)
            : format_(format)
            , frame_count_(frame_count)
            , frame_bytes_(format.bytes_for_frames(frame_count))
            , payload_(kMaxOpusPayloadBytes)
        {
            int error = OPUS_OK;
            encoder_ = opus_encoder_create(config::DEFAULT_AUDIO_SAMPLE_RATE,
                static_cast<int>(format.channels),
                OPUS_APPLICATION_AUDIO, &error);
            if (encoder_ == nullptr || error != OPUS_OK) {
                // 构造函数失败没法回传错误：把状态标成不可用，encode() 会返回空载荷，
                // 上层按"编码失败"计数，而不是当作编码出了 0 字节。
                log_error_fmt("event=codec.create_failed kind=opus_encoder err=\"{}\"",
                    aqua::log_quote(error == OPUS_OK ? "null encoder" : opus_strerror(error)));
                encoder_ = nullptr;
                return;
            }
            const opus_int32 bitrate = static_cast<opus_int32>(
                (bitrate_kbps != 0 ? bitrate_kbps : config::DEFAULT_OPUS_BITRATE_KBPS)
                    * 1000u);
            (void)opus_encoder_ctl(encoder_, OPUS_SET_BITRATE(bitrate));
            (void)opus_encoder_ctl(encoder_, OPUS_SET_COMPLEXITY(config::DEFAULT_OPUS_COMPLEXITY));
            (void)opus_encoder_ctl(encoder_, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC));
            // DTX 会在静音期产出 0 字节包，与"一个包承载 F 帧媒体单元"的契约冲突；
            // 源静默由时间线标记表达，不靠 codec 少发包。
            (void)opus_encoder_ctl(encoder_, OPUS_SET_DTX(config::DEFAULT_OPUS_DTX ? 1 : 0));
            (void)opus_encoder_ctl(encoder_,
                OPUS_SET_INBAND_FEC(config::DEFAULT_OPUS_INBAND_FEC ? 1 : 0));
        }

        ~OpusMediaEncoder() override
        {
            if (encoder_ != nullptr) {
                opus_encoder_destroy(encoder_);
            }
        }

        OpusMediaEncoder(const OpusMediaEncoder&) = delete;
        OpusMediaEncoder& operator=(const OpusMediaEncoder&) = delete;

        [[nodiscard]] MediaCodecKind codec() const noexcept override { return MediaCodecKind::Opus; }
        [[nodiscard]] bool valid() const noexcept { return encoder_ != nullptr; }

        [[nodiscard]] std::span<const std::byte> encode(const AudioFrame& frame) noexcept override
        {
            if (encoder_ == nullptr || frame.frame_count != frame_count_
                || frame.data.size() != frame_bytes_) {
                return { };
            }
            const auto encode_started = std::chrono::steady_clock::now();
            const int produced = format_.encoding == AudioEncoding::PCM_F32LE
                ? opus_encode_float(encoder_, reinterpret_cast<const float*>(frame.data.data()),
                      static_cast<int>(frame_count_), payload_.data(),
                      static_cast<opus_int32>(payload_.size()))
                : opus_encode(encoder_,
                      reinterpret_cast<const std::int16_t*>(frame.data.data()),
                      static_cast<int>(frame_count_), payload_.data(),
                      static_cast<opus_int32>(payload_.size()));
            if (produced <= 0) {
                return { };
            }
            timing_.note(static_cast<std::uint64_t>(std::chrono::duration_cast
                <std::chrono::nanoseconds>(std::chrono::steady_clock::now() - encode_started).count()));
            return std::span<const std::byte>(
                reinterpret_cast<const std::byte*>(payload_.data()),
                static_cast<std::size_t>(produced));
        }

    private:
        AudioFormat format_;
        std::uint32_t frame_count_ = 0;
        std::size_t frame_bytes_ = 0;
        std::vector<unsigned char> payload_;
        ::OpusEncoder* encoder_ = nullptr;
        CodecTiming timing_;

    public:
        [[nodiscard]] CodecTimingStats take_encode_timing() const noexcept override
        {
            return timing_.take();
        }
    };

    class OpusMediaDecoder final : public MediaDecoder {
    public:
        OpusMediaDecoder(const AudioFormat& format, std::uint32_t frame_count)
            : format_(format)
            , frame_count_(frame_count)
            , frame_bytes_(format.bytes_for_frames(frame_count))
            , pcm_(frame_bytes_)
        {
            int error = OPUS_OK;
            decoder_ = opus_decoder_create(config::DEFAULT_AUDIO_SAMPLE_RATE,
                static_cast<int>(format.channels), &error);
            if (decoder_ == nullptr || error != OPUS_OK) {
                log_error_fmt("event=codec.create_failed kind=opus_decoder err=\"{}\"",
                    aqua::log_quote(error == OPUS_OK ? "null decoder" : opus_strerror(error)));
                decoder_ = nullptr;
            }
        }

        ~OpusMediaDecoder() override
        {
            if (decoder_ != nullptr) {
                opus_decoder_destroy(decoder_);
            }
        }

        OpusMediaDecoder(const OpusMediaDecoder&) = delete;
        OpusMediaDecoder& operator=(const OpusMediaDecoder&) = delete;

        [[nodiscard]] MediaCodecKind codec() const noexcept override { return MediaCodecKind::Opus; }
        [[nodiscard]] bool valid() const noexcept { return decoder_ != nullptr; }

        [[nodiscard]] std::span<const std::byte> decode_plc(
            std::uint32_t frame_count) noexcept override
        {
            if (decoder_ == nullptr || frame_count != frame_count_) {
                return { };
            }
            // opus_decode(nullptr, 0) 用解码器内部状态外推一个帧长（PLC）。
            const auto started = std::chrono::steady_clock::now();
            const int produced = format_.encoding == AudioEncoding::PCM_F32LE
                ? opus_decode_float(decoder_, nullptr, 0,
                      reinterpret_cast<float*>(pcm_.data()), static_cast<int>(frame_count_), 0)
                : opus_decode(decoder_, nullptr, 0,
                      reinterpret_cast<std::int16_t*>(pcm_.data()),
                      static_cast<int>(frame_count_), 0);
            if (produced != static_cast<int>(frame_count_)) {
                return { };
            }
            timing_.note(static_cast<std::uint64_t>(std::chrono::duration_cast
                <std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count()));
            return std::span<const std::byte>(pcm_.data(), frame_bytes_);
        }

        [[nodiscard]] std::span<const std::byte> decode(
            std::span<const std::byte> payload, std::uint32_t frame_count) noexcept override
        {
            if (decoder_ == nullptr || frame_count != frame_count_ || payload.empty()
                || payload.size() > kMaxOpusPayloadBytes) {
                return { };
            }
            const auto decode_started = std::chrono::steady_clock::now();
            const int produced = format_.encoding == AudioEncoding::PCM_F32LE
                ? opus_decode_float(decoder_,
                      reinterpret_cast<const unsigned char*>(payload.data()),
                      static_cast<opus_int32>(payload.size()),
                      reinterpret_cast<float*>(pcm_.data()), static_cast<int>(frame_count_), 0)
                : opus_decode(decoder_,
                      reinterpret_cast<const unsigned char*>(payload.data()),
                      static_cast<opus_int32>(payload.size()),
                      reinterpret_cast<std::int16_t*>(pcm_.data()),
                      static_cast<int>(frame_count_), 0);
            if (produced != static_cast<int>(frame_count_)) {
                // 解码器给出的样本数必须恰好是 F：否则这一包不是"一个媒体单元"，
                // 送进 JB 会让槽几何与时间轴同时错位。
                return { };
            }
            timing_.note(static_cast<std::uint64_t>(std::chrono::duration_cast
                <std::chrono::nanoseconds>(std::chrono::steady_clock::now() - decode_started).count()));
            return std::span<const std::byte>(pcm_.data(), frame_bytes_);
        }

    private:
        AudioFormat format_;
        std::uint32_t frame_count_ = 0;
        std::size_t frame_bytes_ = 0;
        std::vector<std::byte> pcm_;
        ::OpusDecoder* decoder_ = nullptr;
        CodecTiming timing_;

    public:
        [[nodiscard]] CodecTimingStats take_decode_timing() const noexcept override
        {
            return timing_.take();
        }
    };

} // namespace

std::unique_ptr<MediaEncoder> make_media_encoder(MediaCodecKind codec,
    const AudioFormat& pcm_format, std::uint32_t frame_count,
    std::uint32_t opus_bitrate_kbps)
{
    if (!pcm_format.is_valid() || frame_count == 0
        || pcm_format.bytes_for_frames(frame_count) == 0) {
        return nullptr;
    }
    switch (codec) {
    case MediaCodecKind::Pcm:
        log_debug_fmt("event=codec.encoder_created kind=pcm channels={} sample_rate_hz={} encoding={} frame_count={} frame_bytes={}", pcm_format.channels,
            pcm_format.sample_rate, static_cast<int>(pcm_format.encoding), frame_count,
            pcm_format.bytes_for_frames(frame_count));
        return std::make_unique<PcmMediaEncoder>(pcm_format, frame_count);
    case MediaCodecKind::Opus:
        // Opus 只有 1/2 声道映射。多于 2 声道时 opus_encoder_create 会失败，
        // 但对象仍然非空——表现为"握手成功、永远没有声音"，属于最坏的一类静默降级。
        // 所以在构造之前就拒绝，让调用方拿到明确的失败。
        if (pcm_format.channels < 1 || pcm_format.channels > 2) {
            log_error_fmt("event=codec.encoder_rejected kind=opus reason=channels_unsupported channels={}",
                pcm_format.channels);
            return nullptr;
        }
        if (pcm_format.sample_rate != config::DEFAULT_AUDIO_SAMPLE_RATE
            || !opus_supported_encoding(pcm_format.encoding)
            || !is_valid_opus_frame_count(frame_count)) {
            log_error_fmt("event=codec.encoder_rejected kind=opus reason=format_unsupported sample_rate_hz={} encoding={}",
                pcm_format.sample_rate, static_cast<int>(pcm_format.encoding));
            return nullptr;
        }
        auto encoder = std::make_unique<OpusMediaEncoder>(pcm_format, frame_count,
            opus_bitrate_kbps);
        if (!encoder->valid()) {
            return nullptr;
        }
        log_debug_fmt("event=codec.encoder_created kind=opus channels={} sample_rate_hz={} encoding={} frame_count={} bitrate_kbps={}",
            pcm_format.channels, pcm_format.sample_rate,
            static_cast<int>(pcm_format.encoding), frame_count, opus_bitrate_kbps);
        return encoder;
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
        log_debug_fmt("event=codec.decoder_created kind=pcm channels={} sample_rate_hz={} encoding={} frame_count={}", pcm_format.channels,
            pcm_format.sample_rate, static_cast<int>(pcm_format.encoding), frame_count);
        return std::make_unique<PcmMediaDecoder>(pcm_format, frame_count);
    case MediaCodecKind::Opus:
        // 声道数必须在这里拒绝：opus_decoder_create 对 >2 声道失败，而我们仍会
        // 返回一个非空对象——表现为"握手成功、永远没声音"。工厂失败就必须返回失败。
        if (pcm_format.channels < 1 || pcm_format.channels > 2) {
            log_error_fmt("event=codec.decoder_rejected kind=opus reason=channels_unsupported channels={}",
                pcm_format.channels);
            return nullptr;
        }
        if (pcm_format.sample_rate != config::DEFAULT_AUDIO_SAMPLE_RATE
            || !opus_supported_encoding(pcm_format.encoding)
            || !is_valid_opus_frame_count(frame_count)) {
            log_error_fmt("event=codec.decoder_rejected kind=opus reason=format_unsupported sample_rate_hz={} encoding={}",
                pcm_format.sample_rate, static_cast<int>(pcm_format.encoding));
            return nullptr;
        }
        auto decoder = std::make_unique<OpusMediaDecoder>(pcm_format, frame_count);
        if (!decoder->valid()) {
            return nullptr;
        }
        log_debug_fmt("event=codec.decoder_created kind=opus channels={} sample_rate_hz={} encoding={} frame_count={}", pcm_format.channels,
            pcm_format.sample_rate, static_cast<int>(pcm_format.encoding), frame_count);
        return decoder;
    }
    return nullptr;
}

} // namespace aqua::audio
