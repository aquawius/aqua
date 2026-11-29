#include "aqua/runtime/server_runtime_config.h"

#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/duration.h"
#include "aqua/net/control/stream_table.h"
#include "aqua/net/udp/packet_duration.h"

#include <cstdint>
#include <format>
#include <optional>

namespace aqua::runtime {
namespace {

    // 毫秒 → 微秒（ServerCapabilities 的 per-codec 默认时长用整数微秒表达）。
    // 取整公式在 audio::duration_us_from_ms（与客户端握手偏好的换算共用一份）；
    // 非法值（<=0 / >100 / NaN / inf）返回 0：start() 会先于能力使用拒绝配置。
    [[nodiscard]] std::uint32_t packet_us_for_ms(double ms) noexcept
    {
        if (!net::is_valid_packet_duration_ms(ms)) {
            return 0;
        }
        return audio::duration_us_from_ms(ms, config::UDP_AUDIO_MAX_PACKET_MS).value_or(0);
    }

    struct DefaultStreamFailure {
        net::StreamReject reject = net::StreamReject::None;
        std::string detail;
    };

    // 构造"只表态 codec、不表态时长"时客户端会拿到的默认流，并按会话几何验证。
    // 包时长下限不在 validate_stream_key 里（它只管帧数/字节/Opus 白名单），所以
    // 这里再判一次 requested 与 floor 后的实际时长：0.4 ms PCM 会被后者拒掉。
    [[nodiscard]] std::optional<DefaultStreamFailure> check_default_stream(
        const net::ServerCapabilities& caps, audio::MediaCodecKind codec,
        const audio::AudioFormat& session_format)
    {
        net::StreamKey key;
        key.codec = codec;
        key.sample_rate = session_format.sample_rate;
        key.channels = session_format.channels;
        key.encoding = session_format.encoding;
        key.packet_us = caps.default_packet_us(codec);
        if (codec == audio::MediaCodecKind::Opus) {
            key.opus_bitrate_kbps = caps.default_opus_bitrate_kbps;
        }

        const auto validation = net::validate_stream_key(caps, key);
        if (!validation.ok()) {
            return DefaultStreamFailure { validation.reject,
                std::format("codec={} duration_ms={:.3f} sample_rate_hz={} channels={} detail={}",
                    audio::media_codec_kind_name(codec),
                    static_cast<double>(key.packet_us) / 1000.0, key.sample_rate,
                    key.channels, validation.detail) };
        }
        return std::nullopt;
    }

} // namespace

net::ServerCapabilities make_server_capabilities(const ServerRuntimeConfig& config) noexcept
{
    net::ServerCapabilities caps;
    // 两种 codec 是否可以提供给客户端完全由配置决定：PCM 是直通，Opus 用同一帧
    // 重新编码。能不能真的服务由 validate_stream_key 判（Opus 的 48k/声道/帧长
    // 白名单），不由"服务端自己跑的是哪个"预先排除——否则 PCM 服务端永远无法
    // 并行提供 Opus，而"PCM 低延迟 + Opus 省带宽并存"正是这个设计的用途。
    caps.allow_pcm = config.allow_pcm_connection;
    caps.allow_opus = config.allow_opus_connection;
    // 每流不同帧长需要块环（帧队列只能供一种帧长）。
    caps.per_stream_packet_duration = true;
    caps.max_frame_bytes = static_cast<std::uint32_t>(aqua::config::UDP_AUDIO_MAX_FRAME_BYTES);
    caps.min_frame_count = config::MIN_FRAMES_PER_SLOT;
    caps.max_datagram_bytes = static_cast<std::uint32_t>(aqua::config::UDP_AUDIO_PAYLOAD_BYTES);
    caps.default_pcm_packet_us = packet_us_for_ms(config.default_pcm_packet_duration_ms);
    caps.default_opus_packet_us = packet_us_for_ms(config.default_opus_packet_duration_ms);
    caps.default_opus_bitrate_kbps = config.default_opus_bitrate_kbps;
    return caps;
}

DefaultStreamCapabilities validate_default_stream_capabilities(
    const ServerRuntimeConfig& config, const audio::AudioFormat& session_format)
{
    DefaultStreamCapabilities out;
    out.caps = make_server_capabilities(config);

    // 主 codec 的默认流不可表达 = 服务端连"未表态客户端"的默认请求都答不出来，
    // 启动必须失败，而不是把 allow_xxx 广告出去再在第一次握手时拒人。
    if (const auto primary = check_default_stream(out.caps, config.default_codec, session_format)) {
        out.reject = primary->reject;
        out.detail = primary->detail;
        return out;
    }

    // 次级 codec 的默认流不可表达时，关闭它并保留主 codec 的服务能力（典型场景：
    // 44.1 kHz PCM 会话 + 默认允许的 Opus；Opus 固定 48 kHz，会话里无法表达）。
    const auto secondary = config.default_codec == audio::MediaCodecKind::Opus
        ? audio::MediaCodecKind::Pcm
        : audio::MediaCodecKind::Opus;
    const bool secondary_allowed = secondary == audio::MediaCodecKind::Opus
        ? out.caps.allow_opus
        : out.caps.allow_pcm;
    if (!secondary_allowed) {
        return out;
    }
    if (const auto failure = check_default_stream(out.caps, secondary, session_format)) {
        if (secondary == audio::MediaCodecKind::Opus) {
            out.caps.allow_opus = false;
        } else {
            out.caps.allow_pcm = false;
        }
        out.disabled_codecs.push_back(secondary);
        out.disabled_detail = failure->detail;
    }
    return out;
}

} // namespace aqua::runtime
