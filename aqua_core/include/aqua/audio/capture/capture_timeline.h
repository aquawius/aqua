#ifndef AQUA_AUDIO_CAPTURE_CAPTURE_TIMELINE_H
#define AQUA_AUDIO_CAPTURE_CAPTURE_TIMELINE_H

// CaptureTimeline：采集侧的时间线规范化层（doc/server_audio_path.md §3）。
//
// 职责（重构后只做三件）：
//   1) 用块级 QPC 与墙钟对账，发现源丢内容的缺口（切歌 ~9ms/次、停采）;
//   2) 把真实 PCM 原样写进共享媒体环（sink.write），**不打包、不合成静音**;
//   3) 把缺口以帧为单位报告给媒体环（sink.skip），由环推进源媒体时钟。
//
// 第一性原理：**源媒体时钟 = 样本数 + 跳过的丢失内容**，锚在墙钟上。打包是各流自己的
// 事（StreamPacketizer 按各自帧长从环里切，PCM 1/2/2.5ms、Opus 2.5/5/10ms 并存），
// 时间轴层不关心包边界，只关心"源内容到哪了"。切歌丢的内容必须跳（不跳就累积两耳
// 偏移）;停采期间 tick 按墙钟推进媒体时钟、不写 PCM（线上安静，省带宽）。
//
// 掩盖完全在 playback：接收端把跳过的槽自行掩盖（PLC→静音）。capture 不造一个假样本。
//
// Sink 契约：媒体环（AudioBlockRing）实现 write(span) 与 skip(frames)，均 noexcept、
// 采集线程调用。write 无锁;skip 无锁无分配（定长环 + seqlock）——静默期 tick 是
// 50Hz 常态路径，不是罕见事件。
//
// 线程契约：push 仅 capture 生产者线程（RT）;close_stream/reset 仅控制线程且必须
// 在 capture stop（join RT）之后。诊断 getter 任意线程可调：计数器为 relaxed 原子，
// 逐字段近似读（server_diagnostics_snapshot.h 契约），RT 写不受诊断读阻塞。

#include "aqua/audio/audio_block.h"
#include "aqua/config/capture_config.h"
#include "aqua/audio/audio_format.h"
#include "aqua/logger/logger.h"
#include "aqua/util/steady_time.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <span>
#include <type_traits>

namespace aqua::audio {

#ifndef AQUA_SERVER_RT_DEBUG_LOG
#define AQUA_SERVER_RT_DEBUG_LOG 0
#endif

class CaptureTimeline final {
public:
    explicit CaptureTimeline(const AudioFormat& format)
        : format_(format)
    {
    }

    CaptureTimeline(const CaptureTimeline&) = delete;
    CaptureTimeline& operator=(const CaptureTimeline&) = delete;

    [[nodiscard]] bool valid() const noexcept
    {
        return format_.sample_rate != 0 && format_.frame_bytes() != 0;
    }

