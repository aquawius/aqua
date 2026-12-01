// 合成 trace 测试：JitterEstimator 纯观察语义。
// 确定性 (u64 seq, timestamp, arrival_ns) 序列，无 socket、无 JB、无 playback。
// sample_rate=48000, F=480 → 包时长 10ms。
// seq 是 u64 媒体帧序号（不再 u16 回绕）；wrap 边界用例钉住修复后的口径。

#include "aqua/audio/playback/playout/jitter_estimator.h"

#include <gtest/gtest.h>
#include <algorithm>

#include <cmath>
#include <cstdint>

namespace {

using aqua::audio::JitterEstimator;

constexpr std::uint32_t kRate = 48000;
constexpr std::uint32_t kFrames = 480;
constexpr std::uint32_t kSsrcA = 0x11111111u;
constexpr std::uint32_t kSsrcB = 0x22222222u;
constexpr std::int64_t kPacketNs = 10'000'000; // 10ms
constexpr std::int64_t kT0 = 1'000'000'000;

// 确定性 feeder：维护 seq/ts/arrival 三游标。
struct Feeder {
    JitterEstimator& estimator;
    std::uint64_t seq = 0; // u64 媒体帧序号（不再 u16 回绕）
    std::uint32_t timestamp = 0;
    std::int64_t arrival_ns = kT0;
    std::uint32_t ssrc = kSsrcA;
    double ts_fraction = 0.0; // timestamp 小数累积（漂移场景）

    void packet(double arrival_jitter_ms = 0.0, double ts_advance_frames = kFrames)
    {
        ts_fraction += ts_advance_frames;
        const auto whole = static_cast<std::uint32_t>(ts_fraction);
        ts_fraction -= whole;
        timestamp += whole;
        arrival_ns += kPacketNs + static_cast<std::int64_t>(arrival_jitter_ms * 1'000'000.0);
        estimator.observe(seq, timestamp, ssrc, arrival_ns);
        ++seq;
    }

    void skip(std::uint32_t count)
    {
        // 丢包：游标前进但不观测（wire 上缺失）。
        for (std::uint32_t i = 0; i < count; ++i) {
            timestamp += kFrames;
            arrival_ns += kPacketNs;
            ++seq;
        }
    }
};

TEST(JitterEstimatorTest, CleanLanHasZeroJitterAndStableTransit)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 50; ++i) {
        feeder.packet();
    }
    const auto estimates = estimator.estimates();
    EXPECT_EQ(estimates.packets, 50u);
    EXPECT_EQ(estimates.gap_events, 0u);
    EXPECT_EQ(estimates.duplicates, 0u);
    EXPECT_EQ(estimates.reordered, 0u);
    EXPECT_EQ(estimates.late, 0u);
    EXPECT_NEAR(estimates.jitter_ms, 0.0, 1e-6);
    EXPECT_NEAR(estimates.transit_ms, 0.0, 1e-6);
    EXPECT_NEAR(estimates.base_delay_ms, 0.0, 1e-6);
    EXPECT_NEAR(estimates.arrival_interval_ms, 10.0, 1e-6);
}

TEST(JitterEstimatorTest, AlternatingOneMillisecondJitterConvergesToOne)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 200; ++i) {
        feeder.packet(i % 2 == 0 ? 1.0 : -1.0);
    }
    const auto estimates = estimator.estimates();
    EXPECT_EQ(estimates.packets, 200u);
    // RFC J 对 ±1ms 交替收敛到 ~1ms（1/16 增益，200 包充分收敛）。
    EXPECT_GT(estimates.jitter_ms, 0.5);
    EXPECT_LT(estimates.jitter_ms, 1.5);
}

TEST(JitterEstimatorTest, IsolatedSpikeBumpsAndDecaysJitter)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 20; ++i) {
        feeder.packet();
    }
    feeder.packet(30.0); // +30ms 孤立尖峰
    EXPECT_GT(estimator.estimates().jitter_ms, 1.0);
    for (int i = 0; i < 100; ++i) {
        feeder.packet();
    }
    // 尖峰被 1/16 增益洗掉。
    EXPECT_LT(estimator.estimates().jitter_ms, 0.5);
    EXPECT_EQ(estimator.estimates().packets, 121u);
}

// P4b 纯 marker 权威：成比例缺口**没有 marker** 时按网络丢包处理（不再靠成比例
// 启发式猜成源跳变）。mk_heur 记下"启发式会判源跳变但无 marker"的回归信号。
// 有 marker 的对照见 MarkerBeforeProportionalSkipIsConfirmed。
TEST(JitterEstimatorTest, ProportionalBurstGapWithoutMarkerIsLoss)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 30; ++i) {
        feeder.packet();
    }
    feeder.skip(5);
    for (int i = 0; i < 10; ++i) {
        feeder.packet();
    }
    const auto estimates = estimator.estimates();
    EXPECT_EQ(estimates.packets, 40u);
    EXPECT_EQ(estimates.timeline_gap_events, 0u);
    EXPECT_EQ(estimates.gap_events, 1u);
    EXPECT_EQ(estimates.missing_packets, 5u);
    EXPECT_EQ(estimates.marker_heuristic_only_skips, 1u);
    EXPECT_EQ(estimates.marker_confirmed_skips, 0u);
}

// 跳变恢复前 flush 的 marker 佐证成比例跳变：启发式与 marker 一致 → confirmed。
TEST(JitterEstimatorTest, MarkerBeforeProportionalSkipIsConfirmed)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 30; ++i) {
        feeder.packet();
    }
    feeder.skip(5);
    // 恢复音频之前先收到 marker（服务端 flush-before-content 语义）。
    estimator.note_marker(feeder.timestamp, kSsrcA, feeder.arrival_ns);
    for (int i = 0; i < 10; ++i) {
        feeder.packet();
    }
    const auto e = estimator.estimates();
    EXPECT_EQ(e.timeline_gap_events, 1u);
    EXPECT_EQ(e.markers_noted, 1u);
    EXPECT_EQ(e.marker_confirmed_skips, 1u);
    EXPECT_EQ(e.marker_heuristic_only_skips, 0u);
    EXPECT_EQ(e.marker_only_skips, 0u);
}

// 无 marker 的成比例跳变 → 判网络丢包（P4b 权威），mk_heur 记启发式会判跳变的回归信号。
TEST(JitterEstimatorTest, ProportionalSkipWithoutMarkerIsLossHeuristicOnly)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 30; ++i) {
        feeder.packet();
    }
    feeder.skip(5);
    for (int i = 0; i < 10; ++i) {
        feeder.packet();
    }
    const auto e = estimator.estimates();
    EXPECT_EQ(e.timeline_gap_events, 0u);
    EXPECT_EQ(e.gap_events, 1u);
    EXPECT_EQ(e.markers_noted, 0u);
    EXPECT_EQ(e.marker_confirmed_skips, 0u);
    EXPECT_EQ(e.marker_heuristic_only_skips, 1u);
    EXPECT_EQ(e.marker_only_skips, 0u);
}

// marker 标志被每个 max 前进包消费：正常包先清掉标志，其后的跳变就不再被佐证。
TEST(JitterEstimatorTest, MarkerFlagIsConsumedByTheNextNormalPacket)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 30; ++i) {
        feeder.packet();
    }
    estimator.note_marker(feeder.timestamp, kSsrcA, feeder.arrival_ns);
    feeder.packet(); // seq 连续：消费标志，无跳变
    feeder.skip(5); // 此跳变前已无 marker
    for (int i = 0; i < 10; ++i) {
        feeder.packet();
    }
    const auto e = estimator.estimates();
    EXPECT_EQ(e.markers_noted, 1u);
    EXPECT_EQ(e.timeline_gap_events, 0u) << "标志已被正常包消费，跳变前无 marker → 丢包";
    EXPECT_EQ(e.gap_events, 1u);
    EXPECT_EQ(e.marker_confirmed_skips, 0u);
    EXPECT_EQ(e.marker_heuristic_only_skips, 1u);
}

TEST(JitterEstimatorTest, MarkerBeforeFirstPacketIsConsumedByBaseline)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    estimator.note_marker(feeder.timestamp, kSsrcA, feeder.arrival_ns);
    feeder.packet(); // 首包只建立基线，但必须消费启动静默 marker
    feeder.skip(5);
    feeder.packet(); // 之后的真实网络缺口不能再被旧 marker 佐证

    const auto e = estimator.estimates();
    EXPECT_EQ(e.markers_noted, 1u);
    EXPECT_EQ(e.timeline_gap_events, 0u);
    EXPECT_EQ(e.gap_events, 1u);
    EXPECT_EQ(e.missing_packets, 5u);
    EXPECT_EQ(e.marker_confirmed_skips, 0u);
    EXPECT_EQ(e.marker_heuristic_only_skips, 1u);
}

// P4b marker 权威：非成比例缺口（seq 跳 5 槽但 ts 只前进 1 槽）有 marker 佐证 →
// 判源跳变（影子启发式会漏判成丢包，mk_only 记下）。
TEST(JitterEstimatorTest, MarkerAuthoritativeForNonProportionalSkip)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 30; ++i) {
        feeder.packet();
    }
    estimator.note_marker(feeder.timestamp, kSsrcA, feeder.arrival_ns);
    feeder.seq += 5;
    feeder.timestamp += kFrames; // 仅 1 槽 ts 增量，与 seq_gap=5 不成比例
    feeder.arrival_ns += kPacketNs;
    estimator.observe(feeder.seq, feeder.timestamp, kSsrcA, feeder.arrival_ns);
    const auto e = estimator.estimates();
    EXPECT_EQ(e.timeline_gap_events, 1u) << "marker 权威判源跳变";
    EXPECT_EQ(e.gap_events, 0u);
    EXPECT_EQ(e.marker_only_skips, 1u) << "marker 判源跳变，影子启发式漏判（非成比例）";
    EXPECT_EQ(e.marker_confirmed_skips, 0u);
}

// 盲区：长静默后的亚包源跳变——seq 连续(+1)、ts 只多跳半槽，但到达间隔很大。
// 无 marker 时 diff 远超容差会被判 stall;有 marker 权威佐证 → 源跳变，不抬 target。
TEST(JitterEstimatorTest, MarkerConfirmsSubPacketSkipNotStall)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 30; ++i) {
        feeder.packet();
    }
    estimator.note_marker(feeder.timestamp, kSsrcA, feeder.arrival_ns);
    feeder.seq += 1;
    feeder.timestamp += kFrames + kFrames / 2; // 1.5F：亚包跳变
    feeder.arrival_ns += 10 * kPacketNs; // 100ms 静默 gap
    estimator.observe(feeder.seq, feeder.timestamp, kSsrcA, feeder.arrival_ns);
    const auto e = estimator.estimates();
    EXPECT_EQ(e.markers_noted, 1u);
    EXPECT_EQ(e.stall_events, 0u) << "marker 佐证的亚包跳变不判 stall";
    EXPECT_EQ(e.gap_events, 0u);
}

TEST(JitterEstimatorTest, TwoPacketReorderCountsReorderedNotGapRepair)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 10; ++i) {
        feeder.packet();
    }
    // 11 先到（跳跃记 gap，缺 10），10 后到（窗内落后记 reordered）。
    const auto seq_save = feeder.seq;
    feeder.seq = seq_save + 1;
    feeder.packet();
    feeder.seq = seq_save;
    feeder.packet();
    // 游标续到 12（11 已见过，避开 accidental duplicate）。
    feeder.seq = seq_save + 2;
    for (int i = 0; i < 5; ++i) {
        feeder.packet();
    }
    const auto estimates = estimator.estimates();
    EXPECT_EQ(estimates.gap_events, 1u);
    EXPECT_EQ(estimates.missing_packets, 1u);
    EXPECT_EQ(estimates.reordered, 1u);
    EXPECT_EQ(estimates.duplicates, 0u);
}

TEST(JitterEstimatorTest, ImmediateDuplicateCountsDuplicate)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 5; ++i) {
        feeder.packet();
    }
    // seq 5 重发一次（游标回退一格重放）。
    feeder.seq -= 1;
    feeder.timestamp -= kFrames;
    feeder.packet();
    const auto estimates = estimator.estimates();
    EXPECT_EQ(estimates.packets, 6u);
    EXPECT_EQ(estimates.duplicates, 1u);
    EXPECT_EQ(estimates.gap_events, 0u);
}

TEST(JitterEstimatorTest, SteadySenderClockDriftKeepsJitterSmall)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    // +50ppm：每包 ts 多走 480*50e-6 = 0.024 sample。
    for (int i = 0; i < 500; ++i) {
        feeder.packet(0.0, kFrames * 1.00005);
    }
    const auto estimates = estimator.estimates();
    EXPECT_EQ(estimates.packets, 500u);
    EXPECT_EQ(estimates.gap_events, 0u);
    EXPECT_LT(estimates.jitter_ms, 0.5);
    // transit 缓慢漂移（500 包 × 10ms × 50ppm = 0.25ms；发送时钟偏快，
    // dts > darr，故为负），base 钉在起点。
    EXPECT_LT(estimates.transit_ms, -0.1);
    EXPECT_GT(estimates.transit_ms, -0.5);
}

TEST(JitterEstimatorTest, TimestampWrapKeepsTransitContinuous)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    feeder.timestamp = 0xFFFFFFFFu - 5 * kFrames;
    for (int i = 0; i < 20; ++i) {
        feeder.packet();
    }
    const auto estimates = estimator.estimates();
    EXPECT_EQ(estimates.packets, 20u);
    EXPECT_EQ(estimates.gap_events, 0u);
    EXPECT_LT(std::fabs(estimates.transit_ms), 1.0);
    EXPECT_LT(estimates.jitter_ms, 1e-6);
}

// u64 直通天然跨 65535→65536（旧路径靠半窗展开，此处分类口径必须不变）。
TEST(JitterEstimatorTest, SequenceWrapExtendsContinuously)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    feeder.seq = 65530;
    for (int i = 0; i < 40; ++i) {
        feeder.packet();
    }
    const auto estimates = estimator.estimates();
    EXPECT_EQ(estimates.packets, 40u);
    EXPECT_EQ(estimates.gap_events, 0u);
    EXPECT_EQ(estimates.missing_packets, 0u);
}

