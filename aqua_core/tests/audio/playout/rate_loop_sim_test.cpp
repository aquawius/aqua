// 速率环仿真骨架：被控对象 = 积分器 d(BL)/dt = drift − (ratio−1)，lead 测量带
// 锯齿（每包跳 F）+ 到达批次噪声。验证 BL_ewma 滤波 + 纯 P 静态误差 baseline；
// 验证 PI 消静态误差（lead≈T）、临界阻尼无过冲/无 30s 振荡、anti-windup、state 门控。
//
// 控制律要点（PI 路径）：e=bl_ewma−T 全误差进 P 与 I（**PI 不再用 deadband**——
// ewma 已压噪；若只给 P 加 deadband 而 I 积全误差，带内 P=0 失去阻尼 → x''+Ki·x=0
// 无阻尼振荡，周期 2π/√Ki≈63s）。Kp=1/tc，Ki=Kp²/4（ζ=1，闭环重根 −Kp/2，TC=2/Kp=10s）。

#include "aqua/audio/playback/playout/rate_actuator.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace {

using aqua::audio::RateActuator;
using aqua::audio::RateActuatorConfig;
using aqua::audio::RateLoopState;

constexpr double kDtMs = 7.0; // 一次 playback pull 约 7ms（桌面 callback）
constexpr double kPacketMs = 2.0; // PCM 2ms，锯齿周期

struct SimResult {
    double final_bl = 0.0;
    double final_ratio = 1.0;
    double min_bl = 0.0; // 后半程最小 BL
    double min_bl_all = 0.0; // 全程最小 BL（抓瞬态 dip / underrun）
    double max_bl = 0.0; // 全程最大 BL（抓过冲）
    double bl_late_range = 0.0; // 后半程 BL max−min（抓持续振荡）
    double bl_ewma_ripple = 0.0; // 后半程 bl_ewma max−min（ms）
    double lead_ripple = 0.0; // 后半程原始 lead max−min（ms）
    double max_abs_integral = 0.0; // 全程 |I| 峰值（anti-windup）
};

// 闭环仿真：actuator 看到带锯齿的 lead 测量，对象 BL 按积分器连续演化。
// drift = 源率/设备率 − 1（负 = 源慢，lead 下降，抽空风险）。pi=true 走 5 参 PI（u64），
// false 走 3 参纯 P（u16/legacy）。drift_ff 前馈（初始恒 0，后续接入）。
SimResult simulate(const RateActuatorConfig& cfg, double drift, double target_ms,
    double duration_ms, double initial_bl, bool sawtooth, bool pi = false,
    double drift_ff = 0.0)
{
    RateActuator act(cfg);
    double bl = initial_bl;
    double t = 0.0;
    SimResult r;
    r.min_bl = bl;
    r.min_bl_all = bl;
    r.max_bl = bl;
    double ewma_lo = 1e9, ewma_hi = -1e9, lead_lo = 1e9, lead_hi = -1e9;
    double late_lo = 1e9, late_hi = -1e9;
    const double half = duration_ms * 0.5;
    while (t < duration_ms) {
        const double ripple = sawtooth ? (std::fmod(t, kPacketMs) - 0.5 * kPacketMs) : 0.0;
        const double lead_meas = bl + ripple;
        const double ratio = pi
            ? act.update(lead_meas, target_ms, kDtMs, drift_ff, RateLoopState::Normal)
            : act.update(lead_meas, target_ms, kDtMs);
        bl += (drift - (ratio - 1.0)) * kDtMs; // 积分器对象
        t += kDtMs;
        r.min_bl_all = std::min(r.min_bl_all, bl);
        r.max_bl = std::max(r.max_bl, bl);
        r.max_abs_integral = std::max(r.max_abs_integral, std::abs(act.integral()));
        if (t >= half) {
            ewma_lo = std::min(ewma_lo, act.bl_ewma());
            ewma_hi = std::max(ewma_hi, act.bl_ewma());
            lead_lo = std::min(lead_lo, lead_meas);
            lead_hi = std::max(lead_hi, lead_meas);
            late_lo = std::min(late_lo, bl);
            late_hi = std::max(late_hi, bl);
            r.min_bl = std::min(r.min_bl, bl);
        }
    }
    r.final_bl = bl;
    r.final_ratio = act.ratio();
    r.bl_late_range = late_hi - late_lo;
    r.bl_ewma_ripple = ewma_hi - ewma_lo;
    r.lead_ripple = lead_hi - lead_lo;
    return r;
}

