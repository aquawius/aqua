#ifndef AQUA_DIAGNOSTICS_LEAD_TREND_H
#define AQUA_DIAGNOSTICS_LEAD_TREND_H

// LeadTrend：抖动缓冲水位（lead）的**趋势**观测器。
//
// 为什么需要它：lead 在毫秒级来回抖动是正常的；真正让低延迟链路"喘"的是
// **单向漂移**——两台设备的时钟差 30–100 ppm，十几分钟就能把 lead 从 4 槽推到
// 12 槽，再被水位 DROP 拍回去。这个慢锯齿在瞬时快照里看不出来（每次都"正常"），
// 只有看斜率才看得见。
//
// 它只做观测，不参与任何控制决策：采样点来自诊断 tick，统计量放进快照。
//
// 采样契约：
//   - 采样间隔 < kMinInterval 的调用被忽略（GUI 可能 10Hz 轮询，不能让它把
//     180s 的窗口压成 20s）；
//   - 超过 kWindow 的老样本自动过期（按时间过滤，不依赖拷环容量）；
//   - 斜率单位是 ms/min：正 = buffer 在长，负 = 在缩（缩到 0 就是欠载）。

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace aqua::diagnostics {

class LeadTrend final {
public:
    struct Stats {
        double slope_ms_per_min = 0.0; // 最小二乘斜率；正 = 水位在长
        double mean_ms = 0.0;
        double min_ms = 0.0;
        double max_ms = 0.0;
        double residual_std_ms = 0.0; // 去趋势后的标准差 ≈ "喘动"幅度
        std::uint32_t samples = 0;
        double window_seconds = 0.0;
    };

    void sample(std::chrono::steady_clock::time_point now, double lead_ms) noexcept
    {
        if (!std::isfinite(lead_ms)) {
            return;
        }
        if (have_last_ && (now - last_) < kMinInterval) {
            return; // 采样太快：忽略，避免窗口被高频轮询压短
        }
        ring_[next_] = Sample { now, lead_ms };
        next_ = (next_ + 1) % kCapacity;
        if (count_ < kCapacity) {
            ++count_;
        }
        last_ = now;
        have_last_ = true;
    }

    [[nodiscard]] Stats stats() const noexcept
    {
        Stats out;
        if (count_ < 2) {
            out.samples = static_cast<std::uint32_t>(count_);
            return out;
        }
        const auto horizon = last_ - kWindow;
        // 第一遍：均值（时间与 lead）
        double n = 0.0;
        double sum_t = 0.0;
        double sum_y = 0.0;
        double min_y = 0.0;
        double max_y = 0.0;
        bool first = true;
        for (std::size_t i = 0; i < count_; ++i) {
            const auto& s = ring_[i];
            if (s.at < horizon) {
                continue;
            }
            const double t = std::chrono::duration<double>(s.at - horizon).count();
            n += 1.0;
            sum_t += t;
            sum_y += s.lead_ms;
            if (first) {
                min_y = s.lead_ms;
                max_y = s.lead_ms;
                first = false;
            } else {
                min_y = std::min(min_y, s.lead_ms);
                max_y = std::max(max_y, s.lead_ms);
            }
        }
        if (n < 2.0) {
            out.samples = static_cast<std::uint32_t>(n);
            return out;
        }
        const double mean_t = sum_t / n;
        const double mean_y = sum_y / n;
        // 第二遍：协方差 / 方差
        double cov = 0.0;
        double var = 0.0;
        for (std::size_t i = 0; i < count_; ++i) {
            const auto& s = ring_[i];
            if (s.at < horizon) {
                continue;
            }
            const double t = std::chrono::duration<double>(s.at - horizon).count() - mean_t;
            const double y = s.lead_ms - mean_y;
            cov += t * y;
            var += t * t;
        }
        const double slope_per_sec = var > 0.0 ? cov / var : 0.0;
        // 第三遍：去趋势残差
        double ss = 0.0;
        for (std::size_t i = 0; i < count_; ++i) {
            const auto& s = ring_[i];
            if (s.at < horizon) {
                continue;
            }
            const double t = std::chrono::duration<double>(s.at - horizon).count() - mean_t;
            const double predicted = mean_y + slope_per_sec * t;
            const double d = s.lead_ms - predicted;
            ss += d * d;
        }
        out.slope_ms_per_min = slope_per_sec * 60.0;
        out.mean_ms = mean_y;
        out.min_ms = min_y;
        out.max_ms = max_y;
        out.residual_std_ms = std::sqrt(ss / n);
        out.samples = static_cast<std::uint32_t>(n);
        out.window_seconds = n > 0.0 ? std::chrono::duration<double>(last_ - horizon).count() : 0.0;
        return out;
    }

    void reset() noexcept
    {
        next_ = 0;
        count_ = 0;
        have_last_ = false;
        last_ = { };
    }

private:
    struct Sample {
        std::chrono::steady_clock::time_point at;
        double lead_ms = 0.0;
    };

    // 180s 窗口 @ 0.5s 采样 = 360 点；取 512 留余量。
    static constexpr std::size_t kCapacity = 512;
    static constexpr std::chrono::milliseconds kMinInterval { 500 };
    static constexpr std::chrono::seconds kWindow { 180 };

    std::array<Sample, kCapacity> ring_ { };
    std::size_t next_ = 0;
    std::size_t count_ = 0;
    std::chrono::steady_clock::time_point last_ { };
    bool have_last_ = false;
};

} // namespace aqua::diagnostics

#endif // AQUA_DIAGNOSTICS_LEAD_TREND_H
