// P2.0 第 8 步：开播深度必须是一次性事件，稳态只观测不裁剪。
//
// 这个文件的测试在"每拍按 target 前推播放头"的实现上**必须失败**——它断言的是：
//   开播时把播放头前推到 highest - target（一次）；
//   之后即使 lead 涨到 23，播放头也只能按实际消耗的槽前进，不得再被前推。
//
// 上一版把开播块写在了 started_ = true 之前且没有 !started_ 守卫，于是它每拍都在跑，
// 变成一条未声明的 drop-to-target 路径。这个测试就是为了让那种实现无法通过。

#include "aqua/audio/playback/playout_controller.h"

#include <gtest/gtest.h>
#include "playout_test_clock.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

using aqua::audio::PlayoutController;

namespace { aqua::test::PlayoutTestClock g_clock; }
using aqua::audio::PlayoutPolicyConfig;


namespace {

constexpr std::uint32_t kFrameBytes = 8;
constexpr std::uint32_t kFrameCount = 175;
constexpr std::uint32_t kCallbackFrames = 350; // 正好 2 槽
constexpr std::uint32_t kCapacity = 64;

std::vector<std::byte> payload_for(std::uint64_t seq)
{
    std::vector<std::byte> data(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::byte>((seq * 11 + i) & 0xFF);
    }
    return data;
}

} // namespace

TEST(PlayoutStartDepthTest, JumpHappensOnceAndSteadyStateNeverTrims)
{
    constexpr std::uint32_t kTarget = 3;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = static_cast<double>(kTarget) * 3.6458333333333335;
    policy.reanchor_after_rejects = 1000;
    auto created = PlayoutController::create(kCapacity, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;

    // 推 10 包（0..9）：highest = 9，闸门要求 buffered >= 3 → 可播。
    constexpr std::uint64_t kFirstBatch = 10;
    for (std::uint64_t seq = 0; seq < kFirstBatch; ++seq) {
        auto p = payload_for(seq);
        ASSERT_EQ(controller.push(static_cast<std::uint16_t>(seq), 0, 0,
                      aqua::net::kRtpPayloadTypePcm, p, seq + 1),
            aqua::net::PacketStorePushResult::Accepted);
    }

    std::vector<std::byte> out(static_cast<std::size_t>(kCallbackFrames) * kFrameBytes);
    const auto first = controller.pull(out, g_clock.tick());

    // 1) 开播深度：lead 恰好等于 target，跳过的槽 = highest - first - target。
    const std::uint64_t highest = kFirstBatch - 1;
    const std::uint64_t first_seq = 0;
    const std::uint64_t expected_skip = highest - first_seq - kTarget;
    // 同口径（highest+1），此前少算一包
    EXPECT_EQ(first.start_lead_slots, kTarget + 1) << "开播 lead 必须恰好等于 target";
    EXPECT_EQ(first.start_skip_slots, expected_skip)
        << "跳过的槽数必须是 highest - first - target";

    // 2) 输出内容：必须从 highest - target 那一槽开始，逐字节等于参考流。
    const auto start_slot = highest - kTarget;
    const auto reference = payload_for(start_slot);
    ASSERT_EQ(first.frames_filled, kCallbackFrames);
    EXPECT_TRUE(std::equal(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(reference.size()),
        reference.begin()))
        << "开播输出应从第 " << start_slot << " 槽开始";
    EXPECT_EQ(controller.play_sequence(), start_slot + 2) << "本拍消耗 2 槽";

    // 3) 把 lead 冲到 ~23（再推 20 包），然后看稳态是否裁剪。
    for (std::uint64_t seq = kFirstBatch; seq < kFirstBatch + 20; ++seq) {
        auto p = payload_for(seq);
        ASSERT_EQ(controller.push(static_cast<std::uint16_t>(seq), 0, 0,
                      aqua::net::kRtpPayloadTypePcm, p, seq + 1),
            aqua::net::PacketStorePushResult::Accepted);
    }
    const auto lead_before = controller.forward_jumps();
    const auto play_before = controller.play_sequence();
    const auto lead_slots_before = (kFirstBatch + 20 - 1) - play_before; // 已接受最高 - 播放头

    const auto steady = controller.pull(out, g_clock.tick());

    // 稳态：不得前推、不得再写 start_*。
    // 同口径（highest+1）：写一次后恒定，值比 target 多一包
    EXPECT_EQ(steady.start_lead_slots, kTarget + 1) << "start_lead_slots 写一次后必须恒定";
    EXPECT_EQ(steady.start_skip_slots, expected_skip) << "start_skip_slots 同样恒定";
    EXPECT_EQ(controller.play_sequence(), play_before + 2)
        << "稳态每拍只能按实际消耗的 2 槽前进，不得被前推到 highest - target";
    EXPECT_EQ(controller.forward_jumps(), lead_before)
        << "稳态发生了一次播放头前推（即未声明的裁剪/丢槽路径）";
    EXPECT_EQ(steady.silence_frames, 0u) << "积压时应输出真实数据，而不是静音";

    std::printf("STARTDEPTH target=%u skip=%llu lead=%u steady_play=%llu lead_slots=%llu fwd=%llu\n",
        kTarget,
        static_cast<unsigned long long>(first.start_skip_slots),
        first.start_lead_slots,
        static_cast<unsigned long long>(controller.play_sequence()),
        static_cast<unsigned long long>(lead_slots_before),
        static_cast<unsigned long long>(controller.forward_jumps()));
}
