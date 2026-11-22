// E1：同一条抖动剖面喂两种 ptime。
//
// 目的：隔离"ptime 量化对播放机制的影响"，不是 estimator（它有自己的测试）。
// 所以两条 run 都用固定的 initial_target_ms = 30 ms，**不调 update_target**。
//
// 剖面对称性是判据的前提：偏移 = (u - 0.5) × J，均值 0、范围 ±J/2。
// 若用单边剖面（u × J），包只会晚到，而 lead 的 highest 是"最后到达的包"，
// 于是 lead 的期望值系统性变成 setpoint - J/2——那是剖面性质，不是实现性质，
// 会把测试的通过与否绑在抖动分布上。
//
// 另外 target_packets = ceil(30 / packet_ms) 是向上取整，真实 setpoint 不是 30 ms：
// PCM 9 包 = 32.81 ms，Opus 3 包 = 30.0 ms。判据必须围绕 setpoint，而不是名义值。
//
// "同一剖面"的定义是可验证的：两条 run 共用同一个 u[]（固定种子），
// 第 i 个包的偏移 = (u[i] - 0.5) × 8 ms（绝对毫秒、均值 0，不乘包数）。
// 包数不同（15 s / 3.65 ms ≈ 4114 vs / 10 ms = 1500），但共同前缀的偏移逐位相同。
//
// E2（自 playout_stall_term_test.cpp 迁入）：同一 tail/block 下，target_ms 的差必须
// 恰好等于两个 ptime 的包时长之差（10.0 − 3.646 = 6.354 ms）——证明策略是毫秒语义，
// 不是包语义。

#include "aqua/audio/playback/playout/playout_controller.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;

namespace {

constexpr std::uint32_t kRate = 48000;
constexpr std::uint32_t kCallbackFrames = 336; // 7 ms，两条 run 相同
constexpr double kJitterMs = 8.0;
constexpr double kDurationMs = 15000.0;
constexpr double kTargetMs = 30.0;

// E2（跨 ptime 毫秒语义）用例的常量。
constexpr double kPacketPcm = 175.0 * 1000.0 / 48000.0; // 3.6458 ms
constexpr double kPacketOpus = 480.0 * 1000.0 / 48000.0; // 10.0 ms
constexpr double kBlockMs = 10.0;
constexpr double kCapacityPcmMs = 32 * kPacketPcm; // ≈117 ms
constexpr double kCapacityOpusMs = 12 * kPacketOpus; // 120 ms

struct Run {
    double packet_ms = 0.0;
    double p50_ms = 0.0;
    double p99_ms = 0.0;
    std::uint64_t missing = 0;
    std::uint64_t plc = 0;
    std::uint64_t plc_fail = 0;
    std::uint64_t reanchor = 0;
    std::uint64_t forward_jumps = 0;
};

std::vector<double> make_profile(std::size_t n)
{
    std::mt19937 rng(0x5EED);
    std::uniform_real_distribution<double> dist(0.0, 1.0);
    std::vector<double> u(n);
    for (auto& v : u) {
        v = dist(rng);
    }
    return u;
}

// drop_period_packets > 0 时：每 5 s 的开头丢 2 个包（按序号固定挑选）。
Run run_ptime(std::uint32_t frames, std::uint32_t frame_bytes, const std::vector<double>& u,
    std::uint32_t drop_period_packets)
{
    Run out;
    out.packet_ms = static_cast<double>(frames) * 1000.0 / kRate;
    const auto total = static_cast<std::size_t>(kDurationMs / out.packet_ms);

    PlayoutPolicyConfig policy;
    policy.initial_target_ms = kTargetMs;
    policy.max_plc_ms = 50.0;
    auto created = PlayoutController::create(32, frames, frame_bytes, std::byte { 0 }, policy);
    if (!created) {
        return out;
    }
    PlayoutController& controller = **created;
    controller.set_sample_rate(kRate);

    const auto payload = std::vector<std::byte>(
        static_cast<std::size_t>(frames) * frame_bytes, std::byte { 1 });
    std::vector<std::byte> buf(static_cast<std::size_t>(kCallbackFrames) * frame_bytes);

    std::size_t next = 0;
    for (double now_ms = 0.0; now_ms <= kDurationMs; now_ms += 7.0) {
// 到达时刻 = i × packet_ms + (u[i] - 0.5) × 8 ms（绝对毫秒、均值 0）。
        while (next < total && !u.empty()) {
            // 对称：均值 0，范围 ±J/2。
            const double arrival_ms = static_cast<double>(next) * out.packet_ms
                + (u[next % u.size()] - 0.5) * kJitterMs;
            if (arrival_ms > now_ms) {
                break;
            }
            bool dropped = false;
            if (drop_period_packets > 0) {
                const auto in_period = static_cast<std::uint32_t>(next) % drop_period_packets;
                dropped = in_period < 2; // 每周期头两个包
            }
            if (!dropped) {
                (void)controller.push(static_cast<std::uint16_t>(next & 0xFFFF), 0, 0,
                    aqua::net::kRtpPayloadTypePcm, payload,
                    static_cast<std::uint64_t>(arrival_ms * 1'000'000.0));
            }
            ++next;
        }
        const auto pulled = controller.pull(buf, static_cast<std::uint64_t>(now_ms * 1'000'000.0));
        out.missing += pulled.missing_slots;
        out.plc += pulled.plc_slots;
        out.plc_fail += pulled.plc_fail_slots;
    }
    const auto stats = controller.take_lead_stats();
    out.p50_ms = stats.p50_ms;
    out.p99_ms = stats.p99_ms;
    out.reanchor = controller.reanchor_count();
    out.forward_jumps = controller.forward_jumps();
    return out;
}

} // namespace

