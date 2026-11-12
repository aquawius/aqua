// 分片重组（V4 P2）的边界用例。
//
// 这组用例锁三件事：
//   1. 同帧分片按 index 落到正确偏移，乱序也能拼；
//   2. 缺片不算帧、超时算一次丢帧——**丢一整帧只产生一个缺口**；
//   3. 帧序号由 timestamp 派生，丢帧不会让后续下标漂移。

#include "aqua/net/udp/frame_assembler.h"
#include "aqua/net/udp/udp_config.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <vector>

namespace {

using aqua::net::FrameAssembler;
using aqua::net::FrameAssemblerConfig;
using aqua::net::NetworkFrame;

constexpr std::uint32_t kFrameCount = 96; // 2 ms @48k
constexpr std::uint32_t kMaxFrame = 2 * aqua::config::UDP_AUDIO_PAYLOAD_BYTES;

FrameAssemblerConfig make_config()
{
    FrameAssemblerConfig config;
    config.frame_count = kFrameCount;
    config.max_frame_bytes = kMaxFrame;
    config.timeout_ns = 20'000'000;
    return config;
}

std::vector<std::byte> make_bytes(std::size_t n, std::byte seed)
{
    std::vector<std::byte> out(n);
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = static_cast<std::byte>(std::to_integer<std::uint8_t>(seed) + (i & 0xFF));
    }
    return out;
}

