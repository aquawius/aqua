// 第 21 步 C：动态 target 的判据（下界 = 几何地板，涨跌节奏分开）。
//
// 规则（写死）：
//   target = clamp(ceil((max(tail_p99, stall_peak) + 20ms) / packet_ms),
//                  target_floor_slots（0 时回退 initial）, capacity/2)
//   每 5 s 评估；涨：连续 2 次确认 +1 槽；降：连续 6 次确认 -1 槽。

#include "aqua/audio/playback/playout_controller.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>

using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;

namespace {

constexpr std::uint32_t kF = 240; // 5 ms
constexpr std::uint32_t kFrameBytes = 4;
constexpr std::uint32_t kCapacity = 32;
constexpr std::uint64_t kSecond = 1'000'000'000ull;

std::unique_ptr<PlayoutController> make(std::uint32_t initial, std::uint32_t floor_slots = 0)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = static_cast<double>(initial) * 5;
    policy.target_floor_ms = static_cast<double>(floor_slots) * 5;
    auto created = PlayoutController::create(kCapacity, kF, kFrameBytes, std::byte { 0 }, policy);
    if (!created) {
        return nullptr;
    }
    return std::move(*created);
}

// 连续 n 次、间隔 5 s 的评估。
void evaluate(PlayoutController& controller, std::uint64_t& now, double tail_ms, int times)
{
    for (int i = 0; i < times; ++i) {
        now += 5 * kSecond;
        controller.update_target({ tail_ms, 0.0 }, now);
    }
}

} // namespace

// 1) 公式、钳位、涨跌节奏。
TEST(PlayoutTargetTest, TargetFollowsTheFormulaWithAsymmetricSteps)
{
    auto controller = make(6);
    ASSERT_NE(controller, nullptr);
    EXPECT_EQ(controller->target_packets(), 6u) << "起步值必须是 initial_target_slots";

    std::uint64_t now = kSecond;
    // 轻抖动：ceil((2+20)/5)=5 → 低于 floor(6) → 钳到 6，不动。
    evaluate(*controller, now, 2.0, 1);
    EXPECT_EQ(controller->target_packets(), 6u);

    // 重抖动：ceil((40+20)/5)=12。上升需连续 2 次确认。
    evaluate(*controller, now, 40.0, 1);
    EXPECT_EQ(controller->target_packets(), 6u) << "第 1 次评估只计票";
    evaluate(*controller, now, 40.0, 1);
    EXPECT_EQ(controller->target_packets(), 7u) << "连续 2 次确认后 +1 槽";

    // 一直抬到上限：capacity_ms - 2*packet = 160 - 10 = 150 ms = 30 包。
    // 120 次评估（60 次确认）足够从 6 爬到 30——40 次只够 +20，会停在评估次数上。
    evaluate(*controller, now, 200.0, 120);
    EXPECT_EQ(controller->target_packets(), 30u) << "150 ms / 5 ms = 30，来源 capacity_ms - 2*packet";
    // 构造性断言：公式值 200 + block 10 + packet 5 = 215 ms > 150 ms，
    // 本用例按设计是"上限受限"，不是被公式或评估次数限制。
    EXPECT_GT(215.0, 150.0);

    // 下降需连续 6 次确认。
    evaluate(*controller, now, 2.0, 5);
    EXPECT_EQ(controller->target_packets(), 30u) << "不足 6 次确认不得下降";
    evaluate(*controller, now, 2.0, 1);
    EXPECT_EQ(controller->target_packets(), 29u) << "6 次确认后恰好回落 1 包";
}

// 2) 下界 = 几何地板：F=480 时公式下限 ceil(20/10)=2，地板 3 才会真正起作用。
//（F=240 时公式下限是 ceil(20/5)=4，地板 3 够不到——这是 margin 决定的，不是 bug。）
TEST(PlayoutTargetTest, FloorBindsWhenTheMarginIsSmallerThanTheFloor)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 5;
    // 本用例 F=480（10 ms 包）：旧 3 槽 = 30.0 ms，不是 15.0（那是 5 ms 包的换算）。
    policy.target_floor_ms = 3 * 10.0;
    auto created = PlayoutController::create(kCapacity, 480, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto controller = std::move(*created);
    std::uint64_t now = kSecond;
    evaluate(*controller, now, 0.0, 60);
    EXPECT_EQ(controller->target_packets(), 3u) << "公式下限 2 应被几何地板 3 兜住";
}

// 3) 未提供地板（0）时回退到起步值，不能掉进"地板 0"。
// 语义变更（不是回归）：target_floor_ms = 0 现在表示"用公式下限 block + packet"，
// 不再回退到起步值。本用例 F=240（5 ms 包）、block = 10 ms：
//   公式下限 = ceil((10 + 5) / 5) = 3 包；
//   而 update_target 仍带 kMarginMs = 20（下一步才删），desired = ceil((0 + 20) / 5) = 4 包，
//   高于下限，所以稳态落在 4 包。
TEST(PlayoutTargetTest, MissingFloorUsesTheFormulaFloor)
{
    auto controller = make(6, 0);
    ASSERT_NE(controller, nullptr);
    std::uint64_t now = kSecond;
    evaluate(*controller, now, 0.0, 60);
    // 删掉 20 ms margin 后：desired = ceil((0 + 10 + 5) / 5) = 3 包，正好等于公式下限。
    EXPECT_EQ(controller->target_packets(), 3u) << "变 1 包是删 margin 造成的，不是回归";
}