// 修复：wrap 后的大 gap（>半窗 32768）。旧 u16 半窗展开选错 wrap：
// 110000 被重扩展成 44464，落后 max 25536 → 误判 late；u64 直通保持前向缺口。
TEST(JitterEstimatorTest, LargeGapBeyondHalfWindowKeepsForwardDirection)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    feeder.seq = 70000; // 已过一个 u16 wrap
    feeder.packet(); // 基线 max=70000
    feeder.seq = 110000; // 40000 槽 gap > 半窗
    feeder.timestamp += 40000 * kFrames;
    feeder.arrival_ns += 40000 * kPacketNs;
    estimator.observe(feeder.seq, feeder.timestamp, kSsrcA, feeder.arrival_ns);
    const auto e = estimator.estimates();
    EXPECT_EQ(e.gap_events, 1u);
    EXPECT_EQ(e.missing_packets, 39999u);
    EXPECT_EQ(e.late, 0u) << "大 gap 不得因选错 wrap 被误判 late";
    EXPECT_EQ(e.reordered, 0u);
    EXPECT_EQ(e.duplicates, 0u);
}

// 同一大 gap 有 marker 佐证 → 源跳变（marker 权威与 seq_gap 大小无关）：
// 不进丢包/stall/峰值。旧 u16 路径下这包被误判 late，marker 佐证被浪费。
TEST(JitterEstimatorTest, MarkerConfirmedSourceSkipAcrossLargeGap)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    feeder.seq = 70000;
    feeder.packet();
    feeder.seq = 110000;
    feeder.timestamp += 40000 * kFrames;
    feeder.arrival_ns += 40000 * kPacketNs;
    estimator.note_marker(feeder.timestamp, kSsrcA, feeder.arrival_ns);
    estimator.observe(feeder.seq, feeder.timestamp, kSsrcA, feeder.arrival_ns);
    const auto e = estimator.estimates();
    EXPECT_EQ(e.timeline_gap_events, 1u);
    EXPECT_EQ(e.timeline_gap_packets, 39999u);
    EXPECT_EQ(e.gap_events, 0u);
    EXPECT_EQ(e.stall_events, 0u);
    EXPECT_DOUBLE_EQ(e.stall_peak_ms, 0.0);
    EXPECT_EQ(e.marker_confirmed_skips, 1u) << "成比例跳变：影子启发式同意";
    EXPECT_EQ(e.late, 0u);
}

// 跨 65535→65536 的小 gap：旧 u16 前向回绕展开本就正确，u64 直通必须保持
// 同一分类（回归基线：无 marker → 网络丢包）。
TEST(JitterEstimatorTest, GapAcrossU16WrapIsLossWithoutMarker)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    feeder.seq = 65534;
    feeder.packet(); // 65534
    feeder.packet(); // 65535
    feeder.skip(2); // 65536/65537 缺失（跨 wrap）
    feeder.packet(); // 65538
    const auto e = estimator.estimates();
    EXPECT_EQ(e.gap_events, 1u);
    EXPECT_EQ(e.missing_packets, 2u);
    EXPECT_EQ(e.late, 0u);
    EXPECT_EQ(e.timeline_gap_events, 0u);
}

// 同一跨 wrap 缺口有 marker → 源跳变，计数不因 wrap 改变。
TEST(JitterEstimatorTest, MarkerConfirmedGapAcrossU16Wrap)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    feeder.seq = 65534;
    feeder.packet();
    feeder.packet();
    feeder.skip(2);
    estimator.note_marker(feeder.timestamp, kSsrcA, feeder.arrival_ns);
    feeder.packet(); // 65538
    const auto e = estimator.estimates();
    EXPECT_EQ(e.timeline_gap_events, 1u);
    EXPECT_EQ(e.timeline_gap_packets, 2u);
    EXPECT_EQ(e.gap_events, 0u);
    EXPECT_EQ(e.marker_confirmed_skips, 1u);
}

// 超出 u16 范围的媒体帧序号直接可观测（全链路无截断）。
TEST(JitterEstimatorTest, U64SequenceBeyondU16RangeIsContiguous)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    feeder.seq = 1'000'000;
    for (int i = 0; i < 20; ++i) {
        feeder.packet();
    }
    const auto e = estimator.estimates();
    EXPECT_EQ(e.packets, 20u);
    EXPECT_EQ(e.gap_events, 0u);
    EXPECT_EQ(e.missing_packets, 0u);
    EXPECT_EQ(e.late, 0u);
}

// 回归快照：一条混合 trace（干净/丢包 burst/marker 源跳变/乱序/重复/
// stall/源暂停/late）把 mk_*/est_* 全部计数逐项钉死。u64 改造前后（seq 全程
// <65536，旧半窗展开与 u64 直通坐标一致）这些计数必须逐项相同。
// 门限：默认 stall 5 包周期=50ms；timeline 容差 2 包=20ms；reorder 窗 64。
TEST(JitterEstimatorTest, SyntheticMixedTraceCountersMatchItemByItem)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    // A: 30 干净包 seq 0..29（首包只建基线 → 29 个尾样本）。
    for (int i = 0; i < 30; ++i) {
        feeder.packet();
    }
    // B: 无 marker 丢 5 包 → seq_gap=6：gap+1/missing+5/mk_heur+1；
    //    arrival 60ms 虽 > 50ms RAW 门，但 diff≈0 → loss_gap（不再 stall），
    //    不进峰值/J/尾样本；loss_gap+1/loss_gap_packets+5。
    feeder.skip(5);
    feeder.packet();
    // C: 10 干净包 seq 36..45。
    for (int i = 0; i < 10; ++i) {
        feeder.packet();
    }
    // D: marker + 丢 3 包 → seq_gap=4 源跳变：timeline+1/跳 3 槽/mk_conf+1；
    //    不进 stall/J/尾样本。
    estimator.note_marker(feeder.timestamp, kSsrcA, feeder.arrival_ns);
    feeder.skip(3);
    feeder.packet(); // seq 49
    // E: 乱序 seq 47（窗内未见）→ reordered+1，不进尾样本。
    estimator.observe(47, 47 * kFrames, kSsrcA, feeder.arrival_ns + kPacketNs);
    // F: 重复 seq 49（窗内已见）→ duplicates+1。
    estimator.observe(49, 49 * kFrames, kSsrcA, feeder.arrival_ns + 2 * kPacketNs);
    // G: 160ms 断流（seq 连续、ts 只 +F）→ stall+1，峰值刷到 excess 150，进尾样本。
    feeder.packet(150.0); // seq 50
    // H: 源暂停 500ms（seq 连续、ts 同步 +510ms、diff≈0）→ timeline 豁免，
    //    不计 stall/不抬峰值/不进尾样本，也不增 timeline_gap_events（seq_gap=1）。
    feeder.packet(500.0, kFrames + 24000); // seq 51
    // I: 30 干净包 seq 52..81，把 max 推过 reorder 窗。
    for (int i = 0; i < 30; ++i) {
        feeder.packet();
    }
    // J: seq 5 落后 max(81) 76 ≥ 64 → late+1（窗外）。
    estimator.observe(5, 5 * kFrames, kSsrcA, feeder.arrival_ns + kPacketNs);

    const auto e = estimator.estimates();
    EXPECT_EQ(e.packets, 77u);
    EXPECT_EQ(e.gap_events, 1u); // B
    EXPECT_EQ(e.missing_packets, 5u); // B
    EXPECT_EQ(e.loss_gap_events, 1u); // B（纯丢包，diff≈0）
    EXPECT_EQ(e.loss_gap_packets, 5u); // B
    EXPECT_EQ(e.timeline_gap_events, 1u); // D（H 的 seq_gap=1 不计数）
    EXPECT_EQ(e.timeline_gap_packets, 3u); // D
    EXPECT_EQ(e.markers_noted, 1u);
    EXPECT_EQ(e.marker_confirmed_skips, 1u); // D 成比例
    EXPECT_EQ(e.marker_heuristic_only_skips, 1u); // B 无 marker
    EXPECT_EQ(e.marker_only_skips, 0u);
    EXPECT_EQ(e.reordered, 1u); // E
    EXPECT_EQ(e.duplicates, 1u); // F
    EXPECT_EQ(e.late, 1u); // J
    EXPECT_EQ(e.stall_events, 1u); // G(160ms)；B 是 loss_gap 不再计 stall
    EXPECT_DOUBLE_EQ(e.last_stall_gap_ms, 160.0); // RAW legacy 口径
    EXPECT_DOUBLE_EQ(e.last_stall_excess_ms, 150.0); // excess = 160 − 10
    EXPECT_EQ(e.tail_samples, 70u); // 29(A)+10(C)+1(G)+30(I)；B 纯丢包不进尾部
    EXPECT_DOUBLE_EQ(e.tail_p99_ms, -1.0); // 70 < 128 冷启动门
    EXPECT_DOUBLE_EQ(e.arrival_gap_p99_ms, -1.0); // 69 < 128
    EXPECT_DOUBLE_EQ(e.jitter_ms, 0.0); // 进 J 的样本 diff 全 0
    // 峰值：G 刷到 excess 150，H(510ms)+I(300ms) 按 decay 线性衰减；J 提前 return 不衰减。
    const double decay = aqua::config::ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC;
    EXPECT_NEAR(e.stall_peak_ms, 150.0 - 0.810 * decay, 0.01);
    EXPECT_GE(e.transit_step_events, 1u); // G 的 +150ms 台阶
}

TEST(JitterEstimatorTest, SsrcChangeResetsStreamState)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 10; ++i) {
        feeder.packet();
    }
    feeder.ssrc = kSsrcB;
    for (int i = 0; i < 5; ++i) {
        feeder.packet();
    }
    const auto estimates = estimator.estimates();
    // 新流：计数从零起（旧流 10 包已丢弃），无虚假 gap。
    EXPECT_EQ(estimates.packets, 5u);
    EXPECT_EQ(estimates.gap_events, 0u);
}

// stall 与抖动分离（kFrames=480 → 包周期 10ms，默认阈值 5 包周期 = 50ms）。
TEST(JitterEstimatorTest, StallIsExcludedFromJitter)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 40; ++i) {
        feeder.packet(); // 干净流：J→0
    }
    ASSERT_LT(estimator.estimates().jitter_ms, 0.5);

    // 一次 100ms 断流：interval = 10 + 100 = 110ms > 50ms 阈值 → stall，
    // 不进 J。若进了 J，单样本会把它从 ~0 顶到 (100-0)/16 ≈ 6.25ms。
    feeder.packet(100.0);
    auto estimates = estimator.estimates();
    EXPECT_EQ(estimates.stall_events, 1u);
    EXPECT_DOUBLE_EQ(estimates.last_stall_gap_ms, 110.0);
    EXPECT_LT(estimates.jitter_ms, 1.0) << "stall 样本不得进入 RFC 3550 J";

    // stall 后干净流继续：J 保持低位（不被那次断流拖高）。
    for (int i = 0; i < 20; ++i) {
        feeder.packet();
    }
    EXPECT_LT(estimator.estimates().jitter_ms, 1.0);
}

// 源暂停（capture quiescence）：服务端静默期不发包，恢复后 timestamp 按 QPC
// 缺口前跳（seq 连续，见 CaptureTimeline）。到达间隔与发送间隔一起变大，
// |到达 − 发送| ≈ 0 ⇒ 这是时间轴跳变，不是网络断流：不进 stall/峰值/J。
// 若误判为 stall，每次源停顿都会把 target 抬到峰值 cap 并挂十几秒。
TEST(JitterEstimatorTest, SourcePauseIsNotCountedAsStall)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 40; ++i) {
        feeder.packet();
    }
    ASSERT_LT(estimator.estimates().jitter_ms, 0.5);

    // 500ms 静默：到达 +510ms，timestamp 同步 +510ms（24000 + 480 frames）。
    feeder.packet(500.0, kFrames + 24000);

    const auto estimates = estimator.estimates();
    EXPECT_EQ(estimates.stall_events, 0u);
    EXPECT_DOUBLE_EQ(estimates.stall_peak_ms, 0.0);
    EXPECT_DOUBLE_EQ(estimates.last_stall_gap_ms, 0.0);
    EXPECT_LT(estimates.jitter_ms, 0.5)
        << "源暂停不是网络样本，不得进入 J";
    EXPECT_GT(estimates.arrival_interval_ms, 400.0)
        << "到达间隔本身仍如实上报（诊断口径）";
}

// 源虚拟跳变（CaptureTimeline 断档处 seq+ts 同步跳过，恢复前 flush marker）：
// marker 权威判源跳变，不抬 stall 峰值（否则每次切歌都把 target 顶高挂十几秒）。
TEST(JitterEstimatorTest, SourceVirtualSkipDoesNotInflateStallPeak)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 40; ++i) {
        feeder.packet();
    }
    ASSERT_LT(estimator.estimates().jitter_ms, 0.5);

    feeder.skip(50); // 500ms 源跳变（50 个 10ms 槽）
    estimator.note_marker(feeder.timestamp, kSsrcA, feeder.arrival_ns);
    feeder.packet();

    const auto e = estimator.estimates();
    EXPECT_EQ(e.timeline_gap_events, 1u);
    EXPECT_EQ(e.timeline_gap_packets, 50u);
    EXPECT_EQ(e.gap_events, 0u) << "源跳变不是网络丢包";
    EXPECT_EQ(e.stall_events, 0u);
    EXPECT_DOUBLE_EQ(e.stall_peak_ms, 0.0);
    EXPECT_LT(e.jitter_ms, 0.5);
    EXPECT_GT(e.arrival_interval_ms, 400.0);
}

// 事后跳变：seq+ts 成比例跳，但包连续到达（到达间隔正常、diff≠0）。
// marker 权威判源跳变（不再靠成比例判据），不进 stall/J/丢包。
TEST(JitterEstimatorTest, RetroactiveSkipWithNormalArrivalIsSourceSkip)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 40; ++i) {
        feeder.packet();
    }
    ASSERT_LT(estimator.estimates().jitter_ms, 0.5);

    // seq/ts 跳 5 槽，但到达只前进一个包周期（事后跳变，diff = -50ms）。
    feeder.seq += 5;
    feeder.timestamp += 5 * kFrames;
    estimator.note_marker(feeder.timestamp, kSsrcA, feeder.arrival_ns);
    feeder.packet();

    const auto e = estimator.estimates();
    EXPECT_EQ(e.timeline_gap_events, 1u);
    EXPECT_EQ(e.gap_events, 0u) << "成比例跳变不是网络丢包";
    EXPECT_EQ(e.stall_events, 0u);
    EXPECT_DOUBLE_EQ(e.stall_peak_ms, 0.0);
    EXPECT_LT(e.jitter_ms, 0.5) << "源跳变不进 J";
}

