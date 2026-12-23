// 直方图口径的三层验证：人口一致 → 同一把尺子 → 退化分布。
//
// 背景：曾观察到 p50_ms 与"观测中位数的插值"相差 1.79 / 5.00 ms。假设是
// 最近秩百分位（nearest-rank，返回真实样本桶）与插值中位数在双峰分布上的差，
// 而不是直方图有 bug。下面三条按顺序把它切开。
//
// A：人口一致（samples == pull 次数）。
// B：用与 percentile() 相同的最近秩算法从观测值算桶号，必须逐个相等。
// C：分布退化成一个点（每推一包 pull 一包），此时百分位定义无歧义。

#include "aqua/audio/playback/playout/playout_controller.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;

namespace {

constexpr std::uint32_t kRate = 48000;

struct Run {
    aqua::audio::PlayoutController::LeadStats stats;
    std::vector<std::uint64_t> observed_buckets; // 每条 pull 的 lead 毫秒四舍五入
};

// 喂一批包，然后按"一包 + 96 帧"的块拉，每拍补两包，让 lead 在包长尺度上来回走。
Run run_with_blocks(std::uint32_t frames, std::uint32_t frame_bytes)
{
    Run out;
    const double packet_ms = static_cast<double>(frames) * 1000.0 / kRate;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * packet_ms;
    policy.max_plc_ms = 50.0;
    policy.reanchor_after_rejects = 1000;
    auto created = PlayoutController::create(32, frames, frame_bytes, std::byte { 0 }, policy);
    if (!created) {
        return out;
    }
    PlayoutController& controller = **created;
    controller.set_sample_rate(kRate);

    const auto payload = std::vector<std::byte>(
        static_cast<std::size_t>(frames) * frame_bytes, std::byte { 1 });
    std::uint64_t seq = 0;
    for (; seq < 24; ++seq) {
        (void)controller.push(static_cast<std::uint16_t>(seq), 0, 0,
            aqua::net::kRtpPayloadTypePcm, payload, 0);
    }
    std::vector<std::byte> buf(static_cast<std::size_t>(frames + 96) * frame_bytes);
    std::uint64_t now = 1'000'000'000ull;
    for (int i = 0; i < 40; ++i) {
        now += 3'000'000ull;
        for (int k = 0; k < 2; ++k) {
            (void)controller.push(static_cast<std::uint16_t>(seq & 0xFFFF), 0, 0,
                aqua::net::kRtpPayloadTypePcm, payload, 0);
            ++seq;
        }
        const auto pulled = controller.pull(buf, now);
        const double lead_ms = static_cast<double>(pulled.lead_frames) * 1000.0 / kRate;
        out.observed_buckets.push_back(static_cast<std::uint64_t>(std::llround(lead_ms)));
    }
    out.stats = controller.take_lead_stats();
    return out;
}

// 与 percentile() 完全相同的最近秩：target = ceil(n*q)，累积到 ≥ target 返回该桶。
std::uint64_t nearest_rank(std::vector<std::uint64_t> buckets, double q)
{
    std::sort(buckets.begin(), buckets.end());
    const auto n = static_cast<double>(buckets.size());
    const auto target = static_cast<std::uint64_t>(std::ceil(n * q) < 1.0 ? 1.0 : std::ceil(n * q));
    std::uint64_t cumulative = 0;
    for (const auto b : buckets) {
        cumulative += 1;
        if (cumulative >= target) {
            return b;
        }
    }
    return buckets.empty() ? 0u : buckets.back();
}

} // namespace

// A｜人口一致：直方图记的必须就是这 40 次 pull。
TEST(PlayoutLeadMsTest, A_HistogramPopulationEqualsThePullCount)
{
    const auto run = run_with_blocks(175, 4);
    std::printf("LEADMS A samples=%llu observed=%llu\n",
        static_cast<unsigned long long>(run.stats.samples),
        static_cast<unsigned long long>(run.observed_buckets.size()));
    EXPECT_EQ(run.stats.samples, run.observed_buckets.size())
        << "直方图记的不是同一批样本（或早退路径重复记）";
}

