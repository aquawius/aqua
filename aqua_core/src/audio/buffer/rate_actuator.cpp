#include "aqua/audio/buffer/rate_actuator.h"

#include <algorithm>
#include <cmath>

namespace aqua::audio {

namespace {

    [[nodiscard]] double clamp_abs(double value, double limit) noexcept
    {
        return std::clamp(value, -limit, limit);
    }

} // namespace

double RateActuator::update(double lead_ms, double target_ms, double dt_ms) noexcept
{
    if (!config_.enabled || dt_ms <= 0.0) {
        ratio_ = 1.0;
        have_bl_ = false; // 失效拍后重新播种，避免用陈旧 ewma
        return ratio_;
    }

    // BL_ewma（P1.2a）：首拍播种 lead（无启动瞬态），之后一阶低通压锯齿/到达批次噪声。
    // τ=0 关闭滤波退回原始 lead（u16 冻结）。仅滤波，控制律仍纯 P。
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

    const double error = bl_ewma_ - target_ms;
    double desired = 1.0;
    if (std::abs(error) > config_.deadband_ms) {
        // 死区外：误差 / 时间常数。正误差（缓冲多）→ 播快（每输出帧多消耗源帧）。
        const double effective = error > 0.0 ? error - config_.deadband_ms
                                             : error + config_.deadband_ms;
        const double tc = config_.time_constant_ms > 1.0 ? config_.time_constant_ms : 1.0;
        desired = 1.0 + std::clamp(effective / tc, -config_.max_ratio, config_.max_ratio);
    }

    const double max_step = config_.slew_per_second * (dt_ms / 1000.0);
    ratio_ += std::clamp(desired - ratio_, -max_step, max_step);
    ratio_ = std::clamp(ratio_, 1.0 - config_.max_ratio, 1.0 + config_.max_ratio);
    return ratio_;
}


} // namespace aqua::audio
