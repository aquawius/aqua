#ifndef AQUA_AUDIO_QUEUE_AUDIO_FRAME_QUEUE_H
#define AQUA_AUDIO_QUEUE_AUDIO_FRAME_QUEUE_H

// 固定容量的 SPSC AudioFrame 交接队列。
//
// 该队列有意比 JitterBuffer 更窄：
//   capture RT 线程 -> network worker 线程
//
// 特性：
//   - 容量与存储仅在构造期分配；
//   - producer 只做原子 load/store 与一次有界 memcpy；
//   - consumer 占有某个槽，直到传入的回调返回；
//   - 队列满时丢弃最新帧；
//   - push() 不发生互斥、堆分配或 executor 提交。
//
// 同步说明：
//   push() 在发布槽位后立刻依据队列状态给出唤醒提示。该提示不是同步后的
//   队列状态事实，只决定调用方是否应尝试唤醒休眠的 consumer。每次成功 push
//   都必须推进 consumer 唤醒 generation；只有当 consumer 游标仍指向本次 push
//   之前那一刻的 producer 游标值时，才发出 notify_one()。

#include "aqua/audio/audio_frame.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <type_traits>
#include <vector>

namespace aqua::audio {

class AudioFrameQueue final {
public:
    struct PushResult {
        bool accepted = false;
        // 唤醒提示："consumer 可能睡着了，需要被叫醒"。
        //
        // **它是提示，不是契约**：取值取决于 push 那一刻观测到的队列状态，而
        // consumer 与 producer 是并发的——若 consumer 恰好在本次 push 前后把
        // 刚发布的帧取走了，标志会是 false，而那是**正确**的（consumer 本来
        // 就醒着，帧已经被它消费，不需要再被唤醒）。
        //
        // 可以依赖的不变式：**should_notify == false ⟹ consumer 已经消费掉了
        // 本帧（或本来就在工作）** ⇒ 漏掉这次唤醒不会造成卡流。反过来
        // should_notify == true 时必须真的唤醒（AudioNetworkDispatcher 用它决定
        // 是否 notify_one）。
        bool should_notify = false;
        // Approximate queue-depth observations from existing producer cursor reads:
        // before push, and after publish/tail reread. The latter may be zero if the
        // consumer took the new frame immediately.
        std::uint32_t depth_before_slots = 0;
        std::uint32_t depth_after_slots = 0;
    };

    AudioFrameQueue(std::uint32_t capacity_slots,
        std::uint32_t frame_count,
        std::uint32_t frame_bytes)
        : capacity_(capacity_slots)
        , frame_count_(frame_count)
        , frame_bytes_(frame_bytes)
        , slot_bytes_(checked_slot_bytes(frame_count, frame_bytes))
        , valid_(valid_dimensions(capacity_slots, frame_count, frame_bytes))
        , storage_(valid_dimensions(capacity_slots, frame_count, frame_bytes)
                  ? static_cast<std::size_t>(capacity_slots) * slot_bytes_
                  : 0)
        , sequences_(valid_dimensions(capacity_slots, frame_count, frame_bytes)
                  ? capacity_slots
                  : 0,
              0)
        , timestamps_(valid_dimensions(capacity_slots, frame_count, frame_bytes)
                  ? capacity_slots
                  : 0,
              0)
        , enqueue_ns_(valid_dimensions(capacity_slots, frame_count, frame_bytes)
                  ? capacity_slots
                  : 0,
              0)
        , kinds_(valid_dimensions(capacity_slots, frame_count, frame_bytes) ? capacity_slots : 0, 0)
    {
    }

    AudioFrameQueue(const AudioFrameQueue&) = delete;
    AudioFrameQueue& operator=(const AudioFrameQueue&) = delete;

    [[nodiscard]] bool valid() const noexcept { return valid_; }

    [[nodiscard]] std::uint32_t capacity_slots() const noexcept { return capacity_; }
    [[nodiscard]] std::uint32_t frame_count() const noexcept { return frame_count_; }
    [[nodiscard]] std::uint32_t frame_bytes() const noexcept { return frame_bytes_; }
    [[nodiscard]] std::size_t slot_bytes() const noexcept { return slot_bytes_; }

    [[nodiscard]] PushResult push(const AudioFrame& frame, std::uint64_t enqueue_ns = 0) noexcept
    {
        if (!valid_ || frame.frame_count != frame_count_
            || frame.data.size() != slot_bytes_) {
            return { };
        }

        const std::uint64_t head = head_.load(std::memory_order_relaxed);
        const std::uint64_t tail = tail_.load(std::memory_order_acquire);
        const auto depth_before = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(head - tail, capacity_));
        if (head - tail >= capacity_) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return { false, false, depth_before, depth_before };
        }

        const std::uint32_t index = static_cast<std::uint32_t>(head % capacity_);
        auto* dst = storage_.data() + static_cast<std::size_t>(index) * slot_bytes_;
        std::copy_n(frame.data.data(), slot_bytes_, dst);
        sequences_[index] = frame.sequence;
        timestamps_[index] = frame.timestamp;
        kinds_[index] = static_cast<std::uint8_t>(frame.kind);
        enqueue_ns_[index] = enqueue_ns;

