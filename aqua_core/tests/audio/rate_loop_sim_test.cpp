// P1.2a 仿真骨架：被控对象 = 积分器 d(BL)/dt = drift − (ratio−1)，lead 测量带锯齿
// （每包跳 F）+ 到达批次噪声。用来扫参 PI（P1.2b）与验证 BL_ewma 滤波（本阶段）。
// 判据：BL_ewma 把锯齿压到 <1ms；纯 P 静态误差 = drift×tc（baseline，P1.2b 翻转）；
// ewma 仅滤波、不改纯 P 稳态（行为不变）。

#include "aqua/audio/buffer/rate_actuator.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace {

using aqua::audio::RateActuator;
using aqua::audio::RateActuatorConfig;

constexpr double kDtMs = 7.0; // 一次 playback pull 约 7ms（桌面 callback）
constexpr double kPacketMs = 2.0; // PCM 2ms，锯齿周期

struct SimResult {
    double final_bl = 0.0;
    double final_ratio = 1.0;
    double min_bl = 0.0;
    double bl_ewma_ripple = 0.0; // 后半程 bl_ewma 的 max−min（ms）
    double lead_ripple = 0.0; // 后半程原始 lead 测量的 max−min（ms）
};

// 闭环仿真：actuator 看到带锯齿的 lead 测量，对象 BL 按积分器连续演化。
// drift = 源率/设备率 − 1（负 = 源慢，lead 下降，抽空风险）。
SimResult simulate(const RateActuatorConfig& cfg, double drift, double target_ms,
    double duration_ms, double initial_bl, bool sawtooth)
{
    RateActuator act(cfg);
    double bl = initial_bl;
    double t = 0.0;
    SimResult r;
    r.min_bl = bl;
    double ewma_lo = 1e9, ewma_hi = -1e9, lead_lo = 1e9, lead_hi = -1e9;
    const double half = duration_ms * 0.5;
    while (t < duration_ms) {
        // 锯齿：每 kPacketMs 从 −1ms  ramps 到 +1ms（pp 2ms ≈ F），模拟 lead 量化。
        const double ripple = sawtooth ? (std::fmod(t, kPacketMs) - 0.5 * kPacketMs) : 0.0;
        const double lead_meas = bl + ripple;
        const double ratio = act.update(lead_meas, target_ms, kDtMs);
        bl += (drift - (ratio - 1.0)) * kDtMs; // 积分器对象
        t += kDtMs;
        if (t >= half) {
            ewma_lo = std::min(ewma_lo, act.bl_ewma());
            ewma_hi = std::max(ewma_hi, act.bl_ewma());
            lead_lo = std::min(lead_lo, lead_meas);
            lead_hi = std::max(lead_hi, lead_meas);
            r.min_bl = std::min(r.min_bl, bl);
        }
    }
    r.final_bl = bl;
    r.final_ratio = act.ratio();
    r.bl_ewma_ripple = ewma_hi - ewma_lo;
    r.lead_ripple = lead_hi - lead_lo;
    return r;
}

// BL_ewma 把 lead 锯齿压到 <1ms；τ=0（关闭滤波）作对照，证明滤波是 load-bearing。
// 注：dt=7ms 对 2ms 锯齿采样会混叠，原始纹波约 1ms（非 2ms）；判据取"压到 <0.5ms
// 且严格小于原始纹波"，对混叠稳健，仍满足设计"BL_ewma 纹波 <1ms"。
TEST(RateLoopSimTest, BlEwmaSmoothsSawtoothBelowOneMs)
{
    RateActuatorConfig cfg; // 默认 τ=75ms
    cfg.deadband_ms = 3.0;
    const auto filtered = simulate(cfg, /*drift=*/0.0, /*target=*/12.0,
        /*duration=*/2000.0, /*initial_bl=*/12.0, /*sawtooth=*/true);
    EXPECT_GT(filtered.lead_ripple, 0.5) << "原始 lead 测量应带明显锯齿（~1ms）";
    EXPECT_LT(filtered.bl_ewma_ripple, 0.5) << "BL_ewma 必须把锯齿压到 <1ms（留裕量）";
    EXPECT_LT(filtered.bl_ewma_ripple, filtered.lead_ripple) << "滤波必须降低纹波";

    RateActuatorConfig raw = cfg;
    raw.bl_ewma_tau_ms = 0.0; // 关闭滤波
    const auto unfiltered = simulate(raw, 0.0, 12.0, 2000.0, 12.0, true);
    EXPECT_GT(unfiltered.bl_ewma_ripple, 0.5) << "τ=0 时锯齿不被压（对照）";
    EXPECT_NEAR(unfiltered.bl_ewma_ripple, unfiltered.lead_ripple, 0.05)
        << "τ=0 时 bl_ewma==原始 lead";
}

