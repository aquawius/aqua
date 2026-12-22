#include "aqua/audio/playback/playout/playout_store_stage.h"
#include "aqua/audio/playback/playout/playout_controller.h"
#include "audio/format/pcm_sample_codec.h"
#include "aqua/util/steady_time.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace aqua::audio {

namespace {

// Recover 状态 → 速率环控制动作（一拍内 {PI,Drop,hold} 最多一个）。
    [[nodiscard]] RateLoopState rate_loop_state_for(PlayoutState s) noexcept
    {
        switch (s) {
        case PlayoutState::Starved:
        case PlayoutState::Prebuffer:
        case PlayoutState::SourceSilence:
            return RateLoopState::Freeze; // hold/ratchet：冻结 ewma/I，ratio 保持
        case PlayoutState::DropToTarget:
        case PlayoutState::Resync:
            return RateLoopState::Reset; // 落点/reset：I=0、ratio=1、ewma 重播种为 T
        case PlayoutState::Content:
        case PlayoutState::Conceal:
        default:
            return RateLoopState::Normal; // PI 正常收敛
        }
    }

} // namespace

bool StorePlaybackStage::configure(PlayoutController& controller,
    const StorePlaybackConfig& config) noexcept
{
    if (config.frame_bytes == 0 || config.channels == 0
        || config.max_frames > StreamResampler::kMaxFramesPerProcess) {
        return false;
    }
    if (static_cast<std::uint64_t>(pcm_bytes_per_sample(config.encoding)) * config.channels
        != config.frame_bytes) {
        return false;
    }
    controller_ = &controller;
    config_ = config;
    actuator_.set_config(config_.actuator);
    actuator_.reset();
    // configure 期（控制线程）按最坏界预分配重采样器内部缓冲，
    // RT 路径（push/pull、no_content 切换的 reset）此后永不分配。内部含 reset。
    resampler_.configure(config_.channels, config_.max_frames, config_.actuator.max_ratio);
    last_pull_ns_ = 0;
    last_dt_ms_ = 0.0;
    accum_ = 0.0;
    last_ratio_.store(1.0, std::memory_order_relaxed);
    diag_bl_ewma_.store(0.0, std::memory_order_relaxed);
    diag_integral_.store(0.0, std::memory_order_relaxed);
    rate_state_.store(static_cast<std::uint8_t>(RateLoopState::Normal),
        std::memory_order_relaxed);
    rate_saturated_.store(false, std::memory_order_relaxed);
    was_no_content_ = false;

    // scratch 余量必须覆盖"最坏情况下的一次需求"：
    //   want ≤ k × (1 + max_ratio)，因此按 ceil(k_max × (1 + max_ratio)) + 2 帧分配。
    // 旧实现的 "+8 帧" 在 k ≥ 800 时不够（k×1.01 > k+8），会导致每拍溢出、
    // 永久退回直通——速率控制静默失效。
    const auto max_frames = static_cast<std::size_t>(config_.max_frames);
    const auto worst = static_cast<std::size_t>(
                           std::ceil(static_cast<double>(max_frames) * (1.0 + config_.actuator.max_ratio)))
        + 2u;
    scratch_frames_ = worst;
    scratch_.assign(worst * config_.frame_bytes, std::byte { 0 });
    return true;
}