    // 提交一块：真实 PCM（写环 + 报告缺口）或源静默 tick（只报告缺口）。
    template <typename Sink>
    void push(const AudioBlock& block, Sink& sink) noexcept
    {
        static_assert(noexcept(std::declval<Sink&>().write(std::declval<std::span<const std::byte>>())),
            "media sink write must be noexcept");
        static_assert(noexcept(std::declval<Sink&>().skip(std::declval<std::uint64_t>())),
            "media sink skip must be noexcept");

        if (has_block_flag(block.flags, AudioBlockFlag::TimelineTick)) {
            push_tick(block.qpc_ns, sink);
            return;
        }
        if (!valid() || block.data.empty()) {
            return;
        }
        const auto frame_bytes = format_.frame_bytes();
        if (block.data.size() % frame_bytes != 0) {
            rejected_unaligned_blocks_.fetch_add(1, std::memory_order_relaxed);
            return; // 未对齐块：无可信帧数，丢弃
        }
        const auto frames = static_cast<std::uint32_t>(block.data.size() / frame_bytes);

        // QPC 缺口 = 源丢的内容量。跳变报告给环（帧精度），各流再按自己帧长量化。
        // TIMESTAMP_ERROR 的样本仍有效，但 QPC 不可信：不能据此判缺口。
        const bool timestamp_error = has_block_flag(block.flags, AudioBlockFlag::TimestampError);
        if (!timestamp_error && block.qpc_ns != 0 && have_last_qpc_) {
            const std::uint64_t gap_ns = block.qpc_ns > last_end_qpc_ns_
                ? block.qpc_ns - last_end_qpc_ns_
                : 0;
            if (gap_ns >= kGapThresholdNs) {
                discontinuities_.fetch_add(1, std::memory_order_relaxed);
                last_gap_ns_.store(gap_ns, std::memory_order_relaxed);
                const auto capped = gap_ns < kMaxSkipNs ? gap_ns : kMaxSkipNs;
                const auto skip_frames = frames_for_ns(capped);
                if (skip_frames != 0) {
                    sink.skip(skip_frames);
                    skipped_gaps_.fetch_add(1, std::memory_order_relaxed);
                    skipped_frames_.fetch_add(skip_frames, std::memory_order_relaxed);
#if AQUA_SERVER_RT_DEBUG_LOG
                    log_debug_fmt("event=capture.discontinuity reason=timeline_gap gap_ms={:.2f} skipped_frames={}",
                        static_cast<double>(gap_ns) / 1e6, skip_frames);
#endif
                }
            }
        }

        // 真实样本原样入环（不打包、不合成）。
        sink.write(block.data);
        input_blocks_.fetch_add(1, std::memory_order_relaxed);
        input_frames_.fetch_add(frames, std::memory_order_relaxed);

        if (timestamp_error) {
            // 无效时间戳期间按 nominal 帧时长延续锚点，下一有效块不会把这段
            // 已交付样本误算成源缺口；若真实断档同时发生，本层选择不猜、不跳。
            if (have_last_qpc_) {
                last_end_qpc_ns_ = util::saturating_add_u64(last_end_qpc_ns_, frames_to_ns(frames));
            }
        } else if (block.qpc_ns != 0) {
            last_end_qpc_ns_ = util::saturating_add_u64(block.qpc_ns, frames_to_ns(frames));
            have_last_qpc_ = true;
        }
    }

    // 设备切换：解除墙钟锚点，新设备首块重新锚定（不算停采）。环里的残帧由各流
    // 切分器自行处理，时间轴层无 pending。仅允许在没有 capture 生产者时调用。
    void close_stream() noexcept
    {
        have_last_qpc_ = false;
        last_end_qpc_ns_ = 0;
    }

    void reset() noexcept
    {
        last_end_qpc_ns_ = 0;
        have_last_qpc_ = false;
        discontinuities_.store(0, std::memory_order_relaxed);
        last_gap_ns_.store(0, std::memory_order_relaxed);
        skip_ticks_.store(0, std::memory_order_relaxed);
        skipped_gaps_.store(0, std::memory_order_relaxed);
        skipped_frames_.store(0, std::memory_order_relaxed);
        input_blocks_.store(0, std::memory_order_relaxed);
        input_frames_.store(0, std::memory_order_relaxed);
        rejected_unaligned_blocks_.store(0, std::memory_order_relaxed);
    }

