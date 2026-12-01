#include "aqua/audio/buffer/audio_block_ring.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <thread>

namespace aqua::audio {

namespace {

    std::size_t next_power_of_two(std::size_t value) noexcept
    {
        std::size_t result = 1;
        while (result < value) {
        // 溢出防护：value 超过最大可表示 2 的幂时再左移会溢出为 0 死循环；
        // 截断返回上界（正常容量路径远低于此界，行为不变）。
            if (result > (std::numeric_limits<std::size_t>::max)() / 2) {
                break;
            }
            result <<= 1;
        }
        return result;
    }

} // namespace

AudioBlockRing::AudioBlockRing(std::uint32_t bytes_per_frame, std::size_t capacity_frames)
    : bytes_per_frame_(bytes_per_frame == 0 ? 1 : bytes_per_frame)
    , capacity_frames_(capacity_frames == 0 ? 1 : capacity_frames)
{
    // 历史容量覆盖整个 PCM 窗口：可读样本最多每个样本一条事件（同 at 的 tick 合并），
    // 因此不需要靠 base offset 猜测被裁掉的中间事件。
    history_capacity_ = next_power_of_two(capacity_frames_ + 1);
    history_mask_ = history_capacity_ - 1;
    skip_ring_ = std::make_unique<SkipEvent[]>(history_capacity_);

    buffer_bytes_ = static_cast<std::size_t>(bytes_per_frame_) * capacity_frames_;
    const auto words = (buffer_bytes_ + sizeof(std::uint32_t) - 1) / sizeof(std::uint32_t);
    buffer_ = std::make_unique<std::atomic<std::uint32_t>[]>(words);
    for (std::size_t i = 0; i < words; ++i) {
        buffer_[i].store(0, std::memory_order_relaxed);
    }
}

void AudioBlockRing::copy_in(std::size_t byte_pos, const std::byte* src, std::size_t bytes) noexcept
{
    std::size_t done = 0;
    while (done < bytes) {
        const auto offset = byte_pos + done;
        const auto word_index = offset / sizeof(std::uint32_t);
        const auto in_word = offset % sizeof(std::uint32_t);
        const auto chunk = std::min<std::size_t>(sizeof(std::uint32_t) - in_word, bytes - done);
        auto word = buffer_[word_index].load(std::memory_order_relaxed);
        std::memcpy(reinterpret_cast<std::byte*>(&word) + in_word, src + done, chunk);
        buffer_[word_index].store(word, std::memory_order_relaxed);
        done += chunk;
    }
}

void AudioBlockRing::copy_out(std::size_t byte_pos, std::byte* dst, std::size_t bytes) const noexcept
{
    std::size_t done = 0;
    while (done < bytes) {
        const auto offset = byte_pos + done;
        const auto word_index = offset / sizeof(std::uint32_t);
        const auto in_word = offset % sizeof(std::uint32_t);
        const auto chunk = std::min<std::size_t>(sizeof(std::uint32_t) - in_word, bytes - done);
        const auto word = buffer_[word_index].load(std::memory_order_relaxed);
        std::memcpy(dst + done, reinterpret_cast<const std::byte*>(&word) + in_word, chunk);
        done += chunk;
    }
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
        copy_in(pos * frame_bytes, bytes.data() + written * frame_bytes,
            contiguous * frame_bytes);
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
        copy_out(pos * frame_bytes, out.data() + copied * frame_bytes,
            contiguous * frame_bytes);
        copied += contiguous;
    }
    // 拷贝期间写者可能已经绕回来覆盖了这段区间（读者被调度延迟时就会发生）。
    // 那样拷出来的是"旧帧 + 新帧"的混合体；原子字保证没有 UB，但逻辑上仍是
    // 混合块。用一次 acquire 负载复查：只要起点已经落到最旧可读帧之前，就整段
    // 丢弃返回 0，让调用方按"这一拍没有"处理（重对齐）。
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
    // 采集 RT 路径：无 mutex、无堆分配、无 O(n) 搬移。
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

    auto head = skip_head_.load(std::memory_order_relaxed);
    auto tail = skip_tail_.load(std::memory_order_relaxed);

