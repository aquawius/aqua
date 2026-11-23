// playout_config.h 的毫秒 → 槽换算：有效值取整方向不变，非有限值绝不落成
// 静默槽值（NaN 以前会经未定义转换变成 1 槽，+Inf 会被钳到 0xFFFFFFFF 槽）。

#include "aqua/audio/playback/playout/playout_config.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <utility>

namespace {

using aqua::config::slots_for_ms;
using aqua::config::slots_for_ms_ceil;

TEST(PlayoutConfigSlotsTest, RoundsValidMillisecondsAsBefore)
{
    // PCM 2ms 槽 @48kHz（F=96）：110ms → 55 槽；11ms 下界 → ceil(5.5)=6。
    EXPECT_EQ(slots_for_ms(110.0, 96, 48000), 55u);
    EXPECT_EQ(slots_for_ms_ceil(110.0, 96, 48000), 55u);
    EXPECT_EQ(slots_for_ms_ceil(11.0, 96, 48000), 6u);

    // Opus 5ms 槽 @48kHz（F=240）：110ms → 22 槽；11ms 下界 → ceil(2.2)=3。
    EXPECT_EQ(slots_for_ms(110.0, 240, 48000), 22u);
    EXPECT_EQ(slots_for_ms_ceil(110.0, 240, 48000), 22u);
    EXPECT_EQ(slots_for_ms_ceil(11.0, 240, 48000), 3u);

    // 44.1kHz 10ms 槽（F=441）：110ms → 11 槽；11ms 下界 → ceil(1.1)=2。
    EXPECT_EQ(slots_for_ms(110.0, 441, 44100), 11u);
    EXPECT_EQ(slots_for_ms_ceil(11.0, 441, 44100), 2u);

    // 小于一槽时至少 1 槽（历史行为）；0 / 未知几何仍是 0。
    EXPECT_EQ(slots_for_ms(0.5, 96, 48000), 1u);
    EXPECT_EQ(slots_for_ms_ceil(0.5, 96, 48000), 1u);
    EXPECT_EQ(slots_for_ms(0.0, 96, 48000), 0u);
    EXPECT_EQ(slots_for_ms_ceil(0.0, 96, 48000), 0u);
    EXPECT_EQ(slots_for_ms(110.0, 0, 48000), 0u);
    EXPECT_EQ(slots_for_ms_ceil(110.0, 96, 0), 0u);
}

TEST(PlayoutConfigSlotsTest, NonFiniteMillisecondsYieldNoSlots)
{
    const auto nan = std::numeric_limits<double>::quiet_NaN();
    const auto inf = std::numeric_limits<double>::infinity();
    const std::pair<std::uint32_t, std::uint32_t> geometries[] {
        { 96, 48000 },
        { 240, 48000 },
        { 441, 44100 },
    };
    for (const double bad : { nan, inf, -inf }) {
        for (const auto& [frames, rate] : geometries) {
            SCOPED_TRACE(bad);
            EXPECT_EQ(slots_for_ms(bad, frames, rate), 0u)
                << "NaN/Inf 不得变成静默槽值 (F=" << frames << ", rate=" << rate << ")";
            EXPECT_EQ(slots_for_ms_ceil(bad, frames, rate), 0u)
                << "NaN/Inf 不得变成静默槽值 (F=" << frames << ", rate=" << rate << ")";
        }
    }
}

} // namespace
