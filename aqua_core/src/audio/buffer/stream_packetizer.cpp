#include "aqua/audio/buffer/stream_packetizer.h"

#include <algorithm>

namespace aqua::audio {

StreamPacketizer::StreamPacketizer(std::uint32_t frame_count, std::uint32_t bytes_per_frame)
    : frame_count_(frame_count)
    , bytes_per_frame_(bytes_per_frame)
    , valid_geometry_(frame_count != 0 && bytes_per_frame != 0)
{
}

std::optional<StreamPacketizer::FrameSlice> StreamPacketizer::next(
    const AudioBlockRing& ring, std::span<std::byte> out) noexcept
{
    if (!valid_geometry_) {
        return std::nullopt; // 见头文件：非法几何不伪装成 1 帧
    }
    const auto need_bytes = static_cast<std::size_t>(frame_count_) * bytes_per_frame_;
    if (out.size() < need_bytes) {
        return std::nullopt;
    }
    // 掉队：环已经把这期间的数据覆盖掉了。跳到最旧可读帧重新对齐，而不是永久卡住。
    auto cursor = cursor_.load(std::memory_order_relaxed);
    const auto oldest = ring.readable_from_frame();
    if (cursor < oldest) {
        skipped_frames_.fetch_add(oldest - cursor, std::memory_order_relaxed);
        cursor = oldest;
        cursor_.store(cursor, std::memory_order_relaxed);
        resyncs_.fetch_add(1, std::memory_order_relaxed);
    }
    if (ring.available(cursor) < frame_count_) {
        return std::nullopt;
    }
    const auto copied = ring.read(cursor, out.first(need_bytes));
    if (copied != frame_count_) {
        // available() 已经确认够，这里失败只能是并发覆盖；当作"这一拍没有"重试。
        return std::nullopt;
    }
    FrameSlice slice;
    slice.first_frame = cursor;
    slice.frame_count = frame_count_;
    cursor_.store(cursor + frame_count_, std::memory_order_relaxed);
    return slice;
}

} // namespace aqua::audio
