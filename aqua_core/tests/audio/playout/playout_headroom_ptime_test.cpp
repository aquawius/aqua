// headroom/T_max 的 ptime 矩阵表征。
//
// bug：target_headroom_slots=10 写死槽数，"10 槽 = 20ms 前向余量"仅 2ms ptime 成立。
// cap = ceil(110ms / packet_ms)，T_max = cap − headroom：
//   2ms→45 槽(90ms)✓；2.5ms→34(85)；5ms→12(60)✗；10ms→1u 兜底(10)✗；20ms→1u(20)✗。
// 修法：headroom 改时间量 target_headroom_ms=20，u64 槽数 = ceil(20/packet_ms) 派生；
// u16 冻结路径保持 headroom=2 / T_max=cap−2 逐位不变。
//
// 本文件先红后绿：修复前 2.5/5/10/20ms 必失败（headroom_ms 与 T_max_ms 双断言），
// 2ms 与 u16 冻结路径修复前后都必须绿（生产几何不回归）。
// 几何与 make_stopgap_controller（playout_stopgap_test.cpp，kF=96=2ms 生产几何）同源，只换 ptime。

#include "aqua/audio/playback/playout/playout_controller.h"

#include "aqua/audio/playback/playout/playout_policy.h"
#include "aqua/audio/playback/playout/packet_store.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

using aqua::audio::AudioEncoding;
using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;

namespace {

constexpr std::uint32_t kFB = 4; // f32 单声道
constexpr double kHeadroomMs = 20.0; // 前向余量：采集突发 + 抖动 + 阶跃（时间量）
constexpr double kExpectedTmaxMs = 90.0; // cap(110ms) − headroom(20ms)

struct Geometry {
    const char* name;
    double ptime_ms;
    std::uint32_t frames; // ptime_ms × 48（sample_rate=48000）
    std::uint32_t cap;    // ceil(110 / ptime_ms)
};

constexpr Geometry kGeometries[] = {
    { "2ms", 2.0, 96, 55 },
    { "2_5ms", 2.5, 120, 44 },
    { "5ms", 5.0, 240, 22 },
    { "10ms", 10.0, 480, 11 },
    { "20ms", 20.0, 960, 6 },
};

std::unique_ptr<PlayoutController> make_controller(const Geometry& g)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 30.0;
    auto created = PlayoutController::create(g.cap, g.frames, kFB, std::byte { 0 }, policy,
        AudioEncoding::PCM_F32LE);
    EXPECT_TRUE(created.has_value()) << g.name;
    return created.has_value() ? std::move(*created) : nullptr;
}

// 一个 u64 exact-media 包（mirror push_stopgap_packet）：只为置位 has_u64_media()。
void push_one_u64(PlayoutController& c, std::uint32_t frames)
{
    const std::vector<std::byte> payload(static_cast<std::size_t>(frames) * kFB,
        std::byte { 0x7F });
    EXPECT_EQ(c.push(0ull, 0ull, 0u, 0x1u, aqua::net::kRtpPayloadTypePcm, payload, 1),
        aqua::net::PacketStorePushResult::Accepted);
}

} // namespace

class PlayoutHeadroomPtimeTest : public ::testing::TestWithParam<Geometry> { };

// u64：headroom_ms ≈ 20、T_max_ms ≈ 90，容差 ±1 槽量化（20ms ptime 的 cap 向上取整
// 使 T_max 合法地为 100ms，容差覆盖）。修复前 2.5/5/10/20ms 必红。
TEST_P(PlayoutHeadroomPtimeTest, U64HeadroomAndTmaxArePtimeDecoupled)
{
    const auto g = GetParam();
    // 几何自检：cap 与生产 playout_capacity_ms=110 的换算一致。
    EXPECT_EQ(g.cap, static_cast<std::uint32_t>(std::ceil(110.0 / g.ptime_ms))) << g.name;
    auto c = make_controller(g);
    ASSERT_NE(c, nullptr);
    ASSERT_DOUBLE_EQ(c->packet_ms(), g.ptime_ms);
    push_one_u64(*c, g.frames);
    ASSERT_TRUE(c->has_u64_media());

    const double tol = g.ptime_ms + 1e-9; // ±1 槽 = ±packet_ms
    const auto headroom_slots = c->target_headroom_slots();
    const auto tmax_slots = c->max_target_slots();
    EXPECT_GE(tmax_slots, 1u) << g.name;
    EXPECT_NEAR(static_cast<double>(headroom_slots) * g.ptime_ms, kHeadroomMs, tol)
        << g.name << ": headroom=" << headroom_slots << " slots";
    EXPECT_NEAR(static_cast<double>(tmax_slots) * g.ptime_ms, kExpectedTmaxMs, tol)
        << g.name << ": T_max=" << tmax_slots << " slots";
    if (g.ptime_ms != 2.0) {
        EXPECT_NE(headroom_slots, 10u)
            << g.name << ": 非 2ms ptime 不得仍是写死的 10 槽 headroom";
    }
}

INSTANTIATE_TEST_SUITE_P(PtimeMatrix, PlayoutHeadroomPtimeTest,
    ::testing::ValuesIn(kGeometries),
    [](const ::testing::TestParamInfo<Geometry>& info) { return info.param.name; });

// u16 冻结路径：无 u64 push 时 headroom 恒 2 槽、T_max = cap−2，各 ptime 逐位不变。
TEST(PlayoutHeadroomU16FrozenTest, HeadroomTwoAndTmaxCapMinusTwoAcrossPtime)
{
    for (const auto& g : kGeometries) {
        auto c = make_controller(g);
        ASSERT_NE(c, nullptr);
        ASSERT_FALSE(c->has_u64_media()) << g.name;
        EXPECT_EQ(c->target_headroom_slots(), 2u) << g.name;
        EXPECT_EQ(c->max_target_slots(), g.cap - 2u) << g.name;
    }
}