#include "aqua/audio/playback/playout_store_stage.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace aqua::audio {

bool StorePlaybackStage::configure(PlayoutController& controller,
    const StorePlaybackConfig& config) noexcept
{
    if (config.frame_bytes == 0 || config.channels == 0) {
        return false;
    }
    controller_ = &controller;
    config_ = config;
    // 速率路径只在 f32/s16 上实现；别的编码必须退回直通，否则 s24/s32/u8 会被
    // 当成 s16 送进重采样器（整块样本被按错误宽度解释）。
    if (config_.rate_control && config_.encoding != AudioEncoding::PCM_F32LE
        && config_.encoding != AudioEncoding::PCM_S16LE) {
        config_.rate_control = false;
    }
    actuator_.set_config(config_.actuator);
    actuator_.reset();
    resampler_.reset(config_.channels);
    last_pull_ = std::chrono::steady_clock::time_point { };
    accum_ = 0.0;
    last_ratio_ = 1.0;
    was_no_content_ = false;

    // scratch 余量必须覆盖"最坏情况下的一次需求"：
    //   want ≤ k × (1 + max_ratio)，因此按 ceil(k_max × (1 + max_ratio)) + 2 帧分配。
    // 旧实现的 "+8 帧" 在 k ≥ 800 时不够（k×1.01 > k+8），会导致每拍溢出、
    // 永久退回直通——速率控制静默失效。
    const auto max_frames = static_cast<std::size_t>(config_.max_frames);
    const auto worst = static_cast<std::size_t>(
        std::ceil(static_cast<double>(max_frames) * (1.0 + config_.actuator.max_ratio))) + 2u;
    scratch_frames_ = worst;
    scratch_.assign(worst * config_.frame_bytes, std::byte { 0 });
    return true;
}

StorePlaybackResult StorePlaybackStage::passthrough(std::span<std::byte> output,
    std::uint64_t now_ns) noexcept
{
    StorePlaybackResult result;
    const auto pulled = controller_->pull(output, now_ns);
    result.frames_filled = pulled.frames_filled;
    result.silence_frames = pulled.silence_frames;
    result.missing_slots = pulled.missing_slots;
    result.marker_slots = pulled.marker_slots;
    result.late = pulled.late;
    result.out_of_window = pulled.out_of_window;
    result.plc_slots = pulled.plc_slots;
    result.fill_slots = pulled.fill_slots;
    result.plc_fail_slots = pulled.plc_fail_slots;
    result.decode_fail_slots = pulled.decode_fail_slots;
    result.reanchor = pulled.reanchor;
    result.play_age_ns = pulled.play_age_ns;
    return result;
}

StorePlaybackResult StorePlaybackStage::pull(std::span<std::byte> output,
    std::uint64_t now_ns) noexcept
{
    if (controller_ == nullptr || config_.frame_bytes == 0) {
        return { };
    }
    const auto k = static_cast<std::uint32_t>(output.size() / config_.frame_bytes);
    if (k == 0) {
        return { };
    }
    if (!config_.rate_control) {
        return passthrough(output, now_ns);
    }

    // 时间步长：第一拍用标称包时长，之后用单调时钟实测（>0 且限幅）。
    const auto now = std::chrono::steady_clock::now();
    double dt_ms = config_.packet_ms > 0.0 ? config_.packet_ms : 10.0;
    if (last_pull_ != std::chrono::steady_clock::time_point { }) {
        dt_ms = std::chrono::duration<double, std::milli>(now - last_pull_).count();
        dt_ms = std::clamp(dt_ms, 0.1, 100.0);
    }
    last_pull_ = now;

    // 用**帧**换算成 ms：不再有"序列差 × packet_ms"这种槽制中间量。
    const double lead_ms = config_.sample_rate != 0
        ? static_cast<double>(controller_->lead_frames()) * 1000.0
            / static_cast<double>(config_.sample_rate)
        : 0.0;
    // 动态设定值：跟随实测抖动，由 runtime 每 5 s 更新（这里只读）。
    const double target_ms = static_cast<double>(controller_->target_packets())
        * config_.packet_ms;
    // P0.7：无内容态（静默/抽干）喂 neutral lead(=target)，误差为 0，ratio 不被
    // lead=0 拖向 0.99。进出该态重置重采样器/预算/时钟，恢复首拍无残留样本。
    const bool no_content = controller_->no_content();
    if (no_content != was_no_content_) {
        resampler_.reset(config_.channels);
        accum_ = 0.0;
        last_pull_ = std::chrono::steady_clock::time_point { };
        was_no_content_ = no_content;
    }
    const double effective_lead_ms = no_content ? target_ms : lead_ms;
    const double ratio = actuator_.update(effective_lead_ms, target_ms, dt_ms);
    last_ratio_ = ratio;
    if (std::abs(ratio - 1.0) >= config_.actuator.max_ratio - 1e-9) {
        ++saturated_; // 顶到限幅：用于"是否靠饱和硬撑"的判据
    }

    // 平滑的源帧预算：只由 ratio 决定，不受重采样器缓冲余量影响。
    accum_ += static_cast<double>(k) * ratio;
    auto want = static_cast<std::uint32_t>(std::max(0.0, accum_));
    accum_ -= static_cast<double>(want);

    if (want > scratch_frames_) {
        // 契约违例（后端给了意外的 k，或预算异常）：退回直通，绝不扩容。
        ++overflows_;
        accum_ = 0.0;
        return passthrough(output, now_ns);
    }

    StorePlaybackResult result;
    if (want != 0) {
        const auto bytes = static_cast<std::size_t>(want) * config_.frame_bytes;
        const auto pulled = controller_->pull(
            std::span<std::byte>(scratch_.data(), bytes), now_ns);
        // 回退/正常路径都如实累计诊断：少报比崩溃更难查。
        result.silence_frames += pulled.silence_frames;
        result.missing_slots += pulled.missing_slots;
        result.marker_slots += pulled.marker_slots;
        result.late += pulled.late;
        result.out_of_window += pulled.out_of_window;
        result.plc_slots += pulled.plc_slots;
        result.fill_slots += pulled.fill_slots;
        result.plc_fail_slots += pulled.plc_fail_slots;
        result.decode_fail_slots += pulled.decode_fail_slots;
        result.reanchor = result.reanchor || pulled.reanchor;
        result.play_age_ns = pulled.play_age_ns;
        if (config_.encoding == AudioEncoding::PCM_F32LE) {
            resampler_.push_f32(
                std::span<const float>(reinterpret_cast<const float*>(scratch_.data()),
                    static_cast<std::size_t>(want) * config_.channels),
                want);
        }
        else {
            resampler_.push_s16(
                std::span<const std::int16_t>(
                    reinterpret_cast<const std::int16_t*>(scratch_.data()),
                    static_cast<std::size_t>(want) * config_.channels),
                want);
        }
    }
    if (config_.encoding == AudioEncoding::PCM_F32LE) {
        resampler_.pull_f32(
            std::span<float>(reinterpret_cast<float*>(output.data()),
                static_cast<std::size_t>(k) * config_.channels),
            k, ratio);
    }
    else {
        resampler_.pull_s16(
            std::span<std::int16_t>(reinterpret_cast<std::int16_t*>(output.data()),
                static_cast<std::size_t>(k) * config_.channels),
            k, ratio);
    }
    // 速率路径必然交付 k 帧（重采样器补齐），与上面的 passthrough 语义不同，
    // 这一点在头文件里写明。
    result.frames_filled = k;
    return result;
}

} // namespace aqua::audio
