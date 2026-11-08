#include "aqua/diagnostics/lead_trend.h"

#include <gtest/gtest.h>

#include <chrono>

namespace {

using aqua::diagnostics::LeadTrend;
using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using std::chrono::seconds;

// 以 1s 间隔喂 N 个点；lead 按 slope_ms_per_min 线性变化。
void feed(LeadTrend& trend, Clock::time_point start, int seconds_count, double start_ms,
    double slope_ms_per_min)
{
    for (int i = 0; i < seconds_count; ++i) {
        const auto at = start + seconds { i };
        const double lead = start_ms + slope_ms_per_min * (static_cast<double>(i) / 60.0);
        trend.sample(at, lead);
    }
}

} // namespace

TEST(LeadTrendTest, NeedsAtLeastTwoSamples)
{
    LeadTrend trend;
    EXPECT_EQ(trend.stats().samples, 0u);
    trend.sample(Clock::now(), 10.0);
    EXPECT_EQ(trend.stats().samples, 1u);
    EXPECT_DOUBLE_EQ(trend.stats().slope_ms_per_min, 0.0);
}

TEST(LeadTrendTest, DetectsPositiveDriftInMillisecondsPerMinute)
{
    LeadTrend trend;
    const auto start = Clock::now();
    // 30s 内 +3ms ⇒ 6ms/min。
    feed(trend, start, 31, 20.0, 6.0);
    const auto stats = trend.stats();
    EXPECT_EQ(stats.samples, 31u);
    EXPECT_NEAR(stats.slope_ms_per_min, 6.0, 0.2);
    EXPECT_NEAR(stats.min_ms, 20.0, 1e-9);
    EXPECT_NEAR(stats.max_ms, 23.0, 0.2);
    EXPECT_NEAR(stats.mean_ms, 21.5, 0.2);
    EXPECT_LT(stats.residual_std_ms, 0.05); // 完美直线 ⇒ 残差≈0
}

TEST(LeadTrendTest, DetectsNegativeDrift)
{
    LeadTrend trend;
    feed(trend, Clock::now(), 31, 30.0, -12.0);
    EXPECT_NEAR(trend.stats().slope_ms_per_min, -12.0, 0.3);
}

TEST(LeadTrendTest, FlatLeadHasZeroSlopeAndNoResidual)
{
    LeadTrend trend;
    feed(trend, Clock::now(), 60, 18.0, 0.0);
    const auto stats = trend.stats();
    EXPECT_NEAR(stats.slope_ms_per_min, 0.0, 0.01);
    EXPECT_NEAR(stats.residual_std_ms, 0.0, 1e-9);
    EXPECT_NEAR(stats.min_ms, 18.0, 1e-9);
    EXPECT_NEAR(stats.max_ms, 18.0, 1e-9);
}

TEST(LeadTrendTest, ResidualSeparatesBreathingFromDrift)
{
    // 不漂移但在 ±4ms 之间来回：斜率≈0，残差≈4ms —— 这正是"喘动"的形状。
    LeadTrend trend;
    const auto start = Clock::now();
    for (int i = 0; i < 60; ++i) {
        const double lead = (i % 2 == 0) ? 18.0 : 26.0;
        trend.sample(start + seconds { i }, lead);
    }
    const auto stats = trend.stats();
    EXPECT_NEAR(stats.slope_ms_per_min, 0.0, 0.5);
    EXPECT_GT(stats.residual_std_ms, 3.0);
}

TEST(LeadTrendTest, IgnoresSamplesCloserThanTheMinimumInterval)
{
    LeadTrend trend;
    const auto start = Clock::now();
    trend.sample(start, 10.0);
    trend.sample(start + milliseconds { 100 }, 100.0); // 太快，忽略
    trend.sample(start + milliseconds { 200 }, 100.0); // 太快，忽略
    EXPECT_EQ(trend.stats().samples, 1u);
    trend.sample(start + milliseconds { 600 }, 12.0); // 够久，接受
    EXPECT_EQ(trend.stats().samples, 2u);
    EXPECT_NEAR(trend.stats().max_ms, 12.0, 1e-9); // 被忽略的点没有污染 min/max
}

TEST(LeadTrendTest, DropsSamplesOlderThanTheWindow)
{
    LeadTrend trend;
    const auto start = Clock::now();
    // 先喂 200s 的老数据，再喂 10s 的新数据：统计窗口只应包含新数据。
    for (int i = 0; i < 40; ++i) {
        trend.sample(start + seconds { i }, 50.0);
    }
    const auto fresh_start = start + seconds { 250 };
    for (int i = 0; i < 11; ++i) {
        trend.sample(fresh_start + seconds { i }, 10.0 + static_cast<double>(i) / 6.0);
    }
    const auto stats = trend.stats();
    EXPECT_LE(stats.samples, 11u);
    EXPECT_NEAR(stats.min_ms, 10.0, 0.01);
    EXPECT_NEAR(stats.slope_ms_per_min, 10.0, 0.5);
}

TEST(LeadTrendTest, ResetForgetsEverything)
{
    LeadTrend trend;
    feed(trend, Clock::now(), 10, 20.0, 6.0);
    trend.reset();
    EXPECT_EQ(trend.stats().samples, 0u);
}
