// Phase 1 TargetController 单测：纯计算语义 + estimator 联动轨迹验收。
// 验收（细则 §13）：clean→下降、jitter 升→上升、恢复→缓慢下降、不振荡。

#include "aqua/audio/buffer/jitter_estimator.h"
#include "aqua/audio/buffer/target_controller.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <vector>

namespace {

using aqua::audio::JitterEstimator;
using aqua::audio::TargetController;
using aqua::audio::TargetControllerParams;

constexpr std::int64_t kPacketNs = 10'000'000;

TargetControllerParams make_params()
{
    TargetControllerParams params;
    params.capacity_slots = 30;
    params.packet_ms = 10.0;
    // 关掉 dwell：本文件上半部分测的是**控制语义**（涨快/跌慢/
    // 不振荡/钳制），不应随 dwell 取值而失效。默认取值（含几何地板）
    // 由下面 Default* 用例单独钉，dwell 由 RiseDwell* 单独测。
    params.rise_dwell_ms = 0.0;
    // 显式钉住 min_target=3：本文件上半部分测的是**控制语义**，不应随默认
    // 下限漂移。几何地板的托底行为由 GeometricFloor* / MinTarget* 单独钉。
    params.min_target_slots = 3;
    // 显式钉住 fall=1/s：同上，语义测试不应随默认跌速（现 0.2/s）漂移；
    // 默认跌速的取值由实测结论背书，不在这里测。
    params.fall_rate_slots_per_sec = 1.0;
    return params; // min=3 initial=4 k=2 fall=1/s deadband=0 dwell=0
}

TEST(TargetControllerTest, CleanNetworkFallsToMinImmediately)
{
    TargetController controller(make_params());
    EXPECT_EQ(controller.current(), 4u);
    // 零抖动：期望 = ceil(0) → min=3，首拍无时间基全额跟进。
    EXPECT_EQ(controller.update(1'000'000'000), 3u);
    EXPECT_EQ(controller.update(1'000'000'000 + kPacketNs), 3u);
}

TEST(TargetControllerTest, JitterSpikeRisesFast)
{
    TargetController controller(make_params());
    controller.update(1'000'000'000);
    ASSERT_EQ(controller.current(), 3u);
    // tail=50ms：期望 = ceil(50/10+1) = 6，超死区立即跟进（单拍）。
    EXPECT_EQ(controller.update(1'000'000'000 + kPacketNs, 0, 0.0, 50.0, 0), 6u);
}

TEST(TargetControllerTest, RecoveryFallsAtLimitedRate)
{
    TargetController controller(make_params());
    std::int64_t now = 1'000'000'000;
    controller.update(now, 0, 0.0, 50.0, 0); // 首拍全额 → max(3, 6)=6
    ASSERT_EQ(controller.current(), 6u);
    // 恢复干净：10ms 包间隔下 1 格/秒 → 前 50 包（0.5s）一格不动。
    for (int i = 0; i < 50; ++i) {
        now += kPacketNs;
        EXPECT_EQ(controller.update(now), 6u) << "packet " << i;
    }
    // 再 0.6s（60 包）降 1 格到 5。
    for (int i = 0; i < 60; ++i) {
        now += kPacketNs;
        controller.update(now);
    }
    EXPECT_EQ(controller.current(), 5u);
    // 长期恢复单调不增，最终回到 min。
    std::uint32_t last = controller.current();
    for (int i = 0; i < 500; ++i) {
        now += kPacketNs;
        const auto current = controller.update(now);
        EXPECT_LE(current, last);
        last = current;
    }
    EXPECT_EQ(controller.current(), 3u);
}

// 回归锁定：死区默认 1 时，跌侧"不限死区 grind 到底"会把 target 压到 desired，
// 之后 desired 只回升 1 格就被死区吞掉 → target 永久停在 desired−1。实测这条
// 链路上 desired=3（0% 欠载）而 target 卡在 2（16.6% 欠载 + 25% 丢帧）。
TEST(TargetControllerTest, ConvergesToDesiredWithoutPermanentOffset)
{
    TargetController controller(make_params());
    std::int64_t now = 1'000'000'000;
    ASSERT_EQ(controller.update(now), 3u); // 干净网：desired = min = 3
    now += kPacketNs;
    // tail=30ms → desired = ceil(30/10+1) = 4：只高 1 格也必须立即跟进。
    EXPECT_EQ(controller.update(now, 0, 0.0, 30.0, 0), 4u);
    // desired 回落：跌侧限速，不允许瞬时掉回。
    for (int i = 0; i < 50; ++i) {
        now += kPacketNs;
        EXPECT_EQ(controller.update(now), 4u) << "packet " << i;
    }
}

TEST(TargetControllerTest, SteadyDesiredDoesNotMoveTarget)
{
    TargetController controller(make_params());
    std::int64_t now = 1'000'000'000;
    controller.update(now);
    ASSERT_EQ(controller.current(), 3u);
    // 尾部在无效/小值间摆动：期望恒为 min=3（0/10+1=1 < min），target 纹丝不动。
    for (int i = 0; i < 100; ++i) {
        now += kPacketNs;
        const double tail = (i % 2 == 0) ? -1.0 : 0.0;
        controller.update(now, 0, 0.0, tail, 0);
    }
    EXPECT_EQ(controller.current(), 3u);
}

TEST(TargetControllerTest, ClampRespectsSmallCapacity)
{
    TargetControllerParams params = make_params();
    params.capacity_slots = 4;
    TargetController controller(params);
    // initial=4 钳制到 [2,4]；大抖动期望超容量也被钳住。
    EXPECT_EQ(controller.current(), 4u);
    EXPECT_EQ(controller.update(1'000'000'000, 0, 0.0, 190.0, 0), 4u);
}

// ---- 默认取值与几何地板 ----

// 尾部分位数覆盖峰值：P99 本来就是尾部量，不需要 k 再放大。
// packet=3.646ms 时 tail=21ms → 21/3.646+1 ≈ 6.76 → 7 slots。
TEST(TargetControllerTest, TailMarginCoversJitterPeak)
{
    TargetControllerParams params;
    params.capacity_slots = 30;
    params.packet_ms = 3.646; // 175 帧 @48kHz（1400B 净荷 / 8B 每帧）
    TargetController controller(params);
    EXPECT_EQ(controller.update(1'000'000'000, 0, 0.0, 21.0, 0), 7u);
}

// 几何地板：一次 playback callback 消耗 geometric_floor 个包时，target 必须 ≥
// floor+1，否则每个 callback 都把 JB 抽空——与抖动无关的结构性下限。
TEST(TargetControllerTest, GeometricFloorRaisesFloor)
{
    TargetControllerParams params = make_params();
    params.geometric_floor_slots = 3; // 512 帧 callback / 175 帧每包
    TargetController controller(params);
    EXPECT_EQ(controller.min_target(), 4u);
    // 零抖动 + 零底噪：期望被地板抬到 4，而不是 min_target_slots 的 3。
    EXPECT_EQ(controller.update(1'000'000'000), 4u);
}

// 起步初值也不能低于地板（否则启动瞬间就落在结构性排空区）。
TEST(TargetControllerTest, GeometricFloorClampsInitialTarget)
{
    TargetControllerParams params = make_params();
    params.geometric_floor_slots = 4;
    TargetController controller(params);
    EXPECT_EQ(controller.min_target(), 5u);
    EXPECT_EQ(controller.current(), 5u);
}

// 下限旋钮压不到几何地板以下：地板无条件托底（target 低于它 = 每个 callback
// 必然把 JB 抽空，与抖动无关）。想再往下只能改
// config::JB_ADAPTIVE_DEFAULT_MIN_TARGET_SLOTS 重编译——CLI 不提供这条路径。
TEST(TargetControllerTest, MinTargetCannotGoBelowGeometricFloor)
{
    TargetControllerParams params = make_params();
    params.geometric_floor_slots = 3; // 地板 + 1 = 4
    params.min_target_slots = 2; // 显式压低：无效
    TargetController controller(params);
    EXPECT_EQ(controller.min_target(), 4u);
    // 零抖动 + 零底噪：target 落到几何地板的 4，而不是显式给的 2。
    EXPECT_EQ(controller.update(1'000'000'000), 4u);
}

// ---- 运行期几何地板校正（ClientRuntime 拿实际 callback 帧数后调用）----

// 抬高立即生效（current 低于新下限时经涨快分支拉起）；降低只放开下限，
// target 走跌侧限速回落，不瞬时跳变。
TEST(TargetControllerTest, UpdateGeometricFloorRecalibrates)
{
    TargetController controller(make_params());
    std::int64_t now = 1'000'000'000;
    ASSERT_EQ(controller.update(now), 3u); // 首拍全额 → 干净网下限 3

    // 实际 callback 帧数更大：floor 3 → 有效下限 4。
    controller.update_geometric_floor(3);
    EXPECT_EQ(controller.min_target(), 4u);
    // current(3) 低于新下限：desired=4 超死区，涨快分支单拍拉起。
    now += kPacketNs;
    EXPECT_EQ(controller.update(now), 4u);

    // floor 撤销（实际 callback 恢复小）：下限回 3，但 current 不瞬时跌——
    // 跌侧限速 1 格/秒，10ms 包间隔一拍只攒 0.01 格。
    controller.update_geometric_floor(0);
    EXPECT_EQ(controller.min_target(), 3u);
    now += kPacketNs;
    EXPECT_EQ(controller.update(now), 4u);
    // 长期干净：限速回落最终到 3。
    for (int i = 0; i < 200; ++i) {
        now += kPacketNs;
        controller.update(now);
    }
    EXPECT_EQ(controller.current(), 3u);
}

// 校正后的下限同样受容量钳制（floor 超容量 → 夹到容量，不溢出）。
TEST(TargetControllerTest, UpdateGeometricFloorClampedToCapacity)
{
    TargetControllerParams params = make_params();
    params.capacity_slots = 4;
    TargetController controller(params);
    controller.update_geometric_floor(8); // 地板远超容量
    EXPECT_EQ(controller.min_target(), 4u);
}

// ---- 欠载反馈闭环（细则 §3：underrun history 是 controller 的输入）----

TEST(TargetControllerTest, UnderrunRaisesTargetFloorAboveJitterOnlyValue)
{
    TargetController controller(make_params());
    std::int64_t now = 1'000'000'000;
    ASSERT_EQ(controller.update(now), 3u); // 干净网：期望 = min = 3
    now += kPacketNs;
    // 抖动不足以抬升（tail=0 → 0/10+1=1 < min），但发生 2 次欠载 →
    // 下限被顶到 3+2 = 5。预测项管不到的事，反馈项必须管到。
    EXPECT_EQ(controller.update(now, 2u, 0.0, 0.0, 0), 5u);
}

TEST(TargetControllerTest, UnderrunPenaltyDecaysBackWhenUnderrunsStop)
{
    TargetController controller(make_params());
    std::int64_t now = 1'000'000'000;
    controller.update(now, 3u);
    ASSERT_EQ(controller.current(), 6u);
    // 不再欠载：衰减 0.5 槽/秒。0.5s（50 包 @10ms）后 penalty=2.5 → 下限 5。
    for (int i = 0; i < 50; ++i) {
        now += kPacketNs;
        controller.update(now, 3u);
    }
    EXPECT_EQ(controller.min_target() + static_cast<std::uint32_t>(controller.underrun_penalty()), 5u);
    // 跌侧限速仍在（1 格/秒），所以 0.5s 最多降 1 格。
    EXPECT_GE(controller.current(), 5u);
    // 长期无欠载 → 回到纯预测项给出的 min。
    for (int i = 0; i < 800; ++i) {
        now += kPacketNs;
        controller.update(now, 3u);
    }
    EXPECT_EQ(controller.current(), 3u);
    EXPECT_EQ(controller.underrun_penalty(), 0.0);
}

TEST(TargetControllerTest, UnderrunPenaltyIsCapped)
{
    TargetControllerParams params = make_params();
    params.underrun_penalty_max_slots = 4;
    TargetController controller(params);
    // 一次灌 100 次欠载：抬升被 max 封住，不会把整个 buffer 吃满。
    EXPECT_EQ(controller.update(1'000'000'000, 100u), 7u);
    EXPECT_LE(controller.underrun_penalty(), 4.0);
}

TEST(TargetControllerTest, UnderrunFeedbackDisabledByDefaultInComponent)
{
    TargetController controller(make_params());
    // 不传欠载计数（组件单独使用）：行为与 Phase 1 完全一致。
    EXPECT_EQ(controller.update(1'000'000'000), 3u);
    EXPECT_EQ(controller.underrun_penalty(), 0.0);
}

// ---- stall 峰值项：margin = max(尾部项, min(stall_peak/包周期 + 1, CAP)) ----

TEST(TargetControllerTest, StallPeakRaisesTargetAboveJitterOnlyValue)
{
    // 门槛设为 0：本用例验证"峰值抬高 target"这个机制，不验证产品默认的 100ms 门槛。
    auto params = make_params();
    params.stall_significant_ms = 0.0;
    TargetController controller(params);
    std::int64_t now = 1'000'000'000;
    ASSERT_EQ(controller.update(now), 3u); // 干净网：期望 = min = 3
    now += kPacketNs;
    // 尾部只有 0ms（0/10+1 = 1 槽，被 min 盖住），但近期有 50ms stall
    // 峰值 → margin = max(1, 50/10 + 1) = 6 → target = 6。被 stall 门剔除
    // 出 J 的拥塞尾部，必须由峰值项抬起来。
    EXPECT_EQ(controller.update(now, 0u, 50.0, 0.0, 0), 6u);
}

TEST(TargetControllerTest, StallPeakBelowJitterMarginIsIgnored)
{
    TargetController controller(make_params());
    // 尾部项 = 50/10+1 = 6 槽 > stall 峰值项 20/10+1 = 3 → 谁大听谁，
    // 峰值项不改变尾部项已经够高的场景（不重复计）。
    EXPECT_EQ(controller.update(1'000'000'000, 0u, 20.0, 50.0, 0), 6u);
}

// stall 峰值项上限：stall 是"已经发生的恢复风险信号"，不是 steady-state
// 延迟要求——孤立大 stall 的 margin 贡献被 JB_ADAPTIVE_STALL_PEAK_CAP_SLOTS
// （默认 12）限幅，超出的恢复交给欠载惩罚 + reanchor，不再买入十几槽的
// 延迟债务（双机实测 59.6ms stall：限幅前 target 7→17，随后 DROP 还债风暴）。
TEST(TargetControllerTest, StallMarginCappedByConstant)
{
    // 显式钉住 cap：本用例测的是"margin 被 cap 限幅"这条**语义**，不是默认取值
    // ——默认取值 2026-10 由 8 上调到 12，改由下面 StallPeakCapDefaultsToConfig
    // Constant 单独钉（与本文件 make_params() 的一贯做法一致）。
    TargetControllerParams params = make_params();
    params.stall_peak_cap_slots = 8.0;
    TargetController controller(params);
    // 170ms 极端 stall：峰值项 = min(170/10 + 1, 8) = 8（限幅前是 18）。
    // 结构上限（30）不再被 stall 触发——margin cap 先一步接住。
    EXPECT_EQ(controller.update(1'000'000'000, 0u, 170.0, -1.0, 0), 8u);
    EXPECT_EQ(controller.margin_source(), aqua::audio::TargetMarginSource::StallPeak);
    EXPECT_FALSE(controller.cap_bound());
}

// 组件默认的 stall 峰值上限必须等于 config 常量。本文件其它用例一律显式钉住
// 参数以免随默认漂移，于是"默认值本身"需要单独钉——本次 cap 由 8 上调到 12
// 时，只有 StallMarginCappedByConstant 因隐式依赖而失败，没有用例报出"默认
// 值变了"，这条补上那个缺口。
TEST(TargetControllerTest, StallPeakCapDefaultsToConfigConstant)
{
    const double cap = aqua::config::JB_ADAPTIVE_STALL_PEAK_CAP_SLOTS;
    TargetController controller(make_params()); // 不覆盖 cap ⇒ 走组件默认
    // 500ms 的 stall 远超 cap：margin 峰值项被限幅，target = ceil(clamp(cap))。
    EXPECT_EQ(controller.update(1'000'000'000, 0u, 500.0, -1.0, 0),
        static_cast<std::uint32_t>(cap));
    EXPECT_EQ(controller.margin_source(), aqua::audio::TargetMarginSource::StallPeak);
    EXPECT_FALSE(controller.cap_bound());
}

// 结构上限仍兜尾部一侧：stall 侧由 margin cap 限幅后，max_target 的角色
// 退回"极端 gain / 极端 J 的最终护栏"。
TEST(TargetControllerTest, StructuralCapClampsJitterMargin)
{
    TargetControllerParams params = make_params();
    params.capacity_slots = 12; // 组件口径：capacity 即 target 上限
    TargetController controller(params);
    // tail=190ms → 190/10+1 = 20 槽需求，被结构上限夹到 12。
    EXPECT_EQ(controller.update(1'000'000'000, 0, 0.0, 190.0, 0), 12u);
    EXPECT_TRUE(controller.cap_bound());
}

// target reason 诊断：margin 胜出方与上下限夹持状态必须可读（细则 §11：
// target 为什么变必须可解释，不能靠 tail/stall_peak/penalty 倒推）。
TEST(TargetControllerTest, MarginSourceReported)
{
    // 同 StallPeakRaisesTargetAboveJitterOnlyValue：验证"谁主导 margin"的机制，
    // 显式关闭 100ms 的显著性门槛。
    auto params = make_params();
    params.stall_significant_ms = 0.0;
    TargetController controller(params);
    std::int64_t now = 1'000'000'000;
    // 干净网：margin=0 被下限托住（floor binding）。
    controller.update(now);
    EXPECT_EQ(controller.margin_source(), aqua::audio::TargetMarginSource::TailQuantile);
    EXPECT_TRUE(controller.floor_bound());
    EXPECT_FALSE(controller.cap_bound());
    // 尾部主导：50/10+1 = 6 槽 > min。
    now += kPacketNs;
    controller.update(now, 0, 0.0, 50.0, 0);
    EXPECT_EQ(controller.margin_source(), aqua::audio::TargetMarginSource::TailQuantile);
    EXPECT_FALSE(controller.floor_bound());
    // stall 峰值主导：max(0/10+1, min(50/10+1, 8)) = max(1, 6) = 6。
    now += kPacketNs;
    controller.update(now, 0u, 50.0, 0.0, 0);
    EXPECT_EQ(controller.margin_source(), aqua::audio::TargetMarginSource::StallPeak);
    EXPECT_FALSE(controller.floor_bound());
}

TEST(TargetControllerTest, StallPeakDisabledByDefaultInComponent)
{
    TargetController controller(make_params());
    // 不传峰值（组件单独使用）：退回纯尾部项（此处无尾部观测 → 地板）。
    EXPECT_EQ(controller.update(1'000'000'000), 3u);
}

// floor_target() 必须与构造后的 min_target() 一致：ClientRuntime 用它决定起步
// 水位（那时 controller 还没建），两处口径一旦漂移就会出现"起步值低于几何
// 地板"的窗口。
TEST(TargetControllerTest, FloorTargetMatchesConstructedMinTarget)
{
    auto check = [](const TargetControllerParams& p) {
        TargetController controller(p);
        EXPECT_EQ(TargetController::floor_target(p), controller.min_target());
        EXPECT_GE(controller.current(), controller.min_target());
    };
    check(make_params());
    TargetControllerParams granted = make_params();
    granted.geometric_floor_slots = 3;
    check(granted);
    TargetControllerParams tiny = make_params();
    tiny.capacity_slots = 4;
    tiny.geometric_floor_slots = 8; // 地板超过容量：必须被钳到容量，不能溢出
    check(tiny);
}

// ---- 涨后 dwell 峰值保持（防 Wi-Fi 省电发包导致的 target 微跳）----

TEST(TargetControllerTest, RiseDwellPinsTargetWhileJitterOscillates)
{
    TargetControllerParams params = make_params();
    params.rise_dwell_ms = 3000.0;
    TargetController controller(params);
    std::int64_t now = 1'000'000'000;
    controller.update(now);
    ASSERT_EQ(controller.current(), 3u);
    // 涨到 6（tail=50 → 50/10+1=6）。
    now += kPacketNs;
    ASSERT_EQ(controller.update(now, 0, 0.0, 50.0, 0), 6u);
    // 随后尾部在"该降"与"该持平"间快速摆动（desired 3 ↔ 6），3s 窗口内：
    // target 必须钉在 6，一格不许跌。
    for (int i = 0; i < 20; ++i) { // 20 包 @10ms = 200ms
        now += kPacketNs;
        const double tail = (i % 2 == 0) ? -1.0 : 50.0;
        const auto target = controller.update(now, 0, 0.0, tail, 0);
        EXPECT_EQ(target, 6u) << "dwell 窗口内不得下跌 packet " << i;
    }
    // 窗口（3s）过后，持续低 J → 允许回落。从 6 跌回 3 还需 3 槽 = 3s，
    // 加上 dwell 的 3s 共约 6s，跑 8s（800 包）确保到底。
    for (int i = 0; i < 800; ++i) {
        now += kPacketNs;
        controller.update(now);
    }
    EXPECT_EQ(controller.current(), 3u);
}

TEST(TargetControllerTest, RiseDuringDwellRefreshesWindow)
{
    TargetControllerParams params = make_params();
    params.rise_dwell_ms = 3000.0;
    TargetController controller(params);
    std::int64_t now = 1'000'000'000;
    controller.update(now);
    now += kPacketNs;
    ASSERT_EQ(controller.update(now, 0, 0.0, 50.0, 0), 6u); // 涨到 6，记下 t1
    // 窗口内又一次恶化（desired 更高）→ 仍然即时上涨，且窗口从新涨点重算。
    for (int i = 0; i < 200; ++i) { // 2s 后
        now += kPacketNs;
        controller.update(now, 0, 0.0, 50.0, 0);
    }
    now += kPacketNs;
    ASSERT_EQ(controller.update(now, 0, 0.0, 150.0, 0), 16u); // ceil(150/10+1)=16，立即涨
    // 新窗口内（3s）J 掉到 0 → 仍锁跌。
    for (int i = 0; i < 200; ++i) { // 2s
        now += kPacketNs;
        EXPECT_EQ(controller.update(now), 16u);
    }
}

TEST(TargetControllerTest, ZeroDwellDisablesPeakHold)
{
    TargetControllerParams params = make_params();
    params.rise_dwell_ms = 0.0; // 关 dwell：退回纯限速行为
    TargetController controller(params);
    std::int64_t now = 1'000'000'000;
    controller.update(now, 0, 0.0, 50.0, 0);
    ASSERT_EQ(controller.current(), 6u);
    // 持续低 J：1 槽/秒限速，1s（100 包）后降 1 格。
    for (int i = 0; i < 100; ++i) {
        now += kPacketNs;
        controller.update(now);
    }
    EXPECT_EQ(controller.current(), 5u);
}

// estimator → controller 联动：合成 trace 驱动全链，验收 §13 四条轨迹。
struct TraceFeeder {
    JitterEstimator estimator { 48000, 480 };
    TargetController controller { make_params() };
    std::uint16_t seq = 0;
    std::uint32_t timestamp = 0;
    std::int64_t arrival_ns = 1'000'000'000;

    std::uint32_t packet(double arrival_jitter_ms = 0.0)
    {
        timestamp += 480;
        arrival_ns += kPacketNs + static_cast<std::int64_t>(arrival_jitter_ms * 1'000'000.0);
        estimator.observe(seq, timestamp, 0xABu, arrival_ns);
        ++seq;
        const auto estimates = estimator.estimates();
        return controller.update(arrival_ns, 0, estimates.stall_peak_ms,
            estimates.tail_p99_ms, estimates.stall_events);
    }
};

TEST(TargetControllerTest, EndToEndCleanLanDropsAndJitterRaises)
{
    TraceFeeder feeder;
    // clean 200 包：target 从 4 降到 min=3。
    for (int i = 0; i < 200; ++i) {
        feeder.packet();
    }
    EXPECT_EQ(feeder.controller.current(), 3u);

    // ±30ms 抖动 200 包：P99→~30，期望 ceil(30/10+1)=4，超死区涨到 ≥4。
    // （±20ms 时 P99≈20 → margin=3 = 地板，target 不动——尾部只对真尾部反应，
    // 这正是它比均值不神经质的地方；要演示"抖动抬升"需要更大的摆幅。）
    for (int i = 0; i < 200; ++i) {
        feeder.packet(i % 2 == 0 ? 30.0 : -30.0);
    }
    EXPECT_GE(feeder.controller.current(), 4u);
    const auto peak = feeder.controller.current();

    // 恢复干净 1s（100 包）：限速 1 格/s，最多降 1 格。
    for (int i = 0; i < 100; ++i) {
        feeder.packet();
    }
    EXPECT_GE(feeder.controller.current(), peak - 1);
    EXPECT_LE(feeder.controller.current(), peak);
}

TEST(TargetControllerTest, EndToEndSteadyJitterDoesNotOscillate)
{
    TraceFeeder feeder;
    for (int i = 0; i < 100; ++i) {
        feeder.packet();
    }
    // 稳定 ±8ms 抖动 30s：记录 target 极差，不许锯齿。
    std::uint32_t floor = feeder.controller.current();
    std::uint32_t ceiling = floor;
    for (int i = 0; i < 3000; ++i) {
        const auto target = feeder.packet(i % 2 == 0 ? 8.0 : -8.0);
        floor = std::min(floor, target);
        ceiling = std::max(ceiling, target);
    }
    EXPECT_LE(ceiling - floor, 2u);
}

// ---- 尾部分位数抖动项 ----
// 口径：抖动项 = P99/包周期 + 1 包相位余量；无尾部观测（tail<0）时为 0。


TEST(TargetControllerTest, TailMarginDrivesTarget)
{
    TargetController controller(make_params()); // packet_ms=10, min=3, max=30
    // tail=25ms：active = 25/10+1 = 3.5 → desired = ceil(夹[3,30]) = 4。
    // tail=0 → margin=1 < min=3，src 仍记 TailQuantile。
    EXPECT_EQ(controller.update(1'000'000'000, 0, 0.0, 25.0), 4u);
    EXPECT_EQ(controller.margin_source(), aqua::audio::TargetMarginSource::TailQuantile);
    EXPECT_EQ(controller.current(), 4u);
}

TEST(TargetControllerTest, ColdStartFallsBackToFloorWithoutTail)
{
    TargetController controller(make_params());
    // 无尾部观测（冷启动）：抖动项为 0，desired 直接落地板；胜出方仍记
    // TailQuantile（stall 0 不大于抖动项 0）。
    EXPECT_EQ(controller.update(1'000'000'000), 3u);
    EXPECT_EQ(controller.margin_source(), aqua::audio::TargetMarginSource::TailQuantile);
    EXPECT_TRUE(controller.floor_bound());
}

TEST(TargetControllerTest, StormHoldFreezesFallsButNotRises)
{
    TargetController controller(make_params()); // dwell=0，排除锁跌干扰
    constexpr std::int64_t t0 = 1'000'000'000;
    constexpr std::int64_t k10ms = 10'000'000;
    constexpr std::int64_t k2s = 2'000'000'000;
    EXPECT_EQ(controller.update(t0, 0, 0.0, 50.0, 0), 6u); // tail=6，首拍全额
    // 5 个 stall 事件进窗（开窗，不判定）：desired=3，跌速房 0.01 格，原地 6。
    EXPECT_EQ(controller.update(t0 + k10ms, 0, 0.0, -1.0, 5), 6u);
    EXPECT_EQ(controller.path(), aqua::audio::TargetPath::Fall);
    // +2s 到窗边界：5 事件/2s = 2.5/s ≥ 1 → 风暴，冻结在 6。
    EXPECT_EQ(controller.update(t0 + k10ms + k2s, 0, 0.0, -1.0, 5), 6u);
    EXPECT_EQ(controller.path(), aqua::audio::TargetPath::StormHold);
    // 风暴中继续无事件：仍冻结（窗口未到期不重判）。
    EXPECT_EQ(controller.update(t0 + k10ms + k2s + k10ms, 0, 0.0, -1.0, 5), 6u);
    EXPECT_EQ(controller.path(), aqua::audio::TargetPath::StormHold);
    // 风暴中恶化：涨仍即时（tail=18 → 18）。
    EXPECT_EQ(controller.update(t0 + k10ms + k2s + 2 * k10ms, 0, 0.0, 170.0, 5), 18u);
    EXPECT_EQ(controller.path(), aqua::audio::TargetPath::Rise);
}

TEST(TargetControllerTest, StormExitsAfterCalmWindow)
{
    TargetController controller(make_params());
    constexpr std::int64_t t0 = 1'000'000'000;
    constexpr std::int64_t k10ms = 10'000'000;
    constexpr std::int64_t k2s = 2'000'000'000;
    EXPECT_EQ(controller.update(t0, 0, 0.0, 50.0, 0), 6u);
    EXPECT_EQ(controller.update(t0 + k10ms, 0, 0.0, -1.0, 5), 6u);
    EXPECT_EQ(controller.update(t0 + k10ms + k2s, 0, 0.0, -1.0, 5), 6u);
    EXPECT_EQ(controller.path(), aqua::audio::TargetPath::StormHold);
    // +2s 无新事件：完整窗口零事件 → 退出风暴，跌速 1/s × 2s = 2 格 → 6→4。
    EXPECT_EQ(controller.update(t0 + k10ms + 2 * k2s, 0, 0.0, -1.0, 5), 4u);
    EXPECT_EQ(controller.path(), aqua::audio::TargetPath::Fall);
}

TEST(TargetControllerTest, StormNeedsSustainedRateToEnter)
{
    TargetController controller(make_params());
    constexpr std::int64_t t0 = 1'000'000'000;
    constexpr std::int64_t k10ms = 10'000'000;
    constexpr std::int64_t k2s = 2'000'000'000;
    EXPECT_EQ(controller.update(t0, 0, 0.0, 50.0, 0), 6u);
    EXPECT_EQ(controller.update(t0 + k10ms, 0, 0.0, -1.0, 1), 6u);
    // 1 事件/2s = 0.5/s < 1：不成暴，正常跌（2s 房 2 格 → 6→4）。
    EXPECT_EQ(controller.update(t0 + k10ms + k2s, 0, 0.0, -1.0, 1), 4u);
    EXPECT_EQ(controller.path(), aqua::audio::TargetPath::Fall);
}

// ---- 远距快速跌落（overhang 对冲）----
// 跌速 0.2/s 下 19→4 要 75 秒（风暴过后水位偏高 FILL 不断）；
// 距离 ≥4 槽时 4 倍速，近平衡区保持慢速（chatter 抑制不受影响）。

TEST(TargetControllerTest, FarFallAcceleratesWhenFar)
{
    TargetControllerParams params = make_params();
    params.fall_rate_slots_per_sec = 0.2; // 产品默认值（make_params 钉的是 1.0）
    TargetController controller(params);
    constexpr std::int64_t t0 = 1'000'000'000;
    constexpr std::int64_t k1s = 1'000'000'000;
    EXPECT_EQ(controller.update(t0, 0, 0.0, 170.0, 0), 18u); // tail=18，首拍全额
    // 距离 15 ≥ 4 → 0.8/s：5 秒跌 4 格到 14（纯 0.2/s 只到 17）。
    for (int i = 1; i <= 5; ++i) {
        controller.update(t0 + i * k1s);
    }
    EXPECT_EQ(controller.current(), 14u);
    EXPECT_EQ(controller.path(), aqua::audio::TargetPath::Fall);
}

TEST(TargetControllerTest, SelectPenaltyEventsToleratesInaudibleGaps)
{
    using aqua::audio::select_penalty_events;
    // conceal 开：被盖住的缺口不计罚，只有封顶溢出（可闻）才计罚。
    EXPECT_EQ(select_penalty_events(true, 0, 0), 0u);
    EXPECT_EQ(select_penalty_events(true, 6, 0), 0u); // 6 次孤立单槽，全被掩盖
    EXPECT_EQ(select_penalty_events(true, 1, 2), 2u); // 5 槽连洞：3 掩盖 + 2 溢出
    // conceal 关：每个缺口都是静音，退回 underrun_events（旧行为）。
    EXPECT_EQ(select_penalty_events(false, 0, 0), 0u);
    EXPECT_EQ(select_penalty_events(false, 6, 0), 6u);
    EXPECT_EQ(select_penalty_events(false, 1, 2), 1u); // saturated 恒为 0，不看它
}

TEST(TargetControllerTest, NearFieldKeepsSlowFall)
{
    TargetControllerParams params = make_params();
    params.fall_rate_slots_per_sec = 0.2;
    TargetController controller(params);
    constexpr std::int64_t t0 = 1'000'000'000;
    constexpr std::int64_t k1s = 1'000'000'000;
    EXPECT_EQ(controller.update(t0, 0, 0.0, 30.0, 0), 4u); // tail=4，首拍全额
    // 距离 1 < 4 → 0.2/s：4 秒不动，第 5 秒跌 1 格。
    for (int i = 1; i <= 4; ++i) {
        EXPECT_EQ(controller.update(t0 + i * k1s), 4u) << "second " << i;
    }
    EXPECT_EQ(controller.update(t0 + 5 * k1s), 3u);
}

} // namespace

// 结构下限的口径：一次 pull + 一个 10ms 采集块，再减 1（floor_target 会 +1）。
// 这条公式是实测出来的：只按 pull 算会让播放头消费比生产快 ~20%，每 40ms 饿死一次。
TEST(TargetControllerTest, GeometricFloorCountsOnePullPlusOneCaptureBlock)
{
    // 48k / F=175 / pull=336 / 10ms 采集块（480 帧）：
    //   ceil((336 + 480) / 175) = ceil(4.66) = 5 → floor_target = 6 槽 = 21.9ms
    EXPECT_EQ(aqua::audio::geometric_floor_slots(336, 175, 48000), 5u);
    // Opus（F=480，粗槽 ≥9ms）：ceil(816/480)=2，粗槽再 +1 → floor_target = 4 槽 = 40ms
    // （实测 2 槽仍每 ~30ms 饿死一次，3 槽才干净）
    EXPECT_EQ(aqua::audio::geometric_floor_slots(336, 480, 48000), 3u);
    // 病态/未就绪输入
    EXPECT_EQ(aqua::audio::geometric_floor_slots(0, 175, 48000), 0u);
    EXPECT_EQ(aqua::audio::geometric_floor_slots(336, 0, 48000), 0u);
    // 采样率未知时退化成"一个包作为一块"
    EXPECT_EQ(aqua::audio::geometric_floor_slots(336, 175, 0), 3u);
}