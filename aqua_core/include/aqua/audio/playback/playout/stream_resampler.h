#ifndef AQUA_AUDIO_PLAYBACK_PLAYOUT_STREAM_RESAMPLER_H
#define AQUA_AUDIO_PLAYBACK_PLAYOUT_STREAM_RESAMPLER_H

// StreamResampler：流式分数重采样器（Catmull-Rom 三次插值），供 RateActuator 使用。
//
// 为什么在 playout/ 而不在 audio/format/：它做的是**变速**（±0.5% 播放速率修正，
// 输出采样率不变），和 SampleRateConverter 做的**换率**（SpeexDSP，44.1k↔48k）是两件
// 事；后者在采集侧与两端共用，前者只有播放速率链用。名字相近但归属与消费者都不同。
//
// 为什么是三次插值而不是 WSOLA / 相位声码器：修正量本来就在 ±0.5% 量级，听感上等价于
// 一个缓慢移动的分数延迟；三次插值在 ±1% 内足以保持 ~-60dB 的带内失真，CPU 是每输出
// 帧 4 次乘加。WSOLA 是为"整段变速不变调"设计的，CPU 高、音乐上有金属感。
//
// 为什么是流式：一次 pull 只拿 k 帧（7ms），重采样必须跨 pull 保持相位与 3 帧历史，
// 否则每个 pull 边界都会产生一个不连续点——那比跳槽还糟。
//
// 用法（调用方负责"拉多少源帧"）：
//     const auto want = resampler.frames_needed(k, ratio);
//     jb.pull(scratch.subspan(0, want * frame_bytes));
//     resampler.push(scratch, want);
//     resampler.pull(output, k, ratio);
// `frames_needed` 会扣掉缓冲里还没消费的帧，所以多推/少推一帧都会在下一拍自动纠正，
// 不会积累成系统性漂移。
//
// 线程契约：只在 pull（消费）线程使用；不持锁。
// configure() 在控制线程按最坏界一次性预分配内部缓冲；此后
// reset() 保留 capacity，push/pull 在 RT 上**永不分配**——需求超出预分配容量
// 属配置错误，push 丢弃 / pull_s16 兜底静音并计 capacity_overflows()，绝不扩容。
// 未 configure 的实例（旧用法/单测直构）保留按需扩容的 legacy 行为。

#include "aqua/audio/audio_format.h"

#include <atomic>
#include <cstdint>
#include <span>
#include <vector>

namespace aqua::audio {

class StreamResampler final {
public:
    // 单次 pull 的输出帧数上限（一次 playback callback 的帧数远小于它）。
    static constexpr std::uint32_t kMaxFramesPerProcess = 8192;

    StreamResampler() = default;

    // 控制线程调用。按最坏界 ceil(max_frames×(1+max_ratio))+margin
    // 一次性 reserve buffer_/float_scratch_（margin 覆盖 3 帧历史/前瞻 + 预算余量）。
    // max_frames=0 退回 kMaxFramesPerProcess 上界。内部先 reset(channels)。
    // 此后 RT 路径永不 resize 扩容；设备切换重新 configure 只增 capacity（控制线程）。
    void configure(std::uint32_t channels, std::uint32_t max_frames, double max_ratio) noexcept;

    // 初始化声道数。采样率只用于诊断，不参与计算（比例是相对的）。
    // clear() 保留 capacity：configure 过的实例 reset 后仍不分配。
    void reset(std::uint32_t channels) noexcept;
    void reset() noexcept;

    void push_f32(std::span<const float> in, std::uint32_t frames) noexcept;
    void push_s16(std::span<const std::int16_t> in, std::uint32_t frames) noexcept;
    // 任意 PCM 编码的字节流推入/拉出（内部统一转 float 做三次插值）。
    void push_pcm(std::span<const std::byte> in, std::uint32_t frames,
        AudioEncoding encoding) noexcept;

    // 产出 out_frames 帧（交错）。ratio = 播放速度倍率（>1 = 播快 = 每输出帧消耗更多源帧）。
    // speed==1.0 且 head 为整数时直拷 p1；仍保留 1 帧群延迟、3 帧历史/前瞻检查
    // 和原 compact/尾帧状态机。非单位比例（包括 1.0003）始终走 cubic 分数路径。
    void pull_f32(std::span<float> out, std::uint32_t out_frames, double ratio) noexcept;
    void pull_s16(std::span<std::int16_t> out, std::uint32_t out_frames, double ratio) noexcept;
    void pull_pcm(std::span<std::byte> out, std::uint32_t out_frames, double ratio,
        AudioEncoding encoding) noexcept;

    // 为了产出 out_frames 帧，还需要多少源帧（已扣除缓冲区里尚未消费的部分）。
    [[nodiscard]] std::uint32_t frames_needed(std::uint32_t out_frames, double ratio) const noexcept;

    [[nodiscard]] std::uint32_t channels() const noexcept { return channels_; }
    [[nodiscard]] std::uint32_t buffered_frames() const noexcept { return size_; }
    // 预分配容量不足导致的 RT 兜底次数（push 丢弃 / pull_s16 静音）。
    // 正常配置下恒为 0；非 0 = 几何/配置错误，诊断用（pull RT 写、任意线程读，
    // 与诊断计数器同口径 relaxed 原子，避免跨线程数据竞争）。
    [[nodiscard]] std::uint64_t capacity_overflows() const noexcept
    {
        return capacity_overflows_.load(std::memory_order_relaxed);
    }

private:
    [[nodiscard]] std::uint32_t usable_frames() const noexcept;
    void compact() noexcept;

    std::vector<float> buffer_; // 交错，单声道则以帧为单位
    std::vector<float> float_scratch_; // pull_s16 的中间缓冲（避免每次分配）
    std::uint32_t channels_ = 0;
    std::uint32_t size_ = 0; // 有效帧数
    double head_ = 0.0; // 读取位置（帧，含小数）
    bool primed_ = false;
    // configure() 置位后 RT 路径永不扩容（容量不足 → 兜底 + 计数）。
    bool preallocated_ = false;
    std::atomic<std::uint64_t> capacity_overflows_ { 0 };
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_PLAYBACK_PLAYOUT_STREAM_RESAMPLER_H
