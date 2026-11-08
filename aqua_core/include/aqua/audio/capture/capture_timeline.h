#ifndef AQUA_AUDIO_CAPTURE_CAPTURE_TIMELINE_H
#define AQUA_AUDIO_CAPTURE_CAPTURE_TIMELINE_H

// CaptureTimeline：采集侧的时间线规范化层。
//
// 职责只有两件：
//   1) 根据块级 QPC 识别真实断流，在恢复时把媒体时间戳按墙钟欠账推进；
//   2) 把后端交付的变长真实 PCM 重切成定长 AudioFrame（复用 AudioPacketizer）。
//
// 源静默（S6）：backend 每隔一个超时周期发一个 TimelineTick（无样本、只有 QPC）。
// 时间线把它翻译成"若干个 F 帧的时间线标记"——媒体时间按墙钟前进，sequence 连续，
// 于是接收端可以"写静音并推进播放头"，而不是把它当成欠载去掩盖。
// 静默开始时**不补发**"还没被发现"的那段（接收端当时已经自己输出了静音），
// 那段用一次媒体时间跳变表达，避免在客户端制造一段重复的静音 lead。
//
// 明确不做：合成样本（静音/PLC）、设备选择、格式转换、网络打包、codec。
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
        , frame_count_(frame_count)
        , packetizer_(frame_count, format.frame_bytes(), format.silence_byte())
    {
    }

    CaptureTimeline(const CaptureTimeline&) = delete;
    CaptureTimeline& operator=(const CaptureTimeline&) = delete;

    [[nodiscard]] bool valid() const noexcept { return packetizer_.valid(); }

    // 提交一块：真实 PCM 块，或一个时间线 tick（源静默）。
    // DataDiscontinuity / Silent 标志不改变时间轴：前者是引擎的提示，后者是
    // 真实内容（数字静音），二者都应作为普通样本交付。
    template <typename Sink>
    void push(const AudioBlock& block, Sink&& sink) noexcept
    {
        static_assert(std::is_nothrow_invocable_v<Sink&, const AudioFrame&>,
            "CaptureTimeline sink must be noexcept");

        if (has_block_flag(block.flags, AudioBlockFlag::TimelineTick)) {
            push_tick(block.qpc_ns, sink);
            return;
        }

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
            // 刚从静默期回来：那段时间的欠账必须精确表达（tick 边界上的余数
            // 可能小于 1ms 的 gap 阈值，用阈值判会丢掉几帧媒体时间）。
            if (gap_ns >= kGapThresholdNs || silence_episode_) {
                next_timestamp_ += frames_for_ns(gap_ns);
                // 半个 pending 帧属于旧时间线，不能与新块的样本拼成一帧。
                packetizer_.discard_pending();
                if (gap_ns >= kGapThresholdNs) {
                    ++discontinuities_;
                    last_gap_ns_ = gap_ns;
                }
            }
        }
        silence_episode_ = false;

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
        silence_episode_ = false;
        silence_ticks_ = 0;
        silence_slots_ = 0;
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
    // 源静默：tick 数与此期间交付的静音槽数（诊断 / 验收用）。
    [[nodiscard]] std::uint64_t silence_ticks() const noexcept { return silence_ticks_; }
    [[nodiscard]] std::uint64_t silence_slots() const noexcept { return silence_slots_; }

private:
    // 1ms：QPC 是设备时间（100ns 粒度），健康流相邻块的 QPC 差应当恰好等于上一块
    // 的时长；任何更大的空洞都意味着真实样本缺失。取 1ms 只为了吸收整数 ns 的
    // 舍入，而不是把"小断流"当抖动放过去。
    static constexpr std::uint64_t kGapThresholdNs = 1'000'000;

    template <typename Sink>
    void push_tick(std::uint64_t qpc_ns, Sink&& sink) noexcept
    {
        if (qpc_ns == 0 || !have_last_qpc_ || format_.sample_rate == 0 || frame_count_ == 0) {
            return;
        }
        const std::uint64_t gap_ns = qpc_ns > last_end_qpc_ns_ ? qpc_ns - last_end_qpc_ns_ : 0;
        const std::uint64_t due = frames_for_ns(gap_ns);
        if (due < frame_count_) {
            return; // 不足一帧：anchor 不动，余数留作欠账
        }

        std::uint64_t slots = due / frame_count_;
        std::uint64_t skip_frames = 0;
        if (!silence_episode_) {
            // 第一个 tick：due 里的前 (slots-1) 个槽属于"静默尚未被发现"的那段，
            // 接收端当时已经自己输出了静音。不再补发，用一次媒体时间跳变表达。
            silence_episode_ = true;
            skip_frames = (slots - 1) * frame_count_;
            slots = 1;
        }

        // 静默从"下一个待交付样本"的媒体时间开始（掉队的半帧就此作废）。
        const std::uint64_t base = next_timestamp_ + skip_frames;
        const std::uint64_t emitted = packetizer_.emit_silence(base,
            static_cast<std::uint32_t>(slots), sink);
        next_timestamp_ = packetizer_.pending_timestamp();

        // anchor 推进到"已表达"的媒体时间；不足一帧的余数留作欠账。
        const std::uint64_t expressed = skip_frames + emitted;
        const std::uint64_t remainder = due > expressed ? due - expressed : 0;
        last_end_qpc_ns_ = qpc_ns - frames_to_ns(remainder);

        ++silence_ticks_;
        silence_slots_ += slots;
    }

    [[nodiscard]] std::uint64_t frames_for_ns(std::uint64_t ns) const noexcept
    {
        return static_cast<std::uint64_t>(
            std::llround(static_cast<double>(ns) * static_cast<double>(format_.sample_rate) / 1'000'000'000.0));
    }

    [[nodiscard]] std::uint64_t frames_to_ns(std::uint64_t frames) const noexcept
    {
        return static_cast<std::uint64_t>(
            static_cast<double>(frames) * 1'000'000'000.0 / static_cast<double>(format_.sample_rate));
    }

    AudioFormat format_;
    std::uint32_t frame_count_ = 0;
    AudioPacketizer packetizer_;
    std::uint64_t next_timestamp_ = 0;
    std::uint64_t last_end_qpc_ns_ = 0;
    bool have_last_qpc_ = false;
    bool silence_episode_ = false;
    std::uint64_t discontinuities_ = 0;
    std::uint64_t last_gap_ns_ = 0;
    std::uint64_t silence_ticks_ = 0;
    std::uint64_t silence_slots_ = 0;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_CAPTURE_CAPTURE_TIMELINE_H
