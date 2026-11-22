#ifndef AQUA_AUDIO_BUFFER_ENCODED_FRAME_QUEUE_H
#define AQUA_AUDIO_BUFFER_ENCODED_FRAME_QUEUE_H

// 固定容量 SPSC **编码帧**交接队列：编码线程 -> 发送线程。
//
// payload 变长（PCM 定长 / Opus 变长），每槽记实际字节数。槽按 max_payload_bytes
// 定长分配（构造期一次），push 只拷贝实际 payload。
//
// 解耦架构里这是编码级与发送级之间的唯一交接：编码线程数据驱动地切帧+编码+push，
// 发送线程节拍驱动地 consume+分片+发送。Opus 编码再慢也只阻塞编码线程，不拖发送节拍。
//
// 实时契约：容量/存储构造期分配;producer 只做原子 load/store + 有界 memcpy;
// 满队列丢最新帧;push 无互斥/堆分配。队列深度不引入额外延迟——发送时刻由发送线程的
// pacing 决定，队列只是预编码帧等候发车。

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>

namespace aqua::audio {

struct EncodedFrame {
    std::uint64_t sequence = 0;   // 帧序号（媒体时钟量化，供发送侧锚 wire seq）
    std::uint32_t timestamp = 0;  // 媒体帧（含跳变;发送侧加 RTP offset）
    std::span<const std::byte> payload; // 编码后字节（仅 consume 回调内有效）
    // 时钟 marker：零负载，timestamp 携带源媒体时钟位置。发送侧据此发 PT=98
    // 注解包而非音频。marker 与音频共用队列以保证"跳变注解先于其后音频"的顺序。
    bool clock_marker = false;
};

class EncodedFrameQueue final {
public:
    EncodedFrameQueue(std::uint32_t capacity_slots, std::uint32_t max_payload_bytes)
        : capacity_(capacity_slots)
        , max_payload_(max_payload_bytes)
        , valid_(capacity_slots != 0 && max_payload_bytes != 0)
        , storage_(valid_ ? static_cast<std::size_t>(capacity_slots) * max_payload_bytes : 0)
        , sequences_(valid_ ? capacity_slots : 0, 0)
        , timestamps_(valid_ ? capacity_slots : 0, 0)
        , payload_sizes_(valid_ ? capacity_slots : 0, 0)
        , markers_(valid_ ? capacity_slots : 0, 0)
    {
    }

    EncodedFrameQueue(const EncodedFrameQueue&) = delete;
    EncodedFrameQueue& operator=(const EncodedFrameQueue&) = delete;

    [[nodiscard]] bool valid() const noexcept { return valid_; }
    [[nodiscard]] std::uint32_t capacity_slots() const noexcept { return capacity_; }

    // 编码线程调用。满队列丢最新帧（返回 false）。payload 超过 max_payload 拒收。
    // clock_marker=true 时入队一个零负载时钟注解（payload 必须为空）。
    bool push(std::uint64_t sequence, std::uint32_t timestamp,
        std::span<const std::byte> payload, bool clock_marker = false) noexcept
    {
        if (!valid_ || payload.size() > max_payload_) {
            return false;
        }
        const std::uint64_t head = head_.load(std::memory_order_relaxed);
        const std::uint64_t tail = tail_.load(std::memory_order_acquire);
        if (head - tail >= capacity_) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const auto index = static_cast<std::uint32_t>(head % capacity_);
        auto* dst = storage_.data() + static_cast<std::size_t>(index) * max_payload_;
        std::copy_n(payload.data(), payload.size(), dst);
        sequences_[index] = sequence;
        timestamps_[index] = timestamp;
        payload_sizes_[index] = static_cast<std::uint32_t>(payload.size());
        markers_[index] = clock_marker ? 1 : 0;
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    // 发送线程调用。consumer 必须 noexcept、非阻塞、不分配。回调内 payload 有效，
    // 回调返回后槽才可被 producer 复用。
    template <typename Consumer>
    bool consume_one(Consumer&& consumer) noexcept
    {
        static_assert(std::is_nothrow_invocable_v<Consumer&, const EncodedFrame&>,
            "EncodedFrameQueue consumer must be noexcept");
        if (!valid_) {
            return false;
        }
        const std::uint64_t tail = tail_.load(std::memory_order_relaxed);
        const std::uint64_t head = head_.load(std::memory_order_acquire);
        if (tail == head) {
            return false;
        }
        const auto index = static_cast<std::uint32_t>(tail % capacity_);
        const auto* src = storage_.data() + static_cast<std::size_t>(index) * max_payload_;
        const EncodedFrame frame {
            .sequence = sequences_[index],
            .timestamp = timestamps_[index],
            .payload = std::span<const std::byte>(src, payload_sizes_[index]),
            .clock_marker = markers_[index] != 0,
        };
        consumer(frame);
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool empty() const noexcept
    {
        return !valid_ || head_.load(std::memory_order_acquire) == tail_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t dropped_frames() const noexcept
    {
        return dropped_.load(std::memory_order_relaxed);
    }

private:
    const std::uint32_t capacity_;
    const std::uint32_t max_payload_;
    const bool valid_;
    std::vector<std::byte> storage_;
    std::vector<std::uint64_t> sequences_;
    std::vector<std::uint32_t> timestamps_;
    std::vector<std::uint32_t> payload_sizes_;
    std::vector<std::uint8_t> markers_;

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324)
#endif
    alignas(64) std::atomic<std::uint64_t> head_ { 0 };
    alignas(64) std::atomic<std::uint64_t> tail_ { 0 };
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
    std::atomic<std::uint64_t> dropped_ { 0 };
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_BUFFER_ENCODED_FRAME_QUEUE_H