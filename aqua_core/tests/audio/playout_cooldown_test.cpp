// 第 24 步 C：重锚冷却按**墙钟**，而不是按拍。
//
// E3-a：冷却期内再制造越窗 burst ⇒ reanchor_count 不增（5 ms 与 100 ms 两种 callback）。
// E3-b：推进 100 ms（> 56 ms 冷却）后再来一次 ⇒ reanchor_count 必须增。
//
// E3-b 是防止"永久压制"的唯一保险：按拍计数的旧实现在 100 ms callback 上 8 拍 = 800 ms，
// 而墙钟实现若把 last_reanchor_ns_ 初始化错，就会变成永远压制。

#include "aqua/audio/playback/playout_controller.h"
#include "playout_test_clock.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <vector>

using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;

namespace {

constexpr std::uint32_t kF = 175;
constexpr std::uint32_t kFrameBytes = 4;

std::vector<std::byte> payload()
{
    return std::vector<std::byte>(static_cast<std::size_t>(kF) * kFrameBytes, std::byte { 1 });
}

// 推 3 个"远在窗口之外"的包：连续越窗达到 reanchor_after_rejects，投递一次重锚请求。
void push_far_burst(PlayoutController& controller, std::uint64_t base_seq)
{
    const auto p = payload();
    for (std::uint64_t i = 0; i < 3; ++i) {
        (void)controller.push(static_cast<std::uint16_t>((base_seq + i) & 0xFFFF), 0, 0,
            aqua::net::kRtpPayloadTypePcm, p, 0);
    }
}

struct Scenario {
    std::uint32_t count_after_first = 0;
    std::uint32_t count_in_cooldown = 0;
    std::uint32_t count_after_expiry = 0;
};

Scenario run(std::uint64_t pull_frames, double cooldown_ms = 56.0)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_slots = 2;
    policy.reanchor_after_rejects = 1; // 一个越窗包就请求，便于精确定位
    policy.reanchor_cooldown_ms = cooldown_ms;

    auto created = PlayoutController::create(16, kF, kFrameBytes, std::byte { 0 }, policy);
    if (!created) {
        return { };
    }
    PlayoutController& controller = **created;
    aqua::test::PlayoutTestClock clock(kF, 48000, static_cast<std::uint32_t>(pull_frames));
    std::vector<std::byte> out(static_cast<std::size_t>(pull_frames) * kFrameBytes);

    // 建立时间线。
    const auto p = payload();
    for (std::uint64_t seq = 0; seq < 4; ++seq) {
        (void)controller.push(static_cast<std::uint16_t>(seq), 0, 0,
            aqua::net::kRtpPayloadTypePcm, p, 0);
    }
    (void)controller.pull(out, clock.tick());

    Scenario s;
    // 第一次重锚：跳到远处。
    push_far_burst(controller, 5000);
    (void)controller.pull(out, clock.tick());
    s.count_after_first = static_cast<std::uint32_t>(controller.reanchor_count());

    // E3-a：冷却期内再来一次（时钟只推进一个 callback）。
    push_far_burst(controller, 9000);
    (void)controller.pull(out, clock.tick());
    s.count_in_cooldown = static_cast<std::uint32_t>(controller.reanchor_count());

    // E3-b：推进 100 ms（> 56 ms）再来一次。
    (void)controller.pull(out, clock.tick_to(100));
    push_far_burst(controller, 13000);
    (void)controller.pull(out, clock.tick());
    s.count_after_expiry = static_cast<std::uint32_t>(controller.reanchor_count());
    return s;
}

} // namespace

TEST(PlayoutCooldownTest, FiveMillisecondCallbacksRespectTheCooldown)
{
    const auto s = run(240); // 5 ms callback
    std::printf("COOLDOWN 5ms first=%u during=%u after_expiry=%u\n",
        s.count_after_first, s.count_in_cooldown, s.count_after_expiry);
    EXPECT_EQ(s.count_after_first, 1u);
    EXPECT_EQ(s.count_in_cooldown, 1u) << "冷却期内不得二次重锚";
    EXPECT_EQ(s.count_after_expiry, 2u) << "冷却到期后必须允许重锚（防永久压制）";
}
TEST(PlayoutCooldownTest, HundredMillisecondCallbacksDoNotInheritAnEightPullCooldown)
{
    // 100 ms callback 上，一次 pull 就推进 100 ms > 56 ms：所以"冷却期内"在这个设备上
    // 根本不存在。真正要证明的是**旧实现那 8 拍 = 800 ms 已经消失**：
    // 重锚后一次 100 ms tick 就应当允许第二次重锚。
    const auto s = run(4800, 56.0);
    std::printf("COOLDOWN 100ms/56ms first=%u after_one_tick=%u after_expiry=%u\n",
        s.count_after_first, s.count_in_cooldown, s.count_after_expiry);
    EXPECT_EQ(s.count_after_first, 1u);
    EXPECT_EQ(s.count_in_cooldown, 2u)
        << "100 ms 设备上一拍之后仍被压制：说明还在按拍计数（8 拍 = 800 ms）";
    EXPECT_EQ(s.count_after_expiry, 3u);
}

TEST(PlayoutCooldownTest, HundredMillisecondCallbacksAreSuppressedWhenCooldownIsLonger)
{
    // 把冷却设成 200 ms（> 一个 100 ms callback），才谈得上"冷却期内"。
    const auto s = run(4800, 200.0);
    std::printf("COOLDOWN 100ms/200ms first=%u during=%u after_expiry=%u\n",
        s.count_after_first, s.count_in_cooldown, s.count_after_expiry);
    EXPECT_EQ(s.count_after_first, 1u);
    EXPECT_EQ(s.count_in_cooldown, 1u) << "冷却期内不得二次重锚";
    EXPECT_EQ(s.count_after_expiry, 2u) << "冷却到期后必须允许重锚";
}
