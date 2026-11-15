#include "aqua/audio/queue/audio_block_ring.h"

#include <algorithm>
#include <cstring>

namespace aqua::audio {

AudioBlockRing::AudioBlockRing(std::uint32_t bytes_per_frame, std::size_t capacity_frames)
    : bytes_per_frame_(bytes_per_frame == 0 ? 1 : bytes_per_frame)
    , capacity_frames_(capacity_frames == 0 ? 1 : capacity_frames)
    , buffer_(static_cast<std::size_t>(bytes_per_frame_) * capacity_frames_)
{
}

std::size_t AudioBlockRing::write(std::span<const std::byte> bytes) noexcept
{
    const auto frame_bytes = static_cast<std::size_t>(bytes_per_frame_);
    if (frame_bytes == 0 || bytes.size() % frame_bytes != 0) {
        return 0;
    }
    const auto frames = bytes.size() / frame_bytes;
    if (frames == 0) {
        return 0;
    }
    const auto start = written_.load(std::memory_order_relaxed);
    std::size_t written = 0;
    while (written < frames) {
        const auto pos = (start + written) % capacity_frames_;
        const auto contiguous = std::min<std::size_t>(frames - written,
            capacity_frames_ - static_cast<std::size_t>(pos));
        std::memcpy(buffer_.data() + static_cast<std::size_t>(pos) * frame_bytes,
            bytes.data() + written * frame_bytes, contiguous * frame_bytes);
        written += contiguous;
    }
    written_.store(start + frames, std::memory_order_release);
    return frames;
}

std::size_t AudioBlockRing::read(std::uint64_t from_frame, std::span<std::byte> out) const noexcept
{
    const auto frame_bytes = static_cast<std::size_t>(bytes_per_frame_);
    if (frame_bytes == 0) {
        return 0;
    }
    const auto written = written_.load(std::memory_order_acquire);
    if (from_frame >= written) {
        return 0;
    }
    // 已经落后到被覆盖的读者：不读撕裂数据，返回 0 让调用方重新对齐。
    if (from_frame < readable_from_frame()) {
        return 0;
    }
    const auto want = std::min<std::size_t>(out.size() / frame_bytes, written - from_frame);
    if (want == 0) {
        return 0;
    }
    std::size_t copied = 0;
    while (copied < want) {
        const auto pos = (from_frame + copied) % capacity_frames_;
        const auto contiguous = std::min<std::size_t>(want - copied,
            capacity_frames_ - static_cast<std::size_t>(pos));
        std::memcpy(out.data() + copied * frame_bytes,
            buffer_.data() + static_cast<std::size_t>(pos) * frame_bytes,
            contiguous * frame_bytes);
        copied += contiguous;
    }
    // 拷贝期间写者可能已经绕回来覆盖了这段区间（读者被调度延迟时就会发生）。
    // 那样拷出来的是"旧帧 + 新帧"的混合体——不崩，但会把两个时间点拼成一个包。
    // 用一次 acquire 负载复查：只要起点已经落到最旧可读帧之前，就整段丢弃返回 0，
    // 让调用方按"这一拍没有"处理（重对齐），而不是播放撕块。
    const auto written_after = written_.load(std::memory_order_acquire);
    const auto capacity = static_cast<std::uint64_t>(capacity_frames_);
    const auto oldest_after = written_after > capacity ? written_after - capacity : 0;
    if (from_frame < oldest_after) {
        return 0;
    }
    return copied;
}

std::uint64_t AudioBlockRing::readable_from_frame() const noexcept
{
    const auto written = written_.load(std::memory_order_acquire);
    const auto capacity = static_cast<std::uint64_t>(capacity_frames_);
    return written > capacity ? written - capacity : 0;
}

std::size_t AudioBlockRing::available(std::uint64_t from_frame) const noexcept
{
    const auto written = written_.load(std::memory_order_acquire);
    if (from_frame >= written || from_frame < readable_from_frame()) {
        return 0;
    }
    return static_cast<std::size_t>(written - from_frame);
}

void AudioBlockRing::skip(std::uint64_t frames) noexcept
{
    if (frames == 0) {
        return;
    }
    const auto at = written_.load(std::memory_order_acquire);
    std::lock_guard lock(skip_mutex_);
    cumulative_skip_ += frames;
    skip_history_.emplace_back(at, cumulative_skip_);
    if (skip_history_.size() > kMaxSkipHistory) {
        // 裁掉最旧一条;它的累计值成为早于新首条历史的下标的兜底偏移。
        base_offset_ = skip_history_.front().second;
        skip_history_.erase(skip_history_.begin());
    }
}

std::uint64_t AudioBlockRing::media_frame_at(std::uint64_t sample_index) const noexcept
{
    std::lock_guard lock(skip_mutex_);
    if (skip_history_.empty()) {
        return sample_index + base_offset_;
    }
    // 找最后一条 sample_index <= 目标下标的跳变（升序二分）。
    const auto it = std::upper_bound(skip_history_.begin(), skip_history_.end(), sample_index,
        [](std::uint64_t value, const std::pair<std::uint64_t, std::uint64_t>& event) {
            return value < event.first;
        });
    const auto offset = it == skip_history_.begin() ? base_offset_ : std::prev(it)->second;
    return sample_index + offset;
}

std::uint64_t AudioBlockRing::total_skipped_frames() const noexcept
{
    std::lock_guard lock(skip_mutex_);
    return cumulative_skip_;
}

std::size_t AudioBlockRing::read_skip_events(std::uint64_t after_sample_index,
    std::span<RingSkipEvent> out) const noexcept
{
    std::lock_guard lock(skip_mutex_);
    std::size_t count = 0;
    // prev 追踪"上一条的累计跳变"，用于把累计值差分成单次帧数；首条之前用 base_offset_
    // （被裁剪部分的累计兜底）。即使某条 ≤ after 不发射，也要推进 prev。
    std::uint64_t prev = base_offset_;
    for (const auto& [at, cumulative] : skip_history_) {
        if (at > after_sample_index) {
            if (count >= out.size()) {
                break;
            }
            out[count++] = RingSkipEvent { at, cumulative - prev, at + cumulative };
        }
        prev = cumulative;
    }
    return count;
}

} // namespace aqua::audio