// 同一个到达间隔、但 timestamp 只前进一个包周期 = 包在路上晚了：
// 这是真 stall，必须刷新峰值（与上一条的判据只差 timestamp 差）。
TEST(JitterEstimatorTest, LatePacketWithNormalTimestampIsStillStall)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 40; ++i) {
        feeder.packet();
    }

    feeder.packet(500.0, kFrames); // 到达 +510ms，发送只 +10ms

    const auto estimates = estimator.estimates();
    EXPECT_EQ(estimates.stall_events, 1u);
    // 峰值取 excess（510−10=500），RAW 间隔只留诊断列。
    EXPECT_DOUBLE_EQ(estimates.stall_peak_ms, 500.0);
    EXPECT_DOUBLE_EQ(estimates.last_stall_gap_ms, 510.0);
    EXPECT_DOUBLE_EQ(estimates.last_stall_excess_ms, 500.0);
}

TEST(JitterEstimatorTest, SubThresholdGapStillCountsAsJitter)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 40; ++i) {
        feeder.packet();
    }
    ASSERT_LT(estimator.estimates().jitter_ms, 0.5);

    // 30ms 抖动间隙（interval = 10 + 20 = 30ms < 50ms 阈值）→ 不是 stall，
    // 正常进 J。
    feeder.packet(20.0);
    const auto estimates = estimator.estimates();
    EXPECT_EQ(estimates.stall_events, 0u);
    EXPECT_GT(estimates.jitter_ms, 0.5) << "阈值以下的间隙仍属抖动，必须进 J";
}

// 关闭 stall 剔除（阈值 0）：一切间隙都进 J（退回 RFC 3550 原始口径）。
TEST(JitterEstimatorTest, StallDetectionCanBeDisabled)
{
    JitterEstimator estimator(kRate, kFrames, 0.0);
    Feeder feeder { estimator };
    for (int i = 0; i < 40; ++i) {
        feeder.packet();
    }
    feeder.packet(100.0);
    const auto estimates = estimator.estimates();
    EXPECT_EQ(estimates.stall_events, 0u);
    EXPECT_GT(estimates.jitter_ms, 1.0);
}

// stall 峰值跟踪（NetEq 式 peak detection）：stall 刷新为 max(峰值, excess)，无 stall
// 时按 ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC 线性衰减。target 的 margin
// 峰值项靠它覆盖被 stall 门剔除的尾部。峰值口径 = excess（到达 − 发送）。
TEST(JitterEstimatorTest, StallRefreshesPeakAndDecayForgetsIt)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 10; ++i) {
        feeder.packet();
    }
    // 100ms 断流 → interval 110ms、excess 100ms > 50ms 阈值 → 峰值 = 100。
    feeder.packet(100.0);
    EXPECT_DOUBLE_EQ(estimator.estimates().stall_peak_ms, 100.0);

    // 衰减速率取自常量而不是写死（该常量 2026-10 由 10ms/s 调为 5ms/s，
    // 写死会跟着腐烂）：10 个干净包共 100ms → 衰减 0.1*decay；随后一个
    // 70ms 间隔（excess 60 仍 > 50ms 阈值；严格 >，excess 恰=50 不触发）
    // 在刷新前先衰减 0.07*decay，再 max(峰值, 60) 保持峰值不降（decayed max，
    // 不是最近值）。
    const double decay = aqua::config::ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC;
    for (int i = 0; i < 10; ++i) {
        feeder.packet();
    }
    feeder.packet(60.0);
    EXPECT_EQ(estimator.estimates().stall_events, 2u);
    EXPECT_NEAR(estimator.estimates().stall_peak_ms, 100.0 - 0.17 * decay, 0.01);

    // 无 stall 继续 10s（1000 包 @10ms）：再衰减 decay × 10s。
    for (int i = 0; i < 1000; ++i) {
        feeder.packet();
    }
    // 峰值在 0 处夹底：decay 调到 20ms/s 后，10s 的衰减量（200ms）已经超过初始峰值，
    // 旧写法会得到负数。测试的意图是"以 decay 的速率线性回落"，不是"必须为正"。
    EXPECT_NEAR(estimator.estimates().stall_peak_ms,
        std::max(0.0, 100.0 - 0.17 * decay - 10.0 * decay), 0.01);
}

// 亚阈值间隙（进 J 不进 stall）不刷峰值；峰值只靠衰减缓慢回落。
TEST(JitterEstimatorTest, SubThresholdGapDoesNotRefreshPeak)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 10; ++i) {
        feeder.packet();
    }
    feeder.packet(20.0); // interval 30ms < 50ms 阈值 → 非 stall
    EXPECT_DOUBLE_EQ(estimator.estimates().stall_peak_ms, 0.0);
}

TEST(JitterEstimatorTest, StallPeakClearedOnReset)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 10; ++i) {
        feeder.packet();
    }
    feeder.packet(100.0);
    ASSERT_DOUBLE_EQ(estimator.estimates().stall_peak_ms, 100.0); // excess = 110 − 10
    estimator.reset();
    EXPECT_DOUBLE_EQ(estimator.estimates().stall_peak_ms, 0.0);
}

// ---- 尾部直方图（默认策略的抖动项输入）----
// 口径：只进走到 transit 计算的包（按序 + 时间轴有效），相对时延 = transit - base。

TEST(JitterEstimatorTest, TailP99NearZeroOnCleanLan)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    // 150 包（149 有效样本 ≥ 128 门限）：全落 0ms 桶。
    for (int i = 0; i < 150; ++i) {
        feeder.packet();
    }
    const auto estimates = estimator.estimates();
    EXPECT_EQ(estimates.tail_samples, 149u);
    EXPECT_DOUBLE_EQ(estimates.tail_p99_ms, 0.0);
}

TEST(JitterEstimatorTest, TailP99CapturesStallExcludedSpike)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    // 先过冷启动门（130 包 → 129 样本），再来一簇 spike。
    // 注意是"一簇"不是"一个"：n=130 时单个 spike 占 0.8% <1%，P99 看不见
    // 它——这正是噪声免疫的本意，不是 bug。25 个连续 +60ms 到达（每包都超
    // 50ms stall 阈值 → 进 stall 峰值、不进 J），每包 |到达-发送| = |70-10|
    // = 60ms（差分不累积），全落 60 桶，P99 = 60。
    for (int i = 0; i < 130; ++i) {
        feeder.packet();
    }
    for (int i = 0; i < 25; ++i) {
        feeder.packet(60.0);
    }
    const auto estimates = estimator.estimates();
    EXPECT_DOUBLE_EQ(estimates.tail_p99_ms, 60.0);
    EXPECT_EQ(estimates.tail_samples, 154u);
    // stall 样本确实没进 J（J 只吃了前面的干净包，均值 ≈0）。
    EXPECT_NEAR(estimates.jitter_ms, 0.0, 0.5);
    EXPECT_GT(estimates.stall_peak_ms, 0.0);
}

TEST(JitterEstimatorTest, TailP99ForgetsAsWindowSlides)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 130; ++i) {
        feeder.packet();
    }
    for (int i = 0; i < 25; ++i) {
        feeder.packet(60.0); // 一簇 spike 进窗（全落 60 桶）
    }
    ASSERT_DOUBLE_EQ(estimator.estimates().tail_p99_ms, 60.0);
    // 窗 2048：再推 2048 个干净包，最老的 154 个样本（含整簇 spike）全部滑出。
    for (int i = 0; i < 2048; ++i) {
        feeder.packet();
    }
    const auto estimates = estimator.estimates();
    EXPECT_EQ(estimates.tail_samples, 2048u); // 满窗钳制
    EXPECT_DOUBLE_EQ(estimates.tail_p99_ms, 0.0); // 簇已遗忘
}

TEST(JitterEstimatorTest, TailIgnoresReorderedPackets)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 7; ++i) {
        feeder.packet(); // seq 0..6
    }
    feeder.skip(3); // seq 7,8,9 源跳变（游标走到 10）
    estimator.note_marker(feeder.timestamp, kSsrcA, feeder.arrival_ns);
    feeder.packet(); // seq 10：marker 佐证的源跳变，不进尾部
    // 迟到的 seq 8：behind=2 且位未置 → reordered，提前 return 不进 transit/尾部。
    estimator.observe(8, 8 * kFrames, kSsrcA, feeder.arrival_ns + kPacketNs);
    const auto estimates = estimator.estimates();
    EXPECT_EQ(estimates.reordered, 1u);
    // seq1..6 共 6 个有效尾样本：seq0 是基线，seq10 是源跳变（|D|≈0 不入尾部），
    // seq8 乱序提前 return——尾部未被乱序包污染。
    EXPECT_EQ(estimates.tail_samples, 6u);
    EXPECT_DOUBLE_EQ(estimates.tail_p99_ms, -1.0);
}

TEST(JitterEstimatorTest, TailIgnoresIsolatedSpikeByDesign)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 130; ++i) {
        feeder.packet();
    }
    // 单个 +60ms spike（占 1/130 <1%）：P99 看不见它是设计本意（噪声免疫），
    // 它由 stall_peak 项负责。不断言具体桶位，只断言不断言 60。
    feeder.packet(60.0);
    EXPECT_DOUBLE_EQ(estimator.estimates().tail_p99_ms, 0.0);
    EXPECT_EQ(estimator.estimates().tail_samples, 130u);
}

TEST(JitterEstimatorTest, TailClearedOnReset)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 130; ++i) {
        feeder.packet();
    }
    for (int i = 0; i < 25; ++i) {
        feeder.packet(60.0);
    }
    ASSERT_DOUBLE_EQ(estimator.estimates().tail_p99_ms, 60.0);
    estimator.reset();
    EXPECT_DOUBLE_EQ(estimator.estimates().tail_p99_ms, -1.0);
    EXPECT_EQ(estimator.estimates().tail_samples, 0u);
}

TEST(JitterEstimatorTest, TransitLevelFollowsPathSteps)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 50; ++i) {
        feeder.packet();
    }
    EXPECT_EQ(estimator.estimates().transit_step_events, 0u);
    EXPECT_LT(std::fabs(estimator.estimates().transit_level_ms), 1.0);
    // 单包迟到 30ms（< 50ms stall 门）：transit 跳 +30，记一次台阶。
    feeder.packet(30.0);
    EXPECT_EQ(estimator.estimates().transit_step_events, 1u);
    EXPECT_GT(estimator.estimates().last_transit_step_ms, 25.0);
    EXPECT_LT(estimator.estimates().last_transit_step_ms, 35.0);
    // 后续干净包：电平在 ~0.23s 时间常数内收敛到新平台（+30）。
    for (int i = 0; i < 200; ++i) {
        feeder.packet();
    }
    EXPECT_EQ(estimator.estimates().transit_step_events, 1u);
    EXPECT_GT(estimator.estimates().transit_level_ms, 25.0);
    // reset 清电平与台阶计数（新流）。
    estimator.reset();
    EXPECT_EQ(estimator.estimates().transit_step_events, 0u);
    EXPECT_DOUBLE_EQ(estimator.estimates().transit_level_ms, 0.0);
}

TEST(JitterEstimatorTest, TransitStepIgnoresJitterNoise)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 200; ++i) {
        feeder.packet((i % 2 == 0) ? 0.5 : -0.5);
    }
    EXPECT_EQ(estimator.estimates().transit_step_events, 0u);
    EXPECT_LT(std::fabs(estimator.estimates().transit_level_ms), 1.0);
}

TEST(JitterEstimatorTest, TransitLevelResetsOnTimelineRebuild)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    for (int i = 0; i < 50; ++i) {
        feeder.packet();
    }
    feeder.packet(30.0); // +30ms 台阶
    for (int i = 0; i < 200; ++i) {
        feeder.packet();
    }
    ASSERT_GT(estimator.estimates().transit_level_ms, 25.0);
    // 发送端时间轴重置（timestamp 回退）：锚点重建，电平同步归零，
    // 不能把"新锚点下的小 transit vs 旧电平"误判成反向台阶。
    feeder.timestamp -= 10000;
    feeder.packet();
    for (int i = 0; i < 100; ++i) {
        feeder.packet();
    }
    EXPECT_EQ(estimator.estimates().transit_step_events, 1u);
    EXPECT_LT(std::fabs(estimator.estimates().transit_level_ms), 2.0);
}

TEST(JitterEstimatorTest, TransitStepThresholdScalesWithPacketSize)
{
    // F=175@48k → 3.646ms/包 → 阈值 ≈ 9.1ms。feeder 的到达按 3.646ms 步进
    // （arrival_jitter 抵消 feeder 自带的 10ms 步长），时间轴与包周期对齐。
    JitterEstimator estimator(kRate, 175);
    Feeder feeder { estimator };
    for (int i = 0; i < 50; ++i) {
        feeder.packet(-6.354, 175.0);
    }
    EXPECT_EQ(estimator.estimates().transit_step_events, 0u);
    // +8ms（≈2.2 包）不记；+11ms（≈3.0 包）记一次。
    feeder.packet(1.646, 175.0);
    EXPECT_EQ(estimator.estimates().transit_step_events, 0u);
    feeder.packet(4.646, 175.0);
    EXPECT_EQ(estimator.estimates().transit_step_events, 1u);
    EXPECT_GT(estimator.estimates().last_transit_step_ms, 10.0);
    EXPECT_LT(estimator.estimates().last_transit_step_ms, 12.0);
}

