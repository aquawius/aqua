#include "aqua/audio/playback/playout/rate_actuator.h"

#include <algorithm>
#include <cmath>

namespace aqua::audio {

namespace {

    [[nodiscard]] double clamp_abs(double value, double limit) noexcept
    {
        return std::clamp(value, -limit, limit);
    }

} // namespace

void RateActuator::filter_bl(double lead_ms, double dt_ms) noexcept
{
    // 首拍播种 lead（无启动瞬态），之后一阶低通压锯齿/到达批次噪声。
    // τ=0 关闭滤波退回原始 lead（u16 冻结）。
    if (!have_bl_) {
        bl_ewma_ = lead_ms;
        have_bl_ = true;
    }
    else if (config_.bl_ewma_tau_ms > 0.0) {
        const double alpha = 1.0 - std::exp(-dt_ms / config_.bl_ewma_tau_ms);
        bl_ewma_ += (lead_ms - bl_ewma_) * alpha;
    }
    else {
        bl_ewma_ = lead_ms;
    }
}

void RateActuator::observe_bl(double lead_ms, double dt_ms, RateLoopState state) noexcept
{
    // 与 5 参 update 同口径：Reset 拍落点即新基线（重播种），Freeze 拍（hold/
    // 静默/预缓冲）不喂，其余 Normal 滤波。只动 EWMA，不碰 ratio/积分器。
    if (state == RateLoopState::Reset) {
        bl_ewma_ = lead_ms;
        have_bl_ = true;
        return;
    }
    if (state == RateLoopState::Freeze) {
        return;
    }
    filter_bl(lead_ms, dt_ms);
}

double RateActuator::update(double lead_ms, double target_ms, double dt_ms) noexcept
{
    if (!config_.enabled || dt_ms <= 0.0) {
        ratio_ = 1.0;
        have_bl_ = false; // 失效拍后重新播种，避免用陈旧 ewma
        return ratio_;
    }

    filter_bl(lead_ms, dt_ms);

    // 纯 P（u16/legacy）：死区内不动，死区外误差/时间常数，限幅 + 斜率。无积分。
    const double error = bl_ewma_ - target_ms;
    double desired = 1.0;
    if (std::abs(error) > config_.deadband_ms) {
        const double effective = error > 0.0 ? error - config_.deadband_ms
                                             : error + config_.deadband_ms;
        const double tc = config_.time_constant_ms > 1.0 ? config_.time_constant_ms : 1.0;
        desired = 1.0 + clamp_abs(effective / tc, config_.max_ratio);
    }

    const double max_step = config_.slew_per_second * (dt_ms / 1000.0);
    ratio_ += std::clamp(desired - ratio_, -max_step, max_step);
    ratio_ = clamp_abs(ratio_ - 1.0, config_.max_ratio) + 1.0;
    return ratio_;
}

double RateActuator::update(double lead_ms, double target_ms, double dt_ms,
    double drift_ff, RateLoopState state) noexcept
{
    if (!config_.enabled || dt_ms <= 0.0) {
        ratio_ = 1.0;
        have_bl_ = false;
        integral_ = 0.0;
        return ratio_;
    }

    // Reset（DropToTarget/Resync/渲染断流）：从干净状态重新收敛。落点 BL=T，
    // 故把 ewma 重播种为当前 lead（≈T），I 清零、ratio 回 unity。
    if (state == RateLoopState::Reset) {
        integral_ = 0.0;
        ratio_ = 1.0;
        bl_ewma_ = lead_ms;
        have_bl_ = true;
        return ratio_;
    }

    // Freeze（Starved/Prebuffer/SourceSilence 的 hold/ratchet 拍）：不更新 ewma/I，
    // ratio 保持上一拍。不喂新 lead/target，避免静默结束首拍 ewma 是"假 T"反向修正。
    if (state == RateLoopState::Freeze) {
        return ratio_;
    }

    // Normal（Content/Conceal）：PI + 前馈。全误差进 P 与 I（无 deadband，ewma 已压噪）。
    // u64 连续权限独立于 u16 冻结的 max_ratio：把输出钳在听阈下（见 max_ratio_u64）。
    const double lim = config_.max_ratio_u64;
    filter_bl(lead_ms, dt_ms);
    const double tc = config_.time_constant_ms > 1.0 ? config_.time_constant_ms : 1.0;
    const double kp = 1.0 / tc;
    const double error = bl_ewma_ - target_ms;

    // 条件积分（anti-windup）：输出顶到限幅时冻结 I，除非误差把输出拉回限幅内。
    const double prospective = drift_ff + kp * error + integral_;
    const bool sat_hi = prospective >= lim;
    const bool sat_lo = prospective <= -lim;
    const bool integrate = (!sat_hi && !sat_lo)
        || (sat_hi && error < 0.0) || (sat_lo && error > 0.0);
    if (integrate) {
        integral_ += config_.ki_per_ms2 * error * dt_ms;
    }
    integral_ = clamp_abs(integral_, lim); // 独立限幅，防 FF+I 叠加越限

    const double desired = 1.0 + clamp_abs(drift_ff + kp * error + integral_, lim);
    const double max_step = config_.slew_per_second * (dt_ms / 1000.0);
    ratio_ += std::clamp(desired - ratio_, -max_step, max_step);
    ratio_ = clamp_abs(ratio_ - 1.0, lim) + 1.0;
    return ratio_;
}

} // namespace aqua::audio