        // 只有当 payload 与元数据都可见后，才发布写完整的槽。
        head_.store(head + 1, std::memory_order_release);
        accepted_.fetch_add(1, std::memory_order_relaxed);

        // 发布后再读一次 consumer 游标。发布前的快照在拷贝槽期间可能已过期
        // （consumer 可能在那段时间排空旧积压）。只有发布后的观测才能确定
        // 本次 push 是否仍是第一个可能需要唤醒休眠 consumer 的未处理项。
        const auto tail_after = tail_.load(std::memory_order_acquire);

        // 峰值深度：复用上面这次 tail 读（RT 路径不再多一次原子访问）。
        // 当前深度超过已记录峰值时才写 CAS；健康稳态（深度远低于历史峰值）
        // 只有一次 relaxed load，零写。
        const auto depth = head + 1 - tail_after;
        auto observed = high_watermark_.load(std::memory_order_relaxed);
        while (depth > observed
            && !high_watermark_.compare_exchange_weak(observed, depth,
                std::memory_order_relaxed, std::memory_order_relaxed)) {
        }

        const bool should_notify = tail_after == head;
        return { true, should_notify, depth_before, static_cast<std::uint32_t>(depth) };
    }

    // Consumer 必须为 nothrow、non-blocking、non-allocating 的实时安全 callable；
    // 编译期强制 nothrow。depth_at_start 是 callback 前 tail/head 快照，包含正在交给
    // callback 处理的当前帧；tail 只会在 callback 返回后推进。
    template <typename Consumer>
    bool consume_one_timed(Consumer&& consumer) noexcept
    {
        static_assert(std::is_nothrow_invocable_v<Consumer&, const AudioFrame&, std::uint64_t,
                          std::uint32_t>,
            "AudioFrameQueue consumer must be noexcept");
        if (!valid_) {
            return false;
        }

        const std::uint64_t tail = tail_.load(std::memory_order_relaxed);
        const std::uint64_t head = head_.load(std::memory_order_acquire);
        if (tail == head) {
            return false;
        }

        const std::uint32_t index = static_cast<std::uint32_t>(tail % capacity_);
        const auto* src = storage_.data() + static_cast<std::size_t>(index) * slot_bytes_;
        const AudioFrame frame {
            .sequence = sequences_[index],
            .frame_count = frame_count_,
            .data = std::span<const std::byte>(src, slot_bytes_),
            .timestamp = timestamps_[index],
            .kind = static_cast<AudioFrameKind>(kinds_[index]),
        };

        consumer(frame, enqueue_ns_[index], static_cast<std::uint32_t>(head - tail));

        // 只有当 consumer 读完该槽后，producer 才能复用它。
        tail_.store(tail + 1, std::memory_order_release);
        consumed_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    template <typename Consumer>
    bool consume_one(Consumer&& consumer) noexcept
    {
        static_assert(std::is_nothrow_invocable_v<Consumer&, const AudioFrame&>,
            "AudioFrameQueue consumer must be noexcept");
        if (!valid_) {
            return false;
        }

        const std::uint64_t tail = tail_.load(std::memory_order_relaxed);
        const std::uint64_t head = head_.load(std::memory_order_acquire);
        if (tail == head) {
            return false;
        }

        const std::uint32_t index = static_cast<std::uint32_t>(tail % capacity_);
        const auto* src = storage_.data() + static_cast<std::size_t>(index) * slot_bytes_;
        const AudioFrame frame {
            .sequence = sequences_[index],
            .frame_count = frame_count_,
            .data = std::span<const std::byte>(src, slot_bytes_),
            .timestamp = timestamps_[index],
            .kind = static_cast<AudioFrameKind>(kinds_[index]),
        };

        consumer(frame);

        // 只有当 consumer 读完该槽后，producer 才能复用它。
        tail_.store(tail + 1, std::memory_order_release);
        consumed_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return !valid_ || head_.load(std::memory_order_acquire) == tail_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::uint32_t size_slots() const noexcept
    {
        if (!valid_) {
            return 0;
        }
        // 先读 tail 再读 head：并发下后读的 head 只可能更大（producer 前进），
        // 差值不会回绕成巨大值；反向顺序会把"陈旧 head + 新 tail"误报为满。
        const auto tail = tail_.load(std::memory_order_acquire);
        const auto head = head_.load(std::memory_order_acquire);
        if (head < tail) {
            return 0;
        }
        const auto size = head - tail;
        return size > capacity_ ? capacity_ : static_cast<std::uint32_t>(size);
    }

    [[nodiscard]] std::uint64_t accepted_frames() const noexcept
    {
        return accepted_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint64_t consumed_frames() const noexcept
    {
        return consumed_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint64_t dropped_frames() const noexcept
    {
        return dropped_.load(std::memory_order_relaxed);
    }

    // ---- 深度峰值（诊断 Gauge；与瞬时 depth 互补）----
    // depth 是"此刻"的采样：depth=0 既可能是"一直很健康"，也可能是"刚被塞满
    // 后 worker 一次性清空"。峰值把它区分开。
    //
    // 两种口径：
    //   - high_watermark_slots()：自**上次 take** 以来的单调峰值（不重置）。
    //     注意它会随 take 被截断——**不是进程终身峰值**。要终身峰值请在调用方
    //     （ServerRuntime）自己跨窗口累计：它按 reap 周期（200ms）取窗口峰值并
    //     维护终身值（snapshot.queue.high_watermark_slots /
    //     high_watermark_slots_recent）。本队列的 take 是**读者无关**的——重置
    //     发生在固定节拍上，CLI 与 GUI 同时读不会瓜分区间。
    //   - take_high_watermark_slots()：读出并重置为当前瞬时深度，得到"自上次
    //     读取以来的区间峰值"。多个读取者会瓜分区间，故只在固定节拍上调用。
    [[nodiscard]] std::uint32_t high_watermark_slots() const noexcept
    {
        return clamp_depth_slots(high_watermark_.load(std::memory_order_relaxed));
    }

    [[nodiscard]] std::uint32_t take_high_watermark_slots() noexcept
    {
        const auto current = size_slots();
        const auto previous = high_watermark_.exchange(current, std::memory_order_acq_rel);
        return clamp_depth_slots(previous);
    }

    // 饱和丢弃统一读 dropped_frames（push 满队列时递增的同一计数）。

private:
    static constexpr bool valid_dimensions(
        std::uint32_t capacity_slots,
        std::uint32_t frame_count,
        std::uint32_t frame_bytes) noexcept
    {
        if (capacity_slots == 0 || frame_count == 0 || frame_bytes == 0) {
            return false;
        }
        const auto frame_count_size = static_cast<std::size_t>(frame_count);
        if (frame_count_size > std::numeric_limits<std::size_t>::max() / frame_bytes) {
            return false;
        }
        const auto slot_bytes = frame_count_size * frame_bytes;
        return static_cast<std::size_t>(capacity_slots)
            <= std::numeric_limits<std::size_t>::max() / slot_bytes;
    }

    // 深度不可能超过容量，裁剪到 uint32（快照/显示口径）。
    [[nodiscard]] std::uint32_t clamp_depth_slots(std::uint64_t depth) const noexcept
    {
        return depth > capacity_ ? capacity_ : static_cast<std::uint32_t>(depth);
    }

    static constexpr std::size_t checked_slot_bytes(
        std::uint32_t frame_count, std::uint32_t frame_bytes) noexcept
    {
        if (frame_count == 0 || frame_bytes == 0) {
            return 0;
        }
        const auto count = static_cast<std::size_t>(frame_count);
        if (count > std::numeric_limits<std::size_t>::max() / frame_bytes) {
            return 0;
        }
        return count * frame_bytes;
    }

    const std::uint32_t capacity_;
    const std::uint32_t frame_count_;
    const std::uint32_t frame_bytes_;
    const std::size_t slot_bytes_;
    const bool valid_;

    std::vector<std::byte> storage_;
    std::vector<std::uint64_t> sequences_;
    // 入队时刻（单调时钟 ns）：只用于测量入队到 dispatcher consumer 开始处理的等待。
    std::vector<std::uint64_t> enqueue_ns_;
    std::vector<std::uint64_t> timestamps_;
    std::vector<std::uint8_t> kinds_;

    // head_/tail_ 各自独占一个缓存行，避免 producer/consumer 伪共享 —— 这份填充是**有意**的。
    // MSVC 会为每个包含本头的 TU 各报一次 C4324（"结构因对齐说明符被填充"）：那是预期噪音，
    // 就地抑制，免得它把真正需要关注的对齐/填充问题淹没。
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
    alignas(64) std::atomic<std::uint64_t> head_ { 0 }; // producer 持有
    alignas(64) std::atomic<std::uint64_t> tail_ { 0 }; // consumer 持有
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
    std::atomic<std::uint64_t> accepted_ { 0 };
    std::atomic<std::uint64_t> consumed_ { 0 };
    std::atomic<std::uint64_t> dropped_ { 0 };
    // 运行期深度峰值（slot）。**写者有两个**：producer 在 push 成功后用 CAS
    // 更新（见 push()）；take_high_watermark_slots() 还会把它 exchange 成当前
    // 深度（区间峰值的结算点，在固定节拍上调用 ⇒ 与读者无关）。CAS 循环在
    // exchange 并发发生时能自愈（CAS 失败后 observed 被刷新、循环重试），不丢值；
    // 但并发发生的那一刻，峰值可能归到**下一个**窗口（最多晚一个结算周期）。
    std::atomic<std::uint64_t> high_watermark_ { 0 };
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_QUEUE_AUDIO_FRAME_QUEUE_H