// B｜同一把尺子：最近秩 vs 最近秩。
TEST(PlayoutLeadMsTest, B_NearestRankMatchesTheObservedBuckets)
{
    const auto run = run_with_blocks(175, 4);
    ASSERT_EQ(run.stats.samples, run.observed_buckets.size());
    const auto p50 = nearest_rank(run.observed_buckets, 0.50);
    const auto p99 = nearest_rank(run.observed_buckets, 0.99);
    std::printf("LEADMS B p50_ms=%.0f observed_p50=%llu p99_ms=%.0f observed_p99=%llu\n",
        run.stats.p50_ms, static_cast<unsigned long long>(p50), run.stats.p99_ms,
        static_cast<unsigned long long>(p99));
    EXPECT_EQ(static_cast<std::uint64_t>(run.stats.p50_ms), p50)
        << "最近秩不一致 ⇒ 直方图或 percentile 有 bug";
    EXPECT_EQ(static_cast<std::uint64_t>(run.stats.p99_ms), p99);
}

// C｜退化分布：每推一包 pull 一包，lead 恒定 ⇒ 百分位定义无歧义。
TEST(PlayoutLeadMsTest, C_DegenerateDistributionPinsMillisecondBuckets)
{
    for (const auto& [frames, frame_bytes] : { std::pair<std::uint32_t, std::uint32_t> { 175, 4 },
             std::pair<std::uint32_t, std::uint32_t> { 480, 2 } }) {
        const double packet_ms = static_cast<double>(frames) * 1000.0 / kRate;
        PlayoutPolicyConfig policy;
        policy.initial_target_ms = 6 * packet_ms;
        policy.max_plc_ms = 50.0;
        policy.reanchor_after_rejects = 1000;
        auto created = PlayoutController::create(32, frames, frame_bytes, std::byte { 0 }, policy);
        ASSERT_TRUE(created.has_value());
        PlayoutController& controller = **created;
        controller.set_sample_rate(kRate);

        const auto payload = std::vector<std::byte>(
            static_cast<std::size_t>(frames) * frame_bytes, std::byte { 1 });
        std::uint64_t seq = 0;
        for (; seq < 8; ++seq) {
            (void)controller.push(static_cast<std::uint16_t>(seq), 0, 0,
                aqua::net::kRtpPayloadTypePcm, payload, 0);
        }
        std::vector<std::byte> buf(static_cast<std::size_t>(frames) * frame_bytes);
        std::uint64_t now = 1'000'000'000ull;
        std::uint64_t lead_frames = 0;
        for (int i = 0; i < 20; ++i) {
            now += static_cast<std::uint64_t>(packet_ms * 1'000'000.0);
            // 推一包、拉一包：highest 与播放头同步前进，lead 恒定。
            (void)controller.push(static_cast<std::uint16_t>(seq & 0xFFFF), 0, 0,
                aqua::net::kRtpPayloadTypePcm, payload, 0);
            ++seq;
            const auto pulled = controller.pull(buf, now);
            lead_frames = pulled.lead_frames;
        }
        const auto stats = controller.take_lead_stats();
        const double expected_ms = static_cast<double>(lead_frames) * 1000.0 / kRate;
        std::printf("LEADMS C frames=%u lead_frames=%llu expected_ms=%.3f p50=%.0f p99=%.0f\n",
            frames, static_cast<unsigned long long>(lead_frames), expected_ms, stats.p50_ms,
            stats.p99_ms);
        EXPECT_EQ(static_cast<long long>(stats.p50_ms), std::llround(expected_ms));
        EXPECT_EQ(static_cast<long long>(stats.p99_ms), std::llround(expected_ms));
        EXPECT_LE(stats.p50_ms, 256.0) << "末桶饱和：不得越界";
    }
}
