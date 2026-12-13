#include "aqua/net/control/stream_table.h"

#include "aqua/audio/audio_format.h"
#include "aqua/config/network_config.h"
#include "aqua/session/stream_profile.h"

#include <algorithm>
#include <format>

namespace aqua::net {
namespace {

    // 打包时长（微秒）→ 帧数。与 audio::frame_count_for_duration 同一算式（向下取整），
    // 两者必须一致：服务端自己的会话几何由打包时长派生（floor），客户端请求同一个
    // "5 ms" 时若这里四舍五入（44.1 kHz → 221 而不是 220），协商会把它判成另一种
    // 几何并拒绝。取整方向是"不超过请求时长"，实际时长由 audio::duration_us_for_frames 回传。
    [[nodiscard]] constexpr std::uint32_t frames_for_duration_us(
        std::uint32_t sample_rate, std::uint32_t packet_us) noexcept
    {
        if (sample_rate == 0) {
            return 0;
        }
        return static_cast<std::uint32_t>(
            static_cast<std::uint64_t>(sample_rate) * packet_us / 1'000'000u);
    }

    [[nodiscard]] bool is_opus_frame_duration(std::uint32_t packet_us) noexcept
    {
        // 产品档位（doc/configuration.md §1.2）：2.5/5/10/20 ms。40/60 ms 是 codec 能力，
        // 但不在产品可选项里——协商层必须拒绝，否则服务端会提供一条自己已声明
        // 不支持的流。
        switch (packet_us) {
        case 2500:
        case 5000:
        case 10000:
        case 20000:
            return true;
        default:
            return false;
        }
    }

