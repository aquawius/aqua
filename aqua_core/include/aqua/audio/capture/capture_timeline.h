#ifndef AQUA_AUDIO_CAPTURE_CAPTURE_TIMELINE_H
#define AQUA_AUDIO_CAPTURE_CAPTURE_TIMELINE_H

// CaptureTimeline：采集侧的时间线规范化层（architecture.md §7 / §10）。
//
// 职责只有三件：
//   1) 把后端交付的变长真实 PCM 重切成定长 AudioFrame（复用 AudioPacketizer）；
//   2) 用块级 QPC 与墙钟对账，把"源没有产生样本"的时间**合成成静音样本**，
//      让线上永远只有一条连续的时间线；
//   3) 超过填充上限的停顿不填充、也不推进媒体时钟——停止交付，接收端按缺包
//      掩盖，恢复后靠接收端的窗口外重锚重新对齐。
//
// 三条硬规则：
//   - **正常路径不产生时间戳跳变**。短停顿（≤ max_fill_frames）用静音样本补齐；
//     长停顿让媒体时钟停在那里，下一次交付的时间戳从原处继续。
//   - **静音也是样本**。源静默（TimelineTick）按墙钟节奏合成静音帧；线上只有
//     PCM 与 Opus 两种负载，不存在"零负载标记"这种第二类形态。
//   - **填充有上限**。上限按毫秒定义（默认 50 ms），换算成帧由采样率决定；
//     填充发生在实时路径上，不能为了几秒的停顿去合成几 MB 的样本。
//
// 与 AudioPacketizer 的关系：半帧 pending 在断档处用**静音补满**（而不是丢弃），
// 这样 seq 与媒体时间都保持连续——丢半帧会造成一个亚帧级的戳跳，接收端会把它
// 误判成时间线异常。
//
// 明确不做：设备选择、格式转换、网络打包、codec。
//
// 线程契约：仅允许 capture 生产者线程调用；push() 不分配、不加锁，sink 必须是
// noexcept 的实时安全 callable（与 AudioPacketizer 相同）。

#include "aqua/audio/audio_block.h"
#include "aqua/audio/audio_format.h"
#include "aqua/audio/packetizer/audio_packetizer.h"
#include "aqua/logger/logger.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>

namespace aqua::audio {

// 采集实时线程日志（与 WASAPI 采集后端同一个开关）：CD 进度只在
// "断档/冻结/关闭" 这类低频事件打，trace 级；宏关闭时零成本。
#ifndef AQUA_SERVER_RT_DEBUG_LOG
#define AQUA_SERVER_RT_DEBUG_LOG 0
#endif

class CaptureTimeline final {
public:
    // 填充上限（毫秒）：短于它的断档用静音样本补齐，长于它的停顿冻结媒体时钟。
    // "几十毫秒"是 architecture.md §7 的量级；它同时约束断档恢复时一次性合成
    // 的样本量（实时路径上不能为几秒停顿合成几 MB）。
    static constexpr double kMaxFillMs = 50.0;

    CaptureTimeline(std::uint32_t frame_count, const AudioFormat& format,
        std::uint32_t max_fill_frames = 0)
        : format_(format)
        , frame_count_(frame_count)
        , packetizer_(frame_count, format.frame_bytes(), format.silence_byte())
        , slot_bytes_(static_cast<std::size_t>(frame_count) * format.frame_bytes())
        , max_fill_frames_(max_fill_frames != 0
                  ? max_fill_frames
                  : static_cast<std::uint32_t>(std::max(1.0,
                        static_cast<double>(format.sample_rate) * kMaxFillMs / 1000.0)))
    {
        if (slot_bytes_ != 0) {
            silence_.assign(slot_bytes_, format.silence_byte());
        }
    }

    CaptureTimeline(const CaptureTimeline&) = delete;
    CaptureTimeline& operator=(const CaptureTimeline&) = delete;

    [[nodiscard]] bool valid() const noexcept { return packetizer_.valid(); }

