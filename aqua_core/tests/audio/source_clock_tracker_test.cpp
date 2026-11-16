// SourceClockTracker（P1.0b）单测：纯观测语义。
// 漂移 / 阶跃（源跳变）/ marker 丢失 / 长 gap 跨 wrap / generation 切换 / 双缓冲发布。
// 确定性 (media_sequence, ts, ssrc, arrival) 序列，无 socket、无 controller/store。

#include "aqua/audio/playback/source_clock_tracker.h"

#include <gtest/gtest.h>

#include <cstdint>

namespace {

using aqua::audio::GapCause;
using aqua::audio::SourceClockTracker;

constexpr std::uint32_t kRate = 48000;
constexpr std::uint32_t kF = 96; // 2ms
constexpr std::uint32_t kSsrcA = 0x11111111u;
constexpr std::uint32_t kSsrcB = 0x22222222u;
constexpr std::int64_t kPktNs = 2'000'000;

// 连续流：seq 0..n-1，ts 从 base 每包 +F，arrival 每包 +2ms。
void feed_contiguous(SourceClockTracker& t, std::uint32_t base_ts, int n, std::uint32_t ssrc = kSsrcA)
{
    for (int i = 0; i < n; ++i) {
        t.observe(static_cast<std::uint64_t>(i), base_ts + static_cast<std::uint32_t>(i) * kF,
            ssrc, static_cast<std::int64_t>(i) * kPktNs);
    }
}

TEST(SourceClockTrackerTest, FirstPacketEstablishesValidAndAnchor)
{
    SourceClockTracker t(kRate, kF);
    EXPECT_FALSE(t.snapshot().valid);
    t.observe(0, 1000, kSsrcA, 0);
    t.publish(0, 0, 0, 0);
    const auto s = t.snapshot();
    EXPECT_TRUE(s.valid);
    EXPECT_EQ(s.ssrc, kSsrcA);
    EXPECT_EQ(s.frontier_media, 0u);
    EXPECT_EQ(s.exact_source_media, 0u); // base=首帧 ext_ts
    EXPECT_TRUE(s.rate_anchor.valid);
    EXPECT_EQ(s.rate_anchor.media, 0u);
    EXPECT_EQ(s.rate_anchor.nominal_rate_hz, kRate);
}

// 漂移：ts 每包 +F+1（源时钟偏快），exact_source_media 累积漂移，与槽量化 frontier×F 分离。
TEST(SourceClockTrackerTest, DriftSeparatesExactMediaFromSlotFrontier)
{
    SourceClockTracker t(kRate, kF);
    const std::uint32_t base = 1000;
    for (int i = 0; i < 10; ++i) {
        t.observe(static_cast<std::uint64_t>(i), base + static_cast<std::uint32_t>(i) * (kF + 1),
            kSsrcA, static_cast<std::int64_t>(i) * kPktNs);
    }
    t.publish(0, 0, 0, 0);
    const auto s = t.snapshot();
    EXPECT_EQ(s.frontier_media, 9u);
    EXPECT_EQ(s.exact_source_media, 9u * (kF + 1)); // 873，含漂移
    EXPECT_NE(s.exact_source_media, s.frontier_media * kF); // 864 ≠ 873
}

// 阶跃（源跳变）：marker 佐证 → GapCause::Source，latest_gap 记起点/长度。
TEST(SourceClockTrackerTest, MarkerConfirmedStepIsSourceGap)
{
    SourceClockTracker t(kRate, kF);
    feed_contiguous(t, 1000, 5); // seq 0..4
    t.note_marker(1000 + 10 * kF, kSsrcA, 5 * kPktNs); // marker 在跳变恢复前
    t.observe(10, 1000 + 10 * kF, kSsrcA, 6 * kPktNs); // seq 4→10，gap 6
    t.publish(0, 0, 0, 0);
    const auto s = t.snapshot();
    EXPECT_EQ(s.gap_cause, GapCause::Source);
    EXPECT_TRUE(s.latest_gap.valid);
    EXPECT_EQ(s.latest_gap.start_media, 4u);
    EXPECT_EQ(s.latest_gap.length_slots, 5u); // seq_gap 6 − 1
    EXPECT_EQ(s.latest_gap.cause, GapCause::Source);
    EXPECT_FALSE(s.source_silence); // 内容恢复清除
    EXPECT_EQ(s.frontier_media, 10u);
}

// marker 丢失：成比例跳变但无 marker → GapCause::Network（marker 权威，与 estimator P4b 一致）。
TEST(SourceClockTrackerTest, ProportionalStepWithoutMarkerIsNetworkGap)
{
    SourceClockTracker t(kRate, kF);
    feed_contiguous(t, 1000, 5);
    t.observe(10, 1000 + 10 * kF, kSsrcA, 6 * kPktNs); // 成比例跳，无 marker
    t.publish(0, 0, 0, 0);
    const auto s = t.snapshot();
    EXPECT_EQ(s.gap_cause, GapCause::Network);
    EXPECT_EQ(s.latest_gap.cause, GapCause::Network);
    EXPECT_EQ(s.latest_gap.length_slots, 5u);
}

// 连续流无 gap：gap_cause Unknown，latest_gap 不置位。
TEST(SourceClockTrackerTest, ContiguousStreamHasNoGap)
{
    SourceClockTracker t(kRate, kF);
    feed_contiguous(t, 1000, 20);
    t.publish(0, 0, 0, 0);
    const auto s = t.snapshot();
    EXPECT_EQ(s.gap_cause, GapCause::Unknown);
    EXPECT_FALSE(s.latest_gap.valid);
    EXPECT_EQ(s.frontier_media, 19u);
    EXPECT_EQ(s.exact_source_media, 19u * kF);
}

// 长 gap 跨 u32 ts wrap：exact_source_media 单调连续（展开正确），gap 分类不变。
TEST(SourceClockTrackerTest, LongGapAcrossTimestampWrapKeepsExactMediaContinuous)
{
    SourceClockTracker t(kRate, kF);
    const std::uint32_t base = 0xFFFFFFF0u; // 接近 wrap
    t.observe(0, base, kSsrcA, 0);
    t.observe(1, base + kF, kSsrcA, kPktNs); // 跨 wrap（base+96 → 0x50）
    t.publish(0, 0, 0, 0);
    EXPECT_EQ(t.snapshot().exact_source_media, kF); // 跨 wrap 后仍 96
    // 长源跳变（marker）：seq 1→1000，ts 前进 1000×F（多次 wrap）
    const std::uint32_t far_ts = base + 1000 * kF;
    t.note_marker(far_ts, kSsrcA, 2 * kPktNs);
    t.observe(1000, far_ts, kSsrcA, 3 * kPktNs);
    t.publish(0, 0, 0, 0);
    const auto s = t.snapshot();
    EXPECT_EQ(s.exact_source_media, 1000u * kF); // 96000，无下溢
    EXPECT_EQ(s.frontier_media, 1000u);
    EXPECT_EQ(s.gap_cause, GapCause::Source);
    EXPECT_EQ(s.latest_gap.length_slots, 998u); // seq_gap 999 − 1
}

// generation 切换：SSRC 变化 → generation++、前沿/精确媒体重置、valid 重建。
TEST(SourceClockTrackerTest, SsrcChangeBumpsGenerationAndResets)
{
    SourceClockTracker t(kRate, kF);
    feed_contiguous(t, 1000, 10, kSsrcA);
    t.publish(0, 0, 0, 0);
    EXPECT_EQ(t.snapshot().generation, 0u);
    EXPECT_EQ(t.snapshot().frontier_media, 9u);
    // 新流 ssrc B
    t.observe(0, 5000, kSsrcB, 100 * kPktNs);
    t.observe(1, 5000 + kF, kSsrcB, 101 * kPktNs);
    t.publish(0, 0, 0, 0);
    const auto s = t.snapshot();
    EXPECT_EQ(s.generation, 1u);
    EXPECT_EQ(s.ssrc, kSsrcB);
    EXPECT_EQ(s.frontier_media, 1u); // 重置后新流前沿
    EXPECT_EQ(s.exact_source_media, kF); // 新 base=5000
    EXPECT_TRUE(s.valid);
}

// 双缓冲发布：playhead/loss/deficit 透传；多次 publish 翻转 index，读到最新。
TEST(SourceClockTrackerTest, PublishCarriesExternalFieldsAndFlipsBuffer)
{
    SourceClockTracker t(kRate, kF);
    feed_contiguous(t, 1000, 5);
    t.publish(500, 0, 3, 7);
    auto s = t.snapshot();
    EXPECT_EQ(s.playhead_media, 500u);
    EXPECT_EQ(s.loss_events, 3u);
    EXPECT_EQ(s.late_deficit, 7);
    EXPECT_EQ(s.frontier_media, 4u);
    EXPECT_TRUE(s.valid);
    // 再发布一帧（翻 buffer），外部量更新
    t.observe(5, 1000 + 5 * kF, kSsrcA, 5 * kPktNs);
    t.publish(600, 0, 4, 0);
    s = t.snapshot();
    EXPECT_EQ(s.playhead_media, 600u);
    EXPECT_EQ(s.loss_events, 4u);
    EXPECT_EQ(s.late_deficit, 0);
    EXPECT_EQ(s.frontier_media, 5u);
}

// marker 媒体位置/到达记录；源静默置位（内容到达前）。
TEST(SourceClockTrackerTest, MarkerRecordsMediaAndSilence)
{
    SourceClockTracker t(kRate, kF);
    feed_contiguous(t, 1000, 3); // seq 0..2
    t.note_marker(1000 + 50 * kF, kSsrcA, 3 * kPktNs);
    t.publish(0, 0, 0, 0);
    const auto s = t.snapshot();
    EXPECT_TRUE(s.source_silence);
    EXPECT_EQ(s.marker_media, 50u * kF);
    EXPECT_EQ(s.marker_arrival_ns, static_cast<std::uint64_t>(3 * kPktNs));
}

// reset：valid 立即 false，generation 保留。
TEST(SourceClockTrackerTest, ResetInvalidatesButKeepsGeneration)
{
    SourceClockTracker t(kRate, kF);
    feed_contiguous(t, 1000, 5, kSsrcA);
    t.observe(0, 9000, kSsrcB, 100 * kPktNs); // generation 1
    t.publish(0, 0, 0, 0);
    EXPECT_EQ(t.snapshot().generation, 1u);
    t.reset();
    const auto s = t.snapshot();
    EXPECT_FALSE(s.valid);
    EXPECT_EQ(s.generation, 1u); // 身份计数保留
}

// late/reorder 包不得拉回 exact_source_media / frontier（P1.1a/b/P1.2 读它，必须单调）。
TEST(SourceClockTrackerTest, LateOrReorderedPacketDoesNotRegressExactMedia)
{
    SourceClockTracker t(kRate, kF);
    feed_contiguous(t, 1000, 6); // seq 0..5
    t.publish(0, 0, 0, 0);
    EXPECT_EQ(t.snapshot().exact_source_media, 5u * kF);
    EXPECT_EQ(t.snapshot().frontier_media, 5u);
    // late 包 seq 3（更旧的源位置）
    t.observe(3, 1000 + 3 * kF, kSsrcA, 6 * kPktNs);
    t.publish(0, 0, 0, 0);
    auto s = t.snapshot();
    EXPECT_EQ(s.exact_source_media, 5u * kF) << "late 包不得拉回 exact";
    EXPECT_EQ(s.frontier_media, 5u) << "frontier 不回退";
    // reorder 包 seq 4
    t.observe(4, 1000 + 4 * kF, kSsrcA, 7 * kPktNs);
    t.publish(0, 0, 0, 0);
    EXPECT_EQ(t.snapshot().exact_source_media, 5u * kF);
    // 前沿前进恢复 exact 推进
    t.observe(6, 1000 + 6 * kF, kSsrcA, 8 * kPktNs);
    t.publish(0, 0, 0, 0);
    EXPECT_EQ(t.snapshot().exact_source_media, 6u * kF);
    EXPECT_EQ(t.snapshot().frontier_media, 6u);
}

} // namespace