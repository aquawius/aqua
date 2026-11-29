// 毫秒 → 微秒共享换算（audio/duration.h）的取整与拒绝语义。
//
// 两个生产调用方（客户端 --request-packet-ms、服务端 per-codec 能力默认时长）
// 必须得到逐位一致的结果；本文件钉住取整公式、44.1kHz 帧几何的回代关系，以及
// 非有限 / 非正 / 越界值一律显式失败（不得落成 0 或默认值）。

#include "aqua/audio/audio_format.h"
#include "aqua/audio/duration.h"
#include "aqua/util/steady_time.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

namespace {

using aqua::audio::AudioEncoding;
using aqua::audio::AudioFormat;
using aqua::audio::duration_us_from_ms;

// 与服务端 per-codec 默认时长的产品上界一致（config::UDP_AUDIO_MAX_PACKET_MS）。
constexpr double kMaxPacketMs = 100.0;

TEST(DurationUsFromMsTest, RoundsTheDocumentedPacketDurations)
{
    const std::pair<double, std::uint32_t> cases[] {
        { 2.0, 2000 },
        { 2.5, 2500 },
        { 5.0, 5000 },
        { 10.0, 10000 },
        { 20.0, 20000 },
        { 100.0, 100000 },
    };
    for (const auto& [ms, expected_us] : cases) {
        SCOPED_TRACE(ms);
        const auto us = duration_us_from_ms(ms, kMaxPacketMs);
        ASSERT_TRUE(us.has_value());
        EXPECT_EQ(*us, expected_us);
    }
}

TEST(DurationUsFromMsTest, UsesTheSingleHalfUpFormula)
{
    // 覆盖半微秒边界与小数毫秒：结果必须与历史 ms*1000+0.5 逐位一致。
    for (const double ms : { 0.0005, 0.0025, 2.5004, 2.5006, 4.989, 7.333, 99.9999 }) {
        SCOPED_TRACE(ms);
        const auto us = duration_us_from_ms(ms, kMaxPacketMs);
        ASSERT_TRUE(us.has_value());
        EXPECT_EQ(*us, static_cast<std::uint32_t>(ms * 1000.0 + 0.5));
    }
}

TEST(DurationUsFromMsTest, RoundTripsThe44100FrameGeometry)
{
    const AudioFormat format { AudioEncoding::PCM_F32LE, 2, 44100 };

    // 220 帧 @44.1kHz = 4988.66us → 帧口径四舍五入 4989us；把这个微秒值按
    // 毫秒口径重新取整必须回到同一个数（两套口径不互相覆盖）。
    const auto us_for_220 = aqua::audio::duration_us_for_frames(220, 44100);
    EXPECT_EQ(us_for_220, 4989u);
    const auto round_trip = duration_us_from_ms(
        static_cast<double>(us_for_220) / 1000.0, kMaxPacketMs);
    ASSERT_TRUE(round_trip.has_value());
    EXPECT_EQ(*round_trip, us_for_220);

    // 2.5 / 5 / 10ms 在 44.1kHz 下不是整数帧：毫秒口径仍是精确的整千微秒，
    // 帧口径是 wire 真值（floor 帧数 → 四舍五入微秒），二者各自成立。
    EXPECT_EQ(aqua::audio::frame_count_for_duration(format, 2.5), 110u);
    EXPECT_EQ(duration_us_from_ms(2.5, kMaxPacketMs).value_or(0), 2500u);
    EXPECT_EQ(aqua::audio::duration_us_for_frames(110, 44100), 2494u);

    EXPECT_EQ(aqua::audio::frame_count_for_duration(format, 5.0), 220u);
    EXPECT_EQ(duration_us_from_ms(5.0, kMaxPacketMs).value_or(0), 5000u);
    EXPECT_EQ(aqua::audio::duration_us_for_frames(220, 44100), 4989u);

    EXPECT_EQ(aqua::audio::frame_count_for_duration(format, 10.0), 441u);
    EXPECT_EQ(duration_us_from_ms(10.0, kMaxPacketMs).value_or(0), 10000u);
    EXPECT_EQ(aqua::audio::duration_us_for_frames(441, 44100), 10000u);
}

TEST(DurationUsFromMsTest, RejectsNonFiniteNonPositiveAndOutOfRange)
{
    const auto nan = std::numeric_limits<double>::quiet_NaN();
    const auto inf = std::numeric_limits<double>::infinity();

    for (const double bad : { nan, inf, -inf, 0.0, -0.0, -2.5, kMaxPacketMs + 0.001 }) {
        SCOPED_TRACE(bad);
        EXPECT_EQ(duration_us_from_ms(bad, kMaxPacketMs), std::nullopt);
    }

    // 越界不仅指调用方上界：换算结果超出 uint32 微秒同样必须失败，而不是 UB。
    EXPECT_EQ(duration_us_from_ms(1e9, std::numeric_limits<double>::max()), std::nullopt);
    // 调用方上界自身非法时也不接受（防止把校验参数写坏后静默放行）。
    EXPECT_EQ(duration_us_from_ms(2.5, nan), std::nullopt);
    EXPECT_EQ(duration_us_from_ms(2.5, 0.0), std::nullopt);
}

TEST(SteadyTimeSaturationTest, AddAndMultiplyNeverWrap)
{
    const auto max = std::numeric_limits<std::uint64_t>::max();
    EXPECT_EQ(aqua::util::saturating_add_u64(max - 5, 10), max);
    EXPECT_EQ(aqua::util::saturating_add_u64(max - 5, 5), max);
    EXPECT_EQ(aqua::util::saturating_add_u64(7, 9), 16u);
    EXPECT_EQ(aqua::util::saturating_mul_u64(max, 100), max);
    EXPECT_EQ(aqua::util::saturating_mul_u64(max / 100, 100), max - max % 100);
    EXPECT_EQ(aqua::util::saturating_mul_u64(7, 0), 0u);
}

} // namespace