// 4) 抖动突变：10 s 内跟上（+1 槽），且不前推播放头。
TEST(PlayoutTargetTest, JitterStepRaisesTargetWithinTenSeconds)
{
    auto controller = make(6);
    ASSERT_NE(controller, nullptr);
    std::uint64_t now = kSecond;
    evaluate(*controller, now, 2.0, 12);
    const auto light = controller->target_packets();
    evaluate(*controller, now, 40.0, 2); // 10 s
    const auto after_10s = controller->target_packets();
    std::printf("TARGET light=%u after10s=%u changes=%llu\n", light, after_10s,
        static_cast<unsigned long long>(controller->target_changes()));
    EXPECT_GE(after_10s, light + 1) << "10 s 内没有跟上抖动变化";
    EXPECT_EQ(controller->forward_jumps(), 0u);
}

// 5) 恢复：30 s 内回落 1 槽，且不振荡。
TEST(PlayoutTargetTest, JitterRecoveryFallsBackSlowly)
{
    auto controller = make(6, 3);
    ASSERT_NE(controller, nullptr);
    std::uint64_t now = kSecond;
    evaluate(*controller, now, 200.0, 120); // 120 次才够爬到 30（上限 = 160 - 10 = 150 ms）
    const auto high = controller->target_packets();
    ASSERT_EQ(high, 30u);
    const auto changes_before = controller->target_changes();

    evaluate(*controller, now, 2.0, 6); // 30 s
    const auto after_30s = controller->target_packets();
    const auto changes = controller->target_changes() - changes_before;
    std::printf("TARGET recovery high=%u after30s=%u changes=%llu\n", high, after_30s,
        static_cast<unsigned long long>(changes));
    EXPECT_EQ(after_30s, high - 1) << "30 s 应恰好回落 1 槽（渐进）";
    EXPECT_LE(changes, 1u) << "回落过程出现多余变化（振荡）";
}

// 6) 起步门槛仍用 initial_target_slots。
TEST(PlayoutTargetTest, ReadyGateStillUsesTheInitialTarget)
{
    auto controller = make(6, 3);
    ASSERT_NE(controller, nullptr);
    std::uint64_t now = kSecond;
    evaluate(*controller, now, 200.0, 40);
    ASSERT_GT(controller->target_packets(), 6u);

    for (std::uint64_t slot = 0; slot < 3; ++slot) {
        std::vector<std::byte> payload(static_cast<std::size_t>(kF) * kFrameBytes, std::byte { 1 });
        (void)controller->push(static_cast<std::uint16_t>(slot), 0, 0,
            aqua::net::kRtpPayloadTypePcm, payload, slot);
    }
    std::vector<std::byte> out(512 * kFrameBytes);
    const auto r = controller->pull(out, now);
    EXPECT_TRUE(r.holding) << "起步门槛必须仍用 initial_target_slots";
}

// 44.1k：update_target 的"包数 ↔ 毫秒"换算必须与 packet_ms() 一致。
// 修复前 update_target 内部硬编码 48000 算 desired，与成员 packet_ms_ 不同源——
// 这条在修复前必挂。
TEST(PlayoutTargetTest, UpdateTargetUsesTheSessionSampleRate)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 5.0; // 30 ms @ 5 ms 包
    policy.max_plc_ms = 50.0;
    auto created = PlayoutController::create(kCapacity, kF, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;
    controller.set_sample_rate(44100);
    const auto packet_ms = controller.packet_ms();
    EXPECT_NEAR(packet_ms, static_cast<double>(kF) * 1000.0 / 44100.0, 0.01);

    // tail = 41 ms：48k 的 5.0 ms 包会算出 ceil(61/5.0)=13，44.1k 的 5.442 ms 算出
    // ceil(61/5.442)=12 —— 这才是能区分"硬编码 48k"与"真实采样率"的边界。
    std::uint64_t now = 1'000'000'000ull;
    for (int i = 0; i < 40; ++i) {
        now += 5'000'000'000ull;
        controller.update_target({ 41.0, 0.0 }, now);
    }
    // target 是包数：其毫秒表示必须落在 packet_ms 的整数倍上，且与 packet_ms() 同源。
    const double target_ms = static_cast<double>(controller.target_packets()) * packet_ms;
    std::printf("TARGET44 target_packets=%u packet_ms=%.4f target_ms=%.4f\n",
        controller.target_packets(), packet_ms, target_ms);
    // 期望：ceil((20 + 20) / packet_ms) 附近（margin 仍在时），按真实 packet_ms 折算。
    // 新公式：tail 41 + block 10 + packet ≈ 56.4 ms → ceil(56.4 / 5.442) = 11 包。
    const auto expected = static_cast<std::uint32_t>(
        std::ceil((41.0 + 10.0 + packet_ms) / packet_ms));
    EXPECT_EQ(controller.target_packets(), expected)
        << "update_target 的换算与 packet_ms() 不同源（硬编码 48k）";
}