    // 提交一块：真实 PCM 块，或一个时间线 tick（源静默，只有 QPC）。
    // Silent / DataDiscontinuity 标志不改变时间轴：前者是真实内容（数字静音），
    // 后者是引擎提示——真正的断档由 QPC 对账发现。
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
        if (frame_bytes == 0 || format_.sample_rate == 0 || block.data.empty()
            || !valid()) {
            return;
        }
        // 未对齐块交给 packetizer 计数并拒绝；时间轴不推进（没有可信的帧数）。
        if (block.data.size() % frame_bytes != 0) {
            packetizer_.push(block.data, sink);
            return;
        }

        const auto frames = static_cast<std::uint32_t>(block.data.size() / frame_bytes);
        const bool has_qpc = block.qpc_ns != 0;
        if (has_qpc && have_last_qpc_) {
            const std::uint64_t gap_ns = block.qpc_ns > last_end_qpc_ns_
                ? block.qpc_ns - last_end_qpc_ns_
                : 0;
            if (gap_ns >= kGapThresholdNs) {
                ++discontinuities_;
                last_gap_ns_ = gap_ns;
                const auto gap_frames = frames_for_ns(gap_ns);
                if (gap_frames <= max_fill_frames_) {
                    // 短断档：补齐静音，媒体时间跟上墙钟（不制造戳跳）。
                    const auto slots = static_cast<std::uint32_t>(gap_frames / frame_count_);
#if AQUA_SERVER_RT_DEBUG_LOG
                    log_trace_fmt(
                        "CaptureTimeline gap filled: gap={:.2f}ms frames={} slots={} "
                        "cap_frames={}",
                        static_cast<double>(gap_ns) / 1e6, gap_frames, slots,
                        max_fill_frames_);
#endif
                    fill_silence(slots, sink);
                } else {
                    // 长停顿：不填充、不推进媒体时钟。半帧用静音补满以保持
                    // 序列与戳连续；随后的真实样本从原处继续。
                    ++capped_gaps_;
#if AQUA_SERVER_RT_DEBUG_LOG
                    log_debug_fmt(
                        "CaptureTimeline capped gap: gap={:.1f}ms frames={} exceeds fill cap {} "
                        "frames; media clock frozen",
                        static_cast<double>(gap_ns) / 1e6, gap_frames, max_fill_frames_);
#endif
                    complete_partial_frame(sink);
                }
            }
        }

        packetizer_.push(block.data, next_timestamp_, sink);
        next_timestamp_ += frames;

        if (has_qpc) {
            last_end_qpc_ns_ = block.qpc_ns + frames_to_ns(frames);
            have_last_qpc_ = true;
        } else {
            // 没有 QPC 就无法对账：下一次带 QPC 的块重新锚定，而不是拿陈旧
            // 终点把中间这段误算成断档（会重复计入已交付的帧）。
            have_last_qpc_ = false;
        }
    }

    // 采集端点切换 / 显式断点：旧生产者的半帧用静音补满（保持时间线连续），
    // 并解除墙钟锚点——新设备的首块重新锚定，不把它算成一次网络断档。
    // 仅允许在没有 capture 生产者时调用。
    template <typename Sink>
    void close_stream(Sink&& sink) noexcept
    {
#if AQUA_SERVER_RT_DEBUG_LOG
        if (const auto pending = packetizer_.pending_size(); pending != 0) {
            log_debug_fmt("CaptureTimeline close: padding {} pending bytes with silence",
                pending);
        }
#endif
        complete_partial_frame(sink);
        have_last_qpc_ = false;
        last_end_qpc_ns_ = 0;
    }