StorePlaybackResult StorePlaybackStage::passthrough(std::span<std::byte> output,
    std::uint64_t now_ns, bool feed_bl, RateLoopState loop_state) noexcept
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

    // 直通路径也必须喂高水位判据。`bl_ewma` 原本只由速率环维护，于是
    // `--disable-rate-control`、s24/s32/u8 会话（setup 强制关环）以及单拍帧数
    // 超过重采样器上限的设备上它恒为 0，`high_water` 判据静默失效——而那是
    // 唯一常规的硬着陆（DropToTarget）触发源。这里用同一个滤波器（同一 τ、
    // 同一份 ewma 状态）只跑滤波，不改 ratio/积分器。
    // feed_bl=false：溢出拍速率环已喂过本拍（update + note_bl_ewma），再喂会把
    // τ 施加两次、高水位判据系统性过阻尼。
    if (feed_bl && config_.sample_rate != 0) {
        const std::uint64_t now = now_ns != 0 ? now_ns : util::steady_now_ns();
        double dt_ms = config_.packet_ms > 0.0 ? config_.packet_ms : 10.0;
        if (last_pull_ns_ != 0 && now > last_pull_ns_) {
            dt_ms = std::clamp(static_cast<double>(now - last_pull_ns_) / 1e6, 0.1, 100.0);
        }
        last_pull_ns_ = now;
        const double lead_ms = static_cast<double>(controller_->lead_frames()) * 1000.0
            / static_cast<double>(config_.sample_rate);
        actuator_.observe_bl(lead_ms, dt_ms, loop_state);
        controller_->note_bl_ewma_ms(actuator_.bl_ewma());
        diag_bl_ewma_.store(actuator_.bl_ewma(), std::memory_order_relaxed);
    }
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
    if (!config_.rate_control || k > StreamResampler::kMaxFramesPerProcess) {
        // 重采样器单拍上限之外的 runtime callback 直接走 controller 直通；
        // 否则 resampler 会静默截断尾部，而 stage 仍报告满帧。
        // 本路径速率环不跑：高水位 EWMA 由 passthrough 喂（门控口径与速率环一致）。
        const auto loop_state = controller_->no_content() ? RateLoopState::Freeze
                                                          : rate_loop_state_for(controller_->state());
        return passthrough(output, now_ns, true, loop_state);
    }

    // 时间步长与 controller 同时钟域（传入 now_ns）：第一拍/重置拍用标称包时长，
    // 之后用虚拟钟实测（>0 且限幅）。now_ns==0 退 steady（兼容不传时钟的旧调用）。
    std::uint64_t now = now_ns;
    if (now == 0) {
        // util::steady_now_ns 内部已 duration_cast<nanoseconds>：MSVC steady_clock
        // period 是 100ns，裸 .count() 与 ns 混用会差 100×。
        now = util::steady_now_ns();
    }
    double dt_ms = config_.packet_ms > 0.0 ? config_.packet_ms : 10.0;
    if (last_pull_ns_ != 0 && now > last_pull_ns_) {
        dt_ms = static_cast<double>(now - last_pull_ns_) / 1e6;
        dt_ms = std::clamp(dt_ms, 0.1, 100.0);
    }
    last_pull_ns_ = now;
    last_dt_ms_ = dt_ms;

    // 用**帧**换算成 ms：不再有"序列差 × packet_ms"这种槽制中间量。
    const double lead_ms = config_.sample_rate != 0
        ? static_cast<double>(controller_->lead_frames()) * 1000.0
            / static_cast<double>(config_.sample_rate)
        : 0.0;
    // 动态设定值：跟随实测抖动，由 runtime 每 5 s 更新（这里只读）。
    const double target_ms = static_cast<double>(controller_->target_slots())
        * config_.packet_ms;
    // 无内容态（静默/抽干）进出重置重采样器/预算/时钟，恢复首拍无残留样本。
    const bool no_content = controller_->no_content();
    if (no_content != was_no_content_) {
        resampler_.reset(config_.channels);
        accum_ = 0.0;
        last_pull_ns_ = 0;
        was_no_content_ = no_content;
    }
    // u64 门控：u64 走 PI + 漂移前馈 + state 门控；u16 退回纯 P + neutral lead
    // （七条冻结边界不动，FF 不接 u16——u16 无 exact media）。has_u64_media 是动态标志
    // （首个 u64 push 置位），故每拍判定，不能在 configure 时静态门控。
    double ratio;
    RateLoopState loop_state = RateLoopState::Normal;
    if (controller_->has_u64_media()) {
        // no_content（lead==0/未开播）冻结 ewma/I，不喂 target（修正 3：避免静默结束
        // 首拍 ewma 是"假 T"导致 PI 反向修正）；否则按 Recover 状态映射控制动作。
        loop_state = no_content ? RateLoopState::Freeze
                                : rate_loop_state_for(controller_->state());
        // 漂移前馈：source_drift() invalid→0；u64 权限是 ±300ppm，避免异常估计顶死。
        const double ff_limit = config_.actuator.max_ratio_u64;
        const double drift_ff = std::clamp(controller_->source_drift(),
            -ff_limit, ff_limit);
        ratio = actuator_.update(lead_ms, target_ms, dt_ms, drift_ff, loop_state);
    } else {
        const double effective_lead_ms = no_content ? target_ms : lead_ms;
        ratio = actuator_.update(effective_lead_ms, target_ms, dt_ms);
    }
    // 把速率环滤波后水位喂给 pull 高水位判据（relaxed 原子；
    // u16 分支 high_water 不生效，调用无害）。必须在 actuator_.update 之后取本拍值。
    controller_->note_bl_ewma_ms(actuator_.bl_ewma());
    last_ratio_.store(ratio, std::memory_order_relaxed);
    diag_bl_ewma_.store(actuator_.bl_ewma(), std::memory_order_relaxed);
    diag_integral_.store(actuator_.integral(), std::memory_order_relaxed);
    // 诊断：本拍控制动作与该拍是否顶到当前路径的限幅（只读快照用，不反馈控制）。
    rate_state_.store(static_cast<std::uint8_t>(loop_state), std::memory_order_relaxed);
    const double ratio_limit = controller_->has_u64_media()
        ? config_.actuator.max_ratio_u64
        : config_.actuator.max_ratio;
    const bool saturated_beat = std::abs(ratio - 1.0) >= ratio_limit - 1e-9;
    rate_saturated_.store(saturated_beat, std::memory_order_relaxed);
    if (saturated_beat) {
        ++saturated_; // 顶到限幅：用于"是否靠饱和硬撑"的判据
        // saturated_ 是音频线程 plain，push strand 经原子快照读；
        // 仅递增时发布（避免每拍原子写）。observe-only，不进 T。
        controller_->note_rate_saturated(saturated_);
    }

    // 平滑的源帧预算：只由 ratio 决定，不受重采样器缓冲余量影响。
    accum_ += static_cast<double>(k) * ratio;
    auto want = static_cast<std::uint32_t>(std::max(0.0, accum_));
    accum_ -= static_cast<double>(want);

    if (want > scratch_frames_) {
        // 契约违例（后端给了意外的 k，或预算异常）：退回直通，绝不扩容。
        ++overflows_;
        accum_ = 0.0;
        // 速率环本拍已喂 bl_ewma：passthrough 不得再喂（双喂 = τ 施加两次）。
        return passthrough(output, now_ns, false, loop_state);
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
        // 重锚（渲染断流/时间线跳变）后重新播种 dt：下一拍回标称 packet_ms，
        // 避免一个横跨断流空档的巨大 dt 喂进 PI。
        if (pulled.reanchor) {
            last_pull_ns_ = 0;
        }
        result.play_age_ns = pulled.play_age_ns;
        if (config_.encoding == AudioEncoding::PCM_F32LE) {
            resampler_.push_f32(
                std::span<const float>(reinterpret_cast<const float*>(scratch_.data()),
                    static_cast<std::size_t>(want) * config_.channels),
                want);
        } else if (config_.encoding == AudioEncoding::PCM_S16LE) {
            resampler_.push_s16(
                std::span<const std::int16_t>(
                    reinterpret_cast<const std::int16_t*>(scratch_.data()),
                    static_cast<std::size_t>(want) * config_.channels),
                want);
        } else {
            resampler_.push_pcm(std::span<const std::byte>(scratch_.data(), bytes),
                want, config_.encoding);
        }
    }
    if (config_.encoding == AudioEncoding::PCM_F32LE) {
        resampler_.pull_f32(
            std::span<float>(reinterpret_cast<float*>(output.data()),
                static_cast<std::size_t>(k) * config_.channels),
            k, ratio);
    } else if (config_.encoding == AudioEncoding::PCM_S16LE) {
        resampler_.pull_s16(
            std::span<std::int16_t>(reinterpret_cast<std::int16_t*>(output.data()),
                static_cast<std::size_t>(k) * config_.channels),
            k, ratio);
    } else {
        resampler_.pull_pcm(output, k, ratio, config_.encoding);
    }
    // 速率路径必然交付 k 帧（重采样器补齐），与上面的 passthrough 语义不同，
    // 这一点在头文件里写明。
    result.frames_filled = k;
    return result;
}

} // namespace aqua::audio