// ---- BL_ewma 滤波 + 纯 P baseline（行为不变）----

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
// 这是 T 被迫 ≥21ms 的根因；下面 PI 测试翻转此断言（lead≈T）。
TEST(RateLoopSimTest, PurePStaticErrorEqualsDriftTimesTcBaseline)
{
    RateActuatorConfig cfg;
    cfg.time_constant_ms = 5000.0;
    cfg.deadband_ms = 3.0;
    cfg.bl_ewma_tau_ms = 75.0;
    const auto r = simulate(cfg, /*drift=*/-0.002, /*target=*/30.0,
        /*duration=*/60000.0, /*initial_bl=*/30.0, /*sawtooth=*/false);
    EXPECT_NEAR(r.final_bl, 17.0, 2.0) << "纯 P 静态水位误差 ≈ drift×tc（+deadband）";
    EXPECT_GE(30.0 - r.final_bl, 8.0) << "0.2% 漂移下 lead 稳态低于 T ≥8ms";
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
    (void)act.update(/*lead=*/25.0, /*target=*/12.0, kDtMs);
    EXPECT_DOUBLE_EQ(act.bl_ewma(), 25.0) << "首拍 bl_ewma 播种为 lead，无启动滞后";
    act.reset();
    EXPECT_DOUBLE_EQ(act.bl_ewma(), 0.0) << "reset 清 ewma";
    (void)act.update(/*lead=*/8.0, /*target=*/12.0, kDtMs);
    EXPECT_DOUBLE_EQ(act.bl_ewma(), 8.0) << "reset 后重新播种";
}

// ---- PI 消静态误差 + 临界阻尼 + anti-windup ----

// 0.2% 源慢：纯 P 在 T=12ms 抽空（lead<0），PI 把 lead 拉回 T（稳态误差 <1ms），
// 瞬态 dip ≈ drift×(2/Kp)×e⁻¹ ≈ 7.4ms（>0，不抽空），ratio→1+drift。
TEST(RateLoopSimTest, PIEliminatesStaticErrorAt02PercentDrift)
{
    RateActuatorConfig cfg; // tc=5000 → Kp=2e-4，ki=1e-8=Kp²/4
    cfg.max_ratio_u64 = 0.01; // 控制律数学测试：权限显式设大，与产品听阈默认解耦
    const auto pure = simulate(cfg, -0.002, 12.0, 60000.0, 12.0, false, /*pi=*/false);
    EXPECT_GE(12.0 - pure.final_bl, 8.0) << "纯 P 在 T=12ms 下被 0.2% 漂移抽空（红）";

    const auto pi = simulate(cfg, -0.002, 12.0, 60000.0, 12.0, false, /*pi=*/true);
    EXPECT_NEAR(pi.final_bl, 12.0, 1.0) << "PI 稳态 lead≈T（消静态误差，绿）";
    EXPECT_NEAR(pi.final_ratio, 1.0 - 0.002, 0.0005) << "稳态 ratio−1=drift（I 扛漂移）";
    EXPECT_GT(pi.min_bl_all, 0.0) << "0.2% 瞬态 dip ~7.4ms，T=12ms 不应抽空";
    EXPECT_NEAR(pi.min_bl_all, 12.0 - 7.36, 1.5) << "dip≈drift×(2/Kp)×e⁻¹";
}

// 0.5% 源慢：T=30ms 下 PI 仍 lead≈T（dip~18.4ms 不抽空）；低 T 的抽空由地板管。
TEST(RateLoopSimTest, PIEliminatesStaticErrorAt05PercentDrift)
{
    RateActuatorConfig cfg;
    cfg.max_ratio_u64 = 0.01; // 控制律数学测试：权限显式设大，与产品听阈默认解耦
    const auto pi = simulate(cfg, -0.005, 30.0, 60000.0, 30.0, false, /*pi=*/true);
    EXPECT_NEAR(pi.final_bl, 30.0, 1.0) << "0.5% 漂移 PI 稳态 lead≈T";
    EXPECT_NEAR(pi.final_ratio, 1.0 - 0.005, 0.0005);
    EXPECT_GT(pi.min_bl_all, 0.0) << "T=30ms 下 0.5% 瞬态 dip ~18.4ms 不抽空";
}

