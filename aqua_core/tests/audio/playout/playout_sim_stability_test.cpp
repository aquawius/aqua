// STABILITY STRATEGY EXPERIMENT — burst coverage vs steady margin vs
// event-triggered target evaluation (TEST-ONLY characterization artifact).
//
// Question (product direction, owner): playback stability matters more than the
// low-latency banner. Small PCM fills are acceptable. 5G should play stably even
// if the target spends ~4-6ms more; 2.4G stays best-effort. Avoid global changes
// that hurt LAN/P5 unnecessarily.
//
// Arms compared with the deterministic closed-loop harness (REAL production
// JitterEstimator + PlayoutController + PacketStore + StorePlaybackStage):
//   baseline  5s eval, 25ms rise cap, current floor.
//   B4   steady margin: effective target floor +4ms (test-only policy floor).
//   B6   steady margin: +6ms.
//   one_shot_event_eval  stall-triggered eval: stall_peak > 30ms -> ONE extra
//        eval per burst episode (one per estimator drain), same 25ms rise cap.
//   repeated_event_eval  stall-triggered eval: repeated evals >=1s apart while
//        stall_peak > 30ms, same 25ms rise cap.
//   multi_step_event_eval  stall-triggered one-step raise: on the first >30ms
//        event, up to 4 back-to-back evals in the same push (production
//        25ms/eval cap retained per call; aggregate rise up to 100ms), i.e.
//        "raise toward desired in one step" without touching production policy
//        constants.
//   margin4_repeated_event_eval / margin6_multi_step_event_eval  best
//        combinations of the steady-margin and event-eval arms.
//
// Stimulus models (both deterministic, seed fixed):
//   * congestion burst = repeated TRUE stalls: every 500ms, packets sent during
//     a 45ms (or 60ms) window are held until the window closes and then
//     released in order (optional 1us/ms serialization so arrival stamps stay
//     strictly increasing). The stream sees a blackout of ~45ms followed by an
//     in-order flush of the held packets. Measured 5G transient: repeated
//     ~48ms stalls, 133 conceal slots, ~22 high-water drops / 744ms dropped in
//     8s. A fixed per-packet additive delay is NOT the same stimulus: later
//     packets overtake the held ones and the estimator classifies the gap as
//     pure loss (no stall_peak), so the event threshold never fires.
//   * plateau step = all packets +48-53ms for 8s (single onset stall + trailing
//     reorder/flush). Included to document that a pure OWD step has different
//     dynamics and is not the observed transient.
//
// Eval-phase sweep: the real transient can start at any phase of the 5s eval
// grid, and the first periodic eval after the burst starts is what decides how
// much damage baseline takes. Each arm is therefore run for warmup =
// 30/31/32/33/34s (first eval 0/4/3/2/1s into the burst) and the metrics are
// aggregated over the 5 deterministic phases (40 burst-seconds). Warmup=30 is
// the aligned corner (event and periodic eval coincide); the emulation
// coalesces them so one push cannot buy two rises by accident.
//
// IMPORTANT — event-eval emulation fidelity: the test-only harness knob advances
// the eval clock (the now_ns fed to update_target) by one 5s period when an event
// fires; the REAL controller then takes its normal eval path. Production uses
// now_ns only for the eval gate and trace timestamps, so the decision is the
// real production law with a shifted eval phase. No production hook exists or is
// needed. Limitation: an event eval also re-phases the next periodic eval to +5s
// from the event (a production implementation could keep the old phase); this is
// called out for recovery timing, not for the burst metrics.

#include "playout_sim_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <string>
#include <vector>

namespace aqua::sim {
namespace {

    constexpr double kStallThresholdMs = 30.0; // candidate event threshold
    constexpr std::size_t kRecoverySec = 16;

// Production wiring (mirrors the golden/acceptance helpers): loss_events =
// estimates.loss_gap_events (backfill-aware) with zero accounting hook delay.
    HarnessConfig production_wiring(HarnessConfig cfg)
    {
        cfg.loss_events_from_loss_gap = true;
        cfg.loss_accounting_delay_ms = 0.0;
        return cfg;
    }

    struct Arm {
        std::string name;
        double floor_margin_ms = 0.0;
        bool event = false;
        bool once_per_episode = true;
        double min_interval_ms = 1000.0;
        std::uint32_t extra_evals = 1;
    };

    [[nodiscard]] SimRun run_arm(const HarnessConfig& base, const Arm& arm)
    {
        HarnessConfig cfg = production_wiring(base);
        cfg.target_floor_margin_ms = arm.floor_margin_ms;
        cfg.event_eval.enabled = arm.event;
        cfg.event_eval.stall_threshold_ms = kStallThresholdMs;
        cfg.event_eval.once_per_episode = arm.once_per_episode;
        cfg.event_eval.min_interval_ms = arm.min_interval_ms;
        cfg.event_eval.extra_evals_per_event = arm.extra_evals;
        return ClosedLoopHarness(cfg).run();
    }

