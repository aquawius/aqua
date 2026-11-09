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
        return ratio_;
    }

    const double error = lead_ms - target_ms;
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
