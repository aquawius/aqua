#include "aqua/net/udp/frame_assembler.h"

#include "aqua/net/udp/udp_config.h"

#include <algorithm>
#include <cstring>

// WP-1.5a（#27）早戳测量门控（默认 0 = 生产路径逐位不变）。
#ifndef AQUA_ARRIVAL_EARLY_MEASURE
#define AQUA_ARRIVAL_EARLY_MEASURE 0
#endif

namespace aqua::net {
namespace {

    // 32 位 timestamp 展开，算法与 extend_rtp_sequence 相同（半窗 0x80000000）。
    // 媒体时钟每帧前进 frame_count，回绕前足够判出方向。
    [[nodiscard]] std::uint64_t extend_rtp_timestamp(
        std::optional<std::uint64_t> last_ext, std::uint32_t raw) noexcept
    {
        constexpr std::uint64_t kPeriod = 0x1'0000'0000ull;
        constexpr std::uint32_t kHalf = 0x8000'0000u;
        if (!last_ext.has_value()) {
            return raw;
        }
        const std::uint64_t base = (*last_ext & ~(kPeriod - 1)) | raw;
        const auto last_raw = static_cast<std::uint32_t>(*last_ext & (kPeriod - 1));
        if (raw < last_raw && static_cast<std::uint32_t>(last_raw - raw) > kHalf) {
            return base + kPeriod; // 前向回绕
        }
        if (raw > last_raw && static_cast<std::uint32_t>(raw - last_raw) > kHalf
            && base >= kPeriod) {
            return base - kPeriod;
        }
        return base;
    }

} // namespace

FrameAssembler::FrameAssembler(const FrameAssemblerConfig& config)
    : config_(config)
{
    config_.max_in_flight = std::max<std::uint32_t>(1, config_.max_in_flight);
    // 单帧上限至少要装得下一个 datagram，否则永远组不出帧。
    config_.max_frame_bytes = std::max<std::uint32_t>(config_.max_frame_bytes,
        static_cast<std::uint32_t>(config::UDP_AUDIO_PAYLOAD_BYTES));
    slots_.resize(config_.max_in_flight);
    for (auto& slot : slots_) {
        slot.data.resize(config_.max_frame_bytes);
    }
}

FrameAssembler::Slot* FrameAssembler::find_or_allocate(
    std::uint32_t ssrc, std::uint32_t timestamp) noexcept
{
    for (auto& slot : slots_) {
        if (slot.used && slot.ssrc == ssrc && slot.timestamp == timestamp) {
            return &slot;
        }
    }
    for (auto& slot : slots_) {
        if (!slot.used) {
            return &slot;
        }
    }
    // 全满：淘汰最早开始、仍缺分片的那一帧（它最可能已经无法补齐）。
    Slot* oldest = &slots_[0];
    for (auto& slot : slots_) {
        if (slot.first_arrival_ns < oldest->first_arrival_ns) {
            oldest = &slot;
        }
    }
    // 注意 evicted_ 的口径：这里淘汰的**也可能是已交付的帧**（槽在交付后仍保持 used，
    // 因为返回的 payload 指向槽内缓冲，见 push() 的收尾注释）。那种淘汰不丢数据，
    // 只是回收缓冲——所以 evicted_ 上升不等于"丢了帧"。真正丢帧看 timeout_dropped_
    // 与上游的序列缺口统计。
    clear(*oldest);
    ++evicted_;
    return oldest;
}

void FrameAssembler::clear(Slot& slot) noexcept
{
    if (slot.used) {
        slot.used = false;
        --in_flight_;
    }
    slot.ssrc = 0;
    slot.timestamp = 0;
    slot.payload_type = 0;
    slot.expected = 0;
    slot.first_arrival_ns = 0;
#if AQUA_ARRIVAL_EARLY_MEASURE
    slot.last_early_ns = 0;
#endif
    slot.received = 0;
    slot.payload_bytes = 0;
    slot.mask.fill(0);
}

bool FrameAssembler::mark_received(Slot& slot, std::uint8_t index) noexcept
{
    const std::uint32_t word = index >> 6;
    const std::uint64_t bit = 1ull << (index & 63);
    if (word >= slot.mask.size()) {
        return false;
    }
    if ((slot.mask[word] & bit) != 0) {
        return false; // 重复分片：忽略
    }
    slot.mask[word] |= bit;
    ++slot.received;
    return true;
}

std::optional<FrameAssembler::FramePosition> FrameAssembler::frame_position_for(
    std::uint32_t timestamp) noexcept
{
    const std::uint64_t ext = extend_rtp_timestamp(last_timestamp_ext_, timestamp);
    // 展开基准只前进：迟到包不得把它写小。否则回绕边界附近的一个迟到包会让
    // **下一帧**失去周期信息（raw 看起来只是小倒退），被映射到错误的周期。
    if (!last_timestamp_ext_.has_value() || ext > *last_timestamp_ext_) {
        last_timestamp_ext_ = ext;
    }
    if (config_.frame_count == 0) {
        return FramePosition { ext, ext }; // 无 F：退化为扩展 ts 本身
    }
    if (!base_timestamp_ext_.has_value()) {
        base_timestamp_ext_ = ext;
    }
    // 早于本流首帧的包是陈旧的：无符号相减会得到一个巨大的下标，看起来像
    // "时间线向前跳了几百万帧"，足以误触一次重锚。直接丢弃。
    if (ext < *base_timestamp_ext_) {
        return std::nullopt;
    }
    // 减去首帧的扩展 timestamp 再除：RTP timestamp 起点随机，直接除会把连续几帧
    // 映射到同一个下标（余数），store 随后把它们当成重复包拒收——症状是"帧都在、
    // 播放头却永远起不来、一直播静音"。media_frame 保留余数（P1.1a 的 sub-slot）。
    const std::uint64_t media = ext - *base_timestamp_ext_;
    return FramePosition { media / config_.frame_count, media };
}

std::optional<AssembledFrame> FrameAssembler::push(
    const NetworkFrame& frame, std::uint64_t arrival_ns
#if AQUA_ARRIVAL_EARLY_MEASURE
    , std::uint64_t early_ns
#endif
    ) noexcept
{
    if (frame.type() != PacketType::Audio || config_.max_frame_bytes == 0) {
        return std::nullopt;
    }
    const auto frag_count = frame.fragment_count();
    const auto frag_index = frame.fragment_index();
    if (frag_count == 0 || frag_index >= frag_count) {
        return std::nullopt;
    }

    // 单分片（绝大多数包）：不进入 in-flight 表，直接返回。
    if (frag_count == 1) {
        const auto pos = frame_position_for(frame.timestamp());
        if (!pos) {
            return std::nullopt;
        }
        AssembledFrame out;
        out.frame_index = pos->frame_index;
        out.media_frame = pos->media_frame;
        out.timestamp = frame.timestamp();
        out.ssrc = frame.ssrc();
        out.payload_type = frame.payload_type();
        out.arrival_ns = arrival_ns;
#if AQUA_ARRIVAL_EARLY_MEASURE
        out.last_early_ns = early_ns; // 单分片：本片即末片
#endif
        out.payload = frame.payload();
        return out;
    }

    Slot* slot = find_or_allocate(frame.ssrc(), frame.timestamp());
    if (slot == nullptr) {
        return std::nullopt;
    }
    if (!slot->used) {
        slot->used = true;
        slot->ssrc = frame.ssrc();
        slot->timestamp = frame.timestamp();
        slot->payload_type = frame.payload_type();
        slot->expected = frag_count;
        slot->first_arrival_ns = arrival_ns;
        ++in_flight_;
    } else if (slot->expected != frag_count) {
        // 同一帧的分片头互相矛盾：整帧作废，等超时清掉。
        return std::nullopt;
    }

    // 偏移由下标决定：除最后一片外发送端都会发满一个 datagram 的 payload 预算。
    // 这条是重组正确性的前提——短的非末片会在缓冲里留下空洞，而空洞里的旧字节
    // 会被当成这一帧的样本交给播放器（听起来像一段随机噪声，且计数上"收齐了"）。
    const auto payload = frame.payload();
    if (frag_index + 1 < frag_count && payload.size() != config::UDP_AUDIO_PAYLOAD_BYTES) {
        clear(*slot);
        return std::nullopt;
    }
    const std::size_t offset
        = static_cast<std::size_t>(frag_index) * config::UDP_AUDIO_PAYLOAD_BYTES;
    if (offset + payload.size() > config_.max_frame_bytes) {
        clear(*slot);
        return std::nullopt;
    }
    std::memcpy(slot->data.data() + offset, payload.data(), payload.size());
    slot->payload_bytes = std::max(slot->payload_bytes,
        static_cast<std::uint32_t>(offset + payload.size()));
    if (!mark_received(*slot, frag_index)) {
        return std::nullopt; // 重复分片
    }
#if AQUA_ARRIVAL_EARLY_MEASURE
    // WP-1.5a：记录每片 early_ns（覆盖式）——帧补齐时最后一次写入即"末片"
    //（按到达序补齐帧的那一片，乱序到达时也成立）。重复分片不更新（上面已返回）。
    slot->last_early_ns = early_ns;
#endif
    if (slot->received != slot->expected) {
        return std::nullopt;
    }

    const auto pos = frame_position_for(slot->timestamp);
    if (!pos) {
        clear(*slot);
        return std::nullopt;
    }
    AssembledFrame out;
    out.frame_index = pos->frame_index;
    out.media_frame = pos->media_frame;
    out.timestamp = slot->timestamp;
    out.ssrc = slot->ssrc;
    out.payload_type = slot->payload_type;
    out.arrival_ns = slot->first_arrival_ns;
#if AQUA_ARRIVAL_EARLY_MEASURE
    out.last_early_ns = slot->last_early_ns; // 末片戳（帧语义，见头文件注释）
#endif
    out.payload = std::span<const std::byte>(slot->data.data(), slot->payload_bytes);
    // 不能在这里 clear：返回的 payload 指向 slot 的缓冲。调用方用完（拷贝进 store）后，
    // 下一次 push 同键会复用；保留 used 直到超时或淘汰，语义上等价于"已完成"。
    return out;
}

std::uint32_t FrameAssembler::expire(std::uint64_t now_ns) noexcept
{
    std::uint32_t dropped = 0;
    for (auto& slot : slots_) {
        if (!slot.used) {
            continue;
        }
        // 已收齐的槽不参与超时判定（它的 payload 可能刚交给调用方）。
        if (slot.received == slot.expected) {
            continue;
        }
        if (now_ns < slot.first_arrival_ns
            || now_ns - slot.first_arrival_ns < config_.timeout_ns) {
            continue;
        }
        clear(slot);
        ++dropped;
        ++timeout_dropped_;
    }
    return dropped;
}

} // namespace aqua::net