    [[nodiscard]] bool same_control_trajectory(const SimRun& a, const SimRun& b)
    {
        if (a.per_second.size() != b.per_second.size() || a.evals.size() != b.evals.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.per_second.size(); ++i) {
            const auto& x = a.per_second[i];
            const auto& y = b.per_second[i];
            if (x.cur_slots != y.cur_slots || x.desired_slots != y.desired_slots
                || x.missing_slots != y.missing_slots || x.fill_slots != y.fill_slots
                || x.drop_events != y.drop_events || x.drop_frames != y.drop_frames
                || x.late_rejects != y.late_rejects || x.oow_rejects != y.oow_rejects
                || x.reanchors != y.reanchors || x.target_changes != y.target_changes) {
                return false;
            }
        }
        return true;
    }

// Window counters over [begin_sec, end_sec) from the cumulative 1Hz snapshots.
    struct WindowMetrics {
        std::uint64_t miss = 0;
        std::uint64_t fill = 0;
        std::uint64_t late = 0;
        std::uint64_t drop_events = 0;
        std::uint64_t drop_frames = 0;
        std::uint64_t reanchors = 0;
        std::uint64_t oow = 0;
        double max_cur_ms = 0.0;
        double end_cur_ms = 0.0;
        double shortfall_ms_s = 0.0; // integral of max(0, depth - T) over the window
        std::size_t covered_seconds = 0; // 1Hz snapshots with T >= depth
        std::size_t seconds = 0;
        int first_cover_sec = -1; // first window second (1-based within window) covering
    };

    [[nodiscard]] WindowMetrics window_metrics(
        const SimRun& run, std::size_t begin_sec, std::size_t end_sec, double depth_ms)
    {
        WindowMetrics m;
        const auto& a = run.at_sec(begin_sec);
        const auto& b = run.at_sec(end_sec);
        m.miss = b.missing_slots - a.missing_slots;
        m.fill = b.fill_slots - a.fill_slots;
        m.late = b.late_rejects - a.late_rejects;
        m.drop_events = b.drop_events - a.drop_events;
        m.drop_frames = b.drop_frames - a.drop_frames;
        m.reanchors = b.reanchors - a.reanchors;
        m.oow = b.oow_rejects - a.oow_rejects;
        m.end_cur_ms = b.cur_ms;
        for (std::size_t s = begin_sec + 1; s <= end_sec; ++s) {
            const auto& x = run.at_sec(s);
            m.max_cur_ms = std::max(m.max_cur_ms, x.cur_ms);
            m.shortfall_ms_s += std::max(0.0, depth_ms - x.cur_ms);
            ++m.seconds;
            if (x.cur_ms >= depth_ms) {
                ++m.covered_seconds;
                if (m.first_cover_sec < 0) {
                    m.first_cover_sec = static_cast<int>(s - begin_sec);
                }
            }
        }
        return m;
    }

    struct BurstTotals {
        std::uint64_t miss = 0;
        std::uint64_t fill = 0;
        std::uint64_t late = 0;
        std::uint64_t drop_events = 0;
        std::uint64_t drop_frames = 0;
        std::uint64_t reanchors = 0;
        std::uint64_t oow = 0;
        std::uint64_t event_evals = 0;
        std::uint64_t stall_events = 0;
        std::uint64_t event_crossings = 0;
        double shortfall_ms_s = 0.0;
        double max_cur_ms = 0.0;
        std::size_t covered_seconds = 0;
        std::size_t seconds = 0;
        int best_first_cover = -1; // min positive (fastest cover)
        int never_covered_phases = 0;
        double recovery_end_t_ms = 0.0; // max T at burst end + kRecoverySec

        void add(const WindowMetrics& m, const SimRun& run, std::size_t phase_end_sec)
        {
            miss += m.miss;
            fill += m.fill;
            late += m.late;
            drop_events += m.drop_events;
            drop_frames += m.drop_frames;
            reanchors += m.reanchors;
            oow += m.oow;
            stall_events += run.final.stall_events;
            event_crossings += run.event_threshold_crossings;
            shortfall_ms_s += m.shortfall_ms_s;
            max_cur_ms = std::max(max_cur_ms, m.max_cur_ms);
            covered_seconds += m.covered_seconds;
            seconds += m.seconds;
            if (m.first_cover_sec > 0
                && (best_first_cover < 0 || m.first_cover_sec < best_first_cover)) {
                best_first_cover = m.first_cover_sec;
            }
            if (m.first_cover_sec < 0) {
                ++never_covered_phases;
            }
            recovery_end_t_ms = std::max(
                recovery_end_t_ms, run.at_sec(phase_end_sec + kRecoverySec).cur_ms);
        }
    };

// Clean-segment steady state over [begin, end).
    struct CleanMetrics {
        double final_cur_ms = 0.0;
        double max_cur_ms = 0.0;
        double max_stall_ms = 0.0;
        std::uint64_t miss = 0;
        std::uint64_t fill = 0;
        std::uint64_t drops = 0;
        std::uint64_t event_evals = 0;
    };

