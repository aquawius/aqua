#ifndef AQUA_AUDIO_PACKETIZER_AUDIO_PACKETIZER_H
#define AQUA_AUDIO_PACKETIZER_AUDIO_PACKETIZER_H

// AudioPacketizer：capture 侧的固定帧重切器。
//
// 实时契约：push() 只进行有界内存拷贝和用户提供的同步 sink 调用；
// 本类在构造期一次性分配 pending storage，push() 本身不分配、不加锁、不做 IO。
// sink 必须满足同样的 realtime contract。
//
// 时间戳：新代码使用 push(pcm, timestamp, sink)，timestamp 是该块首样本的
// 媒体时间（采样帧）。跨 push 的 pending 尾部继承首块的时间戳；断流后由
// CaptureTimeline 先 discard_pending() 再给新基准。旧的两参 push() 仍可用，
// 其时间戳按 sequence × frame_count 派生（与历史 RTP 口径一致）。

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

class AudioPacketizer final {
public:
    // silence_byte：静音标记帧的填充字节（PCM_U8 是 0x80，其余 0x00）。
    AudioPacketizer(std::uint32_t frame_count, std::uint32_t frame_bytes,
        std::byte silence_byte = std::byte { 0x00 });

    [[nodiscard]] static bool is_valid_config(
        std::uint32_t frame_count, std::uint32_t frame_bytes) noexcept;
    [[nodiscard]] bool valid() const noexcept;

    // pcm 必须按 sample-frame 对齐。sink 在本次调用内同步执行，frame.data
    // 仅在 sink 返回前有效。sink 不得阻塞、分配或抛异常。
    template <typename Sink>
    void push(std::span<const std::byte> pcm, Sink&& sink) noexcept
    {
        push_impl(pcm, false, 0, sink);
    }

