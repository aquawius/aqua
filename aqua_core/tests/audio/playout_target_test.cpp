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

    // 一直抬到 capacity/2 = 16。
    evaluate(*controller, now, 200.0, 40);
    EXPECT_EQ(controller->target_packets(), kCapacity / 2) << "上限是半窗";

    // 下降需连续 6 次确认。
    evaluate(*controller, now, 2.0, 5);
    EXPECT_EQ(controller->target_packets(), kCapacity / 2) << "不足 6 次确认不得下降";
    evaluate(*controller, now, 2.0, 1);
    EXPECT_EQ(controller->target_packets(), kCapacity / 2 - 1);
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
    EXPECT_EQ(controller->target_packets(), 4u) << "0 = 公式下限（3 包），desired 20 ms = 4 包";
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
    evaluate(*controller, now, 200.0, 40);
    const auto high = controller->target_packets();
    ASSERT_EQ(high, kCapacity / 2);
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