    // ---- 诊断（任意线程;relaxed 逐字段近似读，精确累计语义不变）----
    [[nodiscard]] std::uint64_t discontinuities() const noexcept
    {
        return discontinuities_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t last_gap_ns() const noexcept
    {
        return last_gap_ns_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t skipped_gaps() const noexcept
    {
        return skipped_gaps_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t skip_ticks() const noexcept
    {
        return skip_ticks_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t skipped_frames() const noexcept
    {
        return skipped_frames_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t input_blocks() const noexcept
    {
        return input_blocks_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t input_frames() const noexcept
    {
        return input_frames_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t rejected_unaligned_blocks() const noexcept
    {
        return rejected_unaligned_blocks_.load(std::memory_order_relaxed);
    }

private:
    // 1ms：吸收 QPC 整数 ns 舍入;更大的空洞才是真丢内容。
    static constexpr std::uint64_t kGapThresholdNs = config::CAPTURE_GAP_THRESHOLD_NS;
    // 单次跳变上限（1s）：防病态 QPC（启动锚点伪影）巨跳;更长停采由 tick 逐拍表达。
    static constexpr std::uint64_t kMaxSkipNs = config::CAPTURE_MAX_SKIP_NS;

    // 源静默 tick：按墙钟缺口推进媒体时钟，不写 PCM。锚点只推进"已表达"的整帧媒体
    // 时间，亚帧余数留作欠账（下一 tick 补足）。
    template <typename Sink>
    void push_tick(std::uint64_t qpc_ns, Sink& sink) noexcept
    {
        if (qpc_ns == 0 || !have_last_qpc_ || !valid()) {
            return;
        }
        const std::uint64_t gap_ns = qpc_ns > last_end_qpc_ns_ ? qpc_ns - last_end_qpc_ns_ : 0;
        const auto frames = frames_for_ns(gap_ns);
        if (frames == 0) {
            return;
        }
        sink.skip(frames);
        last_end_qpc_ns_ = util::saturating_add_u64(last_end_qpc_ns_, frames_to_ns(frames));
        last_gap_ns_.store(gap_ns, std::memory_order_relaxed);
        skip_ticks_.fetch_add(1, std::memory_order_relaxed);
        skipped_frames_.fetch_add(frames, std::memory_order_relaxed);
#if AQUA_SERVER_RT_DEBUG_LOG
        log_debug_fmt("event=capture.quiescent reason=timeline_gap gap_ms={:.2f} skipped_frames={}",
            static_cast<double>(gap_ns) / 1e6, frames);
#endif
    }

    [[nodiscard]] std::uint64_t frames_for_ns(std::uint64_t ns) const noexcept
    {
        return static_cast<std::uint64_t>(std::llround(
            static_cast<double>(ns) * static_cast<double>(format_.sample_rate) / 1'000'000'000.0));
    }
    [[nodiscard]] std::uint64_t frames_to_ns(std::uint64_t frames) const noexcept
    {
        return static_cast<std::uint64_t>(
            static_cast<double>(frames) * 1'000'000'000.0 / static_cast<double>(format_.sample_rate));
    }

    AudioFormat format_;
    // RT 私有墙钟锚点：仅 capture 生产者线程读写（push/push_tick）。唯一跨线程写是
    // close_stream（控制线程，在 capture stop join RT 之后，happens-before 已保证），
    // 无诊断读者，保持普通成员。
    std::uint64_t last_end_qpc_ns_ = 0;
    bool have_last_qpc_ = false;
    // 诊断计数器：capture RT 写（relaxed fetch_add/store），诊断线程读
    // （relaxed load）。lifecycle_mutex_ 只挡 start/stop/switch，RT push 不拿它，
    // 原子化后 RT 写与诊断读之间不再有数据竞争。
    std::atomic<std::uint64_t> discontinuities_ { 0 };
    std::atomic<std::uint64_t> last_gap_ns_ { 0 };
    std::atomic<std::uint64_t> skip_ticks_ { 0 };
    std::atomic<std::uint64_t> skipped_gaps_ { 0 };
    std::atomic<std::uint64_t> skipped_frames_ { 0 };
    std::atomic<std::uint64_t> input_blocks_ { 0 };
    std::atomic<std::uint64_t> input_frames_ { 0 };
    std::atomic<std::uint64_t> rejected_unaligned_blocks_ { 0 };
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_CAPTURE_CAPTURE_TIMELINE_H