TEST(PlayoutPtimeCompareTest, SameJitterProfileLandsInTheSameWindow)
{
    // 15 s / 3.6458 ms ≈ 4114 个包，按较长的那条生成 u[]。
    const auto u = make_profile(4200);
    const auto pcm = run_ptime(175, 4, u, 0);
    const auto opus = run_ptime(480, 2, u, 0);

    std::printf("PTIME offsets pcm: ");
    for (int i = 0; i < 5; ++i) {
        std::printf("%.3f ", (u[i] - 0.5) * kJitterMs);
    }
    std::printf("\nPTIME offsets opus: ");
    for (int i = 0; i < 5; ++i) {
        std::printf("%.3f ", (u[i] - 0.5) * kJitterMs);
    }
    std::printf("\n");
    std::printf("PTIME pcm: pkt=%.4f p50=%.1f p99=%.1f miss=%llu plc=%llu reanch=%llu fwd=%llu\n",
        pcm.packet_ms, pcm.p50_ms, pcm.p99_ms, static_cast<unsigned long long>(pcm.missing),
        static_cast<unsigned long long>(pcm.plc), static_cast<unsigned long long>(pcm.reanchor),
        static_cast<unsigned long long>(pcm.forward_jumps));
    std::printf("PTIME opus: pkt=%.4f p50=%.1f p99=%.1f miss=%llu plc=%llu reanch=%llu fwd=%llu\n",
        opus.packet_ms, opus.p50_ms, opus.p99_ms, static_cast<unsigned long long>(opus.missing),
        static_cast<unsigned long long>(opus.plc), static_cast<unsigned long long>(opus.reanchor),
        static_cast<unsigned long long>(opus.forward_jumps));

    // 1) 落窗：围绕**真实 setpoint**（ceil 后的包数 × 包长），而不是名义 30 ms。
    const auto pcm_target_pk = static_cast<std::uint32_t>(std::ceil(kTargetMs / pcm.packet_ms));
    const auto opus_target_pk = static_cast<std::uint32_t>(std::ceil(kTargetMs / opus.packet_ms));
    const double pcm_setpoint = static_cast<double>(pcm_target_pk) * pcm.packet_ms;
    const double opus_setpoint = static_cast<double>(opus_target_pk) * opus.packet_ms;
    std::printf("PTIME setpoint pcm=%.3f (%u pk) opus=%.3f (%u pk)\n", pcm_setpoint,
        pcm_target_pk, opus_setpoint, opus_target_pk);
    EXPECT_LE(pcm_setpoint, kTargetMs + pcm.packet_ms) << "ceil 量化的上界";
    EXPECT_LE(opus_setpoint, kTargetMs + opus.packet_ms);
    EXPECT_GE(pcm.p50_ms, pcm_setpoint - 1.5 * pcm.packet_ms);
    EXPECT_LE(pcm.p50_ms, pcm_setpoint + 1.5 * pcm.packet_ms);
    EXPECT_GE(opus.p50_ms, opus_setpoint - 1.5 * opus.packet_ms);
    EXPECT_LE(opus.p50_ms, opus_setpoint + 1.5 * opus.packet_ms);
    // 2) 跨 ptime：差 ≤ 2 × max(packet) = 20 ms，**不断言相等**。
    const double max_packet = std::max(pcm.packet_ms, opus.packet_ms);
    EXPECT_LE(std::fabs(pcm.p50_ms - opus.p50_ms), 2.0 * max_packet);
    // 3) 健康
    EXPECT_EQ(pcm.missing, 0u);
    EXPECT_EQ(opus.missing, 0u);
    EXPECT_EQ(pcm.plc, 0u);
    EXPECT_EQ(opus.plc, 0u);
    EXPECT_EQ(pcm.reanchor, 0u);
    EXPECT_EQ(opus.reanchor, 0u);
    EXPECT_EQ(pcm.forward_jumps, 0u);
    EXPECT_EQ(opus.forward_jumps, 0u);
}

