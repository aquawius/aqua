// SourceClockTracker 单测：纯观测语义。
// 漂移 / 阶跃（源跳变）/ marker 丢失 / 长 gap 跨 wrap / generation 切换 / 固定槽发布。
// 确定性 (media_sequence, ts, ssrc, arrival) 序列，无 socket、无 controller/store。

#include "aqua/audio/playback/playout/source_clock_tracker.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <thread>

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

// 固定槽发布：playhead/loss/deficit 透传；多次 publish 读到最新。
TEST(SourceClockTrackerTest, PublishCarriesExternalFieldsAndUpdatesSnapshot)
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
    // 再发布一帧，外部量更新
    t.observe(5, 1000 + 5 * kF, kSsrcA, 5 * kPktNs);
    t.publish(600, 0, 4, 0);
    s = t.snapshot();
    EXPECT_EQ(s.playhead_media, 600u);
    EXPECT_EQ(s.loss_events, 4u);
    EXPECT_EQ(s.late_deficit, 0);
    EXPECT_EQ(s.frontier_media, 5u);
}

TEST(SourceClockTrackerTest, ConcurrentPublishNeverExposesTornIdentity)
{
    SourceClockTracker t(kRate, kF);
    std::atomic<bool> start { false };
    std::atomic<bool> inconsistent { false };
    constexpr int kIterations = 20'000;

    std::thread writer([&] {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        for (int i = 0; i < kIterations; ++i) {
            const auto ssrc = (i & 1) == 0 ? kSsrcA : kSsrcB;
            t.observe(0, static_cast<std::uint32_t>(1000 + i * kF), ssrc,
                static_cast<std::int64_t>(i) * kPktNs);
            t.publish(static_cast<std::uint64_t>(i), 0,
                static_cast<std::uint64_t>(i), -static_cast<std::int64_t>(i));
        }
    });
    std::thread reader([&] {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        for (int i = 0; i < kIterations; ++i) {
            const auto s = t.snapshot();
            if (!s.valid) {
                continue;
            }
            const auto expected_ssrc = (s.generation & 1u) == 0 ? kSsrcA : kSsrcB;
            if (s.ssrc != expected_ssrc || s.playhead_media != s.generation
                || s.loss_events != s.generation
                || s.late_deficit != -static_cast<std::int64_t>(s.generation)) {
                inconsistent.store(true, std::memory_order_release);
                return;
            }
        }
    });

    start.store(true, std::memory_order_release);
    writer.join();
    reader.join();
    EXPECT_FALSE(inconsistent.load(std::memory_order_acquire));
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

// late/reorder 包不得拉回 exact_source_media / frontier（播放头读取，必须单调）。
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

// ---- 漂移前馈估计：连续窗 Δexact_media/Δarrival → 60s EWMA ----

// 注入漂移的连续流：packet i → seq=start_seq+i，ts=start_ts+round(i×F×(1+drift))，
// arrival=start_arrival+i×2ms。i=0 即锚点包本身（媒体偏移 0）。
void feed_drift(SourceClockTracker& t, std::uint64_t start_seq, std::uint32_t start_ts,
    std::int64_t start_arrival_ns, int n, double drift, std::uint32_t ssrc = kSsrcA)
{
    for (int i = 0; i < n; ++i) {
        const auto off = static_cast<std::uint32_t>(
            std::llround(static_cast<double>(i) * kF * (1.0 + drift)));
        t.observe(start_seq + static_cast<std::uint64_t>(i),
            static_cast<std::uint32_t>(start_ts + off), ssrc,
            start_arrival_ns + static_cast<std::int64_t>(i) * kPktNs);
    }
}

// +100ppm 注入 60s 连续 → drift_valid，drift_ppm 收敛到 100±10ppm，符号为正。
// 刺激取真实晶振量级（±20–100ppm）；下包络回归精度远高于旧固定锚点的 ±400ppm。
TEST(SourceClockTrackerTest, DriftConvergesToInjectedCrystalOffset)
{
    SourceClockTracker t(kRate, kF);
    feed_drift(t, 0, 1000, 0, 30001, 0.0001); // 30000×2ms = 60s，+100ppm
    t.publish(0, 0, 0, 0);
    const auto s = t.snapshot();
    EXPECT_TRUE(s.drift_valid);
    EXPECT_NEAR(s.drift_ppm, 100.0, 10.0);
    EXPECT_GT(s.drift_ppm, 0.0) << "源快于设备 → 正漂移";
}

// 源慢于设备 → 负漂移（drift_ff 同号 → ratio<1，播放放慢）。
TEST(SourceClockTrackerTest, DriftIsNegativeWhenSourceSlowerThanDevice)
{
    SourceClockTracker t(kRate, kF);
    feed_drift(t, 0, 1000, 0, 30001, -0.0001); // −100ppm
    t.publish(0, 0, 0, 0);
    const auto s = t.snapshot();
    EXPECT_TRUE(s.drift_valid);
    EXPECT_NEAR(s.drift_ppm, -100.0, 10.0);
    EXPECT_LT(s.drift_ppm, 0.0);
}

// 冷启动：<30s 未播种 → ppm=0/invalid；已播种但连续窗 <60s → 仍 invalid。
TEST(SourceClockTrackerTest, ColdStartDriftInvalidUntilContinuousWindowMatures)
{
    SourceClockTracker early(kRate, kF);
    feed_drift(early, 0, 1000, 0, 100, 0.002); // 200ms < 30s 播种窗
    early.publish(0, 0, 0, 0);
    EXPECT_FALSE(early.snapshot().drift_valid);
    EXPECT_EQ(early.snapshot().drift_ppm, 0.0) << "未播种 → 0";

    SourceClockTracker warm(kRate, kF);
    feed_drift(warm, 0, 1000, 0, 1000, 0.002); // 2s：仍未播种，窗 < 60s
    warm.publish(0, 0, 0, 0);
    EXPECT_FALSE(warm.snapshot().drift_valid) << "连续窗不足 60s 不得 valid";
}

// 源 gap（切歌虚拟跳变）：立即失效 + 重播种锚点到 gap 后沿；续 60s 重新收敛，不被跳变污染。
TEST(SourceClockTrackerTest, SourceGapReseedsAnchorWithoutPollutingDrift)
{
    SourceClockTracker t(kRate, kF);
    feed_drift(t, 0, 1000, 0, 30001, 0.0001);
    t.publish(0, 0, 0, 0);
    ASSERT_TRUE(t.snapshot().drift_valid);
    ASSERT_NEAR(t.snapshot().drift_ppm, 100.0, 10.0);
    // marker + seq 虚拟跳 5000 槽（ts 跳 5000×F），arrival 仅前进 2 拍 → 源 gap。
    const auto ts0 = static_cast<std::uint32_t>(1000 + std::llround(30000.0 * kF * 1.0001));
    const std::int64_t arr0 = 30000 * kPktNs; // 60s
    const std::uint32_t ts_gap = ts0 + 5000 * kF;
    t.note_marker(ts_gap, kSsrcA, arr0 + kPktNs);
    t.observe(35000, ts_gap, kSsrcA, arr0 + 2 * kPktNs);
    t.publish(0, 0, 0, 0);
    auto s = t.snapshot();
    EXPECT_EQ(s.gap_cause, GapCause::Source);
    EXPECT_FALSE(s.drift_valid) << "源 gap 立即失效 FF";
    EXPECT_EQ(s.drift_ppm, 0.0) << "重播种清空估计（虚拟跳变不入窗）";
    EXPECT_EQ(s.rate_anchor.media, s.exact_source_media) << "锚点重播种到 gap 后沿";
    // gap 后续 60s 连续 +100ppm：重新收敛到 100，证明跳变未污染。
    feed_drift(t, 35000, ts_gap, arr0 + 2 * kPktNs, 30001, 0.0001);
    t.publish(0, 0, 0, 0);
    s = t.snapshot();
    EXPECT_TRUE(s.drift_valid);
    EXPECT_NEAR(s.drift_ppm, 100.0, 10.0) << "源 gap 不污染漂移估计";
}

// 网络延迟台阶：单包到达 +100ms，媒体时钟不变。下包络只取桶内最小 offset，
// 被延迟的单包不是 min → 不污染漂移、**不重播种**、FF 保持有效。这是相对旧固定
// 锚点（阶跃即重播种失效）的核心改进：网络抖动/台阶不再打断漂移估计窗。
TEST(SourceClockTrackerTest, NetworkDelayStepDoesNotPolluteDrift)
{
    SourceClockTracker t(kRate, kF);
    feed_drift(t, 0, 1000, 0, 30001, 0.0); // 60s 干净流
    t.publish(0, 0, 0, 0);
    ASSERT_TRUE(t.snapshot().drift_valid);
    EXPECT_NEAR(t.snapshot().drift_ppm, 0.0, 10.0);

    // 续 4s 干净流，其中 seq 31000 单包被延迟 100ms（重排/瞬态抖动）。同桶其余
    // 干净包 offset 更低 → 下包络 min 不被污染，漂移窗保持连续有效。
    constexpr std::int64_t kStepNs = 100'000'000; // 100ms
    for (int i = 30001; i <= 32000; ++i) {
        const std::int64_t arr = static_cast<std::int64_t>(i) * kPktNs
            + (i == 31000 ? kStepNs : 0);
        t.observe(static_cast<std::uint64_t>(i), 1000 + static_cast<std::uint32_t>(i) * kF,
            kSsrcA, arr);
    }
    t.publish(0, 0, 0, 0);
    const auto s = t.snapshot();
    EXPECT_TRUE(s.drift_valid) << "网络台阶不得打断漂移窗（下包络免疫，不重播种）";
    EXPECT_NEAR(s.drift_ppm, 0.0, 10.0) << "单包延迟台阶不得变成假 ppm";
}

// marker 静默：暂停累积，FF 立即失效（静默 span 不计入连续窗）。
TEST(SourceClockTrackerTest, MarkerSilencePausesDriftFeedforward)
{
    SourceClockTracker t(kRate, kF);
    feed_drift(t, 0, 1000, 0, 30001, 0.0001);
    t.publish(0, 0, 0, 0);
    ASSERT_TRUE(t.snapshot().drift_valid);
    t.note_marker(1000 + 30001 * kF, kSsrcA, 30001 * kPktNs);
    t.publish(0, 0, 0, 0);
    EXPECT_TRUE(t.snapshot().source_silence);
    EXPECT_FALSE(t.snapshot().drift_valid) << "静默期 FF 失效";
}

// generation 切换（SSRC 变化）：漂移估计器重置（valid=false，ppm=0）。
TEST(SourceClockTrackerTest, SsrcChangeResetsDriftEstimator)
{
    SourceClockTracker t(kRate, kF);
    feed_drift(t, 0, 1000, 0, 30001, 0.0001, kSsrcA);
    t.publish(0, 0, 0, 0);
    ASSERT_TRUE(t.snapshot().drift_valid);
    t.observe(0, 5000, kSsrcB, 61'000'000'000ull);
    t.publish(0, 0, 0, 0);
    const auto s = t.snapshot();
    EXPECT_EQ(s.generation, 1u);
    EXPECT_FALSE(s.drift_valid);
    EXPECT_EQ(s.drift_ppm, 0.0);
}

// ---- 下包络免疫性：启动突发 / 丢包 / 合理性护栏（变调修复的核心表征）----

// 启动 prefill 突发：前 300 包覆盖 ~600ms 媒体却在 ~5ms 墙钟内成串到达（建链补发）。
// 旧固定锚点把这段摊进源率 → 数千~数万 ppm 污染、随窗长慢慢衰减（用户实测 20000+）。
// 下包络只测斜率：突发造成的是恒定 offset 平移，不改斜率 → 收敛到真实 100ppm。
TEST(SourceClockTrackerTest, StartupPrefillBurstDoesNotPolluteDrift)
{
    SourceClockTracker t(kRate, kF);
    constexpr double kDrift = 0.0001;
    constexpr std::int64_t kBurstWallNs = 300 * kPktNs / 120; // 突发段墙钟 ≈5ms
    for (int i = 0; i <= 30300; ++i) {
        const auto media = static_cast<std::uint64_t>(std::llround(i * kF * (1.0 + kDrift)));
        const std::int64_t arrival = i < 300
            ? static_cast<std::int64_t>(i) * kPktNs / 120
            : kBurstWallNs + static_cast<std::int64_t>(i - 300) * kPktNs;
        t.observe(static_cast<std::uint64_t>(i), static_cast<std::uint32_t>(1000 + media),
            kSsrcA, arrival);
    }
    t.publish(0, 0, 0, 0);
    const auto s = t.snapshot();
    EXPECT_TRUE(s.drift_valid);
    EXPECT_NEAR(s.drift_ppm, 100.0, 15.0) << "启动突发不得污染漂移（旧锚点会报数千 ppm）";
}

// 丢包免疫：10% 成串丢包下，下包络只取收到包的 min，丢包只是少候选点、不产生偏置。
// 这切断"丢包 → 假正 ppm → 播快 → 更丢"的正反馈测量根。
TEST(SourceClockTrackerTest, PacketLossDoesNotBiasDrift)
{
    SourceClockTracker t(kRate, kF);
    constexpr double kDrift = 0.0001;
    for (int i = 0; i <= 30000; ++i) {
        if (i % 500 >= 200 && i % 500 < 250) {
            continue; // 每 500 包丢 50（10% 成串）
        }
        const auto media = static_cast<std::uint64_t>(std::llround(i * kF * (1.0 + kDrift)));
        t.observe(static_cast<std::uint64_t>(i), static_cast<std::uint32_t>(1000 + media),
            kSsrcA, static_cast<std::int64_t>(i) * kPktNs);
    }
    t.publish(0, 0, 0, 0);
    const auto s = t.snapshot();
    EXPECT_TRUE(s.drift_valid);
    EXPECT_NEAR(s.drift_ppm, 100.0, 15.0) << "丢包不得偏置漂移（正反馈测量根被切断）";
}

// 合理性护栏：±500ppm 以外的"漂移"必是伪影（真晶振到不了），拒收、不发布。
TEST(SourceClockTrackerTest, SanityGuardRejectsImplausibleDrift)
{
    SourceClockTracker t(kRate, kF);
    feed_drift(t, 0, 1000, 0, 30001, 0.002); // +2000ppm，远超晶振规格
    t.publish(0, 0, 0, 0);
    const auto s = t.snapshot();
    EXPECT_FALSE(s.drift_valid) << "超护栏的伪影不得发布为可信漂移";
    EXPECT_LT(std::abs(s.drift_ppm), 500.0) << "发布值不得等于伪影 2000ppm";
}

// 源时间线跳变（seq 连续但 timestamp 不连续）必须清桶重播种；下包络本身不能
// 识别这种源身份/时间线变化，否则 min 点会被跳变后的 offset 污染。
TEST(SourceClockTrackerTest, TimelineJumpResetsEnvelopeDrift)
{
    SourceClockTracker t(kRate, kF);
    feed_drift(t, 0, 1000, 0, 30001, 0.0001);
    t.publish(0, 0, 0, 0);
    ASSERT_TRUE(t.snapshot().drift_valid);

    const auto ts0 = static_cast<std::uint32_t>(1000 + std::llround(30000.0 * kF * 1.0001));
    t.note_timeline_jump();
    t.observe(30001, ts0 + 6 * kF, kSsrcA, 30001 * kPktNs);
    t.publish(0, 0, 0, 0);
    const auto s = t.snapshot();
    EXPECT_FALSE(s.drift_valid);
    EXPECT_EQ(s.drift_ppm, 0.0);
}

} // namespace