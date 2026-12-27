#include "aqua/runtime/server_runtime.h"

#include "aqua/audio/audio_block.h"
#include "aqua/audio/capture/capture_state.h"
#include "aqua/audio/capture/sample_rate_converter.h"
#include "aqua/logger/logger.h"
#include "aqua/util/steady_time.h"

#include <cstddef>
#include <cstdint>
#include <span>

// Server 音频实时链诊断开关：on_capture_block / packetizer sink / dispatcher
// 都跑在音频实时线程上，同步日志破坏 RT 契约，仅 debug 构建开启。
#ifndef AQUA_SERVER_RT_DEBUG_LOG
#define AQUA_SERVER_RT_DEBUG_LOG 0
#endif

namespace aqua::runtime {

void ServerRuntime::record_resample_progress(std::span<const std::byte> input,
    std::size_t input_frame_bytes, audio::SampleRateConverter::Progress progress) noexcept
{
    if (input_frame_bytes == 0) {
        return;
    }
    const auto expected_frames = input.size() / input_frame_bytes;
    if (progress.consumed_frames >= expected_frames) {
        return;
    }
    resample_short_consumed_.fetch_add(
        expected_frames - progress.consumed_frames, std::memory_order_relaxed);
}

void ServerRuntime::on_capture_block(const audio::AudioBlock& block) noexcept
{
    const auto state = state_.load(std::memory_order_acquire);
    // 时间线 tick 合法地没有 data（源静默）；真实块仍然必须有数据。
    const bool timeline_tick
        = has_block_flag(block.flags, audio::AudioBlockFlag::TimelineTick);
    // 块龄只统计**真实音频**：loopback 在没有应用播放时交付的是 SILENT 块，
    // 其 QPC 可能因引擎成簇唤醒而很旧（实测会出现 190ms 的均值）；把它算进
    // "采集块 → 写环"会让无播放时的账本凭空多出一段吓人的延迟。
    const bool real_audio_block
        = !timeline_tick && !has_block_flag(block.flags, audio::AudioBlockFlag::Silent);
    if ((state != RuntimeState::Starting && state != RuntimeState::Running
            && state != RuntimeState::Degraded)
        || (!timeline_tick && block.data.empty())) {
#if AQUA_SERVER_RT_DEBUG_LOG
        // 静默丢弃也要留痕：停止/切换窗口期间采集仍在交付，这段“采到了但
        // 没进网络”的时长此前完全不可见。
        log_trace_fmt("event=capture.block_dropped state={} bytes={}",
            runtime_state_name(state), block.data.size());
#endif
        return;
    }
    // 媒体环先于采集启动构建（start() 顺序保证，见启动顺序注释）。防御性空检查：
    //  engaged 标志只在采集线程启动前由控制线程写一次（线程创建 happens-before），
    //  RT 读它是普通 bool 读，无锁无分配;防未来重排 reintroduce 空 optional 解引用。
    if (!block_ring_.has_value()) {
        return;
    }

    // 真实数据到达 = 时间线已恢复。设备切换后新流的首个 block 也走这里，
    // 不必等 backend 的 Resumed 事件（旧流可能停在 quiescent，新流不会再发
    // 一次"进入"事件）。RT 线程只写原子。
    // 只有真实块才算恢复：TimelineTick 是静默期每 20ms 的心跳，恰恰代表"仍在
    // 静默"，若也清零会把 backend 刚置位的 Quiescent 立刻抹掉，quiescent 日志
    // 永远触发不了。
    if (!timeline_tick && capture_quiescent_.load(std::memory_order_relaxed)) {
        capture_quiescent_.store(false, std::memory_order_release);
    }

#if AQUA_SERVER_RT_DEBUG_LOG
    // 本回调交付字节/帧数（时间轴层只写环 + 报告跳变，打包在各流切分器）。
    const auto input_frames_before = timeline_.input_frames();
    {
        const auto bytes = block.data.size();
        const auto fb = effective_format_.frame_bytes();
        log_trace_fmt("event=capture.block bytes={} frames={} qpc_ns={}",
            bytes, fb != 0 ? bytes / fb : 0, block.qpc_ns);
    }
#endif
    // CaptureTimeline：块级 QPC 识别真实断流 → 媒体时间戳按墙钟推进；变长 block
    // 重切成定长帧。它不合成样本；TimelineTick 只把无内容墙钟段折算为媒体时钟
    // 跳变，接收端欠载由客户端 JB concealment 承担。
    // 块龄：块首样本的采集时刻。包从"被采集"到"入队"的延迟由它给出上界
    // （包首样本在块内还要再晚 offset），这是"引擎块大小"对延迟的直接贡献。
    const auto block_qpc_ns = block.qpc_ns;
    // Opus 会话下原生采集编码可能不是 s16/f32：先在采集线程做位深归一化，
    // 再按需做采样率转换；PCM 会话两者都不存在，原样直通。
    audio::AudioBlock converted = block;
    if (pcm_format_converter_ && !block.data.empty()) {
        const auto in_frame_bytes = capture_format_.frame_bytes();
        const auto out_frame_bytes = effective_format_.frame_bytes();
        if (in_frame_bytes == 0 || out_frame_bytes == 0) {
            return;
        }
        const auto capacity_frames = format_convert_scratch_.size() / out_frame_bytes;
        const auto progress = pcm_format_converter_->process(block.data,
            std::span(format_convert_scratch_).first(capacity_frames * out_frame_bytes));
        const auto expected_frames = block.data.size() / in_frame_bytes;
        if (progress.consumed_frames < expected_frames) {
            resample_short_consumed_.fetch_add(
                expected_frames - progress.consumed_frames, std::memory_order_relaxed);
        }
        if (progress.produced_frames == 0) {
            return;
        }
        if (progress.produced_frames > capacity_frames) {
            return; // 防御性：process 不会写出超过 span
        }
        converted.data = std::span<const std::byte>(format_convert_scratch_.data(),
            static_cast<std::size_t>(progress.produced_frames) * out_frame_bytes);
        converted.frames = progress.produced_frames;
    }
    // 设备采样率 ≠ 会话采样率时转换成会话率。转换在**采集线程**上做：流式、无分配
    // （输出写进启动时预留的 resample_scratch_），且时间线看到的帧数与会话率一致。
    if (resampler_ && !converted.data.empty()) {
        const auto in_frame_bytes = effective_format_.frame_bytes();
        const auto out_frame_bytes = effective_format_.frame_bytes();
        if (in_frame_bytes == 0 || out_frame_bytes == 0) {
            return;
        }
        const auto capacity_frames = resample_scratch_.size() / out_frame_bytes;
        const auto progress = resampler_->process(converted.data,
            std::span(resample_scratch_).first(capacity_frames * out_frame_bytes));
        // 输入必须被整块消费：speexdsp 在输出空间不足时会只吃一部分，
        // 剩下的会随本次回调的视图一起消失。RT 只计数，控制线程节流告警。
        record_resample_progress(converted.data, in_frame_bytes, progress);
        if (progress.produced_frames > capacity_frames) {
            // 不可能：process 不会写出超过 span。防御性。
            return;
        }
        converted.data = std::span<const std::byte>(resample_scratch_.data(),
            static_cast<std::size_t>(progress.produced_frames) * out_frame_bytes);
        converted.frames = progress.produced_frames;
        // 设备位置语义是"设备帧"，与会话帧不同；时间线不用它，清零避免误用。
        converted.device_position = 0;
        if (progress.produced_frames == 0) {
            return; // 转换器还在攒首帧
        }
    }
    // 时间轴层把真实 PCM 写进共享媒体环、把 QPC 缺口报告给环推进媒体时钟。
    // 打包/编码/发送由各流切分器在 dispatcher 里按各自帧长完成。
    timeline_.push(converted, *block_ring_);
    {
        const auto enqueue_ns = util::steady_now_ns();
        if (real_audio_block) {
            // 静默/停采后 WASAPI 可能先交出一个停采前的旧 packet，其 QPC 与
            // 当前时刻差可达数秒；把它计入块龄均值会污染很久。只在"连续
            // 真实块"之间统计：与上一个真实块的间隔超过 100ms（或带
            // DATA_DISCONTINUITY）时，本块只作为新的连续性基准，不计入。
            constexpr std::uint64_t kBlockAgeResumeGapNs = 100'000'000ULL;
            // 采集块龄的正常量级是引擎块大小（几 ms 到几十 ms）；秒级绝对不是
            // "块龄"，而是停采/唤醒留下的陈旧时间戳。超过 1s 直接丢弃，避免
            // 一个离群样本把长期均值拉成几千 ms。
            constexpr std::uint64_t kMaxPlausibleBlockAgeNs = 1'000'000'000ULL;
            const bool resumed_from_gap = last_real_block_enqueue_ns_ == 0
                || (enqueue_ns > last_real_block_enqueue_ns_
                    && enqueue_ns - last_real_block_enqueue_ns_ > kBlockAgeResumeGapNs);
            const bool discontinuity
                = has_block_flag(block.flags, audio::AudioBlockFlag::DataDiscontinuity);
            if (!resumed_from_gap && !discontinuity && block_qpc_ns != 0
                && enqueue_ns > block_qpc_ns) {
                const auto age_ns = enqueue_ns - block_qpc_ns;
                if (age_ns <= kMaxPlausibleBlockAgeNs) {
                    dispatcher_.note_block_age(age_ns);
                }
            }
            last_real_block_enqueue_ns_ = enqueue_ns;
        }
    }
    dispatcher_.publish_from_realtime(true);
#if AQUA_SERVER_RT_DEBUG_LOG
    log_trace_fmt("event=capture.written frames={} skipped_frames={}",
        timeline_.input_frames() - input_frames_before, timeline_.skipped_frames());
#endif
}

void ServerRuntime::on_capture_state(const audio::AudioCaptureStateEvent& event) noexcept
{
    // 运行在 backend 实时音频线程：只做原子写，日志/锁/分配一律禁止。
    // Quiescent 是时间线事实，不是错误——绝不能走 on_capture_event 的 Degraded 路径。
    const bool quiescent = event.state == audio::AudioCaptureState::Quiescent;
    capture_quiescent_.store(quiescent, std::memory_order_release);
    if (!quiescent) {
        capture_last_gap_frames_.store(event.gap_frames, std::memory_order_release);
    }
}

} // namespace aqua::runtime
