#include "aqua/audio/packetizer/audio_packetizer.h"

#include "aqua/logger/logger.h"

#include <limits>

namespace aqua::audio {

AudioPacketizer::AudioPacketizer(std::uint32_t frame_count, std::uint32_t frame_bytes,
    std::byte silence_byte)
    : frame_bytes_(frame_bytes)
    , frame_count_(frame_count)
{
    if (is_valid_config(frame_count_, frame_bytes_)) {
        const auto slot_bytes = static_cast<std::size_t>(frame_count_) * frame_bytes_;
        pending_.resize(slot_bytes);
        // 时间线标记帧的内部填充（线上是零负载，这里只是让 Frame 的几何自洽）。
        silence_.assign(slot_bytes, silence_byte);
    }
    log_debug_fmt("AudioPacketizer created: frame_count={} frame_bytes={} pending_bytes={} valid={}",
        frame_count_, frame_bytes_, pending_.size(), valid());
}

bool AudioPacketizer::is_valid_config(
    std::uint32_t frame_count, std::uint32_t frame_bytes) noexcept
{
    return frame_count != 0
        && frame_bytes != 0
        && static_cast<std::size_t>(frame_count)
        <= std::numeric_limits<std::size_t>::max() / frame_bytes;
}

bool AudioPacketizer::valid() const noexcept
{
    return is_valid_config(frame_count_, frame_bytes_) && !pending_.empty();
}

void AudioPacketizer::discard_pending() noexcept
{
    // pending 的时间戳基准随尾部一起作废：下一块（若带显式时间戳）会重建基准；
    // 旧的两参 push 则退回 sequence × F 口径。
    pending_timestamp_ = 0;
    if (pending_size_ == 0) {
        return;
    }
    const auto discarded = pending_size_;
    pending_size_ = 0;
    pending_discards_.fetch_add(1, std::memory_order_relaxed);
    log_debug_fmt("AudioPacketizer discarded pending tail: bytes={} sequence_kept={}",
        discarded, sequence_.load(std::memory_order_relaxed));
}

void AudioPacketizer::reset() noexcept
{
    pending_size_ = 0;
    pending_timestamp_ = 0;
    sequence_.store(0, std::memory_order_relaxed);
    input_blocks_.store(0, std::memory_order_relaxed);
    input_bytes_.store(0, std::memory_order_relaxed);
    rejected_unaligned_blocks_.store(0, std::memory_order_relaxed);
    pending_discards_.store(0, std::memory_order_relaxed);
    log_debug_fmt("AudioPacketizer reset: frame_count={} frame_bytes={} sequence=0",
        frame_count_, frame_bytes_);
}

} // namespace aqua::audio