    // 全新会话：序列号与时间轴一起归零（设备切换禁止调用）。
    void reset() noexcept
    {
        packetizer_.reset();
        next_timestamp_ = 0;
        last_end_qpc_ns_ = 0;
        have_last_qpc_ = false;
        discontinuities_ = 0;
        last_gap_ns_ = 0;
        silence_ticks_ = 0;
        silence_slots_ = 0;
        capped_gaps_ = 0;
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
    // 真实断档次数（QPC 对账发现的空洞）。
    [[nodiscard]] std::uint64_t discontinuities() const noexcept { return discontinuities_; }
    [[nodiscard]] std::uint64_t last_gap_ns() const noexcept { return last_gap_ns_; }
    // 超过填充上限、被冻结（不推进媒体时钟）的断档次数。
    [[nodiscard]] std::uint64_t capped_gaps() const noexcept { return capped_gaps_; }
    // 静音填充：tick 数与此期间合成的静音帧数（诊断 / 验收用）。
    [[nodiscard]] std::uint64_t silence_ticks() const noexcept { return silence_ticks_; }
    [[nodiscard]] std::uint64_t silence_slots() const noexcept { return silence_slots_; }
    [[nodiscard]] std::uint32_t max_fill_frames() const noexcept { return max_fill_frames_; }

private:
    // 1ms：QPC 是设备时间（100ns 粒度），健康流相邻块的 QPC 差应当恰好等于上一块
    // 的时长；任何更大的空洞都意味着真实样本缺失。取 1ms 只为了吸收整数 ns 的舍入。
    static constexpr std::uint64_t kGapThresholdNs = 1'000'000;

    template <typename Sink>
    void push_tick(std::uint64_t qpc_ns, Sink&& sink) noexcept
    {
        if (qpc_ns == 0 || !have_last_qpc_ || format_.sample_rate == 0 || frame_count_ == 0
            || !valid()) {
            return;
        }
        const std::uint64_t gap_ns = qpc_ns > last_end_qpc_ns_ ? qpc_ns - last_end_qpc_ns_ : 0;
        const auto due = frames_for_ns(gap_ns);
        const auto slots = static_cast<std::uint32_t>(due / frame_count_);
        if (slots == 0) {
            return; // 不足一帧：anchor 不动，余数留作欠账
        }
        fill_silence(slots, sink);
        // anchor 推进到"已表达"的媒体时间；不足一帧的余数留作欠账。
        const std::uint64_t expressed = static_cast<std::uint64_t>(slots) * frame_count_;
        last_end_qpc_ns_ += frames_to_ns(expressed);
        ++silence_ticks_;
        silence_slots_ += slots;
    }

    // 从"下一个待交付的整帧"起合成 slots 个静音帧（普通音频帧，不是标记）。
    // 调用前先把半帧补满静音，保证帧边界与时间戳连续。
    template <typename Sink>
    void fill_silence(std::uint32_t slots, Sink&& sink) noexcept
    {
        if (slots == 0 || silence_.empty()) {
            return;
        }
        complete_partial_frame(sink);
        for (std::uint32_t i = 0; i < slots; ++i) {
            packetizer_.push(std::span<const std::byte>(silence_), next_timestamp_, sink);
            next_timestamp_ += frame_count_;
        }
    }

    // 用静音把 pending 半帧补满。时间线连续性的关键：不能丢弃它——丢掉会让
    // 下一个帧的时间戳比上一帧结尾多出 pending 的那几帧，形成一次亚帧戳跳。
    template <typename Sink>
    void complete_partial_frame(Sink&& sink) noexcept
    {
        const auto pending = packetizer_.pending_size();
        if (pending == 0 || silence_.empty() || pending >= silence_.size()) {
            return;
        }
        const auto need = silence_.size() - pending;
        packetizer_.push(std::span<const std::byte>(silence_).first(need), sink);
        // 补齐的样本属于 pending 所属的那个帧：next_timestamp_ 只差这几帧到帧尾。
        const auto frame_bytes = format_.frame_bytes();
        if (frame_bytes != 0) {
            next_timestamp_ += need / frame_bytes;
        }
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
    std::uint32_t frame_count_ = 0;
    AudioPacketizer packetizer_;
    std::vector<std::byte> silence_;
    std::size_t slot_bytes_ = 0;
    std::uint32_t max_fill_frames_ = 0;
    std::uint64_t next_timestamp_ = 0;
    std::uint64_t last_end_qpc_ns_ = 0;
    bool have_last_qpc_ = false;
    std::uint64_t discontinuities_ = 0;
    std::uint64_t last_gap_ns_ = 0;
    std::uint64_t silence_ticks_ = 0;
    std::uint64_t silence_slots_ = 0;
    std::uint64_t capped_gaps_ = 0;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_CAPTURE_CAPTURE_TIMELINE_H
