#ifndef AQUA_AUDIO_BUFFER_RATE_ACTUATOR_H
#define AQUA_AUDIO_BUFFER_RATE_ACTUATOR_H

// RateActuator：把"水位误差"翻译成"播放速度倍率"的连续执行器（S5）。
//
// 为什么需要它：FILL/DROP 是**离散**动作——跳一整个槽（PCM 3.65ms、Opus 10ms）或重复
// 一整个槽。它们让时间轴出现台阶，台阶就是可闻的咔哒；而实测（同机环回）显示水位控制
// 会以 5 次/秒的频率跳槽，等于每秒扔掉/重复 5% 的音频。
//
// 连续速率修正则是听不见的：±0.5% 的短时音高变化远低于感知阈。两者不是替代关系：
//
//   水位（target, ms）  = 策略：要多少缓冲
//   速率（ratio）       = 执行器：把 lead 平滑地拉回 target
//   跳槽（skip/repeat）  = 兜底：重锚 / 切设备 / 大空洞
//
// 控制律：死区内不动（避免在目标附近来回抖），死区外**纯比例**，输出限幅
// ±max_ratio，斜率限幅（每秒最多改变多少速度）防止在抖动下"抽搐"。
// 刻意不用积分项：实测 PI 会在 30s 周期上振荡，纯比例 + 斜率限幅更稳。
//
// 线程契约：只在 pull（消费）线程调用；无分配、无锁、无日志。

#include <cstdint>

namespace aqua::audio {

struct RateActuatorConfig {
    // 总开关（--jb-rate-control off 时退回纯离散水位控制）。
    bool enabled = true;
    // 死区：|lead - target| 小于它就不修正。1.5ms 大于一次 pull 的量化误差，
    // 小于任何可闻的水位偏差。
    // 死区 = 一槽的一半以上：小于它的误差是水位带自己的量化噪声。
    double deadband_ms = 3.0;
    // 速度变化上限（相对量）：0.005 = ±0.5%。超过这个量级音高会开始可闻。
    // 实测链路里采集/回放设备的时钟差可达 0.7%，±0.5% 追不上就只能一直饱和；
    // 1%（约 17 音分）的持续音高偏移仍远好于每秒一次的整槽跳变。
    double max_ratio = 0.01;
    // 纯比例律：ratio = 1 + clamp(误差 / 时间常数, ±max_ratio)。
    // 时间常数 = "把误差清掉要多久"：5s 时 0.36% 的时钟差收敛到约 18ms 的静态误差
    // （漂移 × T），且不会像 PI 那样积分饱和、出现 30s 周期的水位振荡（实测）。
    double time_constant_ms = 5000.0;
    // 斜率限幅：每秒最多改变多少相对速度（0.01 = 1%/s）。
    double slew_per_second = 0.01;
    // BL_ewma 时间常数（ms，P1.2a）：lead=H−P 每包跳 F（锯齿）+ 到达批次噪声，先一阶
    // 低通再进控制律，把锯齿压到 <1ms。50–100ms：远大于包周期（2ms）以压锯齿，远小于
    // 闭环时间常数（2/Kp≈10s）不拖慢响应。**0 = 关闭滤波**（退回原始 lead，u16 冻结用）。
    // 仅滤波，不改控制律（P1.2a 仍纯 P；积分/前馈 P1.2b/c）。
    double bl_ewma_tau_ms = 75.0;
};

class RateActuator final {
public:
    RateActuator() = default;
    explicit RateActuator(const RateActuatorConfig& config) noexcept
        : config_(config)
    {
    }

    // 每次 pull 调用一次。lead_ms / target_ms 是当前水位与目标（毫秒），
    // dt_ms 是距上次调用的时间（由调用方用单调时钟测得，必须 > 0）。
    // 返回播放速度倍率：1.0 = 不修正；>1 = 播快一点（消化多余缓冲）。
    double update(double lead_ms, double target_ms, double dt_ms) noexcept;

    void reset() noexcept
    {
        ratio_ = 1.0;
        bl_ewma_ = 0.0;
        have_bl_ = false;
    }

    void set_config(const RateActuatorConfig& config) noexcept { config_ = config; }

    [[nodiscard]] double ratio() const noexcept { return ratio_; }
    [[nodiscard]] bool active() const noexcept { return ratio_ != 1.0; }
    [[nodiscard]] const RateActuatorConfig& config() const noexcept { return config_; }
    // 滤波后的水位（ms，P1.2a）：控制律的实际输入；诊断/仿真观测用。
    [[nodiscard]] double bl_ewma() const noexcept { return bl_ewma_; }

private:
    RateActuatorConfig config_ { };
    double ratio_ = 1.0;
    double bl_ewma_ = 0.0;
    bool have_bl_ = false;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_BUFFER_RATE_ACTUATOR_H
