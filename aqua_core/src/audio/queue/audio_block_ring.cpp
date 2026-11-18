#include "aqua/audio/queue/audio_block_ring.h"

#include <algorithm>
#include <cstring>
#include <thread>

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
    // 采集 RT 路径（C1）：无 mutex、无堆分配、无 O(n) 搬移。
    // written_ 由本线程写入，relaxed 读即是自己的锚点。
    const auto at = written_.load(std::memory_order_relaxed);
    // 累计计数每次调用都涨（不合并/不丢 tick）：poll_skip_markers 靠它探测
    // 静默期同样本下标的连续 tick。独立于 seqlock，多读者 relaxed 安全。
    const auto cum = cumulative_skip_.fetch_add(frames, std::memory_order_relaxed) + frames;

    // seqlock 写侧：置奇（写入中）→ 写环槽 → 置偶（稳定）。临界区只有几条
    // O(1) store，读者（encode 线程）复查 seq 重试，永不阻塞本线程。
    const auto seq = skip_seq_.load(std::memory_order_relaxed);
    skip_seq_.store(seq + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    const auto head = skip_head_.load(std::memory_order_relaxed);
    const auto tail = skip_tail_.load(std::memory_order_relaxed);
    const auto slot = static_cast<std::size_t>(head & kSkipIndexMask);
    if (head - tail == kMaxSkipHistory) {
        // 满环：待覆盖槽恰是最旧一条。覆盖**之前**取其累计值作兜底偏移
        // （与旧 vector 版"裁最旧、其 cum 成 base_offset_"语义逐位一致）。
        base_offset_.store(skip_ring_[slot].cum.load(std::memory_order_relaxed),
            std::memory_order_relaxed);
        skip_tail_.store(tail + 1, std::memory_order_relaxed);
    }
    skip_ring_[slot].at.store(at, std::memory_order_relaxed);
    skip_ring_[slot].cum.store(cum, std::memory_order_relaxed);
    skip_head_.store(head + 1, std::memory_order_relaxed);
    skip_seq_.store(seq + 2, std::memory_order_release);
}

std::uint64_t AudioBlockRing::media_frame_at(std::uint64_t sample_index) const noexcept
{
    // seqlock 读侧（生产仅 encode jthread，非 WASAPI RT 回调）：无锁、无分配、
    // 无拷贝——逻辑下标 + 掩码直接在环上二分（等价两段 upper_bound，自动处理
    // wrap）。写侧临界区是几条 O(1) store 且无锁，读者重试必然收敛：先快自旋，
    // 超过预算后 yield 继续（encode 线程可容忍调度让出）。绝不返回未经 seq
    // 校验的近似值——媒体时钟必须精确，近似兜底会制造 ts 倒退。
    constexpr int kFastSpinAttempts = 64;
    for (int attempt = 0;; ++attempt) {
        const auto seq = skip_seq_.load(std::memory_order_acquire);
        if ((seq & 1u) == 0) {
            const auto head = skip_head_.load(std::memory_order_relaxed);
            const auto tail = skip_tail_.load(std::memory_order_relaxed);
            const auto base = base_offset_.load(std::memory_order_relaxed);
            const auto count = head - tail;
            // 找最后一条 at <= sample_index 的跳变（升序二分，upper_bound 语义）。
            std::uint64_t lo = 0;
            std::uint64_t hi = count;
            while (lo < hi) {
                const auto mid = lo + (hi - lo) / 2;
                const auto slot = static_cast<std::size_t>((tail + mid) & kSkipIndexMask);
                if (skip_ring_[slot].at.load(std::memory_order_relaxed) <= sample_index) {
                    lo = mid + 1;
                } else {
                    hi = mid;
                }
            }
            const auto offset = lo == 0
                ? base
                : skip_ring_[static_cast<std::size_t>((tail + lo - 1) & kSkipIndexMask)].cum.load(
                      std::memory_order_relaxed);
            // acquire 栅栏把载荷读钉在 seq 复查之前：复查通过 ⇒ 快照一致。
            std::atomic_thread_fence(std::memory_order_acquire);
            if (skip_seq_.load(std::memory_order_relaxed) == seq) {
                return sample_index + offset;
            }
        }
        if (attempt >= kFastSpinAttempts) {
            std::this_thread::yield();
        }
    }
}

std::uint64_t AudioBlockRing::total_skipped_frames() const noexcept
{
    // 独立原子累计（不进 seqlock）：encode/send/诊断多读者 relaxed 安全，单调。
    return cumulative_skip_.load(std::memory_order_relaxed);
}

} // namespace aqua::audio