    // PCM 不使用 Opus 码率；查重与插入共用同一归一化口径，避免客户端带来的
    // 残留字段把相同 PCM 几何拆成不同流。
    [[nodiscard]] StreamKey normalize_stream_key(StreamKey key) noexcept
    {
        if (key.codec == audio::MediaCodecKind::Pcm) {
            key.opus_bitrate_kbps = 0;
        }
        return key;
    }

} // namespace

KeyValidation validate_stream_key(const ServerCapabilities& caps, const StreamKey& key)
{
    KeyValidation out;

    // 先判 codec 身份：除了 PCM/Opus 没有第三种可协商值。未知 codec 若落到下面的
    // PCM 分支，会被当成一条合法 PCM 流（错误的编码/能力判定都是静默的）。
    if (key.codec != audio::MediaCodecKind::Pcm && key.codec != audio::MediaCodecKind::Opus) {
        out.reject = StreamReject::CodecUnsupported;
        out.detail = std::format("unknown codec {} (only pcm/opus are negotiable)",
            static_cast<int>(std::to_underlying(key.codec)));
        return out;
    }
    if (key.sample_rate == 0 || key.sample_rate > audio::AUDIO_FORMAT_MAX_SAMPLE_RATE) {
        out.reject = StreamReject::RateUnsupported;
        out.detail = std::format("sample rate {} is outside 1..{} Hz", key.sample_rate,
            audio::AUDIO_FORMAT_MAX_SAMPLE_RATE);
        return out;
    }
    if (key.channels == 0 || key.channels > audio::AUDIO_FORMAT_MAX_CHANNELS) {
        out.reject = StreamReject::ChannelsUnsupported;
        out.detail = std::format("channels {} is outside 1..{}", key.channels,
            audio::AUDIO_FORMAT_MAX_CHANNELS);
        return out;
    }
    if (key.packet_us == 0) {
        out.reject = StreamReject::PacketDurationUnsupported;
        out.detail = "packet duration must be non-zero";
        return out;
    }

    if (key.codec == audio::MediaCodecKind::Opus) {
        if (!caps.allow_opus) {
            out.reject = StreamReject::CodecUnsupported;
            out.detail = "server is not running Opus";
            return out;
        }
        // Opus 的硬约束：48 kHz、单/双声道、合法帧长。这些不是策略，是编码器本身的要求。
        if (key.sample_rate != caps.opus_rate) {
            out.reject = StreamReject::RateUnsupported;
            out.detail = std::format(
                "Opus needs {} Hz, requested {} Hz", caps.opus_rate, key.sample_rate);
            return out;
        }
        if (key.channels > caps.opus_max_channels) {
            out.reject = StreamReject::ChannelsUnsupported;
            out.detail = std::format("Opus accepts at most {} channels, requested {}",
                caps.opus_max_channels, key.channels);
            return out;
        }
        // 编码器原生输入只有 s16 / f32；其他位深在编码器内部就是一次隐式转换，
        // 而 doc/decisions.md §10 禁止任何隐式转换。
        if (key.encoding != audio::AudioEncoding::PCM_S16LE
            && key.encoding != audio::AudioEncoding::PCM_F32LE) {
            out.reject = StreamReject::CodecUnsupported;
            out.detail = std::format("Opus input must be s16 or f32, not encoding {}",
                static_cast<int>(std::to_underlying(key.encoding)));
            return out;
        }
        if (!is_opus_frame_duration(key.packet_us)) {
            out.reject = StreamReject::PacketDurationUnsupported;
            out.detail = "Opus accepts 2.5/5/10/20 ms only";
            return out;
        }
        if (key.opus_bitrate_kbps < caps.opus_min_kbps
            || key.opus_bitrate_kbps > caps.opus_max_kbps) {
            out.reject = StreamReject::BitrateUnsupported;
            out.detail = std::format("Opus bitrate must be {}..{} kbps, requested {}",
                caps.opus_min_kbps, caps.opus_max_kbps, key.opus_bitrate_kbps);
            return out;
        }
        out.packet_frames = frames_for_duration_us(key.sample_rate, key.packet_us);
        if (!session::StreamProfile::is_valid_opus_frame_count(out.packet_frames)) {
            out.reject = StreamReject::PacketDurationUnsupported;
            out.detail = std::format("{} frames is not a valid Opus frame count", out.packet_frames);
            return out;
        }
        out.actual_packet_us = key.packet_us; // 48 kHz 上六档时长都能整除
        return out;
    }

    if (!caps.allow_pcm) {
        out.reject = StreamReject::CodecUnsupported;
        out.detail = "server is not running PCM";
        return out;
    }
    if (key.encoding != audio::AudioEncoding::PCM_S16LE
        && key.encoding != audio::AudioEncoding::PCM_F32LE
        && key.encoding != audio::AudioEncoding::PCM_S24LE
        && key.encoding != audio::AudioEncoding::PCM_S32LE
        && key.encoding != audio::AudioEncoding::PCM_U8) {
        out.reject = StreamReject::CodecUnsupported;
        out.detail = "unknown PCM encoding";
        return out;
    }

    out.packet_frames = frames_for_duration_us(key.sample_rate, key.packet_us);
    out.actual_packet_us = audio::duration_us_for_frames(out.packet_frames, key.sample_rate);

    // PCM 的产品包时长边界只在协商层执行：上界看请求值，防止 100001 us 先 floor
    // 成 100 ms 后绕过；下界看实际帧时长，防止高采样率下 F>=16 却产生亚毫秒包。
    // Opus 继续只认上面的产品白名单，不叠加这套 PCM 范围规则。
    constexpr auto min_packet_us = static_cast<std::uint32_t>(
        config::UDP_AUDIO_MIN_PACKET_MS * 1000.0);
    constexpr auto max_packet_us = static_cast<std::uint32_t>(
        config::UDP_AUDIO_MAX_PACKET_MS * 1000.0);
    if (key.packet_us > max_packet_us || out.actual_packet_us < min_packet_us) {
        out.reject = StreamReject::PacketDurationUnsupported;
        out.detail = std::format(
            "PCM packet duration requested {} us, actual {} us, allowed range {}..{} us",
            key.packet_us, out.actual_packet_us, min_packet_us, max_packet_us);
        return out;
    }
    if (out.packet_frames == 0 || out.packet_frames < caps.min_frame_count) {
        out.reject = StreamReject::PacketDurationUnsupported;
        out.detail = std::format("{} frames at {} Hz is below the {} frame minimum",
            out.packet_frames, key.sample_rate, caps.min_frame_count);
        return out;
    }
    // 一帧可以跨多个 datagram，所以判的是**帧上限**，不是单包预算。
    const audio::AudioFormat format { key.encoding, key.channels, key.sample_rate };
    const auto bytes = format.bytes_for_frames(out.packet_frames);
    if (bytes == 0 || bytes > caps.max_frame_bytes) {
        out.reject = StreamReject::FrameTooLarge;
        out.detail = std::format("a frame of {} bytes exceeds the {} byte ceiling", bytes,
            caps.max_frame_bytes);
        return out;
    }
    return out;
}

NegotiationOutcome negotiate(StreamTable& table, const StreamRequest& request)
{
    NegotiationOutcome out;
    const auto& caps = table.capabilities();
    out.server_can.reserve(4);
    if (caps.allow_pcm) {
        out.server_can.push_back(std::format(
            "pcm: native rate, 1-{} channels, s16/s24/s32/f32/u8, frames <= {} bytes",
            audio::AUDIO_FORMAT_MAX_CHANNELS, caps.max_frame_bytes));
    }
    if (caps.allow_opus) {
        out.server_can.push_back(std::format(
            "opus: {} Hz, 1-{} channels, 2.5/5/10/20 ms, {}..{} kbps",
            caps.opus_rate, caps.opus_max_channels, caps.opus_min_kbps, caps.opus_max_kbps));
    }
    out.server_can.push_back(std::format("at most {} distinct streams", caps.max_streams));

    // 候选顺序 = 用户表达的优先级。第一个能通过的就被采用。
    const auto try_candidate = [&table](const StreamKey& key, std::size_t index) {
        const auto join = table.join(key);
        NegotiationOutcome result;
        result.chosen = index;
        result.reject = join.reject;
        result.entry = join.entry;
        result.reused = join.reused;
        return result;
    };

    // desired 先试；失败时记住它的原因（最有信息量），继续按次选退让。
    StreamReject first_reject = StreamReject::None;
    std::string first_detail;
    {
        const auto validation = validate_stream_key(caps, request.desired);
        if (validation.ok()) {
            auto attempt = try_candidate(request.desired, 0);
            if (attempt.ok()) {
                return attempt;
            }
            first_reject = attempt.reject;
            first_detail = "the requested configuration is valid but no stream slot is free";
        } else {
            first_reject = validation.reject;
            first_detail = validation.detail;
        }
    }

    for (std::size_t i = 0; i < request.acceptable.size(); ++i) {
        const auto validation = validate_stream_key(caps, request.acceptable[i]);
        if (!validation.ok()) {
            continue; // 次选本身不合法：跳过，不覆盖 desired 的原因
        }
        auto attempt = try_candidate(request.acceptable[i], i + 1);
        if (attempt.ok()) {
            return attempt;
        }
    }

    out.reject = first_reject;
    out.detail = first_detail;
    return out;
}

StreamTable::StreamTable(const ServerCapabilities& caps, std::uint32_t ssrc_seed)
    : caps_(caps)
    , next_ssrc_(ssrc_seed)
{
    if (caps_.max_streams == 0) {
        caps_.max_streams = 1;
    }
}

StreamTable::JoinResult StreamTable::join(const StreamKey& key)
{
    const std::lock_guard lock(mutex_);
    const auto publish = [this] { generation_.fetch_add(1, std::memory_order_release); };
    JoinResult out;

    // 先校验再查重：条目里存的是**归一化**的键（packet_us 是回传的实际时长），
    // 否则同一个请求在第二次到来时会因为请求值与存储值不同而新建一条流。
    const auto validation = validate_stream_key(caps_, key);
    if (!validation.ok()) {
        out.reject = validation.reject;
        out.detail = validation.detail;
        return out;
    }
    StreamKey normalized = normalize_stream_key(key);
    normalized.packet_us = validation.actual_packet_us;

    if (const auto existing = find_by_key_locked(normalized)) {
        // 同配置共享：不新建编码器、不换 SSRC，只是多一个订阅者。
        for (auto& entry : entries_) {
            if (entry.stream_id == existing->stream_id) {
                ++entry.subscribers;
                out.entry = entry;
                out.reused = true;
                publish();  // 订阅者变了：让 worker 重新取快照
                return out;
            }
        }
    }
    if (entries_.size() >= caps_.max_streams) {
        out.reject = StreamReject::StreamLimitReached;
        out.detail = std::format("at most {} distinct streams", caps_.max_streams);
        return out;
    }

    StreamEntry entry;
    entry.stream_id = next_stream_id_++;
    // SSRC 必须非零（客户端钉住首包，0 表示未设置）；递增即可满足"每流不同"。
    entry.ssrc = next_ssrc_++;
    if (entry.ssrc == 0) {
        entry.ssrc = next_ssrc_++;
    }
    entry.key = normalized;
    entry.packet_frames = validation.packet_frames;
    entry.subscribers = 1;
    entries_.push_back(entry);
    // 新建流**必须**也推进 generation：发送 worker 只在 generation 变化时重取快照，
    // 少了这一行，第一条流永远不会被看到——表现为"能连上、完全没声音、服务端
    // enc=0/tx 只有心跳"。（订阅者计数变化那条路径已经 publish 过，容易漏这条。）
    publish();
    out.entry = entry;
    return out;
}

bool StreamTable::leave(std::uint32_t stream_id)
{
    const std::lock_guard lock(mutex_);
    const auto it = std::ranges::find_if(
        entries_, [stream_id](const StreamEntry& e) { return e.stream_id == stream_id; });
    if (it == entries_.end()) {
        return false;
    }
    if (--it->subscribers > 0) {
        generation_.fetch_add(1, std::memory_order_release);
        return true;
    }
    // 最后一个订阅者离开：条目移除。id 不复用（next_stream_id_ 单调递增），后续同配置
    // 请求会建一条新流（新 id、新 SSRC）。
    entries_.erase(it);
    generation_.fetch_add(1, std::memory_order_release);
    return true;
}

std::optional<StreamEntry> StreamTable::find(std::uint32_t stream_id) const
{
    const std::lock_guard lock(mutex_);
    const auto it = std::ranges::find_if(
        entries_, [stream_id](const StreamEntry& e) { return e.stream_id == stream_id; });
    if (it == entries_.end()) {
        return std::nullopt;
    }
    return *it;
}

std::size_t StreamTable::size() const
{
    const std::lock_guard lock(mutex_);
    return entries_.size();
}

std::optional<StreamEntry> StreamTable::find_by_key(const StreamKey& key) const
{
    // 公开读路径：调用方不持锁（诊断/测试），归一化在锁外算完再进临界区。
    const auto normalized = normalize_stream_key(key);
    const std::lock_guard lock(mutex_);
    return find_by_key_locked(normalized);
}

std::optional<StreamEntry> StreamTable::find_by_key_locked(const StreamKey& normalized) const
{
    const auto it = std::ranges::find_if(
        entries_, [&normalized](const StreamEntry& e) { return e.key == normalized; });
    if (it == entries_.end()) {
        return std::nullopt;
    }
    return *it;
}

} // namespace aqua::net
