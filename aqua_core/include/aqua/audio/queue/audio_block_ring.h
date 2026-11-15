#ifndef AQUA_AUDIO_QUEUE_AUDIO_BLOCK_RING_H
#define AQUA_AUDIO_QUEUE_AUDIO_BLOCK_RING_H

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
// 线程契约：write()/skip() 只在采集线程;read()/media_frame_at() 只在发送侧。
// write() 无锁（原子 written_）;skip() 与 media_frame_at() 共用一把历史锁——skip 罕见
// （切歌/停采），media_frame_at 每包一次但只是短二分，争用极小。

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace aqua::audio {

// 一次源媒体时钟跳变的事件视图：源在 sample_index 处跳过了 frames 帧内容（不写 PCM）。
// media_frame 是跳变后的媒体帧位置（= sample_index + 截至该点的累计跳变），即下游
// 时钟 marker 该携带的 ts。读者增量消费这些事件，就能把"源确切跳了多少"显式带上 wire，
// 而不必让接收端看着 seq 窟窿去猜跳变还是丢包。
struct RingSkipEvent {
    std::uint64_t sample_index = 0; // 跳变发生处的样本下标（环坐标）
    std::uint64_t frames = 0; // 这一次跳变跳过的帧数（非累计）
    std::uint64_t media_frame = 0; // 跳变后的媒体帧位置
};

class AudioBlockRing final {
public:
    AudioBlockRing(std::uint32_t bytes_per_frame, std::size_t capacity_frames);

    // 写入连续 PCM（必须整帧倍数）。写满覆盖最旧。返回写入帧数;非整帧返回 0。
    // 只推进样本下标，不触碰媒体时钟跳变。无锁。
    std::size_t write(std::span<const std::byte> bytes) noexcept;

    // 源媒体时钟跳变：源丢了 frames 帧内容（切歌/停采）。只推进媒体时钟，不写 PCM。
    // 在写入下一块 PCM 之前调用，跳变作用于该块及之后。采集线程调用（罕见）。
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
    [[nodiscard]] std::uint64_t media_frame_at(std::uint64_t sample_index) const noexcept;

    // 增量读取跳变事件：把样本下标**严格大于** after_sample_index 的跳变按升序写入
    // 调用方提供的 out（无分配），返回写入条数（≤ out.size()）。读者以最后一条的
    // sample_index 作为下次的 after，即可不重不漏地消费。out 为空返回 0。
    // 跳变历史裁剪到最近 kMaxSkipHistory 条，早于窗口的event不可得（正常读者游标
    // 始终落在环窗口内，远新于裁剪边界）。发送侧线程调用，与 media_frame_at 共用历史锁。
    std::size_t read_skip_events(std::uint64_t after_sample_index,
        std::span<RingSkipEvent> out) const noexcept;

    // 诊断：累计跳变帧数。
    [[nodiscard]] std::uint64_t total_skipped_frames() const noexcept;

private:
    // 跳变历史：(跳变发生时的样本下标, 截至该点的累计跳变帧)。按样本下标升序。
    // 裁剪到最近 kMaxSkipHistory 条;base_offset_ 记住被裁掉部分的累计值，供早于
    // 首条历史的下标兜底（正常读者游标始终落在环窗口内，远新于被裁历史）。
    static constexpr std::size_t kMaxSkipHistory = 1024;
    mutable std::mutex skip_mutex_;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> skip_history_;
    std::uint64_t base_offset_ = 0;
    std::uint64_t cumulative_skip_ = 0;

    std::uint32_t bytes_per_frame_;
    std::size_t capacity_frames_;
    std::vector<std::byte> buffer_;
    std::atomic<std::uint64_t> written_ { 0 };
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_QUEUE_AUDIO_BLOCK_RING_H