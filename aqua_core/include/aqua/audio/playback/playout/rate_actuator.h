#ifndef AQUA_AUDIO_PLAYBACK_PLAYOUT_RATE_ACTUATOR_H
#define AQUA_AUDIO_PLAYBACK_PLAYOUT_RATE_ACTUATOR_H

// RateActuator：把"水位误差"翻译成"播放速度倍率"的连续执行器。
//
// 为什么需要它：FILL/DROP 是**离散**动作——跳一整个槽（PCM 3.65ms、Opus 10ms）或重复
// 一整个槽。它们让时间轴出现台阶，台阶就是可闻的咔哒；而实测（同机环回）显示水位控制
// 会以 5 次/秒的频率跳槽，等于每秒扔掉/重复 5% 的音频。
//
// 连续速率修正则是缓慢的：生产 u64 权限 ±300ppm（约 0.5 音分），远低于整槽跳变。两者不是替代关系：
//
//   水位（target, ms）  = 策略：要多少缓冲
//   速率（ratio）       = 执行器：把 lead 平滑地拉回 target
//   跳槽（skip/repeat）  = 兜底：重锚 / 切设备 / 大空洞
//
// 控制律：3 参（u16 冻结路径）死区内不动、死区外纯比例；5 参（u64 生产路径）
// 用 PI + 源时钟漂移前馈；u64 输出限幅 ±max_ratio_u64（300ppm），u16 用 ±max_ratio。
// 旧"PI 在 30s 周期振荡"的实测是 Ki≈Kp²（ζ≈0.5）+ 饱和 windup 造成的；当前
// Ki=Kp²/4（临界阻尼）且条件积分 anti-windup，不再有该问题。
//
// 线程契约：只在 pull（消费）线程调用；无分配、无锁、无日志。

#include <cstdint>

namespace aqua::audio {

// 速率环每拍的控制动作（由 StorePlaybackStage 从 PlayoutState 映射，u64-only）：
//   Normal — Content/Conceal：PI 正常收敛。
//   Freeze — Starved/Prebuffer/SourceSilence（hold/ratchet 拍）：冻结 bl_ewma 与 I，
//            ratio 保持上一拍，不喂新 lead（修正 3：不再喂 target，避免静默结束首拍反向修正）。
//   Reset  — DropToTarget/Resync/渲染断流：I=0、ratio=1、bl_ewma 重播种为落点 BL(=T)。
// 用 actuator 本地枚举而非 PlayoutState，避免 buffer 层反向依赖 playback 层。
enum class RateLoopState : std::uint8_t { Normal,
    Freeze,
    Reset };

// 稳定短名（诊断渲染/日志用；不要改成数字码）。
[[nodiscard]] constexpr const char* rate_loop_state_name(RateLoopState state) noexcept
{
    switch (state) {
    case RateLoopState::Normal:
        return "normal";
    case RateLoopState::Freeze:
        return "freeze";
    case RateLoopState::Reset:
        return "reset";
    }
    return "unknown";
}

struct RateActuatorConfig {
    // 总开关（--disable-rate-control 时退回纯离散水位控制）。
    bool enabled = true;
    // 死区：|lead - target| 小于它就不修正。1.5ms 大于一次 pull 的量化误差，
    // 小于任何可闻的水位偏差。
    // 死区 = 一槽的一半以上：小于它的误差是水位带自己的量化噪声。
    double deadband_ms = 3.0;
    // 速度变化上限（相对量）：0.005 = ±0.5%。超过这个量级音高会开始可闻。
    // 实测链路里采集/回放设备的时钟差可达 0.7%，±0.5% 追不上就只能一直饱和；
    // 1%（约 17 音分）的持续音高偏移仍远好于每秒一次的整槽跳变。
    double max_ratio = 0.01;
    // u64 生产路径（5 参 PI + 漂移前馈）的连续速率权限。与 u16 冻结路径的 max_ratio
    // 分离：真实晶振漂移 ±20–100ppm，±300ppm（≈0.5 音分）已在听阈下且留 3× 余量。
    // 把权限压到这里，target 阶跃经 PI 产生的瞬态由构造钳到不可闻——速率环只承担
    // 漂移，target 的网络运动交给离散水位动作（DropToTarget/掩盖）。u16 纯 P 不用本项。
    double max_ratio_u64 = 0.0003;
    // 纯比例律：ratio = 1 + clamp(误差 / 时间常数, ±max_ratio)。
    // 时间常数 = "把误差清掉要多久"：5s 时 0.36% 的时钟差收敛到约 18ms 的静态误差
    // （漂移 × T），且不会像 PI 那样积分饱和、出现 30s 周期的水位振荡（实测）。
    double time_constant_ms = 5000.0;
    // 斜率限幅：每秒最多改变多少相对速度（0.01 = 1%/s）。
    double slew_per_second = 0.01;
    // BL_ewma 时间常数（ms）：lead=H−P 每包跳 F（锯齿）+ 到达批次噪声，先一阶
    // 低通再进控制律，把锯齿压到 <1ms。50–100ms：远大于包周期（2ms）以压锯齿，远小于
    // 闭环时间常数（2/Kp≈10s）不拖慢响应。**0 = 关闭滤波**（退回原始 lead，u16 冻结用）。
    // 仅滤波，不改控制律。
    double bl_ewma_tau_ms = 75.0;
    // 积分增益 Ki（ms⁻²，仅 5 参 PI 路径用）。默认 1e-8 = Kp²/4，其中
    // Kp=1/time_constant_ms=2e-4 → 临界阻尼 ζ=1，闭环重根 −Kp/2，环路 TC=2/Kp=10s，
    // 无振荡。旧"PI 30s 振荡"是 Ki≈Kp²（ζ≈0.5）+ 饱和 windup，非积分本身。
    // PI 路径**不用 deadband**（ewma 已压噪；只给 P 加 deadband 会让带内失去阻尼 →
    // x''+Ki·x=0 无阻尼振荡，周期 2π/√Ki≈63s）。deadband_ms 仅 3 参纯 P（u16）用。
    double ki_per_ms2 = 1e-8;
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
    // 3 参 = 纯 P + BL_ewma（u16/legacy，冻结边界）；deadband 生效，无积分。
    double update(double lead_ms, double target_ms, double dt_ms) noexcept;
    // 5 参 = PI + 漂移前馈 + BL_ewma + state 门控（u64-only）。
    // drift_ff = 源时钟漂移前馈（慢变 60s；playout_store_stage 从 controller 的
    // source_drift() 喂入），PI 只修残差。
    // PI 用全误差 e=bl_ewma−T（无 deadband），Kp=1/tc，I+=Ki·e·dt（条件积分 anti-windup，
    // |I|≤max_ratio_u64）；ratio=1+clamp(drift_ff+Kp·e+I,±max_ratio_u64)，slew 沿用。
    double update(double lead_ms, double target_ms, double dt_ms, double drift_ff,
        RateLoopState state) noexcept;