// 纯 P 静态误差 = drift×tc（+deadband）：源慢 0.2%、tc=5s → lead 稳态低于 T 约 10–13ms。
// 这是 T 被迫 ≥21ms 的根因，P1.2b 上积分后翻转此断言（lead≈T）。
TEST(RateLoopSimTest, PurePStaticErrorEqualsDriftTimesTcBaseline)
{
    RateActuatorConfig cfg;
    cfg.time_constant_ms = 5000.0;
    cfg.deadband_ms = 3.0;
    cfg.bl_ewma_tau_ms = 75.0;
    // target 取 30ms 让 BL 保持正（不抽空），便于量静态误差。
    const auto r = simulate(cfg, /*drift=*/-0.002, /*target=*/30.0,
        /*duration=*/60000.0, /*initial_bl=*/30.0, /*sawtooth=*/false);
    // 稳态 error = drift×tc − deadband = −10 − 3 = −13 → BL ≈ 30 − 13 = 17ms。
    EXPECT_NEAR(r.final_bl, 17.0, 2.0) << "纯 P 静态水位误差 ≈ drift×tc（+deadband）";
    EXPECT_GE(30.0 - r.final_bl, 8.0) << "0.2% 漂移下 lead 稳态低于 T ≥8ms（T 降不到 12ms 的根因）";
    EXPECT_NEAR(r.final_ratio, 1.0 - 0.002, 0.0005) << "稳态 ratio−1 = drift";
}

// 行为不变：恒定 lead（无锯齿）下，ewma 仅滤波，纯 P 稳态与 τ=0 一致。
TEST(RateLoopSimTest, BlEwmaPreservesPurePSteadyState)
{
    RateActuatorConfig cfg;
    cfg.bl_ewma_tau_ms = 75.0;
    const auto with_ewma = simulate(cfg, 0.0, 12.0, 30000.0, 20.0, false);
    RateActuatorConfig raw = cfg;
    raw.bl_ewma_tau_ms = 0.0;
    const auto no_ewma = simulate(raw, 0.0, 12.0, 30000.0, 20.0, false);
    EXPECT_NEAR(with_ewma.final_bl, no_ewma.final_bl, 0.5)
        << "恒定 lead 下 ewma 不改纯 P 稳态（行为不变）";
    EXPECT_NEAR(with_ewma.final_ratio, no_ewma.final_ratio, 0.0005);
}

// 首拍播种 lead：无启动瞬态（bl_ewma 第一拍 == lead）。
TEST(RateLoopSimTest, BlEwmaSeedsOnFirstCall)
{
    RateActuator act; // τ=75
    const double ratio = act.update(/*lead=*/25.0, /*target=*/12.0, kDtMs);
    EXPECT_DOUBLE_EQ(act.bl_ewma(), 25.0) << "首拍 bl_ewma 播种为 lead，无启动滞后";
    (void)ratio;
    act.reset();
    EXPECT_DOUBLE_EQ(act.bl_ewma(), 0.0) << "reset 清 ewma";
    (void)act.update(/*lead=*/8.0, /*target=*/12.0, kDtMs);
    EXPECT_DOUBLE_EQ(act.bl_ewma(), 8.0) << "reset 后重新播种";
}

} // namespace