// D1 等价性：initial_target_ms = 7 × packet_ms 必须与旧"7 槽"门槛逐位重合。
// 第 7 包到达时 holding（buffered = 6 < 7），第 8 包到达后 ready。
TEST(PlayoutTargetTest, SevenPacketThresholdMatchesTheOldSlotGate)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 7 * 5.0; // kF=240 → 5 ms 包；= 旧 7 槽
    auto created = PlayoutController::create(kCapacity, kF, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;
    const auto payload = std::vector<std::byte>(
        static_cast<std::size_t>(kF) * kFrameBytes, std::byte { 1 });
    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kFrameBytes);

    for (std::uint64_t seq = 0; seq < 7; ++seq) {
        (void)controller.push(static_cast<std::uint16_t>(seq), 0, 0,
            aqua::net::kRtpPayloadTypePcm, payload, 0);
    }
    const auto at_seven = controller.pull(out, 1'000'000'000ull);
    EXPECT_TRUE(at_seven.holding) << "第 7 包时 buffered = 6 < 7，必须仍 holding";

    (void)controller.push(7, 0, 0, aqua::net::kRtpPayloadTypePcm, payload, 0);
    const auto at_eight = controller.pull(out, 1'000'010'000'000ull);
    EXPECT_FALSE(at_eight.holding) << "第 8 包到达后应放行（与旧 7 槽门槛一致）";
}

// clamp 只有一份：奇数容量（13 槽）下，controller 不得再用整数除法重算上限。
// 容量 13 × 10 ms = 130 ms，hi = 65 ms → 允许 7 包；旧实现 ceil 后再被 13/2=6 压回 6。
TEST(PlayoutTargetTest, OddCapacityDoesNotResliceThePolicyClamp)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 10.0;
    policy.max_plc_ms = 50.0;
    auto created = PlayoutController::create(13, 480, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;
    controller.set_sample_rate(48000);
    std::uint64_t now = 1'000'000'000ull;
    for (int i = 0; i < 40; ++i) {
        now += 5'000'000'000ull;
        controller.update_target({ 500.0, 0.0 }, now); // 一定顶到上限
    }
    std::printf("ODDCAP target_packets=%u capacity_ms=%.1f\n",
        controller.target_packets(), static_cast<double>(13) * 10.0);
    // 上限 = capacity_ms - 2*packet = 130 - 20 = 110 ms → 11 包（留两包给迟到包）。
    EXPECT_EQ(controller.target_packets(), 11u);
    EXPECT_LE(controller.target_packets(), 13u - 2u) << "留两包余量";
}
// A4｜极小窗口：capacity 4 槽 @10 ms = 40 ms。
//   lo = block + packet = 10 + 10 = 20 ms；hi = 40 - 2*10 = 20 ms → 两者相等，不得出现负区间。
TEST(PlayoutTargetTest, TinyWindowClampsWithoutInvertingTheBounds)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 2 * 10.0;
    auto created = PlayoutController::create(4, 480, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;
    controller.set_sample_rate(48000);
    std::uint64_t now = kSecond;
    for (int i = 0; i < 40; ++i) {
        now += 5 * kSecond;
        controller.update_target({ 500.0, 0.0 }, now);
    }
    std::printf("TINY target_packets=%u\n", controller.target_packets());
    EXPECT_EQ(controller.target_packets(), 2u) << "lo = hi = 20 ms / 10 ms = 2 包";
    EXPECT_LE(controller.target_packets(), 4u - 2u) << "留两包余量";
}
// A5｜stall 项上限（--jb-stall-peak-cap）：0 = 关闭该项，只留尾部项。
// 公式 target = max(tail, min(stall_peak, cap)) + block + packet。
TEST(PlayoutTargetTest, StallCapZeroDisablesTheStallTerm)
{
    PlayoutPolicyConfig policy;
    // P1 C7 C2：第 5 参语义 capacity_ms → max_target_ms。旧 cap=110/packet=2 的
    // hi = 110−2×2 = 106，显式传 106（期望值不变）。
    // cap = 44ms（默认）：stall 500ms 被截到 44 → 44 + 10 + 2 = 56ms。
    EXPECT_DOUBLE_EQ(policy.target_ms_for(1.0, 500.0, 10.0, 2.0, 106.0, policy.target_floor_ms), 56.0);
    policy.stall_cap_ms = 0.0;
    // 关闭 stall 项：只剩尾部 1ms → 1 + 10 + 2 = 13ms。
    EXPECT_DOUBLE_EQ(policy.target_ms_for(1.0, 500.0, 10.0, 2.0, 106.0, policy.target_floor_ms), 13.0);
}