    // timestamp = pcm 首样本的媒体时间。仅当 pending 为空时生效；pending 非空
    // 表示该块与上一块连续，时间戳由 pending 基准 + 已缓存帧数决定。
    template <typename Sink>
    void push(std::span<const std::byte> pcm, std::uint64_t timestamp, Sink&& sink) noexcept
    {
        push_impl(pcm, true, timestamp, sink);
    }
    [[nodiscard]] std::uint64_t input_blocks() const noexcept { return input_blocks_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t input_bytes() const noexcept { return input_bytes_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t frames_emitted() const noexcept { return sequence_.load(std::memory_order_relaxed); }
    // 尚未凑满一包的 pending 尾部（字节）。单线程使用（capture 线程内读写），
    // 供 RT 诊断日志回答"打包装不下剩下了多少"。
    [[nodiscard]] std::size_t pending_size() const noexcept { return pending_size_; }
    // 下一帧将使用的媒体时间戳（诊断/测试用；capture 线程内读写）。
    [[nodiscard]] std::uint64_t pending_timestamp() const noexcept { return pending_timestamp_; }
    [[nodiscard]] std::uint64_t rejected_unaligned_blocks() const noexcept
    {
        return rejected_unaligned_blocks_.load(std::memory_order_relaxed);
    }
    // 因切换而丢弃 pending 尾部的次数（诊断用：切换是否发生过半帧残留）。
    [[nodiscard]] std::uint64_t pending_discards() const noexcept
    {
        return pending_discards_.load(std::memory_order_relaxed);
    }

    // 时间线标记帧：从 timestamp 起连续交付 slots 个 F 帧静音（kind=SilenceMarker）。
    // 丢弃 pending 尾部（旧时间线的半帧作废）。返回实际交付的采样帧数。
    // 只由 CaptureTimeline 在源静默期调用。
    template <typename Sink>
    std::uint64_t emit_silence(std::uint64_t timestamp, std::uint32_t slots, Sink&& sink) noexcept
    {
        static_assert(std::is_nothrow_invocable_v<Sink&, const AudioFrame&>,
            "AudioPacketizer sink must be noexcept");
        if (!valid() || slots == 0) {
            return 0;
        }
        discard_pending();
        pending_timestamp_ = timestamp;
        for (std::uint32_t i = 0; i < slots; ++i) {
            sink(AudioFrame {
                .sequence = sequence_.load(std::memory_order_relaxed),
                .frame_count = frame_count_,
                .data = std::span<const std::byte>(silence_.data(), silence_.size()),
                .timestamp = pending_timestamp_,
                .kind = AudioFrameKind::SilenceMarker,
            });
            sequence_.fetch_add(1, std::memory_order_relaxed);
            pending_timestamp_ += frame_count_;
        }
        return static_cast<std::uint64_t>(slots) * frame_count_;
    }

    // 丢弃尚未凑满一帧的 pending 尾部，**保留 sequence 与全部计数器**。
    // 用于采集端点切换 / 真实断流：旧生产者留下的半帧不应由新数据补齐（那会让
    // 一个 AudioFrame 混合两条时间线）。仅允许在没有 capture 生产者时调用。
    // 注意与 reset() 的区别：reset() 会把 sequence 归零，只适用于全新会话，
    // **绝不能用于设备切换**（时间线不变式禁止 seq 重置）。
    void discard_pending() noexcept;

    // 全部状态归零（含 sequence）。仅用于全新会话（如会话重建），
    // 设备切换请使用 discard_pending()。仅允许在 capture producer 停止后调用。
    void reset() noexcept;

private:
    template <typename Sink>
    void push_impl(std::span<const std::byte> pcm, bool has_timestamp,
        std::uint64_t timestamp, Sink&& sink) noexcept
    {
        static_assert(std::is_nothrow_invocable_v<Sink&, const AudioFrame&>,
            "AudioPacketizer sink must be noexcept");
        if (!valid()) {
            return;
        }
        if (pcm.empty()) {
            return;
        }
        // 计数口径（有意如此，勿改顺序）：input_* 统计的是**递交进来**的量，
        // 在对齐校验**之前**计入，因此包含随后被拒的未对齐块。
        // 对账时必须与 rejected_unaligned_blocks 一起读：
        // 不能拿 input_bytes - frames_emitted * slot_bytes 推算“丢了多少”，
        // 那个差值里混着被拒块的字节。口径说明见 modules/packetizer.md。
        input_blocks_.fetch_add(1, std::memory_order_relaxed);
        input_bytes_.fetch_add(pcm.size(), std::memory_order_relaxed);
        if (pcm.size() % frame_bytes_ != 0) {
            rejected_unaligned_blocks_.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        const std::size_t chunk = pending_.size();
        // pending 为空 = 新时间线起点：显式时间戳优先，否则退回历史口径
        // sequence × F（旧的两参 push 仍可用）。
        if (pending_size_ == 0) {
            pending_timestamp_ = has_timestamp
                ? timestamp
                : sequence_.load(std::memory_order_relaxed) * frame_count_;
        }

        // 自消耗 span 游标：rest 恒为"尚未处理的尾部"，无 offset 算术。
        auto rest = pcm;

        // 循环不变量（改动前务必读懂）：进入本循环时恒有 pending_size_ < chunk。
        // 成立依据：pending_size_ 只在本循环里增长，一旦等于 chunk 就立刻 sink
        // 并归零；discard_pending()/reset() 只会把它置 0。
        // 若将来有人把 sink 挪到归零之后（或让 pending_size_ 停在 chunk 上），
        // 下面的 to_copy 会变成 0、rest 不再缩短 —— 直接死循环，且是 RT 线程。
        // chunk > 0 由 valid() 保证（pending_ 非空）。
        while (!rest.empty()) {
            const std::size_t to_copy = std::min(chunk - pending_size_, rest.size());
            std::ranges::copy(rest.first(to_copy), pending_.data() + pending_size_);
            pending_size_ += to_copy;
            rest = rest.subspan(to_copy);

            if (pending_size_ != chunk) {
                continue;
            }

            sink(AudioFrame {
                .sequence = sequence_.load(std::memory_order_relaxed),
                .frame_count = frame_count_,
                .data = std::span<const std::byte>(pending_.data(), chunk),
                .timestamp = pending_timestamp_,
            });
            sequence_.fetch_add(1, std::memory_order_relaxed);
            pending_timestamp_ += frame_count_;
            pending_size_ = 0;
        }
    }

    std::uint32_t frame_bytes_;
    std::uint32_t frame_count_;
    std::vector<std::byte> pending_;
    std::vector<std::byte> silence_;
    std::size_t pending_size_ = 0;
    std::uint64_t pending_timestamp_ = 0;
    std::atomic<std::uint64_t> sequence_ { 0 };
    std::atomic<std::uint64_t> input_blocks_ { 0 };
    std::atomic<std::uint64_t> input_bytes_ { 0 };
    std::atomic<std::uint64_t> rejected_unaligned_blocks_ { 0 };
    std::atomic<std::uint64_t> pending_discards_ { 0 };
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_PACKETIZER_AUDIO_PACKETIZER_H
