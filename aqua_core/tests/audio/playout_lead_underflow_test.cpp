// 回归：缓冲被抽干后 lead 必须是 0，不能无符号回绕。
//
// 背景：lead_frames = (highest + 1) * F - media_frames()。当播放头越过 highest
// （started_ 之后缺包槽照样推进时钟，这是常态），两个 uint64 相减下溢成 ~1.8e19，
// 再经 /F 与 uint32 截断变成 1e9 量级的随机数：速率环被喂进 3.8e17 ms 的误差，
// ratio 直接顶到 -1% 饱和，而直方图看起来"没有异常"。
//
// 这条测试在修复前必挂。

#include "aqua/audio/playback/playout_controller.h"
#include "aqua/audio/playback/playout_store_stage.h"
#include "playout_test_clock.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;
using aqua::audio::StorePlaybackConfig;
using aqua::audio::StorePlaybackStage;

namespace {

constexpr std::uint32_t kF = 240; // 5 ms
constexpr std::uint32_t kFrameBytes = 4;

} // namespace

TEST(PlayoutLeadUnderflowTest, DrainedBufferReportsZeroLead)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_slots = 2;
    auto created = PlayoutController::create(16, kF, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;
    aqua::test::PlayoutTestClock clock(kF, 48000);

    // 建线：推 4 包，拉 2 拍把缓冲吃光。
    const auto payload = std::vector<std::byte>(
        static_cast<std::size_t>(kF) * kFrameBytes, std::byte { 1 });
    for (std::uint64_t seq = 0; seq < 4; ++seq) {
        (void)controller.push(static_cast<std::uint16_t>(seq), 0, 0,
            aqua::net::kRtpPayloadTypePcm, payload, 0);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kFrameBytes);
    for (int i = 0; i < 2; ++i) {
        const auto r = controller.pull(out, clock.tick());
        std::printf("LEAD warmup[%d] seq=%llu frames=%llu slots=%u\n", i,
            static_cast<unsigned long long>(controller.play_sequence()),
            static_cast<unsigned long long>(r.lead_frames), r.lead_slots);
    }

    // 不再 push：播放头会一路越过 highest（这是常态，不是错误）。
    std::uint64_t max_lead_frames = 0;
    std::uint32_t max_lead_slots = 0;
    for (int i = 0; i < 20; ++i) {
        const auto r = controller.pull(out, clock.tick());
        max_lead_frames = std::max(max_lead_frames, r.lead_frames);
        max_lead_slots = std::max(max_lead_slots, r.lead_slots);
    }
    std::printf("LEAD drained max_frames=%llu max_slots=%u seq=%llu\n",
        static_cast<unsigned long long>(max_lead_frames), max_lead_slots,
        static_cast<unsigned long long>(controller.play_sequence()));

    EXPECT_GT(controller.play_sequence(), std::uint64_t { 4 })
        << "构造失败：播放头没有越过 highest";
    EXPECT_EQ(max_lead_frames, 0u) << "抽干后 lead_frames 必须为 0（无符号回绕）";
    EXPECT_EQ(max_lead_slots, 0u) << "抽干后 lead_slots 必须为 0";
}

// 速率环视角：抽干期间喂进去的 lead_ms 必须是 0，ratio 不得饱和。
TEST(PlayoutLeadUnderflowTest, RateActuatorSeesZeroLeadWhenDrained)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_slots = 2;
    auto created = PlayoutController::create(16, kF, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;

    StorePlaybackConfig config;
    config.frame_bytes = kFrameBytes;
    config.channels = 1;
    config.encoding = aqua::audio::AudioEncoding::PCM_F32LE;
    config.packet_ms = 5.0;
    config.sample_rate = 48000;
    config.target_slots = 2;
    config.rate_control = true;
    config.max_frames = 512;
    StorePlaybackStage stage;
    ASSERT_TRUE(stage.configure(controller, config));

    aqua::test::PlayoutTestClock clock(kF, 48000);
    const auto payload = std::vector<std::byte>(
        static_cast<std::size_t>(kF) * kFrameBytes, std::byte { 1 });
    for (std::uint64_t seq = 0; seq < 4; ++seq) {
        (void)controller.push(static_cast<std::uint16_t>(seq), 0, 0,
            aqua::net::kRtpPayloadTypePcm, payload, 0);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(512) * kFrameBytes);
    double max_ratio_dev = 0.0;
    for (int i = 0; i < 22; ++i) {
        (void)stage.pull(out, clock.tick());
        max_ratio_dev = std::max(max_ratio_dev, std::abs(stage.last_ratio() - 1.0));
    }
    std::printf("LEAD stage max_ratio_dev=%.6f saturated=%llu\n", max_ratio_dev,
        static_cast<unsigned long long>(stage.saturated_pulls()));
    EXPECT_LE(max_ratio_dev, 0.0101) << "ratio 越界（lead 回绕把它推到限幅）";
    EXPECT_EQ(stage.saturated_pulls(), 0u) << "抽干不得让执行器饱和";
    EXPECT_EQ(controller.lead_frames(), 0u);
}