// 临界阻尼（Ki=Kp²/4，ζ=1）：单向 dip 全程不过冲；欠阻尼（Ki=Kp²，ζ=0.5）会过冲振荡。
// 这钉死"为什么 Ki=Kp²/4"——旧 30s 振荡源于 ζ<1 + 饱和/ windup，非积分本身。
// 判据用全程 max_bl（过冲）而非后半程 range：ζ=1 的 t·e^(−Kp·t/2) 瞬态尾巴在 30–60s
// 仍有 ~3ms 单调恢复（非振荡），拉长到 120s 后半程才衰减尽。
TEST(RateLoopSimTest, PICriticallyDampedNoOvershoot)
{
    RateActuatorConfig crit;
    crit.max_ratio_u64 = 0.01; // 控制律数学测试：权限显式设大，与产品听阈默认解耦
    crit.ki_per_ms2 = 1e-8; // Kp²/4，ζ=1
    const auto z1 = simulate(crit, -0.002, 12.0, 120000.0, 12.0, false, true);
    EXPECT_LE(z1.max_bl, 12.0 + 0.2) << "ζ=1 单向 dip，全程不过冲高于 T";
    EXPECT_NEAR(z1.final_bl, 12.0, 0.5) << "ζ=1 收敛到 T";
    EXPECT_LT(z1.bl_late_range, 0.5) << "ζ=1 后半程(60–120s)瞬态衰减尽，无持续振荡";

    RateActuatorConfig under;
    under.max_ratio_u64 = 0.01;
    under.ki_per_ms2 = 4e-8; // Kp²，ζ=0.5
    const auto z05 = simulate(under, -0.002, 12.0, 120000.0, 12.0, false, true);
    EXPECT_GT(z05.max_bl, 12.0 + 0.5) << "ζ=0.5 会过冲振荡（对照，证明判据有区分力）";
}

// anti-windup：超出 ±max_ratio 的漂移把输出顶到限幅，|I| 必须被钳在 max_ratio 内，
// 不得积分饱和（否则漂移恢复后大幅过冲）。
TEST(RateLoopSimTest, AntiWindupClampsIntegralUnderSaturation)
{
    RateActuatorConfig cfg; // max_ratio=0.01
    cfg.max_ratio_u64 = 0.01; // 控制律数学测试：权限显式设大，与产品听阈默认解耦
    const auto r = simulate(cfg, /*drift=*/-0.02, /*target=*/30.0,
        /*duration=*/60000.0, /*initial_bl=*/30.0, /*sawtooth=*/false, /*pi=*/true);
    EXPECT_LE(r.max_abs_integral, cfg.max_ratio + 1e-6) << "|I| 必须 ≤ max_ratio（独立限幅）";
    EXPECT_NEAR(r.final_ratio, 1.0 - cfg.max_ratio, 0.0005) << "不可修正漂移下输出顶到限幅";
}

// state 门控：Freeze 冻结 ewma/I/ratio（hold/ratchet 拍）；Reset 清 I/ratio、ewma 重播种。
TEST(RateLoopStateTest, FreezeHoldsAndResetClears)
{
    RateActuatorConfig cfg;
    cfg.max_ratio_u64 = 0.01; // 状态门控数学测试：权限显式设大，与产品听阈默认解耦
    RateActuator act(cfg);
    for (int i = 0; i < 200; ++i) {
        (void)act.update(20.0, 10.0, kDtMs, 0.0, RateLoopState::Normal);
    }
    const double r0 = act.ratio();
    const double ew0 = act.bl_ewma();
    const double i0 = act.integral();
    ASSERT_GT(r0, 1.0) << "构造失败：应已建立非平凡 ratio";
    ASSERT_NE(i0, 0.0) << "构造失败：积分应非零";

    for (int i = 0; i < 50; ++i) {
        (void)act.update(5.0, 10.0, kDtMs, 0.0, RateLoopState::Freeze);
    }
    EXPECT_DOUBLE_EQ(act.ratio(), r0) << "Freeze 保持 ratio";
    EXPECT_DOUBLE_EQ(act.bl_ewma(), ew0) << "Freeze 冻结 ewma（不喂新 lead）";
    EXPECT_DOUBLE_EQ(act.integral(), i0) << "Freeze 冻结积分";

    (void)act.update(12.0, 10.0, kDtMs, 0.0, RateLoopState::Reset);
    EXPECT_DOUBLE_EQ(act.integral(), 0.0) << "Reset 清积分";
    EXPECT_DOUBLE_EQ(act.ratio(), 1.0) << "Reset 回 unity";
    EXPECT_DOUBLE_EQ(act.bl_ewma(), 12.0) << "Reset 把 ewma 重播种为落点 lead(=T)";
}

