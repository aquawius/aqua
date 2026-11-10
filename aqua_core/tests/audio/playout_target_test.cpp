// 第 20 步 C：动态 target 的判据。
//
// 规则（先写死）：
//   target = clamp(ceil((max(tail_p99, stall_peak) + 20ms) / packet_ms),
//                  initial_target_slots, capacity/2)
//   每 5 s 评估一次、每次最多变 1 槽；只改设定值，不动播放头。

#include "aqua/audio/playback/playout_controller.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;

namespace {

constexpr std::uint32_t kF = 240; // 5 ms
constexpr std::uint32_t kFrameBytes = 4;
constexpr std::uint32_t kCapacity = 32;
constexpr double kPacketMs = static_cast<double>(kF) * 1000.0 / 48000.0; // 5.0
constexpr std::uint64_t kSecond = 1'000'000'000ull;

std::unique_ptr<PlayoutController> make(std::uint32_t initial = 6)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_slots = initial;
    auto created = PlayoutController::create(kCapacity, kF, kFrameBytes, std::byte { 0 }, policy);
    if (!created) {
        return nullptr;
    }
    return std::move(*created);
}

} // namespace

// 1) 规则本身：公式、钳位、每次最多 1 槽。
TEST(PlayoutTargetTest, TargetFollowsTheFormulaWithOneSlotSteps)
{
    auto controller = make(6);
    ASSERT_NE(controller, nullptr);
    EXPECT_EQ(controller->target_slots(), 6u) << "起步值必须是 initial_target_slots";

    std::uint64_t now = kSecond;
    // 轻抖动：tail=2ms → ceil((2+20)/5)=5 → 低于 initial(6)，钳到 6。
    controller->update_target({ 2.0, 0.0 }, now);
    EXPECT_EQ(controller->target_slots(), 6u);

    // 重抖动：tail=40ms → ceil(60/5)=12，但每次最多 +1 → 7。
    now += 5 * kSecond;
    controller->update_target({ 40.0, 0.0 }, now);
    EXPECT_EQ(controller->target_slots(), 7u) << "每次最多变 1 槽";

    // 再 5 s → 8；连续推进直到钳位 capacity/2 = 16。
    for (int i = 0; i < 20; ++i) {
        now += 5 * kSecond;
        controller->update_target({ 200.0, 0.0 }, now);
    }
    EXPECT_EQ(controller->target_slots(), kCapacity / 2) << "上限是半窗";

    // 回落同样受限：每次最多 -1 槽。
    now += 5 * kSecond;
    controller->update_target({ 2.0, 0.0 }, now);
    EXPECT_EQ(controller->target_slots(), kCapacity / 2 - 1);
}

// 2) 抖动突变：轻 → 重，10 s 内必须跟上，且过程中不前推、不丢槽。
TEST(PlayoutTargetTest, JitterStepRaisesTargetWithinTenSeconds)
{
    auto controller = make(6);
    ASSERT_NE(controller, nullptr);

    std::uint64_t now = kSecond;
    // 前 60 s 轻抖动。
    for (int i = 0; i < 12; ++i) {
        controller->update_target({ 2.0, 0.0 }, now);
        now += 5 * kSecond;
    }
    const auto light = controller->target_slots();
    EXPECT_EQ(light, 6u);

    // 后 60 s 重抖动（+40 ms 尾）。
    for (int i = 0; i < 2; ++i) { // 只推进 10 s
        controller->update_target({ 40.0, 0.0 }, now);
        now += 5 * kSecond;
    }
    const auto after_10s = controller->target_slots();
    std::printf("TARGET light=%u after10s=%u changes=%llu\n", light, after_10s,
        static_cast<unsigned long long>(controller->target_changes()));
    EXPECT_GE(after_10s, light + 2) << "10 s 内没有跟上抖动变化";
    // 动态 target 只改设定值：不得前推播放头，也不得产生缺槽。
    EXPECT_EQ(controller->forward_jumps(), 0u);
}

// 3) 抖动恢复：重 → 轻，30 s 内缓慢回落，且不振荡（变化次数有界）。
TEST(PlayoutTargetTest, JitterRecoveryFallsBackWithoutOscillating)
{
    auto controller = make(6);
    ASSERT_NE(controller, nullptr);
    std::uint64_t now = kSecond;

    for (int i = 0; i < 12; ++i) { // 抬到上限
        controller->update_target({ 200.0, 0.0 }, now);
        now += 5 * kSecond;
    }
    const auto high = controller->target_slots();
    ASSERT_EQ(high, kCapacity / 2);
    const auto changes_before = controller->target_changes();

    for (int i = 0; i < 6; ++i) { // 30 s 轻抖动
        controller->update_target({ 2.0, 0.0 }, now);
        now += 5 * kSecond;
    }
    const auto after_30s = controller->target_slots();
    const auto changes = controller->target_changes() - changes_before;
    std::printf("TARGET recovery high=%u after30s=%u changes=%llu\n", high, after_30s,
        static_cast<unsigned long long>(changes));
    EXPECT_LE(after_30s, high - 5) << "30 s 内没有明显回落";
    EXPECT_LE(changes, 7u) << "回落过程出现多余的变化（振荡）";
}

// 4) 起步门槛仍用 initial_target_slots：target 抬高不影响 ready 判定。
TEST(PlayoutTargetTest, ReadyGateStillUsesTheInitialTarget)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_slots = 6;
    auto created = PlayoutController::create(kCapacity, kF, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;
    // 先把设定值抬高。
    std::uint64_t now = kSecond;
    for (int i = 0; i < 10; ++i) {
        controller.update_target({ 200.0, 0.0 }, now);
        now += 5 * kSecond;
    }
    ASSERT_GT(controller.target_slots(), 6u);

    // 只推 3 包：少于 initial(6) ⇒ 必须仍然 holding（静音），不能用抬高后的 target 放行。
    for (std::uint64_t slot = 0; slot < 3; ++slot) {
        std::vector<std::byte> payload(static_cast<std::size_t>(kF) * kFrameBytes, std::byte { 1 });
        (void)controller.push(static_cast<std::uint16_t>(slot), 0, 0,
            aqua::net::kRtpPayloadTypePcm, payload, slot);
    }
    std::vector<std::byte> out(512 * kFrameBytes);
    const auto r = controller.pull(out, now);
    EXPECT_TRUE(r.holding) << "起步门槛必须仍用 initial_target_slots";
}
