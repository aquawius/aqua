// 任务单 P2.0 第 1 节四条判断的回归测试。
//
// 本文件最初断言的是**修复前**的行为（四条缺陷确实存在，四条测试当时全部通过）。
// 修复之后它们反过来了：现在断言的是正确行为。名字保留在 PlayoutRegressionTest
// 下，因为"这四个形状"才是要长期守住的东西。

#include "aqua/audio/playback/playout_controller.h"
#include "aqua/audio/audio_format.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

using aqua::audio::AudioEncoding;
using aqua::audio::AudioFormat;
using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;

namespace {

constexpr std::uint32_t kFrameBytes = 8; // 2ch PCM_F32LE
constexpr std::uint32_t kFrameCount = 175;

std::vector<std::byte> payload_for(std::uint64_t seq)
{
    std::vector<std::byte> data(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    std::fill(data.begin(), data.end(), static_cast<std::byte>((seq + 1) & 0xFF));
    return data;
}

// 这些回归用例需要"收到第一包就开始"，所以 prefill=0。
std::unique_ptr<PlayoutController> make_controller(std::uint32_t capacity = 32)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0 * 3.6458333333333335;
    policy.reanchor_after_rejects = 3;
    auto created = PlayoutController::create(capacity, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    EXPECT_TRUE(created.has_value());
    return created.has_value() ? std::move(*created) : nullptr;
}

} // namespace

// ① 样本级续接：336 帧回调不再只交付 1 槽 175 帧，也不拿静音补齐——
//    第二槽的前 161 帧必须接上。
TEST(PlayoutRegressionTest, CallbackOf336FramesContinuesIntoTheNextSlot)
{
    auto controller = make_controller();
    ASSERT_TRUE(controller != nullptr);
    for (std::uint64_t seq = 0; seq < 2; ++seq) {
        const auto payload = payload_for(seq);
        ASSERT_EQ(controller->push(static_cast<std::uint16_t>(seq), 0, 0,
                      aqua::net::kRtpPayloadTypePcm, payload, seq),
            aqua::net::PacketStorePushResult::Accepted);
    }

    std::vector<std::byte> out(static_cast<std::size_t>(336) * kFrameBytes, std::byte { 0x7F });
    const auto result = controller->pull(out);

    EXPECT_EQ(result.frames_filled, 336u) << "必须交付请求的全部帧数";
    EXPECT_EQ(result.silence_frames, 0u) << "两槽数据都在，不该有静音";
    // 第 175..336 帧来自第二槽的头部，填充值是 (seq+1)&0xFF = 2。
    const auto second_slot_start = static_cast<std::size_t>(kFrameCount) * kFrameBytes;
    EXPECT_EQ(out[second_slot_start], std::byte { 2 }) << "跨槽续接未生效";
    // 336 帧 = 1.92 槽：播放头进到第 1 槽（序号 1）、槽内偏移 161，而不是停在 0。
    EXPECT_EQ(controller->play_sequence(), 1u) << "播放头应跨过第 1 槽的边界";
}

// ② 起始锚定：首包 12345 时播放头就在 12345，不先吐一串 Missing。
TEST(PlayoutRegressionTest, PlayheadAnchorsOnFirstPacketNotOnZero)
{
    auto controller = make_controller();
    ASSERT_TRUE(controller != nullptr);
    const auto payload = payload_for(0);
    ASSERT_EQ(controller->push(12345, 0, 0, aqua::net::kRtpPayloadTypePcm, payload, 1),
        aqua::net::PacketStorePushResult::Accepted);
    // 锚定是消费者的事：push 只发布"首个被接受包的序号"，播放头在 pull 里锚定。
    EXPECT_FALSE(controller->seeded()) << "push 之后不应已锚定";

    std::vector<std::byte> out(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    const auto result = controller->pull(out);
    EXPECT_EQ(result.missing_slots, 0u) << "不应有前置静音缺口";
    EXPECT_EQ(result.frames_filled, kFrameCount);
    EXPECT_EQ(out[0], std::byte { 1 });
}

// ③ 大缺口：连续越窗触发自动重锚，且触发的那一包被补投成功——
//    不会出现"之后每个包都被拒、播放永久静音"。
TEST(PlayoutRegressionTest, LargeGapTriggersReanchorInsteadOfPermanentRejection)
{
    auto controller = make_controller(8);
    ASSERT_TRUE(controller != nullptr);
    const auto payload = payload_for(0);
    ASSERT_EQ(controller->push(0, 0, 0, aqua::net::kRtpPayloadTypePcm, payload, 0),
        aqua::net::PacketStorePushResult::Accepted);

    std::vector<std::byte> out(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    (void)controller->pull(out);

    // 跳变到 100（远超 capacity 8）：连续被拒达到阈值后，**生产者投递重锚请求**，
    // 由 pull 入口应用（消费者独占状态不在收包线程里改）。
    auto far = payload_for(100);
    auto result = controller->push(100, 0, 0, aqua::net::kRtpPayloadTypePcm, far, 0);
    std::uint16_t seq = 101;
    while (result == aqua::net::PacketStorePushResult::OutOfWindow && seq < 110) {
        auto p = payload_for(seq);
        result = controller->push(seq, 0, 0, aqua::net::kRtpPayloadTypePcm, p, 0);
        ++seq;
    }
    EXPECT_EQ(result, aqua::net::PacketStorePushResult::OutOfWindow)
        << "push 只投递请求，不自己重锚——拒绝仍会持续到消费者处理请求为止";

    // 消费者入口统一应用挂起的重锚。
    std::vector<std::byte> out2(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    (void)controller->pull(out2);
    EXPECT_GE(controller->reanchor_count(), 1u) << "pull 入口应已应用挂起的重锚";
    EXPECT_GE(controller->epoch(), 1u) << "epoch 必须递增，诊断才能看出时间线跳变";

    // 触发重锚的那一包不进 store（消费者不写生产者侧），丢 1 包；之后的序号继续。
    const auto next = static_cast<std::uint16_t>(controller->play_sequence() + 1);
    auto p = payload_for(next);
    EXPECT_EQ(controller->push(next, 0, 0, aqua::net::kRtpPayloadTypePcm, p, 0),
        aqua::net::PacketStorePushResult::Accepted)
        << "重锚后新时间线上的包必须能被接受";
}

// ④ timestamp / SSRC 不再被丢弃。
TEST(PlayoutRegressionTest, TimestampAndSsrcSurviveTheStore)
{
    auto controller = make_controller();
    ASSERT_TRUE(controller != nullptr);
    const auto payload = payload_for(0);
    ASSERT_EQ(controller->push(7, 0x11223344, 0xAABBCCDD, aqua::net::kRtpPayloadTypePcm,
                  payload, 0),
        aqua::net::PacketStorePushResult::Accepted);

    // P1 C6：pull_sequence 直拷调用方缓冲（瘦结果 + 元数据）。
    std::array<std::byte, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES> buf {};
    const auto pulled = controller->pull_sequence(7, buf);
    ASSERT_EQ(pulled.kind, aqua::net::PacketStorePullKind::Packet);
    EXPECT_EQ(pulled.timestamp, 0x11223344u);
    EXPECT_EQ(pulled.ssrc, 0xAABBCCDDu);
}