TEST(JitterEstimatorTest, TransitStepCountsStallDrivenJumps)
{
    // 这个用例验证的是"一次到达断流同时记 stall 与 transit step"这个机制，
    // 门限显式钉成 5 包周期（50ms@F=480）：产品默认 2026-11 改成 10 包周期，
    // 60ms 的间隙在默认门限下已经不算 stall 了。
    JitterEstimator estimator(kRate, kFrames, 50.0,
        aqua::config::ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC);
    Feeder feeder { estimator };
    for (int i = 0; i < 50; ++i) {
        feeder.packet();
    }
    // 60ms 间隙：既是 stall（>50ms 门），transit 也跳 +50 → 两行各记一次，
    // 对照即区分"到达断了"与"路径跳了"（同一事件的两面）。
    feeder.packet(60.0);
    EXPECT_EQ(estimator.estimates().stall_events, 1u);
    EXPECT_EQ(estimator.estimates().transit_step_events, 1u);
    EXPECT_GT(estimator.estimates().last_transit_step_ms, 45.0);
}

TEST(JitterEstimatorTest, TailGatedUntilMinSamples)
{
    JitterEstimator estimator(kRate, kFrames);
    Feeder feeder { estimator };
    // 50 包（<128 门限）：P99 发布 -1（无尾部数据），controller 取抖动项 0 落地板。
    // 冷启动单个 spike 就是 P99，直接驱动会把启动期一次断流顶到顶。
    for (int i = 0; i < 50; ++i) {
        feeder.packet();
    }
    EXPECT_EQ(estimator.estimates().tail_samples, 49u);
    EXPECT_DOUBLE_EQ(estimator.estimates().tail_p99_ms, -1.0);
    // 过门限后恢复正常发布（干净网 → 0）。
    for (int i = 0; i < 100; ++i) {
        feeder.packet();
    }
    EXPECT_EQ(estimator.estimates().tail_samples, 149u);
    EXPECT_DOUBLE_EQ(estimator.estimates().tail_p99_ms, 0.0);
}

} // namespace

// 物理下限（ESTIMATOR_STALL_FLOOR_MS）：2ms 槽上 5 个包周期只有 10ms，
// 会把正常采集块的成串到达（块间空档 ~7~10ms）误判成断流。下限 15ms 必须
// 放行 11ms 的块间空档，但 20ms 的真断流仍要计。
TEST(JitterEstimatorTest, StallFloorKeepsBlockBurstsOutOfTheGate)
{
    constexpr std::uint32_t kFrames2ms = 96;
    JitterEstimator estimator(kRate, kFrames2ms, 15.0);

    std::uint64_t seq = 0;
    std::uint32_t ts = 0;
    std::int64_t arrival = kT0;
    const auto packet = [&](std::int64_t gap_ns) {
        arrival += gap_ns;
        estimator.observe(seq++, ts, kSsrcA, arrival);
        ts += kFrames2ms;
    };
    // 5 个 2ms 包 + 一个 11ms 的块间空档：低于 15ms 物理下限，不算 stall。
    for (int i = 0; i < 5; ++i) {
        packet(2'000'000);
    }
    packet(11'000'000);
    EXPECT_EQ(estimator.estimates().stall_events, 0u)
        << "正常采集块的成串到达不是断流";
    // 20ms 空档：真断流，必须计入。
    packet(20'000'000);
    EXPECT_EQ(estimator.estimates().stall_events, 1u);
    EXPECT_GE(estimator.estimates().last_stall_gap_ms, 19.0);
}

// ---- stall 三分类 ----
// timeline_gap（源跳变/源暂停）/ stall（超出发送时间轴的净延迟）/ loss_gap（纯丢包）。
// 判别核心：纯丢包 burst 的到达间隔大是因为丢掉的包不占到达时间（diff≈0），
// 不是网络延迟——不得以 RAW 间隔喂 stall_peak 抬 T。
// 组件层（本组用例）：F=96@48k → 2ms 包，显式 6ms 门（旧口径 3 包周期 × 2ms）。
// 生产层：auto = max(5×2ms, 15ms) = 15ms（两层语义不同，必须分层钉死）。

namespace {

constexpr std::uint32_t kF2ms = 96; // 2ms @48k
constexpr std::int64_t kPkt2msNs = 2'000'000;

// 2ms 槽确定性 feeder（与上方 Feeder 同构，包周期 2ms）。
struct Feeder2ms {
    JitterEstimator& estimator;
    std::uint64_t seq = 0;
    std::uint32_t timestamp = 0;
    std::int64_t arrival_ns = kT0;

    void packet(double extra_delay_ms = 0.0, double ts_advance_frames = kF2ms)
    {
        timestamp += static_cast<std::uint32_t>(ts_advance_frames);
        arrival_ns += kPkt2msNs + static_cast<std::int64_t>(extra_delay_ms * 1'000'000.0);
        estimator.observe(seq, timestamp, kSsrcA, arrival_ns);
        ++seq;
    }

    void skip(std::uint32_t count)
    {
        // 丢包：游标前进但不观测（发送端时间轴正常前进，wire 上缺失）。
        timestamp += count * kF2ms;
        arrival_ns += static_cast<std::int64_t>(count) * kPkt2msNs;
        seq += count;
    }

    // loss_gap accounting is deferred until the backfill window expires. To
    // read committed loss accounts mid-trace, force a flush by
    // observing a duplicate packet 200ms in the future (> max(50ms, 3*ptime)
    // for every ptime used here). The behind/duplicate path early-returns
    // before any time statistic, so only packets_/duplicates_ move; all
    // feeder cursors are restored afterwards.
    void flush_pending_loss()
    {
        const auto saved_seq = seq;
        const auto saved_ts = timestamp;
        const auto saved_arrival = arrival_ns;
        estimator.observe(seq - 1, timestamp, kSsrcA, arrival_ns + 200'000'000);
        seq = saved_seq;
        timestamp = saved_ts;
        arrival_ns = saved_arrival;
    }
};

} // namespace

// C-源跳变(marker)：marker 权威源跳变仍是 timeline_gap——不是丢包也不是 stall，
// tail/arrival/J 全部不动。
TEST(JitterEstimatorThreeWayTest, MarkerSourceSkipStaysTimelineGap)
{
    JitterEstimator est(kRate, kF2ms, 6.0);
    Feeder2ms f { est };
    for (int i = 0; i < 30; ++i) {
        f.packet();
    }
    const auto base = est.estimates();
    f.skip(10);
    est.note_marker(f.timestamp, kSsrcA, f.arrival_ns);
    f.packet(); // seq_gap=11、ts 跳 11F、arrival 22ms、diff≈0
    const auto e = est.estimates();
    EXPECT_EQ(e.timeline_gap_events, 1u);
    EXPECT_EQ(e.timeline_gap_packets, 10u);
    EXPECT_EQ(e.gap_events, 0u);
    EXPECT_EQ(e.loss_gap_events, 0u) << "marker 源跳变不是丢包";
    EXPECT_EQ(e.stall_events, 0u);
    EXPECT_DOUBLE_EQ(e.stall_peak_ms, 0.0);
    EXPECT_EQ(e.tail_samples, base.tail_samples) << "源跳变不进 tail";
    EXPECT_DOUBLE_EQ(e.arrival_gap_p99_ms, base.arrival_gap_p99_ms);
    EXPECT_DOUBLE_EQ(e.jitter_ms, base.jitter_ms);
}

// C-丢10包(纯loss)：无 marker、seq_gap=11、ts 跳 11F、arrival 22ms（>6ms RAW 门）、
// diff≈0 → loss_gap：gap/missing 照计，但 stall/峰值/tail/arrival/J 全不动。
// 旧分类下这包 is_stall=true、stall_peak=22（RAW）——本测试旧代码下必失败。
TEST(JitterEstimatorThreeWayTest, PureLossTenPacketsIsNotStall)
{
    JitterEstimator est(kRate, kF2ms, 6.0);
    Feeder2ms f { est };
    for (int i = 0; i < 30; ++i) {
        f.packet();
    }
    const auto base = est.estimates();
    f.skip(10);
    f.packet();
    // loss accounts commit only after the backfill window expires.
    f.flush_pending_loss();
    const auto e = est.estimates();
    EXPECT_EQ(e.gap_events, 1u);
    EXPECT_EQ(e.missing_packets, 10u);
    EXPECT_EQ(e.loss_gap_events, 1u);
    EXPECT_EQ(e.loss_gap_packets, 10u);
    EXPECT_EQ(e.timeline_gap_events, 0u);
    EXPECT_EQ(e.stall_events, 0u) << "纯丢包不是延迟，不得判 stall（残留 loss→T 通路）";
    EXPECT_DOUBLE_EQ(e.stall_peak_ms, 0.0);
    EXPECT_EQ(e.tail_samples, base.tail_samples) << "|D|≈0 恢复样本不得稀释尾部";
    EXPECT_DOUBLE_EQ(e.arrival_gap_p99_ms, base.arrival_gap_p99_ms);
    EXPECT_DOUBLE_EQ(e.jitter_ms, base.jitter_ms);
    // reset 清新计数（新流不背旧账）。
    est.reset();
    EXPECT_EQ(est.estimates().loss_gap_events, 0u);
    EXPECT_EQ(est.estimates().loss_gap_packets, 0u);
}

// C-丢5包：arrival 12ms > 6ms RAW 门（arrival_gap=true）但 excess≈0 → 仍 loss_gap。
TEST(JitterEstimatorThreeWayTest, PureLossFivePacketsAboveRawGateIsStillLossGap)
{
    JitterEstimator est(kRate, kF2ms, 6.0);
    Feeder2ms f { est };
    for (int i = 0; i < 30; ++i) {
        f.packet();
    }
    f.skip(5);
    f.packet(); // seq_gap=6、arrival 12ms、diff≈0
    f.flush_pending_loss(); // commit deferred loss accounts
    const auto e = est.estimates();
    EXPECT_EQ(e.gap_events, 1u);
    EXPECT_EQ(e.missing_packets, 5u);
    EXPECT_EQ(e.loss_gap_events, 1u);
    EXPECT_EQ(e.loss_gap_packets, 5u);
    EXPECT_EQ(e.stall_events, 0u);
    EXPECT_DOUBLE_EQ(e.stall_peak_ms, 0.0);
}

// C-held-burst(延迟)：扣住 N 包再放行，burst 前沿恢复包 seq 连续、ts +1F、
// arrival 22ms、sender 2ms、diff 20ms → stall，峰值取 excess（20）不是 RAW（22）。
TEST(JitterEstimatorThreeWayTest, HeldBurstFrontPacketIsStallWithExcessPeak)
{
    JitterEstimator est(kRate, kF2ms, 6.0);
    Feeder2ms f { est };
    for (int i = 0; i < 30; ++i) {
        f.packet();
    }
    f.packet(20.0); // seq 连续、无 marker
    const auto e = est.estimates();
    EXPECT_EQ(e.stall_events, 1u);
    EXPECT_DOUBLE_EQ(e.stall_peak_ms, 20.0) << "峰值取超出发送时间轴的净延迟（excess）";
    EXPECT_DOUBLE_EQ(e.last_stall_gap_ms, 22.0) << "legacy 诊断保留 RAW 口径";
    EXPECT_DOUBLE_EQ(e.last_stall_excess_ms, 20.0);
    EXPECT_EQ(e.gap_events, 0u);
    EXPECT_EQ(e.loss_gap_events, 0u);
    EXPECT_EQ(e.timeline_gap_events, 0u);
    est.reset();
    EXPECT_DOUBLE_EQ(est.estimates().last_stall_excess_ms, 0.0);
}

// 丢包+延迟：seq_gap=5 且 diff 50ms 超阈 → 既丢包又延迟：gap_events 照计，
// stall 同时触发，峰值取 excess 50（不是 RAW 60）。
TEST(JitterEstimatorThreeWayTest, LossPlusDelayCountsBothGapAndStall)
{
    JitterEstimator est(kRate, kF2ms, 6.0);
    Feeder2ms f { est };
    for (int i = 0; i < 30; ++i) {
        f.packet();
    }
    const auto base = est.estimates();
    f.skip(4);
    f.packet(50.0); // seq_gap=5、arrival 60ms、sender 10ms、diff 50ms
    const auto e = est.estimates();
    EXPECT_EQ(e.stall_events, 1u);
    EXPECT_DOUBLE_EQ(e.stall_peak_ms, 50.0);
    EXPECT_DOUBLE_EQ(e.last_stall_excess_ms, 50.0);
    EXPECT_EQ(e.gap_events, 1u) << "loss+delay 的丢包计数不因 stall 标签丢失";
    EXPECT_EQ(e.missing_packets, 4u);
    EXPECT_EQ(e.loss_gap_events, 0u) << "excess 超阈 → stall，不是纯丢包";
    EXPECT_EQ(e.tail_samples, base.tail_samples + 1) << "stall 的 |D| 是合法尾样本";
}

// 源暂停（保持 RAW 判据）：seq 连续、ts 按墙钟前跳、arrival 40ms、diff≈0 →
// timeline_gap（第二子句必须保持 RAW 间隔判据，改 excess 会漏判源暂停）。
// 注：timeline_gap_events 只在 marker 佐证的 seq_gap>1 分支计数（既有口径，丢包计数不动），
// seq 连续的源暂停不增该计数——分类经"不进 stall/tail/J"验证。
TEST(JitterEstimatorThreeWayTest, SourcePauseStaysTimelineGapViaRawCriterion)
{
    JitterEstimator est(kRate, kF2ms, 6.0);
    Feeder2ms f { est };
    for (int i = 0; i < 30; ++i) {
        f.packet();
    }
    const auto base = est.estimates();
    f.packet(38.0, 20.0 * kF2ms); // arrival 40ms、ts 同步 +40ms
    const auto e = est.estimates();
    EXPECT_EQ(e.stall_events, 0u);
    EXPECT_DOUBLE_EQ(e.stall_peak_ms, 0.0);
    EXPECT_EQ(e.gap_events, 0u);
    EXPECT_EQ(e.tail_samples, base.tail_samples) << "源暂停不是网络样本，不进 tail";
    EXPECT_DOUBLE_EQ(e.jitter_ms, base.jitter_ms);
}

// C-边界(严格>)：diff 恰=6ms（=阈值）不触发；diff=6.01ms 触发。
TEST(JitterEstimatorThreeWayTest, ExcessGateIsStrictlyGreaterThanThreshold)
{
    JitterEstimator est(kRate, kF2ms, 6.0);
    Feeder2ms f { est };
    for (int i = 0; i < 10; ++i) {
        f.packet();
    }
    f.packet(6.0); // arrival 8ms、sender 2ms、diff 恰=6ms
    EXPECT_EQ(est.estimates().stall_events, 0u) << "恰等阈值不触发（严格 >）";
    EXPECT_DOUBLE_EQ(est.estimates().stall_peak_ms, 0.0);
    f.packet(6.01); // diff=6.01ms
    EXPECT_EQ(est.estimates().stall_events, 1u);
    EXPECT_NEAR(est.estimates().stall_peak_ms, 6.01, 0.01);
}