    [[nodiscard]] CleanMetrics clean_metrics(const SimRun& run, std::size_t begin_sec)
    {
        CleanMetrics m;
        const auto& a = run.at_sec(begin_sec);
        const auto& b = run.final;
        m.final_cur_ms = b.cur_ms;
        m.miss = b.missing_slots - a.missing_slots;
        m.fill = b.fill_slots - a.fill_slots;
        m.drops = b.drop_events - a.drop_events;
        m.event_evals = run.event_evals_requested;
        m.max_stall_ms = run.max_stall_peak_ms;
        for (std::size_t s = begin_sec + 1; s <= run.per_second.size(); ++s) {
            m.max_cur_ms = std::max(m.max_cur_ms, run.at_sec(s).cur_ms);
        }
        return m;
    }

    void print_burst_totals(const char* label, double depth_ms, const BurstTotals& t)
    {
        std::printf("[stability] %-28s depth=%4.0fms | miss=%4llu fill=%4llu late=%5llu | "
                    "drop=%3llu dframes=%6llu reanch=%2llu | Tmax=%5.1f cover=%2zu/%2zu "
                    "first=+%d never=%d shortfall=%8.1fms*s | recoverT=%5.1f | "
                    "stalls=%4llu cross=%5llu events=%llu\n",
            label, depth_ms,
            static_cast<unsigned long long>(t.miss),
            static_cast<unsigned long long>(t.fill),
            static_cast<unsigned long long>(t.late),
            static_cast<unsigned long long>(t.drop_events),
            static_cast<unsigned long long>(t.drop_frames),
            static_cast<unsigned long long>(t.reanchors),
            t.max_cur_ms, t.covered_seconds, t.seconds, t.best_first_cover,
            t.never_covered_phases,
            t.shortfall_ms_s, t.recovery_end_t_ms,
            static_cast<unsigned long long>(t.stall_events),
            static_cast<unsigned long long>(t.event_crossings),
            static_cast<unsigned long long>(t.event_evals));
    }

