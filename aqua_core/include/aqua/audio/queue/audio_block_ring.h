#ifndef AQUA_AUDIO_QUEUE_AUDIO_BLOCK_RING_H
#define AQUA_AUDIO_QUEUE_AUDIO_BLOCK_RING_H

// 共享 PCM 块环：一个写者（采集线程），多个读者（发送线程里的每流切分器）。
//
// 为什么需要它：打包时长按 codec 独立之后，同一条采集流要同时服务 2 ms（PCM）和
// 5 ms（Opus）两种周期。帧大小因流而异，**帧是唯一的共同单位**，所以共享的东西必须是
// 连续的 PCM 帧流，而不是"已经按某个时长切好的包"。
//
// 单位约定（与五平面一致）：
//   - 内部按**帧**计数（一帧 = channels 个样本，字节数 = bytes_per_frame）；
//   - 绝对帧下标（从 0 起单调递增，64 位）是媒体时间的真相：timestamp = base + index；
//   - ms、槽都是派生量，不在这个类型里出现。
//
// 写满后覆盖最旧数据。落后超过容量的读者不会读到撕裂数据：read() 返回 0，由调用方
// 当作"这个读者掉队了"处理（丢弃并重新对齐），而不是假装读到了旧数据。
//
// 线程契约：write() 只在采集线程调用；read() 只在发送侧调用。写者与读者之间靠
// written_ 的 release/acquire 同步，读者之间不并发（同一个 worker 线程）。

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace aqua::audio {

class AudioBlockRing final {
public:
    // capacity_frames 决定"最慢的读者最多能落后多少帧"。内存与容忍度的取舍点：
    // 48 kHz 立体声 f32 下 240 帧 = 1920 B，所以 200 ms 缓冲 ≈ 38 KB。
    AudioBlockRing(std::uint32_t bytes_per_frame, std::size_t capacity_frames);

    // 写入连续 PCM（必须是整帧的倍数）。写满后覆盖最旧数据。
    // 返回写入的帧数；bytes 不是整帧倍数时返回 0（不做半帧写入）。
    std::size_t write(std::span<const std::byte> bytes) noexcept;

    // 从绝对帧下标 from_frame 起，最多复制 out.size()/bytes_per_frame 帧。
    // 返回复制的帧数；0 = 没有新数据，**或** from_frame 已落后到被覆盖
    // （调用方据 readable_from_frame() 区分：前者等下一拍，后者要重新对齐）。
    std::size_t read(std::uint64_t from_frame, std::span<std::byte> out) const noexcept;

    // 已写入的绝对帧数（单调）。读者据此判断"够不够切一帧"。
    [[nodiscard]] std::uint64_t written_frames() const noexcept
    {
        return written_.load(std::memory_order_acquire);
    }
    // 仍可安全读取的最旧绝对帧下标；小于它的读者已经掉队。
    [[nodiscard]] std::uint64_t readable_from_frame() const noexcept;
    // 从 from_frame 起可读的帧数（0 表示掉队或没有新数据）。
    [[nodiscard]] std::size_t available(std::uint64_t from_frame) const noexcept;

    [[nodiscard]] std::size_t capacity_frames() const noexcept { return capacity_frames_; }
    [[nodiscard]] std::uint32_t bytes_per_frame() const noexcept { return bytes_per_frame_; }

    // 媒体时间基准：绝对帧 0 对应的 RTP timestamp，由采集侧启动时设定一次。
    void set_timestamp_base(std::uint32_t timestamp) noexcept { timestamp_base_ = timestamp; }
    [[nodiscard]] std::uint32_t timestamp_of(std::uint64_t frame_index) const noexcept
    {
        return timestamp_base_ + static_cast<std::uint32_t>(frame_index);
    }

    // 被覆盖而丢弃的帧数（写者视角的累计）：> 0 说明至少有一个读者没跟上。
    [[nodiscard]] std::uint64_t overwritten_frames() const noexcept
    {
        return overwritten_.load(std::memory_order_relaxed);
    }

private:
    std::uint32_t bytes_per_frame_;
    std::size_t capacity_frames_;
    std::vector<std::byte> buffer_;
    std::atomic<std::uint64_t> written_ { 0 };
    std::atomic<std::uint64_t> overwritten_ { 0 };
    std::uint32_t timestamp_base_ { 0 };
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_QUEUE_AUDIO_BLOCK_RING_H
