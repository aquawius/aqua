#ifndef AQUA_AUDIO_BUFFER_AUDIO_BLOCK_RING_H
#define AQUA_AUDIO_BUFFER_AUDIO_BLOCK_RING_H

// 共享 PCM 块环 + 源媒体时钟：一个写者（采集线程），多个读者（发送线程里的每流切分器）。
//
// 为什么需要它：打包时长按 codec 独立（PCM 1/2/2.5ms、Opus 2.5/5/10ms 可同时存在），
// 同一条采集流要服务多种周期。**帧（样本）是唯一的共同单位**，所以共享的是连续 PCM
// 帧流 + 一个以帧为单位的源媒体时钟，而不是"已按某时长切好的包"。
//
// 两套坐标，务必分清：
//   - **样本下标**（written_）：环里 PCM 的物理位置，连续递增，write() 推进。
//   - **媒体帧**（media_frame_at）：源内容位置 = 样本下标 + 该点之前的累计跳变。
//     切歌/停采丢的内容由 skip() 计入媒体时钟（不写字节）。媒体时钟锚在墙钟上，
//     是各流 seq/ts 的唯一真相;样本下标只用于定位 PCM 字节。
//
// 跳变（skip）只推进媒体时钟、不写 PCM：源丢内容时线上不发样本，接收端按 seq/ts 跳变
// 自行掩盖。各流按自己的帧长把媒体帧整除量化成 seq（余数丢弃，亚毫秒级），ts 取媒体帧。
//
// 写满后覆盖最旧 PCM。落后超过容量的读者 read() 返回 0，由调用方重新对齐。
//
// 线程契约：write()/skip() 只在采集 RT 线程;read()/media_frame_at() 只在发送侧
// （media_frame_at 生产读者仅 encode jthread;total_skipped_frames 另有 send/诊断
// 读者，relaxed 原子天然多读者安全）。write() 无锁（原子 written_）。
// skip 历史 = 定长环 + seqlock：静默期 tick 是 50Hz 常态路径，RT 写侧
// 无 mutex、无堆分配、无 O(n) 搬移;读侧（encode，非 WASAPI RT）无锁无分配，
// 直接在环上二分并复查序列号，冲突则重试。
//
// PCM payload 以 32-bit 原子字存储。读写并发时使用 relaxed 原子 load/store：
// 这消除了"memcpy 与 memcpy 撞同一块非原子内存"的 C++ 数据竞争；seqlock/floor
// 复查仍负责拒绝逻辑上的混合块。不要退回裸 memcpy。

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace aqua::audio {

class AudioBlockRing final {
public:
    AudioBlockRing(std::uint32_t bytes_per_frame, std::size_t capacity_frames);
    AudioBlockRing(const AudioBlockRing&) = delete;
    AudioBlockRing& operator=(const AudioBlockRing&) = delete;

    // 写入连续 PCM（必须整帧倍数）。写满覆盖最旧。返回写入帧数;非整帧返回 0。
    // 只推进样本下标，不触碰媒体时钟跳变。无锁。
    std::size_t write(std::span<const std::byte> bytes) noexcept;

    // 源媒体时钟跳变：源丢了 frames 帧内容（切歌缺口/静默 tick）。只推进媒体时钟，
    // 不写 PCM。在写入下一块 PCM 之前调用，跳变作用于该块及之后。采集 RT 线程调用：
    // 无锁、无堆分配、O(1)（定长环覆盖最旧）。每次调用累计计数都增长（不合并 tick）。
    void skip(std::uint64_t frames) noexcept;

    // 从样本下标 from_frame 起最多复制 out.size()/bytes_per_frame 帧。
    // 返回复制帧数;0 = 无新数据或已掉队被覆盖（调用方据 readable_from_frame 区分）。
    std::size_t read(std::uint64_t from_frame, std::span<std::byte> out) const noexcept;

    [[nodiscard]] std::uint64_t written_frames() const noexcept
    {
        return written_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t readable_from_frame() const noexcept;
    [[nodiscard]] std::size_t available(std::uint64_t from_frame) const noexcept;

    [[nodiscard]] std::size_t capacity_frames() const noexcept { return capacity_frames_; }
    [[nodiscard]] std::uint32_t bytes_per_frame() const noexcept { return bytes_per_frame_; }

    // 样本下标 → 媒体帧（= 样本下标 + 该点之前累计跳变）。各流据此推 seq/ts；
    // RTP 随机偏移不含在内，由 dispatcher 统一加一次。
    //
    // 返回 nullopt 表示该样本已落到 media 历史的 base_at 之前（通常也已被 PCM 环
    // 覆盖）：调用方必须按"重对齐"处理，不能拿猜出来的时间戳继续发包。
    [[nodiscard]] std::optional<std::uint64_t> media_frame_at(std::uint64_t sample_index) const noexcept;

    // 诊断：累计跳变帧数。
    [[nodiscard]] std::uint64_t total_skipped_frames() const noexcept;

private:
    // 跳变历史：定长环 + seqlock，构造期一次性预分配（无 RT 堆分配）。
    // 事件 = (跳变发生时的样本下标 at, 截至该点的累计跳变帧 cum)，按样本下标升序。
    //
    // 容量 >= PCM 帧容量 + 1：每个可读样本最多一条事件（同 at 的 tick 会合并），
    // 因此被 PCM 环覆盖的样本永远有精确映射，不靠 base offset 猜。base_at_/base_cum_
    // 只折叠已经低于 readable floor 的历史，供仍可读的样本使用。
    struct SkipEvent {
        std::atomic<std::uint64_t> at { 0 };
        std::atomic<std::uint64_t> cum { 0 };
    };
    // seqlock 序列号：奇 = 写入中，偶 = 稳定。写侧临界区只有几条 O(1) store。
    mutable std::atomic<std::uint64_t> skip_seq_ { 0 };
    std::unique_ptr<SkipEvent[]> skip_ring_;
    std::size_t history_capacity_ = 0;
    std::size_t history_mask_ = 0;
    // 绝对事件序号（单调不回绕）：head = 下一条写入位置，tail = 最旧保留位置。
    // 仅 RT 写者推进（seqlock 奇窗口内）;读者在 seq 校验窗口内 relaxed 读。
    std::atomic<std::uint64_t> skip_head_ { 0 };
    std::atomic<std::uint64_t> skip_tail_ { 0 };
    // base_at_ 是最早可精确映射的样本下标；base_cum_ 是它之前（含 at == base_at_）
    // 已折叠的累计跳变。只有 readable floor 之前的旧事件会折叠。
    std::atomic<std::uint64_t> base_at_ { 0 };
    std::atomic<std::uint64_t> base_cum_ { 0 };
    // 独立累计计数：每次 skip 都 fetch_add（relaxed），绝不合并/丢 tick——
    // poll_skip_markers 靠"每 tick 都涨"探测静默期同下标的连续 tick。
    // 多读者（encode + send + 诊断）relaxed load 天然安全，单调。
    std::atomic<std::uint64_t> cumulative_skip_ { 0 };

    std::uint32_t bytes_per_frame_;
    std::size_t capacity_frames_;
    // PCM 按 32-bit 原子字保存；size 向上取整，尾部 padding 不参与可见字节。
    std::unique_ptr<std::atomic<std::uint32_t>[]> buffer_;
    std::size_t buffer_bytes_ = 0;
    std::atomic<std::uint64_t> written_ { 0 };

    void copy_in(std::size_t byte_pos, const std::byte* src, std::size_t bytes) noexcept;
    void copy_out(std::size_t byte_pos, std::byte* dst, std::size_t bytes) const noexcept;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_BUFFER_AUDIO_BLOCK_RING_H
