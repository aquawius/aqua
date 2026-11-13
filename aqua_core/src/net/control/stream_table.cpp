#include "aqua/net/control/stream_table.h"

#include "aqua/net/udp/udp_config.h"
#include "aqua/session/stream_profile.h"

#include <algorithm>
#include <format>

namespace aqua::net {
namespace {

    [[nodiscard]] bool is_opus_frame_duration(std::uint32_t packet_us) noexcept
    {
        // Opus 只接受 2.5/5/10/20/40/60 ms。
        switch (packet_us) {
        case 2500:
        case 5000:
        case 10000:
        case 20000:
        case 40000:
        case 60000:
            return true;
        default:
            return false;
        }
    }

} // namespace

KeyValidation validate_stream_key(const ServerCapabilities& caps, const StreamKey& key)
{
    KeyValidation out;

    if (key.sample_rate == 0 || key.channels == 0) {
        out.reject = StreamReject::RateUnsupported;
        out.detail = "sample rate and channels must be non-zero";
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
        if (!is_opus_frame_duration(key.packet_us)) {
            out.reject = StreamReject::PacketDurationUnsupported;
            out.detail = "Opus accepts 2.5/5/10/20/40/60 ms only";
            return out;
        }
        if (key.opus_bitrate_kbps < caps.opus_min_kbps
            || key.opus_bitrate_kbps > caps.opus_max_kbps) {
            out.reject = StreamReject::BitrateUnsupported;
            out.detail = std::format("Opus bitrate must be {}..{} kbps, requested {}",
                caps.opus_min_kbps, caps.opus_max_kbps, key.opus_bitrate_kbps);
            return out;
        }
        out.frame_count = static_cast<std::uint32_t>(
            static_cast<std::uint64_t>(key.sample_rate) * key.packet_us / 1'000'000u);
        if (!session::StreamProfile::is_valid_opus_frame_count(out.frame_count)) {
            out.reject = StreamReject::PacketDurationUnsupported;
            out.detail = std::format("{} frames is not a valid Opus frame count", out.frame_count);
            return out;
        }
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

    out.frame_count = static_cast<std::uint32_t>(
        static_cast<std::uint64_t>(key.sample_rate) * key.packet_us / 1'000'000u);
    if (out.frame_count < caps.min_frame_count) {
        out.reject = StreamReject::PacketDurationUnsupported;
        out.detail = std::format("{} frames at {} Hz is below the {} frame minimum",
            out.frame_count, key.sample_rate, caps.min_frame_count);
        return out;
    }
    // 一帧可以跨多个 datagram，所以判的是**帧上限**，不是单包预算。
    const audio::AudioFormat format { key.encoding, key.channels, key.sample_rate };
    const auto bytes = format.is_valid() ? format.bytes_for_frames(out.frame_count) : 0;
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
            "pcm: any rate, 1-8 channels, any encoding, frames <= {} bytes", caps.max_frame_bytes));
    }
    if (caps.allow_opus) {
        out.server_can.push_back(std::format(
            "opus: {} Hz, 1-{} channels, 2.5/5/10/20/40/60 ms, {}..{} kbps",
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
    if (const auto existing = find_by_key(key)) {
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
        return out;
    }
    const auto validation = validate_stream_key(caps_, key);
    if (!validation.ok()) {
        out.reject = validation.reject;
        return out;
    }

    StreamEntry entry;
    entry.stream_id = next_stream_id_++;
    // SSRC 必须非零（客户端钉住首包，0 表示未设置）；递增即可满足"每流不同"。
    entry.ssrc = next_ssrc_++;
    if (entry.ssrc == 0) {
        entry.ssrc = next_ssrc_++;
    }
    entry.key = key;
    entry.frame_count = validation.frame_count;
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
    // 最后一个订阅者离开：释放 id，后续同配置请求会建一条新流（新 SSRC）。
    entries_.erase(it);
    generation_.fetch_add(1, std::memory_order_release);
    return true;
}

std::optional<StreamEntry> StreamTable::find(std::uint32_t stream_id) const
{
    const auto it = std::ranges::find_if(
        entries_, [stream_id](const StreamEntry& e) { return e.stream_id == stream_id; });
    if (it == entries_.end()) {
        return std::nullopt;
    }
    return *it;
}

std::optional<StreamEntry> StreamTable::find_by_key(const StreamKey& key) const
{
    const auto it = std::ranges::find_if(
        entries_, [&key](const StreamEntry& e) { return e.key == key; });
    if (it == entries_.end()) {
        return std::nullopt;
    }
    return *it;
}

} // namespace aqua::net