TEST(PlayoutPtimeCompareTest, FixedGapsKeepTheWindowAndCountTheSamePackets)
{
    const auto u = make_profile(4200);
    // 每 5 s 丢 2 包：PCM 5 s / 3.6458 = 1371 包，Opus 500 包。
    const auto pcm = run_ptime(175, 4, u, 1371);
    const auto opus = run_ptime(480, 2, u, 500);
    std::printf("PTIME gaps pcm: miss=%llu plc=%llu fail=%llu reanch=%llu p50=%.1f\n",
        static_cast<unsigned long long>(pcm.missing), static_cast<unsigned long long>(pcm.plc),
        static_cast<unsigned long long>(pcm.plc_fail),
        static_cast<unsigned long long>(pcm.reanchor), pcm.p50_ms);
    std::printf("PTIME gaps opus: miss=%llu plc=%llu fail=%llu reanch=%llu p50=%.1f\n",
        static_cast<unsigned long long>(opus.missing), static_cast<unsigned long long>(opus.plc),
        static_cast<unsigned long long>(opus.plc_fail),
        static_cast<unsigned long long>(opus.reanchor), opus.p50_ms);

    EXPECT_GT(pcm.missing, 0u) << "构造失败：没有制造缺口";
    EXPECT_GT(opus.missing, 0u);
    EXPECT_EQ(pcm.missing, opus.missing) << "missing 是包（槽）计数，语义相同";
    EXPECT_EQ(pcm.reanchor, 0u);
    EXPECT_EQ(opus.reanchor, 0u);
    EXPECT_EQ(pcm.plc_fail, 0u);
    EXPECT_EQ(opus.plc_fail, 0u);
    // 缺口不应把 lead 挤出 setpoint 窗口（±1.5 包）。
    const auto pcm_pk = static_cast<std::uint32_t>(std::ceil(kTargetMs / pcm.packet_ms));
    const auto opus_pk = static_cast<std::uint32_t>(std::ceil(kTargetMs / opus.packet_ms));
    EXPECT_GE(pcm.p50_ms, static_cast<double>(pcm_pk) * pcm.packet_ms - 1.5 * pcm.packet_ms);
    EXPECT_LE(pcm.p50_ms, static_cast<double>(pcm_pk) * pcm.packet_ms + 1.5 * pcm.packet_ms);
    EXPECT_GE(opus.p50_ms, static_cast<double>(opus_pk) * opus.packet_ms - 1.5 * opus.packet_ms);
    EXPECT_LE(opus.p50_ms, static_cast<double>(opus_pk) * opus.packet_ms + 1.5 * opus.packet_ms);
}

// E2：同 tail/block 下，两个 ptime 的 target_ms 差 = 包时长之差。
TEST(PlayoutPtimeTest, TargetMsDifferenceEqualsThePacketDurationDifference)
{
    aqua::audio::PlayoutPolicyConfig config;
    const auto pcm = config.target_ms_for(20.0, 0.0, kBlockMs, kPacketPcm, kCapacityPcmMs - 2 * kPacketPcm, config.target_floor_ms);
    const auto opus = config.target_ms_for(20.0, 0.0, kBlockMs, kPacketOpus, kCapacityOpusMs - 2 * kPacketOpus, config.target_floor_ms);
    const auto difference = opus - pcm;
    std::printf("PTIME pcm=%.4fms opus=%.4fms diff=%.4fms expected=%.4fms\n",
        pcm, opus, difference, kPacketOpus - kPacketPcm);
    EXPECT_NEAR(difference, kPacketOpus - kPacketPcm, 0.01)
        << "策略必须是毫秒语义：差只等于包时长之差";
}