// ---- 生产层：floor=15ms（client_runtime 实际口径），2ms 包 → 阈值 15ms ----

// P-丢5包不触发：arrival 12ms < 15ms（RAW 门都不触发），diff≈0 → loss_gap，
// gap_events 照计（loss_gap 不依赖 arrival_gap 阈值）。
TEST(JitterEstimatorProductionGateTest, LossFiveBelowFloorIsLossGapNotStall)
{
    JitterEstimator est(kRate, kF2ms, 15.0);
    Feeder2ms f { est };
    for (int i = 0; i < 20; ++i) {
        f.packet();
    }
    f.skip(5);
    f.packet(); // seq_gap=6、arrival 12ms、diff≈0
    f.flush_pending_loss(); // commit deferred loss accounts
    const auto e = est.estimates();
    EXPECT_EQ(e.stall_events, 0u);
    EXPECT_DOUBLE_EQ(e.stall_peak_ms, 0.0);
    EXPECT_EQ(e.gap_events, 1u);
    EXPECT_EQ(e.missing_packets, 5u);
    EXPECT_EQ(e.loss_gap_events, 1u) << "loss_gap 不依赖 arrival_gap 阈值";
    EXPECT_EQ(e.loss_gap_packets, 5u);
}

// P-丢10 vs held-burst（核心判别对）：两者 arrival_interval 同为 22ms，
// 丢包（seq_gap=11、diff≈0）→ loss_gap、stall_peak=0；
// 延迟（seq 连续、diff 20ms）→ stall、stall_peak=20。旧分类下两者都 stall。
TEST(JitterEstimatorProductionGateTest, LossTenVsHeldBurstSameArrivalDifferentClass)
{
    JitterEstimator loss(kRate, kF2ms, 15.0);
    Feeder2ms fl { loss };
    for (int i = 0; i < 20; ++i) {
        fl.packet();
    }
    fl.skip(10);
    fl.packet(); // arrival 22ms、diff≈0
    fl.flush_pending_loss(); // commit deferred loss accounts (loss est only)
    const auto el = loss.estimates();
    EXPECT_EQ(el.stall_events, 0u);
    EXPECT_DOUBLE_EQ(el.stall_peak_ms, 0.0);
    EXPECT_EQ(el.gap_events, 1u);
    EXPECT_EQ(el.loss_gap_events, 1u);
    EXPECT_EQ(el.loss_gap_packets, 10u);

    JitterEstimator delay(kRate, kF2ms, 15.0);
    Feeder2ms fd { delay };
    for (int i = 0; i < 20; ++i) {
        fd.packet();
    }
    fd.packet(20.0); // seq 连续、arrival 22ms、diff 20ms
    const auto ed = delay.estimates();
    EXPECT_EQ(ed.stall_events, 1u);
    EXPECT_DOUBLE_EQ(ed.stall_peak_ms, 20.0);
    EXPECT_EQ(ed.gap_events, 0u);
    EXPECT_EQ(ed.loss_gap_events, 0u);

    EXPECT_DOUBLE_EQ(el.arrival_interval_ms, 22.0);
    EXPECT_DOUBLE_EQ(el.arrival_interval_ms, ed.arrival_interval_ms)
        << "同 arrival_interval，不同归类——判别靠 seq_gap/excess，不靠 RAW 间隔";
}

// P-边界15ms：diff 恰=15ms 不刷新峰值；diff=15.01ms 刷新（严格 >，生产口径钉死）。
TEST(JitterEstimatorProductionGateTest, ExcessGateStrictAtFloor15ms)
{
    JitterEstimator est(kRate, kF2ms, 15.0);
    Feeder2ms f { est };
    for (int i = 0; i < 10; ++i) {
        f.packet();
    }
    f.packet(15.0); // arrival 17ms、sender 2ms、diff 恰=15ms
    EXPECT_EQ(est.estimates().stall_events, 0u);
    EXPECT_DOUBLE_EQ(est.estimates().stall_peak_ms, 0.0);
    f.packet(15.01); // diff=15.01ms
    EXPECT_EQ(est.estimates().stall_events, 1u);
    EXPECT_NEAR(est.estimates().stall_peak_ms, 15.01, 0.01);
}

// ---- 分类表征测试（自旧三分类表征迁移）----
// 原有 4 条钉三分类语义（亚阈延迟被 loss_gap 整体吞掉）；六分类落地后按新语义
// 更新（设计明示"落地后随新语义更新/移除"）：loss_gap 拆 pure/early/delay 三账，
// loss_delay 进 tail/J、不进 arrival；pure/early 仍全排除；timeline 第六类显式
// 排除；J/tail stall 不对称保留（J 在 else of is_stall 结构里，tail 独立 if）。
// 全部用生产构造（floor=15 → 2ms 包阈值 15ms）；基线统一喂 200 个正常包越过
// 冷启动门（ESTIMATOR_TAIL_MIN_SAMPLES=128），使 p99 已发布、消费者断言有意义。
// 注：首包只建锚点不进直方图，故基线 tail_samples=199。

// 纯丢包5（extra=0）：diff≈0 → pure_loss，gap/missing/loss_gap 总账照计，
// tail/arrival/J 三消费者全不动——纯丢包不抬 T、不稀释尾部（六分类后仍成立）。
TEST(JitterEstimatorClassificationCharacterizationTest, PureLossFiveKeepsAllConsumersUnchanged)
{
    JitterEstimator est(kRate, kF2ms, 15.0);
    Feeder2ms f { est };
    for (int i = 0; i < 200; ++i) {
        f.packet();
    }
    const auto base = est.estimates();
    f.skip(5);
    f.packet(); // seq_gap=6、sender 12ms、arrival 12ms、diff≈0
    f.flush_pending_loss(); // commit deferred loss accounts
    const auto e = est.estimates();
    EXPECT_NEAR(e.arrival_interval_ms, 12.0, 0.01);
    EXPECT_EQ(e.loss_gap_events, 1u);
    EXPECT_EQ(e.loss_gap_packets, 5u);
    EXPECT_EQ(e.loss_pure_events, 1u) << "diff≈0 → pure 分账";
    EXPECT_EQ(e.loss_pure_packets, 5u);
    EXPECT_EQ(e.loss_early_events, 0u);
    EXPECT_EQ(e.loss_delay_events, 0u);
    EXPECT_EQ(e.gap_events, 1u);
    EXPECT_EQ(e.missing_packets, 5u);
    EXPECT_EQ(e.stall_events, 0u);
    EXPECT_DOUBLE_EQ(e.stall_peak_ms, 0.0);
    EXPECT_EQ(e.tail_samples, base.tail_samples) << "纯丢包不进 tail（不稀释尾部）";
    EXPECT_DOUBLE_EQ(e.tail_p99_ms, base.tail_p99_ms);
    EXPECT_DOUBLE_EQ(e.arrival_gap_p99_ms, base.arrival_gap_p99_ms);
    EXPECT_DOUBLE_EQ(e.jitter_ms, base.jitter_ms) << "纯丢包不进 J（不抬 T）";
}

// 丢包5+亚阈延迟10ms（分类修复锚点，旧缺陷表征翻转）：diff=10 ∈
// (2,15] → loss_delay。10ms 真实网络延迟现在进 tail/J（控制相关净增量聚焦
// tail），arrival 仍不见其 RAW 跨度。5 次事件使 10ms 样本占比 >1% → p99 可见。
TEST(JitterEstimatorClassificationCharacterizationTest, LossFivePlusSubthresholdDelayEntersTailAndJNotArrival)
{
    JitterEstimator est(kRate, kF2ms, 15.0);
    Feeder2ms f { est };
    for (int i = 0; i < 200; ++i) {
        f.packet();
    }
    const auto base = est.estimates();
    for (int i = 0; i < 5; ++i) {
        f.skip(5);
        f.packet(10.0); // seq_gap=6、sender 12ms、arrival 22ms、diff=10 ∈ (2,15]
    }
    f.flush_pending_loss(); // commit deferred loss accounts
    const auto e = est.estimates();
    EXPECT_NEAR(e.arrival_interval_ms, 22.0, 0.01);
    EXPECT_EQ(e.loss_gap_events, 5u) << "总账口径不变：亚阈 excess 仍是 loss_gap";
    EXPECT_EQ(e.loss_gap_packets, 25u);
    EXPECT_EQ(e.loss_delay_events, 5u) << "亚阈延迟分账到 loss_delay";
    EXPECT_EQ(e.loss_delay_packets, 25u);
    EXPECT_EQ(e.loss_pure_events, 0u);
    EXPECT_EQ(e.loss_early_events, 0u);
    EXPECT_EQ(e.gap_events, 5u);
    EXPECT_EQ(e.missing_packets, 25u);
    EXPECT_EQ(e.stall_events, 0u);
    EXPECT_DOUBLE_EQ(e.stall_peak_ms, 0.0);
    EXPECT_EQ(e.tail_samples, base.tail_samples + 5) << "loss_delay 进 tail";
    EXPECT_NEAR(e.tail_p99_ms, 10.0, 0.01) << "5/204 >1% → p99 看见 10ms 延迟";
    EXPECT_DOUBLE_EQ(e.arrival_gap_p99_ms, base.arrival_gap_p99_ms)
        << "arrival 门不变：loss_delay 的 RAW 跨度不进 arrival";
    EXPECT_GT(e.jitter_ms, base.jitter_ms) << "loss_delay 进 J（仅诊断）";
}

// 连续亚阈延迟（无 seam，证明三消费者口径差）：seq 连续、每包
// diff=10 < 15 → normal（arrival 12 < 15 → 非 timeline；无缺口 → 非 loss）。
// 20 spike / 219 总样本 ≈ 9% > 1% → p99 抬升可见。钉死口径：
//   tail 吃 excess（|diff|=10）、arrival 吃 RAW（interval=12）、J 吃 excess。
// 与"丢包5+亚阈延迟"对照：同样 10ms 延迟，seq 连续与伴随丢包（loss_delay）都可见。
TEST(JitterEstimatorClassificationCharacterizationTest, ContinuousSubthresholdDelayTailEatsExcessArrivalEatsRaw)
{
    JitterEstimator est(kRate, kF2ms, 15.0);
    Feeder2ms f { est };
    for (int i = 0; i < 200; ++i) {
        f.packet();
    }
    const auto base = est.estimates();
    for (int i = 0; i < 20; ++i) {
        f.packet(10.0); // seq 连续、sender 2ms、arrival 12ms、diff=10
    }
    const auto e = est.estimates();
    EXPECT_EQ(e.stall_events, 0u);
    EXPECT_EQ(e.loss_gap_events, 0u);
    EXPECT_EQ(e.loss_pure_events, 0u);
    EXPECT_EQ(e.loss_early_events, 0u);
    EXPECT_EQ(e.loss_delay_events, 0u) << "seq 连续无缺口 → 不是 loss_delay，是 normal";
    EXPECT_EQ(e.gap_events, 0u);
    EXPECT_EQ(e.tail_samples, base.tail_samples + 20);
    EXPECT_GE(e.tail_p99_ms, 0.0) << "冷启动门已过，p99 必须已发布";
    EXPECT_GE(e.arrival_gap_p99_ms, 0.0);
    EXPECT_NEAR(e.tail_p99_ms, 10.0, 0.01) << "tail 吃 excess（|arrival−sender|=10）";
    EXPECT_NEAR(e.arrival_gap_p99_ms, 12.0, 0.01) << "arrival 吃 RAW（interval=12）";
    EXPECT_GT(e.jitter_ms, base.jitter_ms) << "J 吃 excess=10，EWMA(1/16) 向 10 收敛";
}

// 丢包5+超阈延迟20ms：diff=20 > 15 → stall（非 loss_gap 总账）。
// gap/missing 照计（丢包计数不因 stall 标签丢失）；stall 进 tail
// （|D| 是合法尾样本）但**不进 arrival、不进 J**（J/tail stall 不对称，
// 结构红线：J 在 else of is_stall 里）；峰值取 excess=20 不是 RAW=32。
TEST(JitterEstimatorClassificationCharacterizationTest, LossFivePlusSuprathresholdDelayIsStallEntersTailNotArrival)
{
    JitterEstimator est(kRate, kF2ms, 15.0);
    Feeder2ms f { est };
    for (int i = 0; i < 200; ++i) {
        f.packet();
    }
    const auto base = est.estimates();
    f.skip(5);
    f.packet(20.0); // seq_gap=6、sender 12ms、arrival 32ms、diff=20 > 15
    const auto e = est.estimates();
    EXPECT_NEAR(e.arrival_interval_ms, 32.0, 0.01);
    EXPECT_EQ(e.stall_events, 1u);
    EXPECT_NEAR(e.stall_peak_ms, 20.0, 0.01) << "峰值取 excess，不是 RAW 32";
    EXPECT_NEAR(e.last_stall_excess_ms, 20.0, 0.01);
    EXPECT_EQ(e.gap_events, 1u) << "丢包计数不因 stall 标签丢失";
    EXPECT_EQ(e.missing_packets, 5u);
    EXPECT_EQ(e.loss_gap_events, 0u) << "excess 超阈 → stall，不是 loss_gap";
    EXPECT_EQ(e.loss_pure_events, 0u);
    EXPECT_EQ(e.loss_early_events, 0u);
    EXPECT_EQ(e.loss_delay_events, 0u) << "loss_delay 谓词含 !is_stall，不吸 stall";
    EXPECT_EQ(e.tail_samples, base.tail_samples + 1) << "stall 进 tail";
    EXPECT_DOUBLE_EQ(e.arrival_gap_p99_ms, base.arrival_gap_p99_ms)
        << "stall 不进 arrival（仍=2，与 tail 口径不对称）";
    EXPECT_DOUBLE_EQ(e.jitter_ms, base.jitter_ms)
        << "结构红线：stall 不进 J（J 在 else of is_stall 里，tail 独立 if）";
}