    // 折叠已经完全落到 PCM 可读窗口之前的旧事件。仍可读样本的映射必须保留；
    // base_at_ 之后的样本按 base_cum_ + 保留事件计算。
    const auto capacity = static_cast<std::uint64_t>(capacity_frames_);
    const auto readable_floor = at > capacity ? at - capacity : 0;
    auto base_at = base_at_.load(std::memory_order_relaxed);
    auto base_cum = base_cum_.load(std::memory_order_relaxed);
    while (head > tail) {
        const auto oldest_at = skip_ring_[tail & history_mask_].at.load(std::memory_order_relaxed);
        if (oldest_at > readable_floor) {
            break;
        }
        base_cum = skip_ring_[tail & history_mask_].cum.load(std::memory_order_relaxed);
        base_at = oldest_at;
        ++tail;
    }
    // readable floor 本身之后没有事件时，也允许把 base 推进到 floor；这样任何
    // 低于 floor 的样本都会显式返回 nullopt，而不是拿到旧 base。
    if (readable_floor > base_at) {
        base_at = readable_floor;
    }

    const auto count = head - tail;
    const bool same_sample = count != 0
        && skip_ring_[(head - 1) & history_mask_].at.load(std::memory_order_relaxed) == at;
    if (same_sample) {
        // 同一样本下标上的连续静默 tick 合并为一条事件；cumulative_skip_ 仍逐次增长。
        skip_ring_[(head - 1) & history_mask_].cum.store(cum, std::memory_order_relaxed);
    } else {
        if (count == history_capacity_) {
            // 防御：容量 >= PCM 窗口 + 1 时不该发生。真溢出则折叠最旧事件，宁可把
            // 极旧样本变成 nullopt，也不返回错误时间戳。
            base_cum = skip_ring_[tail & history_mask_].cum.load(std::memory_order_relaxed);
            base_at = skip_ring_[tail & history_mask_].at.load(std::memory_order_relaxed);
            ++tail;
        }
        skip_ring_[head & history_mask_].at.store(at, std::memory_order_relaxed);
        skip_ring_[head & history_mask_].cum.store(cum, std::memory_order_relaxed);
        ++head;
    }
    base_at_.store(base_at, std::memory_order_relaxed);
    base_cum_.store(base_cum, std::memory_order_relaxed);
    skip_tail_.store(tail, std::memory_order_relaxed);
    skip_head_.store(head, std::memory_order_relaxed);
    skip_seq_.store(seq + 2, std::memory_order_release);
}

std::optional<std::uint64_t> AudioBlockRing::media_frame_at(
    std::uint64_t sample_index) const noexcept
{
    // seqlock 读侧（生产仅 encode jthread，非 WASAPI RT 回调）：无锁、无分配、
    // 无拷贝——逻辑下标 + 掩码直接在环上二分（等价两段 upper_bound，自动处理
    // wrap）。写侧临界区是几条 O(1) store 且无锁，读者重试必然收敛：先快自旋，
    // 超过预算后 yield 继续（encode 线程可容忍调度让出）。绝不返回未经 seq
    // 校验的近似值——媒体时钟必须精确。
    constexpr int kFastSpinAttempts = 64;
    for (int attempt = 0;; ++attempt) {
        const auto seq = skip_seq_.load(std::memory_order_acquire);
        if ((seq & 1u) == 0) {
            const auto head = skip_head_.load(std::memory_order_relaxed);
            const auto tail = skip_tail_.load(std::memory_order_relaxed);
            const auto base_at = base_at_.load(std::memory_order_relaxed);
            const auto base_cum = base_cum_.load(std::memory_order_relaxed);
            const auto count = head - tail;
            if (sample_index < base_at) {
                // 该样本的精确映射已随 PCM 窗口一起退出历史；调用方必须重对齐。
                std::atomic_thread_fence(std::memory_order_acquire);
                if (skip_seq_.load(std::memory_order_relaxed) == seq) {
                    return std::nullopt;
                }
                continue;
            }
            // 找最后一条 at <= sample_index 的跳变（升序二分，upper_bound 语义）。
            std::uint64_t lo = 0;
            std::uint64_t hi = count;
            while (lo < hi) {
                const auto mid = lo + (hi - lo) / 2;
                const auto slot = (tail + mid) & history_mask_;
                if (skip_ring_[slot].at.load(std::memory_order_relaxed) <= sample_index) {
                    lo = mid + 1;
                } else {
                    hi = mid;
                }
            }
            const auto offset = lo == 0
                ? base_cum
                : skip_ring_[(tail + lo - 1) & history_mask_].cum.load(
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
