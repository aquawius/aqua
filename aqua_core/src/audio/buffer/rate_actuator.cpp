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
        integral_ = 0.0;
        return ratio_;
    }

    // 误差 > 0 = 缓冲比目标多（要播快一点）。
    const double error = lead_ms - target_ms;
    double desired = 1.0;

    if (std::abs(error) > config_.deadband_ms) {
        // 死区外才积累积分：死区内的残差是量化噪声，积分它只会让执行器漂移。
        const double effective = error > 0.0 ? error - config_.deadband_ms : error + config_.deadband_ms;
        integral_ = clamp_abs(integral_ + effective * (dt_ms / 1000.0),
            config_.integral_limit_ms_s);
        desired = 1.0 + clamp_abs(config_.kp * effective + config_.ki * integral_,
                             config_.max_ratio);
    } else {
        // 死区内：让积分缓慢回零（不修正时不需要历史），比例项归零。
        integral_ *= 0.995;
        if (std::abs(integral_) < 1e-9) {
            integral_ = 0.0;
        }
    }

    // 斜率限幅：一次 pull 的时间片内最多改变 slew × dt。
    const double max_step = config_.slew_per_second * (dt_ms / 1000.0);
    ratio_ += std::clamp(desired - ratio_, -max_step, max_step);
    // 限幅兜底（斜率限幅不会越界，但防御配置改动）。
    ratio_ = std::clamp(ratio_, 1.0 - config_.max_ratio, 1.0 + config_.max_ratio);
    return ratio_;
}

} // namespace aqua::audio