// ---- 六分类新增锚点（表征测试迁移节）----
// timeline 两子句 / loss_early 负 diff / loss_tol=2ms 两侧边界 / J-tail stall
// 不对称 / ptime 矩阵（stall_threshold 15/15/25/50/100，loss_tol 恒 2ms）/
// 分账和=总账 / loss_gap 总账逐位等价现行谓词口径。

namespace {

// ptime 参数化 feeder（与 Feeder2ms 同构，包周期/F 可配）。
struct PtimeFeeder {
    JitterEstimator& estimator;
    std::uint32_t frames; // F = ptime_ms × 48 @48k
    std::int64_t packet_ns; // ptime_ms × 1e6
    std::uint64_t seq = 0;
    std::uint32_t timestamp = 0;
    std::int64_t arrival_ns = kT0;

    void packet(double extra_delay_ms = 0.0)
    {
        timestamp += frames;
        arrival_ns += packet_ns + static_cast<std::int64_t>(extra_delay_ms * 1'000'000.0);
        estimator.observe(seq, timestamp, kSsrcA, arrival_ns);
        ++seq;
    }

    void skip(std::uint32_t count)
    {
        timestamp += count * frames;
        arrival_ns += static_cast<std::int64_t>(count) * packet_ns;
        seq += count;
    }

    // Same duplicate-packet flush as Feeder2ms::flush_pending_loss.
    // 200ms > max(50ms, 3*ptime) for every ptime in the matrix (max 20ms).
    void flush_pending_loss()
    {
        const auto saved_seq = seq;
        const auto saved_ts = timestamp;
        const auto saved_arrival = arrival_ns;
        estimator.observe(seq - 1, timestamp, kSsrcA, arrival_ns + 200'000'000);
        seq = saved_seq;
        timestamp = saved_ts;
        arrival_ns = saved_arrival;
    }
};

// 生产构造（auto = max(5 × ptime, 15ms)）便捷工厂。Core 在连接期把 auto 解析成
// 最终毫秒门；组件只收毫秒值，所以这里按 frames 现算同一个公式。
JitterEstimator make_production_estimator(std::uint32_t frames)
{
    const double packet_ms = 1000.0 * static_cast<double>(frames) / static_cast<double>(kRate);
    const double stall_threshold_ms = std::max(
        aqua::config::ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS * packet_ms,
        aqua::config::ESTIMATOR_STALL_FLOOR_MS);
    return JitterEstimator(kRate, frames, stall_threshold_ms,
        aqua::config::ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC);
}

} // namespace

// ---- 毫秒权威门（P3）----
// Core 把 auto 解析成最终毫秒值后传给组件；组件不再做乘法/套地板。下面三条钉住：
//   1. auto 15/25/50 的历史边界行为原样保留（严格 > 才触发）；
//   2. 显式 10ms 就是 10ms，**没有 15ms 地板**；
//   3. 0 = 关检测：stall_events/stall_peak 永不变化，大间隙回到裸 RFC 3550 J。

// auto 值 = max(5 × ptime, 15ms)：2ms→15、5ms→25、10ms→50。组件收到的就是最终
// 毫秒门，estimates() 原样回显（诊断可见），边界仍按严格 > 判定。
TEST(JitterEstimatorProductionGateTest, AutoMillisecondGateIsExposedAndClassifiesAtBoundary)
{
    struct Case {
        double ptime_ms;
        std::uint32_t frames;
        double gate_ms;
    };
    const Case cases[] {
        { 2.0, 96, 15.0 },
        { 5.0, 240, 25.0 },
        { 10.0, 480, 50.0 },
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(::testing::Message() << "ptime=" << c.ptime_ms << "ms");
        auto est = make_production_estimator(c.frames);
        EXPECT_DOUBLE_EQ(est.estimates().stall_threshold_ms, c.gate_ms);
        EXPECT_EQ(est.estimates().stall_threshold_source,
            aqua::audio::EstimatorStallGateSource::Auto);
        PtimeFeeder f { est, c.frames,
            static_cast<std::int64_t>(c.ptime_ms * 1'000'000.0) };
        for (int i = 0; i < 20; ++i) {
            f.packet();
        }
        f.packet(c.gate_ms); // diff 恰等门：严格 >，不触发
        EXPECT_EQ(est.estimates().stall_events, 0u);
        EXPECT_DOUBLE_EQ(est.estimates().stall_peak_ms, 0.0);
        f.packet(c.gate_ms + 0.01);
        EXPECT_EQ(est.estimates().stall_events, 1u);
        EXPECT_NEAR(est.estimates().stall_peak_ms, c.gate_ms + 0.01, 0.01);
    }
}

// 显式 10ms：低于 auto 的 15ms 物理地板也必须原样生效（显式就是显式）。
TEST(JitterEstimatorTest, ExactTenMillisecondGateHasNoFifteenMillisecondFloor)
{
    // source 是 Core 解析后传入的诊断标签（组件不自行推导），这里显式给 Exact。
    JitterEstimator est(kRate, kF2ms, 10.0,
        aqua::config::ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC,
        aqua::audio::EstimatorStallGateSource::Exact);
    EXPECT_DOUBLE_EQ(est.estimates().stall_threshold_ms, 10.0);
    EXPECT_EQ(est.estimates().stall_threshold_source,
        aqua::audio::EstimatorStallGateSource::Exact);
    Feeder2ms f { est };
    for (int i = 0; i < 20; ++i) {
        f.packet();
    }
    f.packet(9.99); // diff=9.99 < 10：不是 stall
    EXPECT_EQ(est.estimates().stall_events, 0u);
    EXPECT_DOUBLE_EQ(est.estimates().stall_peak_ms, 0.0);
    f.packet(10.01); // diff=10.01 > 10：stall（若被 15ms 地板托住就不会触发）
    EXPECT_EQ(est.estimates().stall_events, 1u);
    EXPECT_NEAR(est.estimates().stall_peak_ms, 10.01, 0.01);
}

// 0 = 关检测：没有任何 stall 分类/峰值；大间隙按裸 RFC 3550 进入 J。
TEST(JitterEstimatorTest, ZeroGateDisablesStallEventsAndPeak)
{
    JitterEstimator est(kRate, kF2ms, 0.0,
        aqua::config::ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC,
        aqua::audio::EstimatorStallGateSource::Disabled);
    EXPECT_DOUBLE_EQ(est.estimates().stall_threshold_ms, 0.0);
    EXPECT_EQ(est.estimates().stall_threshold_source,
        aqua::audio::EstimatorStallGateSource::Disabled);
    Feeder2ms f { est };
    for (int i = 0; i < 20; ++i) {
        f.packet();
    }
    for (int i = 0; i < 3; ++i) {
        f.packet(40.0); // 任意正门下的巨大 stall
    }
    const auto e = est.estimates();
    EXPECT_EQ(e.stall_events, 0u);
    EXPECT_DOUBLE_EQ(e.stall_peak_ms, 0.0);
    EXPECT_DOUBLE_EQ(e.last_stall_gap_ms, 0.0);
    EXPECT_GT(e.jitter_ms, 0.0) << "关检测时大间隙进裸 RFC 3550 J";
}

// 佐证的源跳变仍是 timeline——tail/J/arrival/stall_peak 全不动，只计 timeline_gap。
TEST(JitterEstimatorSixWayTest, TimelineMarkerSkipExcludedFromAllConsumers)
{
    auto est = make_production_estimator(kF2ms);
    Feeder2ms f { est };
    for (int i = 0; i < 200; ++i) {
        f.packet();
    }
    const auto base = est.estimates();
    f.skip(10);
    est.note_marker(f.timestamp, kSsrcA, f.arrival_ns);
    f.packet(30.0); // seq_gap=11、diff=30 > 15，但 source_skip → timeline
    const auto e = est.estimates();
    EXPECT_EQ(e.timeline_gap_events, 1u);
    EXPECT_EQ(e.timeline_gap_packets, 10u);
    EXPECT_EQ(e.stall_events, 0u) << "timeline 优先于 stall（!is_timeline_gap 谓词）";
    EXPECT_DOUBLE_EQ(e.stall_peak_ms, 0.0);
    EXPECT_EQ(e.gap_events, 0u) << "marker 缺口不进 gap/missing";
    EXPECT_EQ(e.loss_gap_events, 0u);
    EXPECT_EQ(e.loss_pure_events, 0u);
    EXPECT_EQ(e.loss_early_events, 0u);
    EXPECT_EQ(e.loss_delay_events, 0u);
    EXPECT_EQ(e.tail_samples, base.tail_samples);
    EXPECT_DOUBLE_EQ(e.tail_p99_ms, base.tail_p99_ms);
    EXPECT_DOUBLE_EQ(e.arrival_gap_p99_ms, base.arrival_gap_p99_ms);
    EXPECT_DOUBLE_EQ(e.jitter_ms, base.jitter_ms);
}

// timeline 第二子句（seq 连续源暂停，保持 RAW 判据）：arrival 40ms 大间隔、
// ts 同步前跳 40ms、diff≈0 → timeline。四消费者全不动；timeline_gap_events
// 沿用现状**不自增**（该计数只在 marker 分支，第二子句只 log）。
TEST(JitterEstimatorSixWayTest, TimelineSourcePauseRawCriterionExcludedFromAllConsumers)
{
    auto est = make_production_estimator(kF2ms);
    Feeder2ms f { est };
    for (int i = 0; i < 200; ++i) {
        f.packet();
    }
    const auto base = est.estimates();
    f.packet(38.0, 20.0 * kF2ms); // seq 连续、arrival 40ms、sender 40ms、diff≈0
    const auto e = est.estimates();
    EXPECT_EQ(e.stall_events, 0u);
    EXPECT_DOUBLE_EQ(e.stall_peak_ms, 0.0);
    EXPECT_EQ(e.timeline_gap_events, 0u) << "第二子句只 log 不自增（既有计数行为）";
    EXPECT_EQ(e.gap_events, 0u);
    EXPECT_EQ(e.loss_gap_events, 0u);
    EXPECT_EQ(e.tail_samples, base.tail_samples) << "源暂停不是网络样本，不进 tail";
    EXPECT_DOUBLE_EQ(e.tail_p99_ms, base.tail_p99_ms);
    EXPECT_DOUBLE_EQ(e.arrival_gap_p99_ms, base.arrival_gap_p99_ms);
    EXPECT_DOUBLE_EQ(e.jitter_ms, base.jitter_ms);
}

// loss_early（diff=−5 < −2ms）：丢包恢复包早到，非真实抖动——tail/J/arrival
// 全不动（与 pure_loss 同口径），gap/missing/loss_gap 总账保留，分账到 early。
TEST(JitterEstimatorSixWayTest, LossEarlyNegativeDiffExcludedFromAllConsumers)
{
    auto est = make_production_estimator(kF2ms);
    Feeder2ms f { est };
    for (int i = 0; i < 200; ++i) {
        f.packet();
    }
    const auto base = est.estimates();
    f.skip(5);
    f.packet(-5.0); // seq_gap=6、sender 12ms、arrival 7ms、diff=−5 < −2
    f.flush_pending_loss(); // commit deferred loss accounts
    const auto e = est.estimates();
    EXPECT_NEAR(e.arrival_interval_ms, 7.0, 0.01);
    EXPECT_EQ(e.gap_events, 1u);
    EXPECT_EQ(e.missing_packets, 5u);
    EXPECT_EQ(e.loss_gap_events, 1u) << "总账口径不变：!excess_gap 仍是 loss_gap";
    EXPECT_EQ(e.loss_gap_packets, 5u);
    EXPECT_EQ(e.loss_early_events, 1u);
    EXPECT_EQ(e.loss_early_packets, 5u);
    EXPECT_EQ(e.loss_pure_events, 0u);
    EXPECT_EQ(e.loss_delay_events, 0u);
    EXPECT_EQ(e.stall_events, 0u);
    EXPECT_DOUBLE_EQ(e.stall_peak_ms, 0.0);
    EXPECT_EQ(e.tail_samples, base.tail_samples) << "负 diff 非真实抖动，不进 tail";
    EXPECT_DOUBLE_EQ(e.tail_p99_ms, base.tail_p99_ms);
    EXPECT_DOUBLE_EQ(e.arrival_gap_p99_ms, base.arrival_gap_p99_ms);
    EXPECT_DOUBLE_EQ(e.jitter_ms, base.jitter_ms) << "loss_early 不进 J";
}

// loss_delay 单事件：进 J（EWMA 向 10 收敛）+ tail（样本+1），不进 arrival。
// p99 的可见运动由"丢包5+亚阈延迟"（5 事件 >1%）覆盖，这里钉单事件的消费者门。
TEST(JitterEstimatorSixWayTest, LossDelayEntersJAndTailNotArrival)
{
    auto est = make_production_estimator(kF2ms);
    Feeder2ms f { est };
    for (int i = 0; i < 200; ++i) {
        f.packet();
    }
    const auto base = est.estimates();
    f.skip(5);
    f.packet(10.0); // diff=10 ∈ (2,15] → loss_delay
    f.flush_pending_loss(); // commit deferred loss accounts
    const auto e = est.estimates();
    EXPECT_EQ(e.loss_delay_events, 1u);
    EXPECT_EQ(e.loss_delay_packets, 5u);
    EXPECT_EQ(e.loss_gap_events, 1u);
    EXPECT_EQ(e.stall_events, 0u);
    EXPECT_EQ(e.tail_samples, base.tail_samples + 1) << "loss_delay 进 tail";
    EXPECT_DOUBLE_EQ(e.arrival_gap_p99_ms, base.arrival_gap_p99_ms) << "不进 arrival";
    EXPECT_GT(e.jitter_ms, base.jitter_ms) << "loss_delay 进 J";
    EXPECT_NEAR(e.jitter_ms, 10.0 / 16.0, 0.01) << "基线 J=0，单样本 EWMA=10/16";
}

