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
    // P1.0a：exact media 与下标同口径（丢帧不漂移）。
    EXPECT_EQ(f0->media_frame, 0u);
    EXPECT_EQ(f1->media_frame, kFrameCount);
    EXPECT_EQ(f3->media_frame, 3u * kFrameCount);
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
    // 第 0 片按规则发满预算，这样它走到"片数矛盾"而不是被短片检查拦下。
    const auto payload = make_bytes(aqua::config::UDP_AUDIO_PAYLOAD_BYTES, std::byte { 0x90 });
    const std::uint32_t ts = 2880;

    (void)assembler.push(NetworkFrame::audio(50, ts, 7u, payload, aqua::net::kRtpPayloadTypePcm, 0, 2), 100u);
    // 同一 (ssrc, timestamp) 却声称有 3 片：矛盾，不能拼。
    EXPECT_FALSE(assembler.push(NetworkFrame::audio(51, ts, 7u, payload, aqua::net::kRtpPayloadTypePcm, 1, 3), 200u)
                     .has_value());
}

// 传输层协议要求：除最后一片外，其余分片必须发满一个 datagram 的 payload 预算。
// 短的非末片会在缓冲里留下空洞，而空洞里的旧字节会被当作这一帧的样本交给播放器。
TEST(FrameAssemblerTest, NonFinalShortFragmentIsRejectedInsteadOfLeavingAHole)
{
    FrameAssembler assembler(make_config());
    const auto short_piece = make_bytes(100, std::byte { 0xA0 });
    const auto last_piece = make_bytes(8, std::byte { 0xB0 });
    const std::uint32_t ts = 3840;

    EXPECT_FALSE(assembler.push(
                     NetworkFrame::audio(60, ts, 7u, short_piece,
                         aqua::net::kRtpPayloadTypePcm, 0, 2),
                     100u)
                     .has_value());
    EXPECT_EQ(assembler.in_flight(), 0u) << "短的非末片必须整帧作废";
    // 后续分片会开始一个新的（永远补不齐的）槽，但绝不会把空洞当成数据交付。
    EXPECT_FALSE(assembler.push(
                     NetworkFrame::audio(61, ts, 7u, last_piece,
                         aqua::net::kRtpPayloadTypePcm, 1, 2),
                     200u)
                     .has_value());
}

// 早于"本流首帧"的迟到包没有有效下标：无符号相减会得到天文数字，看起来像
// 时间线向前跳了几百万帧。它必须被丢弃，而不是被当成新数据。
TEST(FrameAssemblerTest, FrameOlderThanTheFirstAssembledOneIsDropped)
{
    FrameAssembler assembler(make_config());
    const auto payload = make_bytes(64, std::byte { 0xC0 });

    const auto first = assembler.push(NetworkFrame::audio(1, kFrameCount, 7u, payload), 1u);
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->frame_index, 0u);

    const auto stale = assembler.push(NetworkFrame::audio(0, 0, 7u, payload), 2u);
    EXPECT_FALSE(stale.has_value());
}

// 回绕边界：迟到包不得把 timestamp 的展开基准写小，否则回绕后的下一帧会被
// 映射到错误的周期。
TEST(FrameAssemblerTest, LatePacketNearTheWrapDoesNotPoisonTheNextFrame)
{
    FrameAssemblerConfig config = make_config();
    config.frame_count = 256;
    FrameAssembler assembler(config);
    const auto payload = make_bytes(64, std::byte { 0xD0 });

    const std::uint32_t before_wrap = 0xFFFFFF00u;
    const auto f0 = assembler.push(NetworkFrame::audio(1, before_wrap, 7u, payload), 1u);
    ASSERT_TRUE(f0.has_value());
    EXPECT_EQ(f0->frame_index, 0u);

    // 回绕后的帧 1（timestamp +256）。
    const auto f1 = assembler.push(NetworkFrame::audio(2, 0x00000000u, 7u, payload), 2u);
    ASSERT_TRUE(f1.has_value());
    EXPECT_EQ(f1->frame_index, 1u);

    // 回绕前的一个迟到包（比首帧还早 256）：必须被丢弃，且不影响基准。
    const auto stale
        = assembler.push(NetworkFrame::audio(0, 0xFFFFFE00u, 7u, payload), 3u);
    EXPECT_FALSE(stale.has_value());

    // 回绕后的帧 2：仍是帧 2，而不是掉回某个错误周期。
    const auto f2 = assembler.push(NetworkFrame::audio(3, 0x00000100u, 7u, payload), 4u);
    ASSERT_TRUE(f2.has_value());
    EXPECT_EQ(f2->frame_index, 2u);
}

// ---- P1.0a：media_frame（relative exact media）与 frame_index 的一致性 ----