TEST(FrameAssemblerTest, WholeFramePassesStraightThrough)
{
    FrameAssembler assembler(make_config());
    const auto payload = make_bytes(96 * 8, std::byte { 1 });
    const auto frame = NetworkFrame::audio(10, 480, 7u, payload);
    const auto out = assembler.push(frame, 1'000u);

    ASSERT_TRUE(out.has_value());
    // 帧序号以**首帧**为基准（RTP timestamp 起点随机），因此第一个帧恒为 0。
    EXPECT_EQ(out->frame_index, 0u);
    EXPECT_EQ(out->payload.size(), payload.size());
    EXPECT_EQ(std::to_integer<std::uint8_t>(out->payload[0]), 1u);
    EXPECT_EQ(assembler.in_flight(), 0u);
}

TEST(FrameAssemblerTest, TwoFragmentsAssembleInOrder)
{
    FrameAssembler assembler(make_config());
    const auto first = make_bytes(aqua::config::UDP_AUDIO_PAYLOAD_BYTES, std::byte { 0x10 });
    const auto second = make_bytes(10, std::byte { 0x20 });
    const std::uint32_t ts = 960;

    EXPECT_FALSE(assembler.push(NetworkFrame::audio(11, ts, 7u, first, aqua::net::kRtpPayloadTypePcm, 0, 2), 100u)
                     .has_value());
    auto out = assembler.push(
        NetworkFrame::audio(12, ts, 7u, second, aqua::net::kRtpPayloadTypePcm, 1, 2), 200u);

    ASSERT_TRUE(out.has_value());
    EXPECT_EQ(out->payload.size(), aqua::config::UDP_AUDIO_PAYLOAD_BYTES + 10u);
    // 第二片必须落在 1400 字节偏移处，而不是紧接第一片之后。
    EXPECT_EQ(std::to_integer<std::uint8_t>(out->payload[aqua::config::UDP_AUDIO_PAYLOAD_BYTES]),
        0x20u);
    EXPECT_EQ(out->arrival_ns, 100u); // 首片到达时间
}

TEST(FrameAssemblerTest, OutOfOrderFragmentsStillAssemble)
{
    FrameAssembler assembler(make_config());
    const auto first = make_bytes(aqua::config::UDP_AUDIO_PAYLOAD_BYTES, std::byte { 0x30 });
    const auto second = make_bytes(16, std::byte { 0x40 });
    const std::uint32_t ts = 1440;

    EXPECT_FALSE(assembler.push(NetworkFrame::audio(21, ts, 7u, second, aqua::net::kRtpPayloadTypePcm, 1, 2), 100u)
                     .has_value());
    auto out = assembler.push(
        NetworkFrame::audio(20, ts, 7u, first, aqua::net::kRtpPayloadTypePcm, 0, 2), 200u);
    ASSERT_TRUE(out.has_value());
    EXPECT_EQ(out->timestamp, ts);
}

TEST(FrameAssemblerTest, MissingFragmentYieldsNoFrameAndExpiresAsOneDrop)
{
    FrameAssembler assembler(make_config());
    const auto first = make_bytes(aqua::config::UDP_AUDIO_PAYLOAD_BYTES, std::byte { 0x50 });
    const std::uint32_t ts = 1920;

    EXPECT_FALSE(assembler.push(NetworkFrame::audio(30, ts, 7u, first, aqua::net::kRtpPayloadTypePcm, 0, 2), 1'000u)
                     .has_value());
    EXPECT_EQ(assembler.in_flight(), 1u);
    // 未到超时：不丢。
    EXPECT_EQ(assembler.expire(5'000'000u), 0u);
    // 超过 20 ms：丢一帧，计一次。
    EXPECT_EQ(assembler.expire(25'000'000u), 1u);
    EXPECT_EQ(assembler.timeout_dropped(), 1u);
    EXPECT_EQ(assembler.in_flight(), 0u);
}

TEST(FrameAssemblerTest, FrameIndexComesFromTimestampSoDroppedFramesDoNotShiftLaterOnes)
{
    FrameAssembler assembler(make_config());
    const auto payload = make_bytes(64, std::byte { 0x60 });

    // 帧 0、1 到达，帧 2 整帧丢失，帧 3 到达。
    const auto f0 = assembler.push(NetworkFrame::audio(1, 0, 7u, payload), 1u);
    const auto f1 = assembler.push(NetworkFrame::audio(2, kFrameCount, 7u, payload), 2u);
    const auto f3 = assembler.push(NetworkFrame::audio(4, 3 * kFrameCount, 7u, payload), 3u);
    ASSERT_TRUE(f0.has_value());
    ASSERT_TRUE(f1.has_value());
    ASSERT_TRUE(f3.has_value());
    EXPECT_EQ(f0->frame_index, 0u);
    EXPECT_EQ(f1->frame_index, 1u);
    // 关键：帧 2 丢了，帧 3 的下标仍是 3（差 2 说明恰好缺了一帧，不是两帧）。
    EXPECT_EQ(f3->frame_index, 3u);
}

TEST(FrameAssemblerTest, DuplicateFragmentIsIgnored)
{
    FrameAssembler assembler(make_config());
    const auto first = make_bytes(aqua::config::UDP_AUDIO_PAYLOAD_BYTES, std::byte { 0x70 });
    const auto second = make_bytes(8, std::byte { 0x80 });
    const std::uint32_t ts = 2400;

    (void)assembler.push(NetworkFrame::audio(40, ts, 7u, first, aqua::net::kRtpPayloadTypePcm, 0, 2), 100u);
    // 重复第 0 片：不应推进完成度。
    EXPECT_FALSE(assembler.push(NetworkFrame::audio(40, ts, 7u, first, aqua::net::kRtpPayloadTypePcm, 0, 2), 150u)
                     .has_value());
    auto out = assembler.push(
        NetworkFrame::audio(41, ts, 7u, second, aqua::net::kRtpPayloadTypePcm, 1, 2), 200u);
    ASSERT_TRUE(out.has_value());
}

TEST(FrameAssemblerTest, ConflictingFragmentCountDiscardsTheFrame)
{
    FrameAssembler assembler(make_config());
    const auto payload = make_bytes(64, std::byte { 0x90 });
    const std::uint32_t ts = 2880;

    (void)assembler.push(NetworkFrame::audio(50, ts, 7u, payload, aqua::net::kRtpPayloadTypePcm, 0, 2), 100u);
    // 同一 (ssrc, timestamp) 却声称有 3 片：矛盾，不能拼。
    EXPECT_FALSE(assembler.push(NetworkFrame::audio(51, ts, 7u, payload, aqua::net::kRtpPayloadTypePcm, 1, 3), 200u)
                     .has_value());
}

} // namespace
