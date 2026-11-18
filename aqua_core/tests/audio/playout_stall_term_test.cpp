// stall 项与跨 ptime 的毫秒语义。
//
// A：jitter = max(tail, min(stall, stall_cap=44))，即两项取 max 不相加、stall 有上限。
// E2：同一 tail/block 下，target_ms 的差必须恰好等于两个 ptime 的包时长之差
//     （10.0 − 3.646 = 6.354 ms）——这条证明策略是毫秒语义，不是包语义。

#include "aqua/audio/playback/playout_policy.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <cstdio>

namespace {

constexpr double kPacketPcm = 175.0 * 1000.0 / 48000.0; // 3.6458 ms
constexpr double kPacketOpus = 480.0 * 1000.0 / 48000.0; // 10.0 ms
constexpr double kBlockMs = 10.0;
constexpr double kCapacityPcmMs = 32 * kPacketPcm; // ≈117 ms
constexpr double kCapacityOpusMs = 12 * kPacketOpus; // 120 ms

} // namespace

// stall = 60 ms 被 cap 在 44；tail = 5。
// P1 C7 C2：target_ms_for 第 5 参语义 capacity_ms → max_target_ms，各处显式传
// 旧 hi = cap−2×packet（期望值不变，不静默漂移）。
TEST(PlayoutStallTermTest, StallIsCappedAtFortyFour)
{
    aqua::audio::PlayoutPolicyConfig config;
    // 用 32 槽的容量（hi = 300 ms），否则上限会先于 stall cap 生效。
    const auto target_ms = config.target_ms_for(5.0, 60.0, kBlockMs, kPacketOpus, 32 * kPacketOpus - 2 * kPacketOpus, config.target_floor_ms);
    // jitter = 44 → 44 + 10 + 10 = 64 ms → 7 包（若没 cap：5? 60+10+10=80 → 8 包）
    const auto packets = static_cast<std::uint32_t>(std::ceil(target_ms / kPacketOpus));
    std::printf("STALL 60ms target_ms=%.2f packets=%u\n", target_ms, packets);
    EXPECT_DOUBLE_EQ(target_ms, 44.0 + kBlockMs + kPacketOpus) << "stall 必须被 cap 在 44 ms";
    EXPECT_EQ(packets, 7u);
}

// stall = 20 ms 胜过 tail = 5 ms。
TEST(PlayoutStallTermTest, StallWinsOverTailWhenLarger)
{
    aqua::audio::PlayoutPolicyConfig config;
    const auto target_ms = config.target_ms_for(5.0, 20.0, kBlockMs, kPacketOpus, kCapacityOpusMs - 2 * kPacketOpus, config.target_floor_ms);
    const auto packets = static_cast<std::uint32_t>(std::ceil(target_ms / kPacketOpus));
    std::printf("STALL 20ms target_ms=%.2f packets=%u\n", target_ms, packets);
    EXPECT_DOUBLE_EQ(target_ms, 20.0 + kBlockMs + kPacketOpus);
    EXPECT_EQ(packets, 4u);
}

// stall = 0：行为与只有 tail 时完全一致（realish 的 4 包不能被这条打乱）。
TEST(PlayoutStallTermTest, ZeroStallKeepsTheTailOnlyBehaviour)
{
    aqua::audio::PlayoutPolicyConfig config;
    const auto with_zero = config.target_ms_for(5.0, 0.0, kBlockMs, kPacketOpus, kCapacityOpusMs - 2 * kPacketOpus, config.target_floor_ms);
    const auto tail_only = config.target_ms_for(5.0, 0.0, kBlockMs, kPacketOpus, kCapacityOpusMs - 2 * kPacketOpus, config.target_floor_ms);
    std::printf("STALL 0ms target_ms=%.2f packets=%u\n", with_zero,
        static_cast<std::uint32_t>(std::ceil(with_zero / kPacketOpus)));
    EXPECT_DOUBLE_EQ(with_zero, tail_only);
    EXPECT_DOUBLE_EQ(with_zero, 5.0 + kBlockMs + kPacketOpus);
}

// E2：同 tail/block 下，两个 ptime 的 target_ms 差 = 包时长之差。
TEST(PlayoutPtimeTest, TargetMsDifferenceEqualsThePacketDurationDifference)
{
    aqua::audio::PlayoutPolicyConfig config;
    const auto pcm = config.target_ms_for(20.0, 0.0, kBlockMs, kPacketPcm, kCapacityPcmMs - 2 * kPacketPcm, config.target_floor_ms);
    const auto opus = config.target_ms_for(20.0, 0.0, kBlockMs, kPacketOpus, kCapacityOpusMs - 2 * kPacketOpus, config.target_floor_ms);
    const auto difference = opus - pcm;
    std::printf("PTIME pcm=%.4fms opus=%.4fms diff=%.4fms expected=%.4fms\n",
        pcm, opus, difference, kPacketOpus - kPacketPcm);
    EXPECT_NEAR(difference, kPacketOpus - kPacketPcm, 0.01)
        << "策略必须是毫秒语义：差只等于包时长之差";
}
