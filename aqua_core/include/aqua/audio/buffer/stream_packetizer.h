#ifndef AQUA_AUDIO_BUFFER_STREAM_PACKETIZER_H
#define AQUA_AUDIO_BUFFER_STREAM_PACKETIZER_H

// 每流一个的切分器：从共享的 PCM 块环里，按**自己这条流的帧长**切帧。
//
// 为什么不是全局 packetizer：打包时长按 codec 独立（PCM 2 ms、Opus 10 ms 可以同时存在），
// 而采集只产生一条连续 PCM 流。每条流按自己的周期从同一条流里取帧，帧边界互不相干。
//
// 单位：帧（一帧 = channels 个样本）。游标是**绝对帧下标**，与 AudioBlockRing 同一坐标系，
// 媒体时间戳由 ring.media_frame_at(first_frame) 得到（含源跳变）。

#include "aqua/audio/buffer/audio_block_ring.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace aqua::audio {

class StreamPacketizer final {
public:
    struct FrameSlice {
        std::uint64_t first_frame = 0; // 绝对帧下标（媒体时间戳 = ring.media_frame_at(this)）
        std::uint32_t frame_count = 0;
    };

    StreamPacketizer(std::uint32_t frame_count, std::uint32_t bytes_per_frame);

    // 切出下一帧写入 out（容量必须 >= frame_count × bytes_per_frame）。
    // 数据不足返回 nullopt（等下一拍）。
    //
    // 掉队处理：如果游标已经落后到被环覆盖，**跳到最旧可读帧**并记一次 resync，
    // 而不是永远卡在那里。这对应"这条流的消费者没能跟上采集"的实际情况。
    std::optional<FrameSlice> next(const AudioBlockRing& ring, std::span<std::byte> out) noexcept;

    // 重新对齐到绝对帧下标（建流/重连时用）。
    void reset(std::uint64_t from_frame) noexcept
    {
        cursor_.store(from_frame, std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint64_t cursor() const noexcept
    {
        return cursor_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint32_t frame_count() const noexcept { return frame_count_; }
    [[nodiscard]] std::uint32_t bytes_per_frame() const noexcept { return bytes_per_frame_; }
    // 诊断计数是**原子**的：编码线程写，诊断线程读（take_diagnostics_snapshot）。
    // 普通 uint64 在这里是数据竞争，哪怕 x64 上读不出撕裂值。
    [[nodiscard]] std::uint64_t resyncs() const noexcept
    {
        return resyncs_.load(std::memory_order_relaxed);
    }
    // 因掉队被跳过的帧数（诊断：持续增长说明这条流的发送跟不上）。
    [[nodiscard]] std::uint64_t skipped_frames() const noexcept
    {
        return skipped_frames_.load(std::memory_order_relaxed);
    }

private:
    std::uint32_t frame_count_;
    std::uint32_t bytes_per_frame_;
    // 几何非法（0 帧或 0 字节）时**不要**偷偷当成 1：那会变成"每包 1 帧"，
    // 在 44.1k 上就是 4.4 万包/秒——一件听起来像"能跑"的故障。
    // 非法几何时 next() 恒返回 nullopt，调用方看得到"取不到帧"。
    bool valid_geometry_ = true;
    // 编码线程写、诊断/拓扑重建跨线程读，原子避免数据竞争。
    std::atomic<std::uint64_t> cursor_ { 0 };
    std::atomic<std::uint64_t> resyncs_ { 0 };
    std::atomic<std::uint64_t> skipped_frames_ { 0 };
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_BUFFER_STREAM_PACKETIZER_H