    [[nodiscard]] std::vector<Arm> arm_matrix()
    {
        return {
            Arm { "baseline", 0.0, false },
            Arm { "B4", 4.0, false },
            Arm { "B6", 6.0, false },
            Arm { "one_shot_event_eval", 0.0, true, true, 1000.0, 1 },
            Arm { "repeated_event_eval", 0.0, true, false, 1000.0, 1 },
            Arm { "multi_step_event_eval", 0.0, true, true, 1000.0, 4 },
            Arm { "margin4_repeated_event_eval", 4.0, true, false, 1000.0, 1 },
            Arm { "margin6_multi_step_event_eval", 6.0, true, true, 1000.0, 4 },
        };
    }

// ---------------------------------------------------------------------------
// Clean segments: the event threshold must not move a clean link (the 18ms
// clean-5G max stall stays under 30ms), and the steady margin must be exactly
// +4/+6ms on the effective floor with zero concealment.
// ---------------------------------------------------------------------------
    TEST(PlayoutSimStability, CleanSegmentImpact)
    {
        const auto clean = production_wiring(clean_scenario(60.0));
        const auto wifi = production_wiring(wifi_clean_scenario(60.0));
        const auto wifi_stall = production_wiring(wifi_clean_max_stall_scenario(60.0));

        const auto arms = arm_matrix();
        std::vector<SimRun> clean_runs;
        std::vector<SimRun> wifi_runs;
        std::vector<SimRun> wifi_stall_runs;

        std::printf("== clean-segment impact (60s; expect zero miss/fill/drop) ==\n");
        for (const auto& arm : arms) {
            const auto a = run_arm(clean, arm);
            const auto b = run_arm(wifi, arm);
            const auto c = run_arm(wifi_stall, arm);
            const auto cm = clean_metrics(a, 30);
            const auto wm = clean_metrics(b, 30);
            const auto sm = clean_metrics(c, 30);
            std::printf("[stability] %-28s clean LAN: T=%5.1fms max=%5.1f miss=%llu drop=%llu "
                        "evals=%llu || clean 5G: T=%5.1fms maxstall=%4.1f miss=%llu drop=%llu "
                        "evals=%llu || 5G stall probe: T=%5.1fms maxstall=%4.1f evals=%llu\n",
                arm.name.c_str(), cm.final_cur_ms, cm.max_cur_ms,
                static_cast<unsigned long long>(cm.miss),
                static_cast<unsigned long long>(cm.drops),
                static_cast<unsigned long long>(cm.event_evals),
                wm.final_cur_ms, wm.max_stall_ms,
                static_cast<unsigned long long>(wm.miss),
                static_cast<unsigned long long>(wm.drops),
                static_cast<unsigned long long>(wm.event_evals),
                sm.final_cur_ms, sm.max_stall_ms,
                static_cast<unsigned long long>(sm.event_evals));
            clean_runs.push_back(a);
            wifi_runs.push_back(b);
            wifi_stall_runs.push_back(c);
        }

    // Baseline + per-arm structural assertions.
        EXPECT_EQ(clean_runs.front().at_sec(60).cur_slots, 5u);
        EXPECT_DOUBLE_EQ(clean_runs.front().final.cur_ms, 10.0);
        ASSERT_EQ(wifi_runs.front().at_sec(60).cur_slots, 7u)
            << "5G-like clean settles at 7 slots = 14ms (measured 5G steady target)";
        for (std::size_t i = 0; i < arms.size(); ++i) {
            EXPECT_EQ(clean_runs[i].final.missing_slots, 0u) << arms[i].name;
            EXPECT_EQ(clean_runs[i].final.fill_slots, 0u) << arms[i].name;
            EXPECT_EQ(clean_runs[i].final.drop_events, 0u) << arms[i].name;
            EXPECT_EQ(clean_runs[i].event_evals_requested, 0u) << arms[i].name;
            EXPECT_EQ(wifi_runs[i].event_evals_requested, 0u) << arms[i].name;
            EXPECT_EQ(wifi_stall_runs[i].event_evals_requested, 0u) << arms[i].name;
            if (arms[i].event) {
                std::size_t ref = 0;
                for (std::size_t j = 0; j < arms.size(); ++j) {
                    if (!arms[j].event
                        && arms[j].floor_margin_ms == arms[i].floor_margin_ms) {
                        ref = j;
                    }
                }
                EXPECT_TRUE(same_control_trajectory(clean_runs[i], clean_runs[ref]))
                    << arms[i].name << " changed a clean trajectory";
                EXPECT_TRUE(same_control_trajectory(wifi_runs[i], wifi_runs[ref]))
                    << arms[i].name << " changed a clean 5G trajectory";
                EXPECT_TRUE(same_control_trajectory(wifi_stall_runs[i], wifi_stall_runs[ref]))
                    << arms[i].name << " changed the clean 18ms-stall trajectory";
            }
        }
        for (std::size_t i = 0; i < arms.size(); ++i) {
            const double expected_lan = 10.0 + arms[i].floor_margin_ms;
            const double expected_wifi = 14.0 + arms[i].floor_margin_ms;
            EXPECT_NEAR(clean_runs[i].final.cur_ms, expected_lan, 0.01) << arms[i].name;
            EXPECT_NEAR(wifi_runs[i].final.cur_ms, expected_wifi, 0.01) << arms[i].name;
        }
        for (std::size_t i = 0; i < arms.size(); ++i) {
            EXPECT_EQ(wifi_stall_runs[i].event_evals_requested, 0u) << arms[i].name;
            EXPECT_GE(wifi_stall_runs[i].max_stall_peak_ms, 15.0)
                << arms[i].name << " probe must register as a stall";
            EXPECT_LT(wifi_stall_runs[i].max_stall_peak_ms, kStallThresholdMs)
                << arms[i].name << " probe must stay below the event threshold";
        }
        EXPECT_GE(wifi_stall_runs.front().per_second.size(), 60u);
    }

// ---------------------------------------------------------------------------
// Congestion burst 45ms (8s): the measured 5G transient depth.
// ---------------------------------------------------------------------------
    TEST(PlayoutSimStability, CongestionBurst45)
    {
        constexpr double kDepthMs = 45.0;
        constexpr double kWarmups[] = { 30.0, 31.0, 32.0, 33.0, 34.0 };
        constexpr std::size_t kBurstSec = 8;

        std::printf("== congestion burst 45ms, 8s x 5 eval phases (depth 45ms) ==\n");
        const auto arms = arm_matrix();
        std::vector<BurstTotals> totals;
        for (const auto& arm : arms) {
            BurstTotals total;
            for (const double warmup : kWarmups) {
                const auto run = run_arm(
                    congestion_burst_scenario(warmup, 8.0, kRecoverySec, 45.0, 500.0), arm);
                const auto m = window_metrics(run,
                    static_cast<std::size_t>(warmup),
                    static_cast<std::size_t>(warmup) + kBurstSec, kDepthMs);
                total.add(m, run, static_cast<std::size_t>(warmup) + kBurstSec);
                total.event_evals += run.event_evals_requested;
                EXPECT_GT(run.packets_sent, 0u);
            }
            print_burst_totals(arm.name.c_str(), kDepthMs, total);
            totals.push_back(total);
        // Determinism spot check: same arm twice -> identical counters.
            const auto r1 = run_arm(
                congestion_burst_scenario(31.0, 8.0, kRecoverySec, 45.0, 500.0), arm);
            const auto r2 = run_arm(
                congestion_burst_scenario(31.0, 8.0, kRecoverySec, 45.0, 500.0), arm);
            EXPECT_EQ(r1.final.missing_slots, r2.final.missing_slots) << arm.name;
            EXPECT_EQ(r1.final.drop_frames, r2.final.drop_frames) << arm.name;
        }
        const auto total_of = [&](const char* name) -> const BurstTotals& {
            for (std::size_t i = 0; i < totals.size(); ++i) {
                if (arms[i].name == name) {
                    return totals[i];
                }
            }
            return totals.front();
        };
        for (const auto& t : totals) {
            EXPECT_EQ(t.oow, 0u) << "no OOW self-excitation";
        }
    // Baseline really reproduces the measured 5G signature: high-water drops
    // with hundreds of ms of dropped audio, and T below the burst depth.
        EXPECT_GT(total_of("baseline").drop_events, 0u);
        EXPECT_GT(total_of("baseline").drop_frames, 20'000u); // > 400ms dropped
        EXPECT_GT(total_of("baseline").miss, 50u);
        EXPECT_LT(total_of("baseline").covered_seconds, total_of("baseline").seconds / 2u);
    // Steady margin alone does NOT prevent the high-water drops.
        EXPECT_GT(total_of("B4").drop_events, 0u);
        EXPECT_GT(total_of("B6").drop_events, 0u);
    // Any event-triggered eval eliminates drops/dropped audio (flushes then fit
    // inside T+high_water); repeated eval also cuts PCM fills and improves
    // coverage; the one-step raise covers the full burst.
        for (const char* name : { "one_shot_event_eval", "repeated_event_eval",
                 "multi_step_event_eval", "margin4_repeated_event_eval",
                 "margin6_multi_step_event_eval" }) {
            EXPECT_EQ(total_of(name).drop_events, 0u) << name;
            EXPECT_EQ(total_of(name).drop_frames, 0u) << name;
            EXPECT_GT(total_of(name).event_evals, 0u) << name;
            EXPECT_LT(total_of(name).miss, total_of("baseline").miss) << name;
        }
        EXPECT_GT(total_of("one_shot_event_eval").covered_seconds, total_of("baseline").covered_seconds);
        EXPECT_GT(total_of("repeated_event_eval").covered_seconds, total_of("one_shot_event_eval").covered_seconds);
        EXPECT_GE(total_of("repeated_event_eval").covered_seconds, 30u);
        EXPECT_GE(total_of("multi_step_event_eval").covered_seconds, 38u);
        EXPECT_DOUBLE_EQ(total_of("multi_step_event_eval").shortfall_ms_s, 0.0);
        EXPECT_LT(total_of("repeated_event_eval").shortfall_ms_s, total_of("baseline").shortfall_ms_s);
    }

// ---------------------------------------------------------------------------
// Deeper burst 60ms: 44ms stall_cap interaction. The stall term is capped at
// 44ms, so desired tops out at 44 + block(7) + packet(2) = 53ms; T cannot cover
// a 60ms burst depth even with unlimited eval speed.
// ---------------------------------------------------------------------------
    TEST(PlayoutSimStability, CongestionBurst60StallCapInteraction)
    {
        constexpr double kDepthMs = 60.0;
        constexpr double kWarmups[] = { 31.0, 32.0, 33.0 };
        constexpr std::size_t kBurstSec = 8;

        std::printf("== congestion burst 60ms, 8s x 3 eval phases (stall_cap 44ms) ==\n");
        const auto arms = arm_matrix();
        std::vector<BurstTotals> totals;
        for (const auto& arm : arms) {
            BurstTotals total;
            for (const double warmup : kWarmups) {
                const auto run = run_arm(
                    congestion_burst_scenario(warmup, 8.0, kRecoverySec, 60.0, 500.0), arm);
                const auto m = window_metrics(run,
                    static_cast<std::size_t>(warmup),
                    static_cast<std::size_t>(warmup) + kBurstSec, kDepthMs);
                total.add(m, run, static_cast<std::size_t>(warmup) + kBurstSec);
                total.event_evals += run.event_evals_requested;
            // Stall term is capped at 44ms: desired <= 27 slots (54ms) during
            // the whole burst, i.e. T can never cover a 60ms depth.
                for (std::size_t s = static_cast<std::size_t>(warmup) + 1;
                    s <= static_cast<std::size_t>(warmup) + kBurstSec; ++s) {
                    EXPECT_LE(run.at_sec(s).desired_slots, 27u)
                        << arm.name << " second " << s;
                }
            }
            print_burst_totals(arm.name.c_str(), kDepthMs, total);
            totals.push_back(total);
        }
        const auto total_of = [&](const char* name) -> const BurstTotals& {
            for (std::size_t i = 0; i < totals.size(); ++i) {
                if (arms[i].name == name) {
                    return totals[i];
                }
            }
            return totals.front();
        };
    // 44ms stall cap: nobody covers 60ms; the best possible desired is 54ms.
        for (const auto& t : totals) {
            EXPECT_EQ(t.covered_seconds, 0u);
            EXPECT_LE(t.max_cur_ms, 54.0 + 0.01);
            EXPECT_EQ(t.oow, 0u) << "no OOW self-excitation";
        }
    // Baseline still suffers drops. Event eval cuts them sharply, but after the
    // eval-gate fix a same-arrival-timestamp tie is coalesced instead of buying
    // one extra eval per tied packet, so the repeated-event-eval arm keeps a small
    // residual (6 drop events / 3 phases) and the one-shot arm also loses
    // part of its old tie-driven benefit; the multi-step arms still remove
    // drops entirely. The old "repeated_event_eval exactly 0" expectation was an
    // artifact of the equal-timestamp double eval, not a production property.
        EXPECT_GT(total_of("baseline").drop_events, 0u);
        EXPECT_GT(total_of("baseline").drop_frames, 20'000u);
        EXPECT_LT(total_of("repeated_event_eval").miss, total_of("baseline").miss);
        EXPECT_LT(total_of("repeated_event_eval").drop_events, total_of("baseline").drop_events);
        EXPECT_LT(total_of("repeated_event_eval").drop_frames, total_of("baseline").drop_frames);
        EXPECT_EQ(total_of("multi_step_event_eval").drop_events, 0u);
    // multi_step_event_eval one-step raise hits the formula cap exactly, not just
    // asymptotically.
        EXPECT_LE(total_of("multi_step_event_eval").shortfall_ms_s, total_of("repeated_event_eval").shortfall_ms_s);
    }

// ---------------------------------------------------------------------------
// RISK MODEL — same 45ms blackouts, but the held packets are released with
// 0-20ms extra jitter, so later packets overtake earlier ones inside the flush
// (realistic AP scheduling / queue drain). This is the adversarial case for the
// event trigger: an overtaken recovery shows up as a seq gap with diff~=0 (pure
// loss / reorder), NOT as a stall, so stall_peak only fires on the windows whose
// release happens to preserve order. Quantifies how much of the benefit depends
// on the transient being classified as a stall.
// ---------------------------------------------------------------------------
    TEST(PlayoutSimStability, CongestionBurst45ReorderedRecoveryRisk)
    {
        constexpr double kDepthMs = 45.0;
        constexpr double kWarmups[] = { 31.0, 32.0, 33.0 };
        constexpr std::size_t kBurstSec = 8;
        const Arm arms[] = {
            { "baseline", 0.0, false },
            { "B4", 4.0, false },
            { "one_shot_event_eval", 0.0, true, true, 1000.0, 1 },
            { "repeated_event_eval", 0.0, true, false, 1000.0, 1 },
            { "multi_step_event_eval", 0.0, true, true, 1000.0, 4 },
        };

        std::printf("== 45ms blackouts with reordered recovery (0-20ms release jitter) ==\n");
        std::vector<BurstTotals> totals;
        for (const auto& arm : arms) {
            BurstTotals total;
            for (const double warmup : kWarmups) {
                const auto run = run_arm(
                    congestion_burst_scenario(warmup, 8.0, kRecoverySec, 45.0, 500.0, 20.0),
                    arm);
                const auto m = window_metrics(run,
                    static_cast<std::size_t>(warmup),
                    static_cast<std::size_t>(warmup) + kBurstSec, kDepthMs);
                total.add(m, run, static_cast<std::size_t>(warmup) + kBurstSec);
                total.event_evals += run.event_evals_requested;
            }
            print_burst_totals(arm.name.c_str(), kDepthMs, total);
            totals.push_back(total);
        }
        const auto total_of = [&](const char* name) -> const BurstTotals& {
            for (std::size_t i = 0; i < totals.size(); ++i) {
                if (arms[i].name == name) {
                    return totals[i];
                }
            }
            return totals.front();
        };
    // The reordered-recovery model is materially harsher than the in-order one
    // (matches the measured ~133 fills / ~744ms dropped per 8s better).
        EXPECT_GT(total_of("baseline").miss, 300u);
        EXPECT_GT(total_of("baseline").drop_events, 30u);
        EXPECT_GT(total_of("baseline").drop_frames, 60'000u);
    // Only a minority of the 48 flush windows are classified as stalls (later
    // packets overtake => seq gap + diff~=0 => pure loss, no stall_peak), so the
    // event trigger fires only once per phase and cannot recover the full
    // benefit. This is the explicit real-5G validation risk.
        EXPECT_LT(total_of("baseline").stall_events, 48u);
        EXPECT_GT(total_of("baseline").stall_events, 0u);
        EXPECT_LT(total_of("repeated_event_eval").stall_events, 48u);
    // Direction only: still no worse than baseline, but the improvement is far
    // smaller than in the stall-rich model.
        EXPECT_LE(total_of("repeated_event_eval").miss, total_of("baseline").miss);
        EXPECT_LE(total_of("repeated_event_eval").drop_events, total_of("baseline").drop_events);
        EXPECT_LE(total_of("repeated_event_eval").drop_frames, total_of("baseline").drop_frames);
    }

// ---------------------------------------------------------------------------
// Detector robustness sweep: how much release reordering inside each flush does
// the stall classifier tolerate? release_jitter_ms adds U[0,j] to the flush
// release; j=0 is the in-order stall-rich burst, j=20 is the overtake-heavy risk
// model. baseline/repeated_event_eval only, one deterministic phase, to keep it fast.
// ---------------------------------------------------------------------------
    TEST(PlayoutSimStability, EventTriggerReorderSensitivity)
    {
        constexpr double kDepthMs = 45.0;
        const double jitters[] = { 0.0, 1.0, 2.0, 3.0, 5.0, 10.0, 20.0 };
        const Arm arms[] = { { "baseline", 0.0, false },
            { "repeated_event_eval", 0.0, true, false, 1000.0, 1 } };
        struct Sweep {
            WindowMetrics m;
            std::uint64_t stalls = 0;
            std::uint64_t events = 0;
        };
        std::vector<Sweep> sweeps[2];

        std::printf("== stall-detector vs flush reordering (warmup 31, depth 45ms) ==\n");
        for (std::size_t ai = 0; ai < std::size(arms); ++ai) {
            for (const double jitter : jitters) {
                const auto run = run_arm(
                    congestion_burst_scenario(31.0, 8.0, kRecoverySec, 45.0, 500.0, jitter),
                    arms[ai]);
                const auto m = window_metrics(run, 31, 39, kDepthMs);
                std::printf("[stability] %-3s jitter=%4.1fms | miss=%3llu late=%3llu drop=%2llu "
                            "dframes=%5llu | Tmax=%4.1f cover=%zu/8 | stalls=%3llu "
                            "cross=%4llu events=%llu\n",
                    arms[ai].name.c_str(), jitter,
                    static_cast<unsigned long long>(m.miss),
                    static_cast<unsigned long long>(m.late),
                    static_cast<unsigned long long>(m.drop_events),
                    static_cast<unsigned long long>(m.drop_frames),
                    m.max_cur_ms, m.covered_seconds,
                    static_cast<unsigned long long>(run.final.stall_events),
                    static_cast<unsigned long long>(run.event_threshold_crossings),
                    static_cast<unsigned long long>(run.event_evals_requested));
                sweeps[ai].push_back(Sweep { m,
                    run.final.stall_events, run.event_evals_requested });
            }
        }
        const auto& base_in_order = sweeps[0].front().m; // in-order, baseline
        const auto& repeated_in_order = sweeps[1].front().m; // in-order, repeated_event_eval
        const auto& base_reordered = sweeps[0].back().m; // reordered, baseline
        const auto& repeated_reordered = sweeps[1].back().m; // reordered, repeated_event_eval
    // In the stall-rich model, repeated_event_eval removes the drops and most fills.
        EXPECT_EQ(repeated_in_order.drop_events, 0u);
        EXPECT_LT(repeated_in_order.miss, base_in_order.miss);
        EXPECT_GT(sweeps[1].front().events, 0u);
    // 16 blackouts in 8s: in-order release makes every one a stall; 20ms release
    // reordering makes most of them look like pure loss. The event trigger's
    // exposure to the transient calibration is therefore FIRST ORDER.
        EXPECT_EQ(sweeps[0].front().stalls, 16u);
        EXPECT_LT(sweeps[0].back().stalls, 8u);
        EXPECT_GT(sweeps[1].front().events, sweeps[1].back().events);
        const auto gain_in_order = base_in_order.miss > repeated_in_order.miss
            ? base_in_order.miss - repeated_in_order.miss
            : 0u;
        const auto gain_reordered = base_reordered.miss > repeated_reordered.miss
            ? base_reordered.miss - repeated_reordered.miss
            : 0u;
        EXPECT_GT(gain_in_order, 2u * gain_reordered)
            << "benefit collapses when recovery packets overtake";
    }

// ---------------------------------------------------------------------------
// Parameter sweep for the recommended event-triggered policy (repeated event
// evaluation semantics):
// stall threshold x minimum eval interval, one deterministic phase (warmup 31,
// 45ms burst, depth 45ms). Justifies the 30ms / 1s recommendation and shows the
// sensitivity to a too-late threshold / too-slow rate limit.
// ---------------------------------------------------------------------------
    TEST(PlayoutSimStability, EventEvalParameterSweep)
    {
        constexpr double kDepthMs = 45.0;
        const double thresholds[] = { 25.0, 30.0, 35.0, 40.0 };
        const double intervals[] = { 500.0, 1000.0, 2000.0 };

        std::printf("== repeated-event-eval parameter sweep (warmup 31, depth 45ms) ==\n");
        struct SweepResult {
            double threshold = 0.0;
            double interval = 0.0;
            WindowMetrics m;
            std::uint64_t events = 0;
        };
        std::vector<SweepResult> results;
        for (const double threshold : thresholds) {
            for (const double interval : intervals) {
                HarnessConfig cfg = production_wiring(
                    congestion_burst_scenario(31.0, 8.0, kRecoverySec, 45.0, 500.0));
                cfg.event_eval.enabled = true;
                cfg.event_eval.once_per_episode = false;
                cfg.event_eval.stall_threshold_ms = threshold;
                cfg.event_eval.min_interval_ms = interval;
                cfg.event_eval.extra_evals_per_event = 1;
                const auto run = ClosedLoopHarness(cfg).run();
                const auto m = window_metrics(run, 31, 39, kDepthMs);
                std::printf("[stability] thr=%4.1fms int=%4.0fms | miss=%3llu drop=%2llu "
                            "dframes=%5llu | Tmax=%4.1f cover=%zu/8 | events=%llu\n",
                    threshold, interval,
                    static_cast<unsigned long long>(m.miss),
                    static_cast<unsigned long long>(m.drop_events),
                    static_cast<unsigned long long>(m.drop_frames),
                    m.max_cur_ms, m.covered_seconds,
                    static_cast<unsigned long long>(run.event_evals_requested));
                results.push_back(SweepResult { threshold, interval, m,
                    run.event_evals_requested });
            }
        }
    // All four thresholds are below the 45ms stall peak, so every variant
    // eliminates the drops here; 30ms is the middle of the safe band (clean 5G
    // measured max 18.9ms, so 30ms keeps 11ms of margin against false triggers).
    // The rate limit trades target coverage for eval count: 1s keeps 7/8 burst
    // seconds covered at half the eval rate of 0.5s.
        for (const auto& r : results) {
            EXPECT_EQ(r.m.drop_events, 0u) << r.threshold << "/" << r.interval;
            EXPECT_EQ(r.m.drop_frames, 0u) << r.threshold << "/" << r.interval;
            EXPECT_LE(r.m.miss, 8u) << r.threshold << "/" << r.interval;
            EXPECT_NEAR(r.m.max_cur_ms, 54.0, 0.01) << r.threshold << "/" << r.interval;
        }
        const auto at = [&](double threshold, double interval) -> const SweepResult& {
            for (const auto& r : results) {
                if (std::abs(r.threshold - threshold) < 1e-9
                    && std::abs(r.interval - interval) < 1e-9) {
                    return r;
                }
            }
            return results.front();
        };
        for (const double threshold : thresholds) {
            EXPECT_GE(at(threshold, 500.0).m.covered_seconds,
                at(threshold, 1000.0).m.covered_seconds);
            EXPECT_GE(at(threshold, 1000.0).m.covered_seconds,
                at(threshold, 2000.0).m.covered_seconds);
            EXPECT_GT(at(threshold, 1000.0).events, at(threshold, 2000.0).events);
            EXPECT_GT(at(threshold, 500.0).events, at(threshold, 1000.0).events);
            EXPECT_GE(at(threshold, 2000.0).m.miss, at(threshold, 1000.0).m.miss);
        }
    }

// ---------------------------------------------------------------------------
// Trailing plateau step (documented non-match): a single OWD step produces one
// onset stall and one trailing flush, not the repeated stalls measured on 5G.
// ---------------------------------------------------------------------------
    TEST(PlayoutSimStability, DelayPlateauStepCharacterization)
    {
        constexpr double kDepthMs = 48.0;
        constexpr double kWarmups[] = { 31.0, 32.0, 33.0 };
        constexpr std::size_t kBurstSec = 8;

        std::printf("== plateau step +48-53ms, 8s x 3 phases (non-matching stimulus) ==\n");
        std::vector<BurstTotals> totals;
        for (const auto& arm : arm_matrix()) {
            BurstTotals total;
            for (const double warmup : kWarmups) {
                const auto run = run_arm(
                    delay_plateau_scenario(warmup, 8.0, kRecoverySec, 48.0), arm);
                const auto m = window_metrics(run,
                    static_cast<std::size_t>(warmup),
                    static_cast<std::size_t>(warmup) + kBurstSec, kDepthMs);
                total.add(m, run, static_cast<std::size_t>(warmup) + kBurstSec);
                total.event_evals += run.event_evals_requested;
            }
            print_burst_totals(arm.name.c_str(), kDepthMs, total);
            totals.push_back(total);
        // Structural invariants hold for every arm on this stimulus.
            EXPECT_EQ(total.oow, 0u) << arm.name;
            EXPECT_LE(total.fill, total.miss) << arm.name;
            EXPECT_EQ(total.drop_events, 0u) << arm.name;
        }
    // The pure step is a different failure mode: late packets / holes, no
    // high-water drop (the playhead is ahead of the late stream, not behind a
    // flushing frontier). It is not the measured transient and is not used for
    // the strategy recommendation.
        EXPECT_GT(totals.front().late, 0u);
        EXPECT_GT(totals.front().miss, 0u);
    }

// ---------------------------------------------------------------------------
// Determinism replay of the repeated-eval arm (the most likely candidate).
// ---------------------------------------------------------------------------
    TEST(PlayoutSimStability, DeterministicReplay)
    {
        const auto base = congestion_burst_scenario(10.0, 8.0, 10.0, 45.0, 500.0);
        const Arm repeated { "repeated_event_eval", 0.0, true, false, 1000.0, 1 };
        const auto a = run_arm(base, repeated);
        const auto b = run_arm(base, repeated);
        EXPECT_TRUE(same_control_trajectory(a, b));
        EXPECT_EQ(a.final.missing_slots, b.final.missing_slots);
        EXPECT_EQ(a.final.drop_frames, b.final.drop_frames);
        EXPECT_EQ(a.event_evals_requested, b.event_evals_requested);
        EXPECT_GT(a.event_evals_requested, 0u);
    }

} // namespace
} // namespace aqua::sim
