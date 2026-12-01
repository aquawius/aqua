// RateActuator：把水位误差翻译成播放速度倍率。
// 判据：死区内不动、死区外方向正确、输出与斜率都被限幅、关闭时恒等。

#include "aqua/audio/playback/playout/rate_actuator.h"

#include <gtest/gtest.h>

#include <cmath>

namespace {

using aqua::audio::RateActuator;
using aqua::audio::RateActuatorConfig;

constexpr double kDtMs = 7.0; // 一次 playback pull 约 7ms

TEST(RateActuatorTest, DeadbandLeavesTheRatioAtOne)
{
    RateActuator actuator;
    for (int i = 0; i < 100; ++i) {
        // 误差 1.0ms < 死区 1.5ms：不修正。
        const double ratio = actuator.update(/*lead=*/11.0, /*target=*/10.0, kDtMs);
        EXPECT_EQ(ratio, 1.0);
    }
    EXPECT_FALSE(actuator.active());
}

TEST(RateActuatorTest, ExcessBufferSpeedsPlaybackUp)
{
    RateActuator actuator;
    // 缓冲比目标多 10ms：应该播快（ratio > 1），且不超过 max_ratio。
    double ratio = 1.0;
    for (int i = 0; i < 200; ++i) {
        ratio = actuator.update(20.0, 10.0, kDtMs);
    }
    EXPECT_GT(ratio, 1.0);
    EXPECT_LE(ratio, 1.0 + actuator.config().max_ratio + 1e-12);
}

TEST(RateActuatorTest, DeficitSlowsPlaybackDown)
{
    RateActuator actuator;
    double ratio = 1.0;
    for (int i = 0; i < 200; ++i) {
        ratio = actuator.update(2.0, 10.0, kDtMs);
    }
    EXPECT_LT(ratio, 1.0);
    EXPECT_GE(ratio, 1.0 - actuator.config().max_ratio - 1e-12);
}

TEST(RateActuatorTest, SlewLimitsHowFastTheRatioMoves)
{
    RateActuator actuator;
    // 巨大误差之下，一拍内的变化量不得超过 slew × dt。
    const double max_step = actuator.config().slew_per_second * (kDtMs / 1000.0);
    const double first = actuator.update(500.0, 0.0, kDtMs);
    EXPECT_LE(std::abs(first - 1.0), max_step + 1e-12);
    // 收敛后的总变化不超过 max_ratio。
    double ratio = first;
    for (int i = 0; i < 2000; ++i) {
        ratio = actuator.update(500.0, 0.0, kDtMs);
    }
    EXPECT_LE(std::abs(ratio - 1.0), actuator.config().max_ratio + 1e-9);
}

TEST(RateActuatorTest, DisabledOrZeroDtIsIdentity)
{
    RateActuatorConfig config;
    config.enabled = false;
    RateActuator actuator(config);
    EXPECT_EQ(actuator.update(100.0, 0.0, kDtMs), 1.0);

    RateActuator normal;
    EXPECT_EQ(normal.update(100.0, 0.0, 0.0), 1.0);
    EXPECT_FALSE(normal.active());
}

TEST(RateActuatorTest, ResetReturnsToUnity)
{
    RateActuator actuator;
    for (int i = 0; i < 100; ++i) {
        (void)actuator.update(30.0, 10.0, kDtMs);
    }
    ASSERT_TRUE(actuator.active());
    actuator.reset();
    EXPECT_EQ(actuator.ratio(), 1.0);
}

} // namespace

// 直通路径 observe_bl 与 5 参 update 同门控：Freeze 拍不喂、Reset 拍重播种、
// Normal 滤波。防止 hold/静默拍污染高水位 EWMA（passthrough 接通后的口径）。
TEST(RateActuatorTest, ObserveBlMirrorsUpdateGating)
{
    RateActuator actuator;
    actuator.observe_bl(/*lead=*/10.0, kDtMs, aqua::audio::RateLoopState::Normal);
    EXPECT_DOUBLE_EQ(actuator.bl_ewma(), 10.0) << "首拍播种";

    actuator.observe_bl(/*lead=*/30.0, kDtMs, aqua::audio::RateLoopState::Freeze);
    EXPECT_DOUBLE_EQ(actuator.bl_ewma(), 10.0) << "Freeze 拍不得喂 EWMA";

    actuator.observe_bl(/*lead=*/0.0, kDtMs, aqua::audio::RateLoopState::Reset);
    EXPECT_DOUBLE_EQ(actuator.bl_ewma(), 0.0) << "Reset 拍重播种为落点水位";

    actuator.observe_bl(/*lead=*/20.0, kDtMs, aqua::audio::RateLoopState::Normal);
    EXPECT_GT(actuator.bl_ewma(), 0.0);
    EXPECT_LT(actuator.bl_ewma(), 20.0) << "Normal 拍向新水位滤波";
}
