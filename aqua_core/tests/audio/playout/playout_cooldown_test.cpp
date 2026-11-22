// 重锚冷却：按墙钟差计算，且跟着 callback 周期自适应。
//
// 规则：effective_cooldown_ms = max(reanchor_cooldown_ms, 2 × pull_interval_ewma_ms)。
// 固定 56 ms 在 100 ms callback 的设备上一次 pull 就跨过去了，等于没有冷却。

#include "aqua/audio/playback/playout/playout_controller.h"
#include "playout_test_clock.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;

namespace {

constexpr std::uint32_t kF = 240; // 5 ms
constexpr std::uint32_t kFrameBytes = 4;

std::vector<std::byte> payload()
{
    return std::vector<std::byte>(static_cast<std::size_t>(kF) * kFrameBytes, std::byte { 1 });
}

void push_far_burst(PlayoutController& controller, std::uint64_t base_seq)
{
    const auto p = payload();
    for (std::uint64_t i = 0; i < 3; ++i) {
        (void)controller.push(static_cast<std::uint16_t>((base_seq + i) & 0xFFFF), 0, 0,
            aqua::net::kRtpPayloadTypePcm, p, 0);
    }
}

struct Trace {
    std::uint32_t after_first = 0;
    std::uint32_t at_100ms = 0;
    std::uint32_t at_250ms = 0;
};

// 以指定 callback 周期（毫秒）运行：先重锚一次，再在 +100 ms 与 +250 ms 各来一次越窗。
Trace run_with_callback(std::uint64_t callback_ms)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 2 * 5;
    policy.reanchor_after_rejects = 1;
    policy.reanchor_cooldown_ms = 56.0;

    auto created = PlayoutController::create(16, kF, kFrameBytes, std::byte { 0 }, policy);
    if (!created) {
        return { };
    }
    PlayoutController& controller = **created;
    aqua::test::PlayoutTestClock clock;
    clock.step_ns = callback_ms * 1'000'000ull;
    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kFrameBytes);

    // 建线（多次 pull 让 EWMA 建立起来）。
    const auto p = payload();
    for (std::uint64_t seq = 0; seq < 4; ++seq) {
        (void)controller.push(static_cast<std::uint16_t>(seq), 0, 0,
            aqua::net::kRtpPayloadTypePcm, p, 0);
    }
    for (int i = 0; i < 6; ++i) {
        (void)controller.pull(out, clock.tick());
    }

    Trace trace;
    push_far_burst(controller, 5000);
    (void)controller.pull(out, clock.tick());
    trace.after_first = static_cast<std::uint32_t>(controller.reanchor_count());

    push_far_burst(controller, 9000);
    (void)controller.pull(out, clock.tick_to(100));
    trace.at_100ms = static_cast<std::uint32_t>(controller.reanchor_count());

    push_far_burst(controller, 13000);
    (void)controller.pull(out, clock.tick_to(150)); // 累计 250 ms
    trace.at_250ms = static_cast<std::uint32_t>(controller.reanchor_count());
    return trace;
}

} // namespace

// 100 ms callback：有效冷却 = max(56, 200) = 200 ms。
//   100 ms 时仍压制；250 ms 时允许（同时证明不是旧的 8 拍 = 800 ms）。
TEST(PlayoutCooldownTest, HundredMillisecondCallbacksUseTwoCyclesOfCooldown)
{
    const auto t = run_with_callback(100);
    std::printf("COOLDOWN 100ms first=%u at100=%u at250=%u\n", t.after_first, t.at_100ms,
        t.at_250ms);
    EXPECT_EQ(t.after_first, 1u);
    EXPECT_EQ(t.at_100ms, 1u) << "一个 callback（100 ms）后仍在冷却期";
    EXPECT_EQ(t.at_250ms, 2u) << "250 ms 后应允许重锚（且不是旧实现的 800 ms）";
}

// 5 ms callback：有效冷却 = max(56, 10) = 56 ms。
//   50 ms 时压制；250 ms 时允许。
TEST(PlayoutCooldownTest, FiveMillisecondCallbacksKeepTheFiftySixMillisecondFloor)
{
    const auto t = run_with_callback(5);
    std::printf("COOLDOWN 5ms first=%u at100=%u at250=%u\n", t.after_first, t.at_100ms,
        t.at_250ms);
    EXPECT_EQ(t.after_first, 1u);
    // 100 ms > 56 ms，所以 5 ms 设备上 100 ms 已经允许——这里断言的是"按时间"，不是"按拍"。
    EXPECT_EQ(t.at_100ms, 2u);
    EXPECT_EQ(t.at_250ms, 3u);
}
