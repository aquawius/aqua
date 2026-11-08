#ifndef AQUA_AUDIO_CAPTURE_CAPTURE_TIMELINE_H
#define AQUA_AUDIO_CAPTURE_CAPTURE_TIMELINE_H

// CaptureTimeline：采集侧的时间线规范化层。
//
// 职责只有两件：
//   1) 根据块级 QPC 识别真实断流，在恢复时把媒体时间戳按墙钟欠账推进；
//   2) 把后端交付的变长真实 PCM 重切成定长 AudioFrame（复用 AudioPacketizer）。
//
// 明确不做：合成样本（静音/PLC）、设备选择、格式转换、网络打包、codec。
// 它是 backend 与 encoder/transport 之间唯一的"时间轴负责人"：
//   - backend 只报告真实数据与 QPC；
//   - 接收端欠载由 JitterBuffer concealment 负责；
//   - 源停顿表达为"sequence 连续 + timestamp 跳变"，不额外发假包。
//
// 线程契约：仅允许 capture 生产者线程调用；push() 不分配、不加锁，sink 必须是
// noexcept 的实时安全 callable（与 AudioPacketizer 相同）。

#include "aqua/audio/audio_block.h"
#include "aqua/audio/audio_format.h"
#include "aqua/audio/packetizer/audio_packetizer.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace aqua::audio {

class CaptureTimeline final {
public:
    CaptureTimeline(std::uint32_t frame_count, const AudioFormat& format)
        : format_(format)
        , packetizer_(frame_count, format.frame_bytes())
    {
    }

    CaptureTimeline(const CaptureTimeline&) = delete;
    CaptureTimeline& operator=(const CaptureTimeline&) = delete;

    [[nodiscard]] bool valid() const noexcept { return packetizer_.valid(); }

    // 提交一块真实 PCM。sink 收到带媒体时间戳的定长帧。
    // DataDiscontinuity / Silent 标志不改变时间轴：前者是引擎的提示，后者是
    // 真实内容（数字静音），二者都应作为普通样本交付。
    template <typename Sink>
    void push(const AudioBlock& block, Sink&& sink) noexcept
    {
        static_assert(std::is_nothrow_invocable_v<Sink&, const AudioFrame&>,
            "CaptureTimeline sink must be noexcept");

        const auto frame_bytes = format_.frame_bytes();
        if (frame_bytes == 0 || format_.sample_rate == 0 || block.data.empty()) {
            return;
        }
        // 未对齐块交给 packetizer 计数并拒绝；时间轴不推进（没有可信的帧数）。
        if (block.data.size() % frame_bytes != 0) {
            packetizer_.push(block.data, sink);
            return;
        }

        const auto frames = static_cast<std::uint32_t>(block.data.size() / frame_bytes);

        // 真实断流：块首 QPC 与"上一块最后样本的 QPC"之间出现了超出量化误差的
        // 空洞。媒体时间必须跟着墙钟走，否则接收端 estimator 会把这段到达间隔
        // 误当成网络抖动（transit 台阶）。
        const bool has_qpc = block.qpc_ns != 0;
        if (has_qpc && have_last_qpc_) {
            const std::uint64_t gap_ns = block.qpc_ns > last_end_qpc_ns_
                ? block.qpc_ns - last_end_qpc_ns_
                : 0;
            if (gap_ns >= kGapThresholdNs) {
                next_timestamp_ += frames_for_ns(gap_ns);
                // 半个 pending 帧属于旧时间线，不能与新块的样本拼成一帧。
                packetizer_.discard_pending();
                ++discontinuities_;
                last_gap_ns_ = gap_ns;
            }
        }

        packetizer_.push(block.data, next_timestamp_, sink);
        next_timestamp_ += frames;

        if (has_qpc) {
            last_end_qpc_ns_ = block.qpc_ns + frames_to_ns(frames);
            have_last_qpc_ = true;
        } else {
            // 中间块没有 QPC：无法判断下一段的真实缺口。重新锚定，而不是拿
            // 陈旧终点把中间这段误算成 gap（会重复计入已发出的帧）。
            have_last_qpc_ = false;
        }
    }

    // 采集端点切换 / 显式断点：丢弃半帧尾部。媒体时间戳由下一次 push 重建。
    void discard_pending() noexcept { packetizer_.discard_pending(); }

    // 全新会话：序列号与时间轴一起归零（设备切换禁止调用）。
    void reset() noexcept
    {
        packetizer_.reset();
        next_timestamp_ = 0;
        last_end_qpc_ns_ = 0;
        have_last_qpc_ = false;
        discontinuities_ = 0;
        last_gap_ns_ = 0;
    }

    // ---- 委托给 packetizer 的诊断口径 ----
    [[nodiscard]] std::uint64_t input_blocks() const noexcept { return packetizer_.input_blocks(); }
    [[nodiscard]] std::uint64_t input_bytes() const noexcept { return packetizer_.input_bytes(); }
    [[nodiscard]] std::uint64_t frames_emitted() const noexcept { return packetizer_.frames_emitted(); }
    [[nodiscard]] std::size_t pending_size() const noexcept { return packetizer_.pending_size(); }
    [[nodiscard]] std::uint64_t rejected_unaligned_blocks() const noexcept
    {
        return packetizer_.rejected_unaligned_blocks();
    }
    [[nodiscard]] std::uint64_t pending_discards() const noexcept { return packetizer_.pending_discards(); }
    [[nodiscard]] std::uint64_t pending_timestamp() const noexcept { return packetizer_.pending_timestamp(); }

    // ---- 时间线诊断 ----
    [[nodiscard]] std::uint64_t next_timestamp() const noexcept { return next_timestamp_; }
    [[nodiscard]] std::uint64_t discontinuities() const noexcept { return discontinuities_; }
    [[nodiscard]] std::uint64_t last_gap_ns() const noexcept { return last_gap_ns_; }

private:
    // 1ms：QPC 是设备时间（100ns 粒度），健康流相邻块的 QPC 差应当恰好等于上一块
    // 的时长；任何更大的空洞都意味着真实样本缺失。取 1ms 只为了吸收整数 ns 的
    // 舍入，而不是把"小断流"当抖动放过去。
    static constexpr std::uint64_t kGapThresholdNs = 1'000'000;

    [[nodiscard]] std::uint64_t frames_for_ns(std::uint64_t ns) const noexcept
    {
        return static_cast<std::uint64_t>(
            std::llround(static_cast<double>(ns) * static_cast<double>(format_.sample_rate) / 1'000'000'000.0));
    }

    [[nodiscard]] std::uint64_t frames_to_ns(std::uint32_t frames) const noexcept
    {
        return static_cast<std::uint64_t>(
            static_cast<double>(frames) * 1'000'000'000.0 / static_cast<double>(format_.sample_rate));
    }

    AudioFormat format_;
    AudioPacketizer packetizer_;
    std::uint64_t next_timestamp_ = 0;
    std::uint64_t last_end_qpc_ns_ = 0;
    bool have_last_qpc_ = false;
    std::uint64_t discontinuities_ = 0;
    std::uint64_t last_gap_ns_ = 0;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_CAPTURE_CAPTURE_TIMELINE_H