// loss_tol=2ms 两侧边界（取等归 pure）：+2/−2 → pure；+2.01 → delay；−2.01 →
// early。同一 estimator 顺序注入四个事件，累计计数钉互斥分账。
TEST(JitterEstimatorSixWayTest, LossTolBoundaryTwoMsBothSides)
{
    auto est = make_production_estimator(kF2ms);
    Feeder2ms f { est };
    for (int i = 0; i < 200; ++i) {
        f.packet();
    }
    const auto base = est.estimates();
    // loss accounts are deferred; flush before every intermediate read.
    f.skip(5);
    f.packet(2.0); // diff=+2 恰等 tol → pure（≤ 取等）
    f.flush_pending_loss();
    EXPECT_EQ(est.estimates().loss_pure_events, 1u);
    EXPECT_EQ(est.estimates().loss_delay_events, 0u);
    f.skip(5);
    f.packet(-2.0); // diff=−2 恰等 −tol → pure（|diff|≤tol）
    f.flush_pending_loss();
    EXPECT_EQ(est.estimates().loss_pure_events, 2u);
    EXPECT_EQ(est.estimates().loss_early_events, 0u);
    f.skip(5);
    f.packet(2.01); // diff=+2.01 > tol → delay
    f.flush_pending_loss();
    EXPECT_EQ(est.estimates().loss_delay_events, 1u);
    EXPECT_EQ(est.estimates().loss_pure_events, 2u);
    f.skip(5);
    f.packet(-2.01); // diff=−2.01 < −tol → early
    f.flush_pending_loss();
    const auto e = est.estimates();
    EXPECT_EQ(e.loss_early_events, 1u);
    EXPECT_EQ(e.loss_pure_events, 2u);
    EXPECT_EQ(e.loss_delay_events, 1u);
    EXPECT_EQ(e.loss_gap_events, 4u) << "四事件全在总账（diff 均 ≤ 阈值）";
    EXPECT_EQ(e.loss_gap_packets, 20u);
    EXPECT_EQ(e.loss_pure_packets + e.loss_early_packets + e.loss_delay_packets,
        e.loss_gap_packets);
    EXPECT_EQ(e.stall_events, 0u);
    EXPECT_EQ(e.tail_samples, base.tail_samples + 1) << "只有 delay 事件进 tail";
    EXPECT_DOUBLE_EQ(e.arrival_gap_p99_ms, base.arrival_gap_p99_ms) << "四事件全不进 arrival";
    EXPECT_GT(e.jitter_ms, base.jitter_ms) << "只有 delay 事件进 J";
}

// J/tail stall 不对称（结构红线，seq 连续版）：stall 样本 →
// J 逐位不动、tail 动、arrival 不动、stall_peak 刷新。与"丢包5+超阈延迟"（伴随丢包版）
// 一起钉死"J 必须留在 else of is_stall 结构里"。
TEST(JitterEstimatorSixWayTest, StallSampleKeepsJStillButMovesTail)
{
    auto est = make_production_estimator(kF2ms);
    Feeder2ms f { est };
    for (int i = 0; i < 200; ++i) {
        f.packet();
    }
    const auto base = est.estimates();
    f.packet(20.0); // seq 连续、diff=20 > 15 → stall
    const auto e = est.estimates();
    EXPECT_EQ(e.stall_events, 1u);
    EXPECT_NEAR(e.stall_peak_ms, 20.0, 0.01);
    EXPECT_DOUBLE_EQ(e.jitter_ms, base.jitter_ms) << "红线：stall 不进 J";
    EXPECT_EQ(e.tail_samples, base.tail_samples + 1) << "stall 进 tail（独立 if）";
    EXPECT_DOUBLE_EQ(e.arrival_gap_p99_ms, base.arrival_gap_p99_ms) << "stall 不进 arrival";
    EXPECT_EQ(e.loss_gap_events, 0u);
    EXPECT_EQ(e.loss_delay_events, 0u);
}

// ptime 矩阵 2/2.5/5/10/20ms：stall_threshold = max(5×ptime,15) = 15/15/25/50/100。
// 每个几何钉：diff 恰等阈值不触发 stall（STRICT >）且归 loss_delay；阈值+0.01
// 触发 stall；loss_tol 恒 2ms 不随 ptime（+2 pure / +2.01 delay / −2.01 early）。
TEST(JitterEstimatorSixWayTest, PtimeMatrixStallThresholdBoundariesAndFixedLossTol)
{
    constexpr double kPtimes[] = { 2.0, 2.5, 5.0, 10.0, 20.0 };
    constexpr double kThresholds[] = { 15.0, 15.0, 25.0, 50.0, 100.0 };
    for (int g = 0; g < 5; ++g) {
        const double ptime = kPtimes[g];
        const double threshold = kThresholds[g];
        SCOPED_TRACE(::testing::Message() << "ptime=" << ptime << "ms threshold=" << threshold);
        const auto frames = static_cast<std::uint32_t>(ptime * 48.0);
        auto est = make_production_estimator(frames);
        PtimeFeeder f { est, frames, static_cast<std::int64_t>(ptime * 1'000'000.0) };
        for (int i = 0; i < 30; ++i) {
            f.packet();
        }
        // diff 恰等阈值：STRICT > 不触发 stall；loss 前提下归 loss_delay（≤阈值）。
        // flush deferred loss accounts before every loss read.
        f.skip(5);
        f.packet(threshold);
        f.flush_pending_loss();
        EXPECT_EQ(est.estimates().stall_events, 0u) << "恰等阈值不触发（严格 >）";
        EXPECT_DOUBLE_EQ(est.estimates().stall_peak_ms, 0.0);
        EXPECT_EQ(est.estimates().loss_delay_events, 1u);
        EXPECT_EQ(est.estimates().loss_gap_events, 1u);
        // 阈值+0.01：stall 触发，峰值取 excess；不再计 loss_gap。
        f.skip(5);
        f.packet(threshold + 0.01);
        EXPECT_EQ(est.estimates().stall_events, 1u);
        EXPECT_NEAR(est.estimates().stall_peak_ms, threshold + 0.01, 0.01);
        EXPECT_EQ(est.estimates().loss_gap_events, 1u) << "超阈 → stall，不是 loss_gap";
        EXPECT_EQ(est.estimates().gap_events, 2u) << "gap 全量计数含 stall 伴随缺口";
        // loss_tol 恒 2ms（ptime 独立）：+2 pure / +2.01 delay / −2.01 early。
        f.skip(5);
        f.packet(2.0);
        f.flush_pending_loss();
        EXPECT_EQ(est.estimates().loss_pure_events, 1u);
        f.skip(5);
        f.packet(2.01);
        f.flush_pending_loss();
        EXPECT_EQ(est.estimates().loss_delay_events, 2u);
        f.skip(5);
        f.packet(-2.01);
        f.flush_pending_loss();
        const auto e = est.estimates();
        EXPECT_EQ(e.loss_early_events, 1u);
        EXPECT_EQ(e.loss_pure_events, 1u);
        EXPECT_EQ(e.loss_gap_events, 4u);
        EXPECT_EQ(e.loss_pure_events + e.loss_early_events + e.loss_delay_events,
            e.loss_gap_events);
        EXPECT_EQ(e.stall_events, 1u) << "loss_tol 事件不随 ptime 误触 stall";
    }
}

// 分账和=总账（事件与包数双口径）+ reset 清零。混合注入 pure/early/delay/stall
// 四类事件：stall 伴随缺口计 gap/missing 但不进 loss_gap 总账与任何分账。
TEST(JitterEstimatorSixWayTest, SubAccountSumsEqualLossGapTotalsAndResetClears)
{
    auto est = make_production_estimator(kF2ms);
    Feeder2ms f { est };
    for (int i = 0; i < 200; ++i) {
        f.packet();
    }
    f.skip(3);
    f.packet(0.0); // pure（3 缺失）
    f.skip(2);
    f.packet(-4.0); // early（2 缺失）
    f.skip(4);
    f.packet(8.0); // delay（4 缺失）
    f.skip(5);
    f.packet(20.0); // stall（5 缺失，diff=20 > 15）
    for (int i = 0; i < 10; ++i) {
        f.packet(); // normal 收尾
    }
    // 10×2ms trailing packets only advance 20ms < 50ms backfill window;
    // force commitment before reading loss accounts.
    f.flush_pending_loss();
    const auto e = est.estimates();
    EXPECT_EQ(e.loss_pure_events, 1u);
    EXPECT_EQ(e.loss_early_events, 1u);
    EXPECT_EQ(e.loss_delay_events, 1u);
    EXPECT_EQ(e.loss_gap_events, 3u);
    EXPECT_EQ(e.loss_pure_events + e.loss_early_events + e.loss_delay_events,
        e.loss_gap_events)
        << "分账事件和 = 总账";
    EXPECT_EQ(e.loss_pure_packets, 3u);
    EXPECT_EQ(e.loss_early_packets, 2u);
    EXPECT_EQ(e.loss_delay_packets, 4u);
    EXPECT_EQ(e.loss_gap_packets, 9u);
    EXPECT_EQ(e.loss_pure_packets + e.loss_early_packets + e.loss_delay_packets,
        e.loss_gap_packets)
        << "分账包数和 = 总账";
    EXPECT_EQ(e.gap_events, 4u) << "gap 全量：含 stall 伴随缺口";
    EXPECT_EQ(e.missing_packets, 14u);
    EXPECT_EQ(e.stall_events, 1u);
    est.reset();
    const auto r = est.estimates();
    EXPECT_EQ(r.loss_pure_events, 0u);
    EXPECT_EQ(r.loss_pure_packets, 0u);
    EXPECT_EQ(r.loss_early_events, 0u);
    EXPECT_EQ(r.loss_early_packets, 0u);
    EXPECT_EQ(r.loss_delay_events, 0u);
    EXPECT_EQ(r.loss_delay_packets, 0u);
    EXPECT_EQ(r.loss_gap_events, 0u);
    EXPECT_EQ(r.loss_gap_packets, 0u);
}

// loss_gap 总账逐位等价现行谓词口径：seq_gap>1 && !source_skip && !excess_gap。
// diff 扫掠（负/零/正/恰等阈值/超阈）：loss_gap_events 当且仅当 diff ≤ 15 自增，
// 与分账无关——分类只拆分账，不改总账谓词（旧口径 loss_gap_events=1 测不破）。
TEST(JitterEstimatorSixWayTest, LossGapTotalBitwiseEquivalentToCurrentPredicate)
{
    constexpr double kDiffs[] = { -10.0, -2.01, -2.0, 0.0, 2.0, 2.01, 10.0, 14.99, 15.0,
        15.01, 20.0, 50.0 };
    for (const double diff : kDiffs) {
        SCOPED_TRACE(::testing::Message() << "diff=" << diff);
        auto est = make_production_estimator(kF2ms);
        Feeder2ms f { est };
        for (int i = 0; i < 10; ++i) {
            f.packet();
        }
        f.skip(5);
        f.packet(diff);
        f.flush_pending_loss(); // commit deferred loss accounts
        const auto e = est.estimates();
        const bool expected_loss_gap = diff <= 15.0; // !excess_gap（STRICT > 阈值）
        EXPECT_EQ(e.loss_gap_events, expected_loss_gap ? 1u : 0u);
        EXPECT_EQ(e.loss_gap_packets, expected_loss_gap ? 5u : 0u);
        EXPECT_EQ(e.gap_events, 1u) << "gap 全量与 diff 无关";
        EXPECT_EQ(e.missing_packets, 5u);
        EXPECT_EQ(e.loss_pure_events + e.loss_early_events + e.loss_delay_events,
            e.loss_gap_events)
            << "任何 diff 下分账和=总账";
    }
}

// ---- 乱序回填窗 ----
// loss_gap 总账+分账改为延迟承诺：seq 缺口进 pending 窗（时间量
// max(ESTIMATOR_REORDER_BACKFILL_MS=50ms, 3×ptime)），窗内回填 → 不算丢包；
// 到期未回填 → 真丢包承诺。gap_events/missing_packets 保持即时全量；
// stall 伴随缺口（excess_gap）不进 pending。回填窗只影响记账，永不延迟播放。

// 窗内回填：5 缺失全部在窗内补到 → flush 后 loss_gap=0；
// gap_events/missing 在缺口观测时即时可见（不等承诺）。
TEST(JitterEstimatorReorderBackfillTest, InWindowReorderBackfillCommitsNoLoss)
{
    auto est = make_production_estimator(kF2ms);
    Feeder2ms f { est };
    for (int i = 0; i < 30; ++i) {
        f.packet();
    }
    f.skip(5);
    f.packet(); // seq_gap=6、diff≈0 → pure loss 前提，进 pending
    const auto gap_seq = f.seq - 1; // 恢复包 seq；缺失 = [gap_seq-5, gap_seq)
    const auto t_gap = f.arrival_ns;
    // 即时口径：gap/missing 立刻可见，loss 账尚未承诺。
    EXPECT_EQ(est.estimates().gap_events, 1u);
    EXPECT_EQ(est.estimates().missing_packets, 5u);
    EXPECT_EQ(est.estimates().loss_gap_events, 0u) << "loss 账延迟到窗到期";
    EXPECT_EQ(est.estimates().loss_gap_packets, 0u);
    // 5 个缺失包在 +5/+10/.../+25ms 乱序补到（全部 < 50ms 窗）。
    for (std::uint64_t k = 0; k < 5; ++k) {
        est.observe(gap_seq - 5 + k, 0, kSsrcA, t_gap + 5'000'000 * (k + 1));
    }
    f.flush_pending_loss();
    const auto e = est.estimates();
    EXPECT_EQ(e.loss_gap_events, 0u) << "窗内全回填 → 不是丢包";
    EXPECT_EQ(e.loss_gap_packets, 0u);
    EXPECT_EQ(e.loss_pure_events, 0u);
    EXPECT_EQ(e.gap_events, 1u) << "gap 全量口径不变（观测事实）";
    EXPECT_EQ(e.missing_packets, 5u);
    EXPECT_EQ(e.reordered, 5u);
}

// 超窗真丢包：无任何回填，尾包推进 >50ms → 自然到期承诺（不用 flush helper，
// 证明承诺由时间驱动而非测试钩子）。
TEST(JitterEstimatorReorderBackfillTest, OverWindowExpiryCommitsRealLoss)
{
    auto est = make_production_estimator(kF2ms);
    Feeder2ms f { est };
    for (int i = 0; i < 30; ++i) {
        f.packet();
    }
    f.skip(5);
    f.packet();
    EXPECT_EQ(est.estimates().loss_gap_events, 0u) << "窗未到期";
    for (int i = 0; i < 24; ++i) {
        f.packet(); // 48ms：仍 < 50ms 窗
    }
    EXPECT_EQ(est.estimates().loss_gap_events, 0u) << "48ms < 50ms，尚未承诺";
    f.packet(); // +2ms → 恰 50ms：deadline <= now → 承诺
    const auto e = est.estimates();
    EXPECT_EQ(e.loss_gap_events, 1u);
    EXPECT_EQ(e.loss_gap_packets, 5u);
    EXPECT_EQ(e.loss_pure_events, 1u);
    EXPECT_EQ(e.loss_pure_packets, 5u);
}