    void reset() noexcept
    {
        ratio_ = 1.0;
        bl_ewma_ = 0.0;
        have_bl_ = false;
        integral_ = 0.0;
    }

    // 只维护 BL_ewma，不动 ratio / 积分器。供**直通路径**使用（关闭速率环、
    // 或单拍帧数超过重采样器上限）：高水位判据的输入只有这一个来源，直通时
    // 不喂就会让 `bl_ewma` 永久停在 0，HighWater 这条常规硬着陆路径静默失效。
    // 门控口径与 5 参 update 一致：Reset 重播种、Freeze 不喂——hold/静默拍
    // 不得污染高水位 EWMA；速率环已喂过的拍由调用方传 feed_bl=false 防双喂。
    void observe_bl(double lead_ms, double dt_ms, RateLoopState state) noexcept;

    void set_config(const RateActuatorConfig& config) noexcept { config_ = config; }

    [[nodiscard]] double ratio() const noexcept { return ratio_; }
    [[nodiscard]] bool active() const noexcept { return ratio_ != 1.0; }
    [[nodiscard]] const RateActuatorConfig& config() const noexcept { return config_; }
    // 滤波后的水位（ms）：控制律的实际输入；诊断/仿真观测用。
    [[nodiscard]] double bl_ewma() const noexcept { return bl_ewma_; }
    // 积分项（相对量）：稳态 → drift_true−drift_ff；诊断/仿真观测用。
    [[nodiscard]] double integral() const noexcept { return integral_; }

private:
    // BL_ewma 一阶低通（首拍播种 lead，τ=0 退回原始 lead）；两条 update 路径共用。
    void filter_bl(double lead_ms, double dt_ms) noexcept;

    RateActuatorConfig config_ { };
    double ratio_ = 1.0;
    double bl_ewma_ = 0.0;
    bool have_bl_ = false;
    double integral_ = 0.0;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_PLAYBACK_PLAYOUT_RATE_ACTUATOR_H