// cold_bound 降到 400ppm（真实晶振 worst-case ±100–200ppm 的 2–4×）。地板漂移项
// = 400ppm×TC_floor(10s) = 4ms，是临界阻尼阶跃峰值 dip(0.368×drift×TC≈1.47ms) 的 ~2.7× 保守
// 上界。T = 地板 11ms（drift4 + packet2 + 实测 block3 + margin2）必须覆盖 400ppm 阶跃瞬态
// 不抽空，且 PI 稳态 lead≈T。证明降界后地板仍覆盖瞬态（不是只靠 e2e）。
TEST(RateLoopSimTest, ColdBound400ppmFloorCoversCrystalDriftTransient)
{
    RateActuatorConfig cfg; // tc=5000 → Kp=2e-4，2/Kp=10s=TC_floor
    cfg.max_ratio_u64 = 0.01; // 地板覆盖数学测试：权限显式设大，与产品听阈默认解耦
    const double drift = -0.0004; // 400ppm 源慢（新 cold bound worst-case）
    const double drift_term = 0.0004 * 10000.0; // 4ms
    const double floor_ms = drift_term + 2.0 + 3.0 + 2.0; // 11ms
    const auto r = simulate(cfg, drift, floor_ms, 60000.0, floor_ms, false, /*pi=*/true);
    EXPECT_GT(r.min_bl_all, 0.0) << "400ppm 阶跃下 T=11ms 地板不抽空";
    EXPECT_GE(r.min_bl_all, floor_ms - drift_term) << "峰值 dip ≤ drift_used×TC（保守上界成立）";
    EXPECT_NEAR(r.min_bl_all, floor_ms - 1.47, 0.6) << "dip≈0.368×drift×TC_floor=1.47ms";
    EXPECT_NEAR(r.final_bl, floor_ms, 1.0) << "PI 稳态 lead≈T";
}

// ---- 产品默认（u64 听阈权限）：变调修复的核心保证 ----

// target 阶跃（网络抖动把 T 从 12 抬到 32ms）经 PI 产生的速率瞬态，必须被产品权限
// 钳在 ±300ppm（≈0.5 音分，听阈下）。这是"ppm 不准/target 介入 → 变调"的修复判据：
// 无论水位误差多大，u64 连续速率永不超出可闻阈。
TEST(RateLoopSimTest, U64ProductAuthorityClampsTargetStepBelowAudibility)
{
    RateActuatorConfig cfg; // 产品默认 max_ratio_u64=0.0003
    RateActuator act(cfg);
    double max_dev = 0.0;
    // 前 30s 水位贴 T=12；之后 T 阶跃到 32ms（lead 仍 12 → 误差 −20ms），持续 30s。
    for (int i = 0; i < 8571; ++i) { // ~60s @7ms
        const double target = i < 4285 ? 12.0 : 32.0;
        const double ratio = act.update(/*lead=*/12.0, target, kDtMs, 0.0, RateLoopState::Normal);
        max_dev = std::max(max_dev, std::abs(ratio - 1.0));
    }
    EXPECT_LE(max_dev, cfg.max_ratio_u64 + 1e-9)
        << "u64 速率瞬态必须 ≤ ±300ppm（≈0.5 音分），target 阶跃不得造成可闻变调";
    EXPECT_GT(max_dev, 0.0) << "阶跃应激发非平凡修正（证明判据有区分力）";
}

// 真实晶振漂移（±100ppm）下，FF+PI 把水位稳态拉到 T，且速率全程在听阈权限内。
TEST(RateLoopSimTest, U64TracksRealisticCrystalDriftInaudibly)
{
    RateActuatorConfig cfg; // 产品默认
    const double drift = -0.0001; // −100ppm 源慢（真实晶振量级）
    const auto r = simulate(cfg, drift, 12.0, 60000.0, 12.0, false, /*pi=*/true,
        /*drift_ff=*/drift);
    EXPECT_NEAR(r.final_bl, 12.0, 1.0) << "FF+PI 稳态 lead≈T（漂移被吸收）";
    EXPECT_NEAR(r.final_ratio, 1.0 + drift, 0.00005) << "稳态 ratio−1=drift";
    EXPECT_LE(std::abs(r.final_ratio - 1.0), cfg.max_ratio_u64 + 1e-9)
        << "真实漂移修正落在听阈权限内";
    EXPECT_GT(r.min_bl_all, 0.0) << "100ppm 漂移不抽空";
}

} // namespace