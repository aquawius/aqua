#include "aqua/net/packet_store_audit.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <vector>

using aqua::net::PacketStoreAudit;
using aqua::net::PacketStoreAuditStats;
using aqua::net::PacketStoreCreateError;

namespace {

constexpr std::uint16_t kPayloadBytes = 16;

std::vector<std::byte> payload_for(std::uint64_t sequence)
{
    std::vector<std::byte> bytes(kPayloadBytes);
    for (std::uint16_t i = 0; i < kPayloadBytes; ++i) {
        bytes[i] = static_cast<std::byte>((sequence * 3 + i) & 0xFF);
    }
    return bytes;
}

// 一次"正常到达"：raw 由 ext 截断得到，负载由 ext 唯一决定。
void observe_audio(PacketStoreAudit& audit, std::uint64_t extended)
{
    const auto payload = payload_for(extended);
    audit.observe(static_cast<std::uint16_t>(extended & 0xFFFF),
        aqua::net::kRtpPayloadTypePcm, payload, extended, extended);
}

void observe_marker(PacketStoreAudit& audit, std::uint64_t extended)
{
    audit.observe(static_cast<std::uint16_t>(extended & 0xFFFF),
        aqua::net::kRtpPayloadTypeTimelineMarker, {}, extended, extended);
}

} // namespace

// 顺序到达：每个包都逐字节比对通过，没有任何洞或意外。
TEST(PacketStoreAuditTest, InOrderStreamVerifiesEveryPacket)
{
    auto created = PacketStoreAudit::create(32);
    ASSERT_TRUE(created.has_value());
    auto& audit = **created;

    constexpr std::uint64_t kTotal = 200;
    for (std::uint64_t seq = 0; seq < kTotal; ++seq) {
        observe_audio(audit, seq);
    }

    const auto stats = audit.take();
    EXPECT_EQ(stats.pushes, kTotal);
    EXPECT_EQ(stats.accepted, kTotal);
    EXPECT_EQ(stats.verified, kTotal);
    EXPECT_EQ(stats.mismatch, 0u);
    EXPECT_EQ(stats.holes, 0u);
    EXPECT_EQ(stats.out_of_order, 0u);
    EXPECT_EQ(stats.extension_mismatch, 0u);
    EXPECT_EQ(stats.kind_mismatch, 0u);
}

// 中间丢一个包：洞计数 +1，后面的包仍然逐字节验证通过。
TEST(PacketStoreAuditTest, HoleIsCountedAndLaterPacketsStillVerify)
{
    auto created = PacketStoreAudit::create(32);
    ASSERT_TRUE(created.has_value());
    auto& audit = **created;

    observe_audio(audit, 0);
    observe_audio(audit, 1);
    // 2 丢失
    observe_audio(audit, 3);
    observe_audio(audit, 4);

    const auto stats = audit.take();
    EXPECT_EQ(stats.verified, 4u);
    EXPECT_EQ(stats.holes, 1u);
    EXPECT_EQ(stats.mismatch, 0u);
}

// marker 必须取回为 TimelineMarker，且与音频包互不混淆。
TEST(PacketStoreAuditTest, MarkersStayMarkers)
{
    auto created = PacketStoreAudit::create(32);
    ASSERT_TRUE(created.has_value());
    auto& audit = **created;

    observe_audio(audit, 0);
    observe_marker(audit, 1);
    observe_audio(audit, 2);
    observe_marker(audit, 3);

    const auto stats = audit.take();
    EXPECT_EQ(stats.markers_verified, 2u);
    EXPECT_EQ(stats.verified, 2u);
    EXPECT_EQ(stats.kind_mismatch, 0u);
    EXPECT_EQ(stats.mismatch, 0u);
}

// 重传包在"已经被消费之后"到达，按 store 的窗口语义应归为 Late，而不是 Duplicate：
// 立即对账会把每个 Accepted 的包当场取走，所以 Duplicate 这一类在本组件里不会出现。
// 这条测试把这个事实钉住，免得以后有人以为 Duplicate 计数坏掉了。
TEST(PacketStoreAuditTest, RetransmissionAfterConsumptionIsLate)
{
    auto created = PacketStoreAudit::create(32);
    ASSERT_TRUE(created.has_value());
    auto& audit = **created;

    observe_audio(audit, 0);
    observe_audio(audit, 1);
    observe_audio(audit, 1); // 重传

    const auto stats = audit.take();
    EXPECT_EQ(stats.verified, 2u);
    EXPECT_EQ(stats.late, 1u);
    EXPECT_EQ(stats.duplicate, 0u) << "立即对账下不存在尚未消费的重复包";
    EXPECT_EQ(stats.mismatch, 0u);
}

// 传输层扩展与 store 扩展必须一致；故意喂一个不同值应当被抓到。
TEST(PacketStoreAuditTest, ExtensionMismatchIsDetected)
{
    auto created = PacketStoreAudit::create(32);
    ASSERT_TRUE(created.has_value());
    auto& audit = **created;

    const auto payload = payload_for(7);
    // raw 7 但传输层声称是 7，store 也应为 7 → 一致。
    audit.observe(7, aqua::net::kRtpPayloadTypePcm, payload, 7, 7);
    // raw 8 但传输层声称 999 → 不一致，必须被计数。
    const auto payload8 = payload_for(8);
    audit.observe(8, aqua::net::kRtpPayloadTypePcm, payload8, 999, 8);

    const auto stats = audit.take();
    EXPECT_EQ(stats.extension_mismatch, 1u);
}

// 跨 16 位回绕：ext 继续递增，对账不受 raw 截断影响。
TEST(PacketStoreAuditTest, VerifiesAcrossSequenceWrap)
{
    auto created = PacketStoreAudit::create(32);
    ASSERT_TRUE(created.has_value());
    auto& audit = **created;

    constexpr std::uint64_t kBase = 65530;
    for (std::uint64_t seq = kBase; seq < kBase + 20; ++seq) {
        observe_audio(audit, seq);
    }

    const auto stats = audit.take();
    EXPECT_EQ(stats.verified, 20u);
    EXPECT_EQ(stats.mismatch, 0u);
    EXPECT_EQ(stats.holes, 0u);
}

// 超过窗口的包被拒收，且不影响后续对账。
TEST(PacketStoreAuditTest, FarAheadPacketIsReportedOutOfWindow)
{
    auto created = PacketStoreAudit::create(8);
    ASSERT_TRUE(created.has_value());
    auto& audit = **created;

    observe_audio(audit, 0); // 建立期望，floor 推到 1
    observe_audio(audit, 100);

    const auto stats = audit.take();
    // 100 - 1 >= capacity 8 → OutOfWindow
    EXPECT_EQ(stats.out_of_window, 1u);
    EXPECT_EQ(stats.mismatch, 0u);
}

TEST(PacketStoreAuditTest, RejectsZeroCapacity)
{
    const auto created = PacketStoreAudit::create(0);
    ASSERT_FALSE(created.has_value());
    EXPECT_EQ(created.error(), PacketStoreCreateError::InvalidCapacity);
}
