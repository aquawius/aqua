#include "aqua/audio/queue/audio_block_ring.h"

#include <algorithm>
#include <cstring>

namespace aqua::audio {

AudioBlockRing::AudioBlockRing(std::uint32_t bytes_per_frame, std::size_t capacity_frames)
    : bytes_per_frame_(bytes_per_frame == 0 ? 1 : bytes_per_frame)
    , capacity_frames_(capacity_frames == 0 ? 1 : capacity_frames)
    , buffer_(static_cast<std::size_t>(bytes_per_frame_)
          * (capacity_frames == 0 ? 1 : capacity_frames))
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
    // 本次写覆盖掉的旧帧数 = min(本次写入帧数, 超越容量的部分)。
    // 不能直接用 (start + frames - capacity)：环形写满之后那个值很大，
    // 每次写都会把"历史上被覆盖的总量"再加一遍（实测把 15 秒的 7.5k 帧记成 81M）。
    if (start + frames > capacity_frames_) {
        const auto lost = std::min<std::uint64_t>(frames, start + frames - capacity_frames_);
        overwritten_.fetch_add(lost, std::memory_order_relaxed);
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

} // namespace aqua::audio
