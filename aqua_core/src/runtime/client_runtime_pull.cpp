#include "aqua/runtime/client_runtime.h"

#include "aqua/logger/logger.h"
#include "aqua/util/steady_time.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

#ifndef AQUA_CLIENT_RT_DEBUG_LOG
#define AQUA_CLIENT_RT_DEBUG_LOG 0
#endif

namespace aqua::runtime {

// 端到端延迟（客户端侧）累加：1ms 桶直方图 + 原子计数，RT 路径上无分配、无锁、无排序。
void ClientRuntime::accumulate_playout_age(std::uint64_t age_ns) noexcept
{
    if (age_ns == 0) {
        return;
    }
    age_sum_ns_.fetch_add(age_ns, std::memory_order_relaxed);
    age_count_.fetch_add(1, std::memory_order_relaxed);
    std::uint64_t previous = age_max_ns_.load(std::memory_order_relaxed);
    while (age_ns > previous
        && !age_max_ns_.compare_exchange_weak(previous, age_ns,
            std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
    const auto bucket_ms = static_cast<std::size_t>(
        std::min<std::uint64_t>(age_ns / 1000000u, kAgeBuckets - 1));
    age_hist_[bucket_ms].fetch_add(1, std::memory_order_relaxed);
}

// p99：从直方图读（诊断线程 1Hz 调用）。桶宽 1ms，返回桶中值。
double ClientRuntime::playout_age_p99_ms() const noexcept
{
    const auto total = age_count_.load(std::memory_order_relaxed);
    if (total == 0) {
        return 0.0;
    }
    const auto target = std::max<std::uint64_t>(1, (total * 99 + 99) / 100);
    std::uint64_t cumulative = 0;
    for (std::size_t i = 0; i < kAgeBuckets; ++i) {
        cumulative += age_hist_[i].load(std::memory_order_relaxed);
        if (cumulative >= target) {
            return static_cast<double>(i) + 0.5;
        }
    }
    return static_cast<double>(kAgeBuckets - 1);
}

std::uint32_t ClientRuntime::pull_playback(std::span<std::byte> output) noexcept
{
    // Identity remains a direct playout pull into the backend-owned buffer.
    // The mapped case performs one same-callback pull into bounded preallocated
    // session scratch, then copies samples into the endpoint channel geometry.
    if (playback_format_stage_.identity()) {
        return pull_session_playback(output);
    }

    const auto endpoint_frame_bytes = playback_format_stage_.endpoint_frame_bytes();
    if (endpoint_frame_bytes == 0 || output.size() % endpoint_frame_bytes != 0) {
        playback_format_stage_.fill_endpoint_silence(output);
        playback_format_overflow_.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const auto frames = output.size() / endpoint_frame_bytes;
    auto session_output = playback_format_stage_.session_buffer(frames);
    if (session_output.empty() && frames != 0) {
        playback_format_stage_.fill_endpoint_silence(output);
        playback_format_overflow_.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    const auto filled = pull_session_playback(session_output);
    if (!playback_format_stage_.map_mono_to_stereo(session_output, output, frames)) {
        playback_format_stage_.fill_endpoint_silence(output);
        playback_format_overflow_.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    return filled;
}

std::uint32_t ClientRuntime::pull_session_playback(std::span<std::byte> output) noexcept
{
    // 几何地板的权威观测：本次 callback 实际请求的帧数（backend 决定，可能
    // 大于 start 时的请求值）。relaxed 原子缓存，控制线程据此校正策略下限。
    if (frame_bytes_ != 0) {
        last_callback_frames_.store(
            static_cast<std::uint32_t>(output.size() / frame_bytes_),
            std::memory_order_relaxed);
    }
    if (playout_controller_ == nullptr || frame_bytes_ == 0) {
        std::fill(output.begin(), output.end(),
            connect_result_.audio_format.silence_byte());
        return 0;
    }
    // 取帧 / 解码 / 掩盖 / 速率修正全部在 StorePlaybackStage 内（可单测）。
    const auto result = store_stage_.pull(output, util::steady_now_ns());
    psv_missing_.fetch_add(result.missing_slots, std::memory_order_relaxed);
    psv_marker_.fetch_add(result.marker_slots, std::memory_order_relaxed);
    psv_late_.fetch_add(result.late, std::memory_order_relaxed);
    psv_oow_.fetch_add(result.out_of_window, std::memory_order_relaxed);
    psv_plc_.fetch_add(result.plc_slots, std::memory_order_relaxed);
    psv_fill_.fetch_add(result.fill_slots, std::memory_order_relaxed);
    psv_plc_fail_.fetch_add(result.plc_fail_slots, std::memory_order_relaxed);
    psv_decode_fail_.fetch_add(result.decode_fail_slots, std::memory_order_relaxed);
    if (result.reanchor) {
        // 重锚 = 可闻的时间线断点。RT 线程日志，必须与其它 RT 行同门控。
#if AQUA_CLIENT_RT_DEBUG_LOG
        log_warn_fmt("event=client.reanchor reason={} epoch={} play_slot={} lead_slots={} target_slots={}",
            audio::playout_reanchor_reason_name(playout_controller_->last_reanchor_reason()),
            playout_controller_->epoch(), playout_controller_->play_sequence(),
            playout_controller_->lead_slots(), playout_controller_->target_slots());
#endif
    }
    accumulate_playout_age(result.play_age_ns);
    playback_pull_calls_.fetch_add(1, std::memory_order_relaxed);
    playback_pull_frames_.fetch_add(result.frames_filled, std::memory_order_relaxed);
    playback_pull_silence_frames_.fetch_add(result.silence_frames, std::memory_order_relaxed);
#if AQUA_CLIENT_RT_DEBUG_LOG
    log_trace_fmt("event=client.playback_pull req_frames={} filled_frames={} silence_frames={} lead_slots={} target_slots={}",
        output.size() / frame_bytes_, result.frames_filled, result.silence_frames,
        playout_controller_->lead_slots(), playout_controller_->target_slots());
#endif
    return result.frames_filled;
}

} // namespace aqua::runtime