// 部分回填：5 缺失补回 2 → 到期只承诺未回填的 3（事件仍 1 起）。
TEST(JitterEstimatorReorderBackfillTest, PartialBackfillCommitsUnfilledOnly)
{
    auto est = make_production_estimator(kF2ms);
    Feeder2ms f { est };
    for (int i = 0; i < 30; ++i) {
        f.packet();
    }
    f.skip(5);
    f.packet();
    const auto gap_seq = f.seq - 1;
    const auto t_gap = f.arrival_ns;
    est.observe(gap_seq - 5, 0, kSsrcA, t_gap + 10'000'000);
    est.observe(gap_seq - 3, 0, kSsrcA, t_gap + 20'000'000);
    f.flush_pending_loss();
    const auto e = est.estimates();
    EXPECT_EQ(e.loss_gap_events, 1u);
    EXPECT_EQ(e.loss_gap_packets, 3u) << "只承诺未回填的 3 包";
    EXPECT_EQ(e.loss_pure_packets, 3u);
    EXPECT_EQ(e.missing_packets, 5u) << "missing 即时全量不回填抵扣";
}

// 重复回填不重复抵扣：同一缺失 seq 到两次（reordered+duplicate），
// 只抵扣 1 个 unfilled。
TEST(JitterEstimatorReorderBackfillTest, DuplicateBackfillDoesNotDoubleCancel)
{
    auto est = make_production_estimator(kF2ms);
    Feeder2ms f { est };
    for (int i = 0; i < 30; ++i) {
        f.packet();
    }
    f.skip(3);
    f.packet();
    const auto gap_seq = f.seq - 1;
    const auto t_gap = f.arrival_ns;
    est.observe(gap_seq - 3, 0, kSsrcA, t_gap + 10'000'000); // reordered
    est.observe(gap_seq - 3, 0, kSsrcA, t_gap + 15'000'000); // duplicate
    EXPECT_EQ(est.estimates().reordered, 1u);
    EXPECT_EQ(est.estimates().duplicates, 1u);
    f.flush_pending_loss(); // 注意：flush 探针自身也是 duplicate（+1）
    const auto e = est.estimates();
    EXPECT_EQ(e.loss_gap_events, 1u);
    EXPECT_EQ(e.loss_gap_packets, 2u) << "重复包不得二次抵扣";
}

// ptime 矩阵 2/5/20ms：窗 = max(50, 3×ptime) = 50/50/60ms。
// 同一构造（3 缺失、回填迟到 d）：d=窗−5ms → 0 丢包；d=窗+5ms → 3 包真丢。
TEST(JitterEstimatorReorderBackfillTest, PtimeMatrixBackfillWindowBoundaries)
{
    constexpr double kPtimes[] = { 2.0, 5.0, 20.0 };
    constexpr double kWindows[] = { 50.0, 50.0, 60.0 };
    for (int g = 0; g < 3; ++g) {
        const double ptime = kPtimes[g];
        const double window = kWindows[g];
        const auto frames = static_cast<std::uint32_t>(ptime * 48.0);
        const auto packet_ns = static_cast<std::int64_t>(ptime * 1'000'000.0);
        for (const bool inside : { true, false }) {
            SCOPED_TRACE(::testing::Message()
                << "ptime=" << ptime << " window=" << window << " inside=" << inside);
            auto est = make_production_estimator(frames);
            PtimeFeeder f { est, frames, packet_ns };
            for (int i = 0; i < 30; ++i) {
                f.packet();
            }
            f.skip(3);
            f.packet(); // diff≈0 → pure loss 前提
            const auto gap_seq = f.seq - 1;
            const auto t_gap = f.arrival_ns;
            const double lateness = inside ? window - 5.0 : window + 5.0;
            const auto backfill_ns = t_gap + static_cast<std::int64_t>(lateness * 1'000'000.0);
            for (std::uint64_t k = 0; k < 3; ++k) {
                est.observe(gap_seq - 3 + k, 0, kSsrcA, backfill_ns);
            }
            f.flush_pending_loss();
            const auto e = est.estimates();
            EXPECT_EQ(e.loss_gap_events, inside ? 0u : 1u);
            EXPECT_EQ(e.loss_gap_packets, inside ? 0u : 3u);
            EXPECT_EQ(e.gap_events, 1u);
            EXPECT_EQ(e.missing_packets, 3u);
        }
    }
}

// 20ms 3 包边界（max() 数据证据，指挥要求）：3 包块整体迟到，恢复包准点
// 观测缺口后，块内包按序陆续补到，最后一包迟到 55ms（>50ms、<60ms）。
// 对照实验：同一迟到时间线 {+15,+35,+55}ms 喂给两个生产 estimator——
//   2ms ptime（窗=max(50,6)=50ms）：+50ms 探针到期承诺 unfilled=1 → 误计 1 包丢包；
//   20ms ptime（窗=max(50,60)=60ms）：+50ms 探针不承诺（证明窗>50ms），
//   +55ms 末包回填 → 全回填 loss_gap=0。
// 结论：20ms ptime 下平窗 50ms 会把 3 包乱序误判为 1 包丢包；max(50,3×ptime)=60ms
// 才能容纳 3 包块的完整回填跨度。
TEST(JitterEstimatorReorderBackfillTest, TwentyMsThreePacketBoundaryProvesMaxWindow)
{
    // --- 对照组：2ms ptime → 窗 50ms（平窗语义的代理）---
    {
        auto est = make_production_estimator(kF2ms);
        Feeder2ms f { est };
        for (int i = 0; i < 30; ++i) {
            f.packet();
        }
        f.skip(3);
        f.packet(); // 缺口观测：3 缺失、diff≈0 → pure
        const auto gap_seq = f.seq - 1;
        const auto t_gap = f.arrival_ns;
        est.observe(gap_seq - 3, 0, kSsrcA, t_gap + 15'000'000);
        est.observe(gap_seq - 2, 0, kSsrcA, t_gap + 35'000'000);
        // +50ms 探针（重复包，只触发 flush 不抵扣）：deadline==now → 承诺。
        est.observe(gap_seq, 0, kSsrcA, t_gap + 50'000'000);
        const auto mid = est.estimates();
        EXPECT_EQ(mid.loss_gap_events, 1u) << "50ms 窗：55ms 迟到必然误计";
        EXPECT_EQ(mid.loss_gap_packets, 1u) << "第 3 包尚未到就被判丢";
        EXPECT_EQ(mid.loss_pure_packets, 1u);
        est.observe(gap_seq - 1, 0, kSsrcA, t_gap + 55'000'000); // 迟到回填已无济于事
        f.flush_pending_loss();
        const auto e = est.estimates();
        EXPECT_EQ(e.loss_gap_events, 1u);
        EXPECT_EQ(e.loss_gap_packets, 1u) << "承诺不可撤销";
    }
    // --- 实验组：20ms ptime → 窗 max(50,60)=60ms ---
    {
        constexpr std::uint32_t kF20ms = 960;
        auto est = make_production_estimator(kF20ms);
        PtimeFeeder f { est, kF20ms, 20'000'000 };
        for (int i = 0; i < 30; ++i) {
            f.packet();
        }
        f.skip(3);
        f.packet(); // 恢复包准点：interval 80ms、sender 80ms、diff≈0 → pure
        const auto gap_seq = f.seq - 1;
        const auto t_gap = f.arrival_ns;
        est.observe(gap_seq - 3, 0, kSsrcA, t_gap + 15'000'000);
        est.observe(gap_seq - 2, 0, kSsrcA, t_gap + 35'000'000);
        // +50ms 探针：若窗是平 50ms 此刻已误承诺；max()=60ms 必须仍为 0。
        est.observe(gap_seq, 0, kSsrcA, t_gap + 50'000'000);
        const auto mid = est.estimates();
        EXPECT_EQ(mid.loss_gap_events, 0u) << "数据证据：窗必须 >50ms（=60ms）";
        EXPECT_EQ(mid.loss_gap_packets, 0u);
        est.observe(gap_seq - 1, 0, kSsrcA, t_gap + 55'000'000); // 55ms < 60ms → 回填成功
        f.flush_pending_loss();
        const auto e = est.estimates();
        EXPECT_EQ(e.loss_gap_events, 0u) << "max(50,3×20)=60ms 容纳 3 包块全回填";
        EXPECT_EQ(e.loss_gap_packets, 0u);
        EXPECT_EQ(e.gap_events, 1u);
        EXPECT_EQ(e.missing_packets, 3u);
        EXPECT_EQ(e.reordered, 3u);
    }
}

// stall 伴随缺口不进 pending：excess_gap → is_loss_gap=false，
// stall/gap/missing 全即时，flush 前后 loss 账恒 0；回填也不产生负账。
TEST(JitterEstimatorReorderBackfillTest, StallAccompaniedGapNeverEntersPending)
{
    auto est = make_production_estimator(kF2ms);
    Feeder2ms f { est };
    for (int i = 0; i < 30; ++i) {
        f.packet();
    }
    f.skip(5);
    f.packet(20.0); // diff=20 > 15 → stall（伴随 5 缺失）
    const auto gap_seq = f.seq - 1;
    const auto t_gap = f.arrival_ns;
    const auto e0 = est.estimates();
    EXPECT_EQ(e0.stall_events, 1u) << "stall 即时（不延迟）";
    EXPECT_EQ(e0.gap_events, 1u);
    EXPECT_EQ(e0.missing_packets, 5u);
    EXPECT_EQ(e0.loss_gap_events, 0u);
    for (std::uint64_t k = 0; k < 5; ++k) {
        est.observe(gap_seq - 5 + k, 0, kSsrcA, t_gap + 5'000'000 * (k + 1));
    }
    f.flush_pending_loss();
    const auto e = est.estimates();
    EXPECT_EQ(e.loss_gap_events, 0u) << "stall 缺口本就不在 loss 账，回填无影响";
    EXPECT_EQ(e.loss_gap_packets, 0u);
    EXPECT_EQ(e.stall_events, 1u);
}

// reset 清 pending：未承诺缺口在 reset 后不得幽灵承诺（新流不背旧账）。
TEST(JitterEstimatorReorderBackfillTest, ResetClearsPendingGaps)
{
    auto est = make_production_estimator(kF2ms);
    Feeder2ms f { est };
    for (int i = 0; i < 30; ++i) {
        f.packet();
    }
    f.skip(5);
    f.packet(); // pending 未承诺
    est.reset();
    Feeder2ms g { est };
    for (int i = 0; i < 40; ++i) {
        g.packet(); // 80ms > 50ms：若 pending 残留会在此窗口内幽灵承诺
    }
    const auto e = est.estimates();
    EXPECT_EQ(e.loss_gap_events, 0u);
    EXPECT_EQ(e.loss_gap_packets, 0u);
    EXPECT_EQ(e.gap_events, 0u);
}

// 分账随承诺落账：delay 事件部分回填 → 承诺只进 delay 分账，和=总账。
TEST(JitterEstimatorReorderBackfillTest, SubAccountsCommitWithClassAfterPartialBackfill)
{
    auto est = make_production_estimator(kF2ms);
    Feeder2ms f { est };
    for (int i = 0; i < 30; ++i) {
        f.packet();
    }
    f.skip(4);
    f.packet(8.0); // diff=8 ∈ (2,15] → loss_delay 前提
    const auto gap_seq = f.seq - 1;
    const auto t_gap = f.arrival_ns;
    est.observe(gap_seq - 4, 0, kSsrcA, t_gap + 10'000'000); // 回填 1/4
    f.flush_pending_loss();
    const auto e = est.estimates();
    EXPECT_EQ(e.loss_gap_events, 1u);
    EXPECT_EQ(e.loss_gap_packets, 3u);
    EXPECT_EQ(e.loss_delay_events, 1u);
    EXPECT_EQ(e.loss_delay_packets, 3u) << "分账按承诺时点的 unfilled 落账";
    EXPECT_EQ(e.loss_pure_events, 0u);
    EXPECT_EQ(e.loss_early_events, 0u);
    EXPECT_EQ(e.loss_pure_packets + e.loss_early_packets + e.loss_delay_packets,
        e.loss_gap_packets);
}

// 存储护栏（非语义窗）：pending 环 32 槽，溢出强制承诺最旧缺口。
// 构造：到达时间不前进（burst 交付，extra_delay=-4ms 抵消 skip+packet 的 4ms），
// 缺口 sender 时间每 4ms 产生一个 → 时间窗永不自然到期，第 33 个缺口触发溢出承诺。
TEST(JitterEstimatorReorderBackfillTest, PendingRingOverflowForceCommitsOldest)
{
    auto est = make_production_estimator(kF2ms);
    Feeder2ms f { est };
    for (int i = 0; i < 30; ++i) {
        f.packet();
    }
    for (int i = 0; i < 32; ++i) {
        f.skip(1);
        f.packet(-4.0); // arrival 不前进：diff=-4 → early loss 前提
    }
    EXPECT_EQ(est.estimates().loss_gap_events, 0u) << "32 槽恰满，无溢出无到期";
    f.skip(1);
    f.packet(-4.0); // 第 33 个缺口 → 溢出强制承诺最旧
    EXPECT_EQ(est.estimates().loss_gap_events, 1u);
    EXPECT_EQ(est.estimates().loss_gap_packets, 1u);
    EXPECT_EQ(est.estimates().loss_early_events, 1u);
    f.flush_pending_loss();
    const auto e = est.estimates();
    EXPECT_EQ(e.loss_gap_events, 33u) << "其余 32 个到期全承诺";
    EXPECT_EQ(e.loss_gap_packets, 33u);
    EXPECT_EQ(e.loss_early_packets, 33u);
    EXPECT_EQ(e.gap_events, 33u);
}