// 首包恒 0（RTP 起点随机，base=首帧 ext_ts）；对齐流里 media == index × F。
TEST(FrameAssemblerTest, MediaFrameIsZeroBasedAndConsistentWithFrameIndex)
{
    FrameAssembler assembler(make_config());
    const auto payload = make_bytes(64, std::byte { 0xE0 });
    const std::uint32_t base = 1000; // 非 F 整数倍：随机起点

    for (std::uint32_t i = 0; i < 4; ++i) {
        const auto out = assembler.push(
            NetworkFrame::audio(static_cast<std::uint16_t>(10 + i), base + i * kFrameCount,
                7u, payload),
            i + 1);
        ASSERT_TRUE(out.has_value()) << "i=" << i;
        EXPECT_EQ(out->frame_index, i);
        EXPECT_EQ(out->media_frame, i * kFrameCount) << "media_frame 必须与 frame_index 同口径";
    }
}

// 亚槽源跳变（ts 跳 479 而 F=96）：media_frame 保留余数，frame_index 量化到槽。
// 余数正是 P1.1a 采样级播放头要的 sub-slot。
TEST(FrameAssemblerTest, MediaFrameKeepsSubSlotRemainder)
{
    FrameAssembler assembler(make_config());
    const auto payload = make_bytes(64, std::byte { 0xE1 });

    const auto f0 = assembler.push(NetworkFrame::audio(1, 1000, 7u, payload), 1u);
    ASSERT_TRUE(f0.has_value());
    const auto f1 = assembler.push(NetworkFrame::audio(2, 1000 + 479, 7u, payload), 2u);
    ASSERT_TRUE(f1.has_value());
    EXPECT_EQ(f1->media_frame, 479u);
    EXPECT_EQ(f1->frame_index, 479u / kFrameCount); // = 4
    EXPECT_EQ(f1->media_frame % kFrameCount, 95u); // sub-slot 余数
    EXPECT_EQ(f1->frame_index, f1->media_frame / kFrameCount);
}

// timestamp 跨 u32 回绕：media_frame 连续（展开后差分），不掉周期。
TEST(FrameAssemblerTest, MediaFrameContinuousAcrossTimestampWrap)
{
    FrameAssemblerConfig config = make_config();
    config.frame_count = 256;
    FrameAssembler assembler(config);
    const auto payload = make_bytes(64, std::byte { 0xE2 });

    const auto f0 = assembler.push(NetworkFrame::audio(1, 0xFFFFFF00u, 7u, payload), 1u);
    ASSERT_TRUE(f0.has_value());
    EXPECT_EQ(f0->media_frame, 0u);
    const auto f1 = assembler.push(NetworkFrame::audio(2, 0x00000000u, 7u, payload), 2u);
    ASSERT_TRUE(f1.has_value());
    EXPECT_EQ(f1->frame_index, 1u);
    EXPECT_EQ(f1->media_frame, 256u);
    const auto f2 = assembler.push(NetworkFrame::audio(3, 0x00000100u, 7u, payload), 3u);
    ASSERT_TRUE(f2.has_value());
    EXPECT_EQ(f2->frame_index, 2u);
    EXPECT_EQ(f2->media_frame, 512u);
}

// 多分片重组帧同样携带 media_frame（与单分片同口径）。
TEST(FrameAssemblerTest, MultiFragmentFrameCarriesMediaFrame)
{
    FrameAssembler assembler(make_config());
    const auto payload = make_bytes(64, std::byte { 0xE3 });
    const auto first = make_bytes(aqua::config::UDP_AUDIO_PAYLOAD_BYTES, std::byte { 0xE4 });
    const auto second = make_bytes(10, std::byte { 0xE5 });

    const auto f0 = assembler.push(NetworkFrame::audio(1, 480, 7u, payload), 1u);
    ASSERT_TRUE(f0.has_value());
    EXPECT_EQ(f0->media_frame, 0u);
    const std::uint32_t ts = 480 + kFrameCount;
    EXPECT_FALSE(assembler.push(NetworkFrame::audio(2, ts, 7u, first, aqua::net::kRtpPayloadTypePcm, 0, 2), 10u)
                     .has_value());
    const auto f1 = assembler.push(
        NetworkFrame::audio(3, ts, 7u, second, aqua::net::kRtpPayloadTypePcm, 1, 2), 20u);
    ASSERT_TRUE(f1.has_value());
    EXPECT_EQ(f1->frame_index, 1u);
    EXPECT_EQ(f1->media_frame, kFrameCount);
}

// F=0（未配置帧长）退化：media_frame == frame_index == 扩展 ts，无 sub-slot 概念。
TEST(FrameAssemblerTest, ZeroFrameCountDegradesToExtendedTimestamp)
{
    FrameAssemblerConfig config = make_config();
    config.frame_count = 0;
    FrameAssembler assembler(config);
    const auto payload = make_bytes(64, std::byte { 0xE6 });

    const auto f0 = assembler.push(NetworkFrame::audio(1, 500, 7u, payload), 1u);
    ASSERT_TRUE(f0.has_value());
    EXPECT_EQ(f0->frame_index, 500u);
    EXPECT_EQ(f0->media_frame, 500u);
    const auto f1 = assembler.push(NetworkFrame::audio(2, 600, 7u, payload), 2u);
    ASSERT_TRUE(f1.has_value());
    EXPECT_EQ(f1->frame_index, 600u);
    EXPECT_EQ(f1->media_frame, 600u);
}

} // namespace
