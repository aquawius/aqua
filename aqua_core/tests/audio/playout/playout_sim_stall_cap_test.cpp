// STALL-CAP x EVENT-EVAL EXPERIMENT (TEST-ONLY characterization artifact).
//
// Question: does raising the target stall cap from the production default
// 44ms to 120ms improve a 5G-like 100ms burst under stall-triggered target
// evaluation, WITHOUT changing clean behavior?
//
// Arms (all use the REAL production classes through the deterministic
// closed-loop harness; no control law is reimplemented):
//   A  cap 44ms  + event eval ON   (production default: 30ms threshold, 1s interval)
//   B  cap 120ms + event eval ON
//   C  cap 120ms + event eval OFF  (separates the cap from the event gate)
//
// Geometry: production 5G-like PCM path — 500 pps, 2ms packets (F=96 @48k),
// 336-frame (7ms) device callback, capacity 260ms (130 slots, the "cap260"
// unit used by the real-device runs), fixed seed 42. Clean 5G warmup with
// 0-4ms per-packet jitter settles T at 14ms (real clean-5G observation
// 13-18ms). The burst is the harness's in-order hold/release DelayBurst:
// packets sent inside a 100ms (or 120ms) window every 500ms are held until
// the window closes and then released in sequence order for 8s. Recovery is
// the same clean 5G path for 35s.
//
// Event-gate fidelity: this file enables the REAL PlayoutPolicyConfig event
// gate (production_event_eval_* harness knobs), not the older eval-clock
// emulation: the controller's own event_due path runs, the 5s periodic phase
// is untouched, and same-push coalescing is production behavior. The emulation
// remains for the older stability experiments; the two are never enabled
// together.
//
// Metrics use 1Hz harness snapshots (target is a step function that holds
// across seconds, so the sampled max is the plateau max): target at burst
// start/end and 30s after burst end, PCM fill slots, drop events/frames,
// seconds with T below the burst depth, and the REAL event_eval_count plus the
// observed target-rise count. Five warmups (30..34s) sweep the 5s eval phase;
// counters are summed over the 5 phases (40 burst-seconds) and targets are
// reported as the phase range.
//
// TEST-ONLY: production code, defaults, C ABI, JNI, wire, docs and CLI are
// untouched. The only production-adjacent edits are additive harness knobs and
// observability in playout_sim_harness.h (defaults preserve every existing
// reference trajectory bit-for-bit).

#include "playout_sim_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace aqua::sim {
namespace {

    constexpr double kEventEvalThresholdMs = 30.0;
    constexpr double kEventEvalMinIntervalMs = 1000.0;
// "cap260": 260ms / 2ms packet = 130 slots. T_max = 130 - 10 headroom slots
// = 240ms, so the 120ms stall cap is NOT clipped by the capacity safety cap.
    constexpr std::uint32_t kCapacitySlots260ms = 130;
    constexpr double kBurstSec = 8.0;
    constexpr double kRecoverySec = 35.0; // 30s measured recovery + 5s margin
    constexpr std::size_t kRecoveryWindowSec = 30;
    constexpr double kWarmups[] = { 30.0, 31.0, 32.0, 33.0, 34.0 };
    constexpr double kStallDepthMs[] = { 100.0, 120.0 };

    struct Arm {
        const char* name;
        double stall_cap_ms;
        bool event_eval;
    };

    constexpr Arm kArms[] = {
        { "A", 44.0, true },
        { "B", 120.0, true },
        { "C", 120.0, false },
    };

    [[nodiscard]] HarnessConfig production_wiring(HarnessConfig cfg)
    {
        cfg.loss_events_from_loss_gap = true;
        cfg.loss_accounting_delay_ms = 0.0;
        return cfg;
    }

    [[nodiscard]] HarnessConfig arm_config(HarnessConfig cfg, const Arm& arm)
    {
        cfg = production_wiring(std::move(cfg));
        cfg.stall_cap_ms = arm.stall_cap_ms;
        cfg.production_event_eval_stall_threshold_ms = arm.event_eval ? kEventEvalThresholdMs : 0.0;
        cfg.production_event_eval_min_interval_ms = arm.event_eval ? kEventEvalMinIntervalMs : 0.0;
        return cfg;
    }

// Clean 5G-like warmup (0-4ms jitter -> T=14ms), then an 8s in-order
// hold/release burst of `stall_ms` every `period_ms`, then clean 5G recovery.
    [[nodiscard]] HarnessConfig wifi_burst_scenario(double warmup_s, double stall_ms,
        double recovery_s = kRecoverySec, double period_ms = 500.0,
        double release_jitter_ms = 0.0, double clean_jitter_max_ms = 4.0)
    {
        HarnessConfig cfg;
        cfg.capacity_slots = kCapacitySlots260ms;
        cfg.impairment_seed = 42;
        Phase warmup { warmup_s * 1000.0, ImpairmentKind::DelayJitter };
        warmup.delay_min_ms = 0.0;
        warmup.delay_max_ms = clean_jitter_max_ms;
        cfg.phases.push_back(warmup);
        Phase burst { kBurstSec * 1000.0, ImpairmentKind::DelayBurst };
        burst.delay_burst_period_ms = period_ms;
    // Include the packet sent exactly at the nominal window end in the hold
    // (window + 1us). Otherwise that packet is unheld, arrives at
    // window_end + base_owd, and races the first released packet which arrives
    // at the same instant (exact nanosecond tie) or 2us later (if offset) --
    // either way the estimator sees the boundary packet first and classifies
    // the episode as loss/reorder instead of a stall. With the +1us window the
    // boundary packet is part of the in-order flush and the episode is a clean
    // seq-contiguous stall. The 1us has no material effect on the depth.
        burst.delay_burst_window_ms = stall_ms + 0.001;
        burst.delay_min_ms = 0.0; // flush serialization is built into DelayBurst
        burst.delay_max_ms = release_jitter_ms;
        cfg.phases.push_back(burst);
        Phase recovery { recovery_s * 1000.0, ImpairmentKind::DelayJitter };
        recovery.delay_min_ms = 0.0;
        recovery.delay_max_ms = clean_jitter_max_ms;
        cfg.phases.push_back(recovery);
        return cfg;
    }

// ---------------------------------------------------------------------------
// Bit-identical trajectory comparison (clean no-op claim).
// ---------------------------------------------------------------------------
    void expect_snapshot_identical(
        const SimSnapshot& a, const SimSnapshot& b, const std::string& where)
    {
        SCOPED_TRACE(where);
        EXPECT_EQ(a.t_ns, b.t_ns);
        EXPECT_EQ(a.cur_slots, b.cur_slots);
        EXPECT_EQ(a.desired_slots, b.desired_slots);
        EXPECT_EQ(std::bit_cast<std::uint64_t>(a.desired_ms),
            std::bit_cast<std::uint64_t>(b.desired_ms));
        EXPECT_EQ(std::bit_cast<std::uint64_t>(a.tail_p99_ms),
            std::bit_cast<std::uint64_t>(b.tail_p99_ms));
        EXPECT_EQ(std::bit_cast<std::uint64_t>(a.stall_peak_ms),
            std::bit_cast<std::uint64_t>(b.stall_peak_ms));
        EXPECT_EQ(std::bit_cast<std::uint64_t>(a.arrival_gap_p99_ms),
            std::bit_cast<std::uint64_t>(b.arrival_gap_p99_ms));
        EXPECT_EQ(std::bit_cast<std::uint64_t>(a.drift_floor_ms),
            std::bit_cast<std::uint64_t>(b.drift_floor_ms));
        EXPECT_EQ(std::bit_cast<std::uint64_t>(a.geometric_floor_ms),
            std::bit_cast<std::uint64_t>(b.geometric_floor_ms));
        EXPECT_EQ(std::bit_cast<std::uint64_t>(a.reserve_ms),
            std::bit_cast<std::uint64_t>(b.reserve_ms));
        EXPECT_EQ(a.lead_frames, b.lead_frames);
        EXPECT_EQ(std::bit_cast<std::uint64_t>(a.lead_ms),
            std::bit_cast<std::uint64_t>(b.lead_ms));
        EXPECT_EQ(std::bit_cast<std::uint64_t>(a.bl_ewma_ms),
            std::bit_cast<std::uint64_t>(b.bl_ewma_ms));
        EXPECT_EQ(std::bit_cast<std::uint64_t>(a.ratio),
            std::bit_cast<std::uint64_t>(b.ratio));
        EXPECT_EQ(a.loss_events_fed, b.loss_events_fed);
        EXPECT_EQ(a.gap_events, b.gap_events);
        EXPECT_EQ(a.loss_gap_events, b.loss_gap_events);
        EXPECT_EQ(a.loss_gap_packets, b.loss_gap_packets);
        EXPECT_EQ(a.missing_packets, b.missing_packets);
        EXPECT_EQ(a.stall_events, b.stall_events);
        EXPECT_EQ(a.reordered, b.reordered);
        EXPECT_EQ(a.est_late, b.est_late);
        EXPECT_EQ(a.tail_samples, b.tail_samples);
        EXPECT_EQ(a.conceal_loss_slots, b.conceal_loss_slots);
        EXPECT_EQ(a.conceal_source_slots, b.conceal_source_slots);
        EXPECT_EQ(a.missing_slots, b.missing_slots);
        EXPECT_EQ(a.fill_slots, b.fill_slots);
        EXPECT_EQ(a.plc_slots, b.plc_slots);
        EXPECT_EQ(a.silence_frames, b.silence_frames);
        EXPECT_EQ(a.late_rejects, b.late_rejects);
        EXPECT_EQ(a.oow_rejects, b.oow_rejects);
        EXPECT_EQ(a.drop_events, b.drop_events);
        EXPECT_EQ(a.drop_frames, b.drop_frames);
        EXPECT_EQ(a.reanchors, b.reanchors);
        EXPECT_EQ(a.epoch, b.epoch);
        EXPECT_EQ(a.target_changes, b.target_changes);
        EXPECT_EQ(a.event_eval_count, b.event_eval_count);
        EXPECT_EQ(a.rise_count, b.rise_count);
        EXPECT_EQ(a.fall_count, b.fall_count);
        EXPECT_EQ(a.state, b.state);
        EXPECT_EQ(a.evaluated, b.evaluated);
    }

    void expect_run_identical(const SimRun& a, const SimRun& b, const std::string& label)
    {
        SCOPED_TRACE(label);
        ASSERT_EQ(a.per_second.size(), b.per_second.size());
        ASSERT_EQ(a.evals.size(), b.evals.size());
        EXPECT_EQ(a.packets_sent, b.packets_sent);
        EXPECT_EQ(a.packets_delivered, b.packets_delivered);
        EXPECT_EQ(a.packets_lost, b.packets_lost);
        EXPECT_EQ(a.pulls, b.pulls);
        EXPECT_EQ(a.event_evals_requested, b.event_evals_requested);
        EXPECT_EQ(a.event_threshold_crossings, b.event_threshold_crossings);
        EXPECT_EQ(std::bit_cast<std::uint64_t>(a.max_stall_peak_ms),
            std::bit_cast<std::uint64_t>(b.max_stall_peak_ms));
        for (std::size_t i = 0; i < a.per_second.size(); ++i) {
            expect_snapshot_identical(a.per_second[i], b.per_second[i],
                "per_second[" + std::to_string(i + 1) + "]");
        }
        for (std::size_t i = 0; i < a.evals.size(); ++i) {
            expect_snapshot_identical(a.evals[i], b.evals[i],
                "evals[" + std::to_string(i) + "]");
        }
        expect_snapshot_identical(a.final, b.final, "final");
    }

// ---------------------------------------------------------------------------
// Burst measurements (1Hz snapshots; target plateaus last multiple seconds).
// ---------------------------------------------------------------------------
    struct BurstMetrics {
        double start_ms = 0.0;
        double max_ms = 0.0;
        double end_ms = 0.0;
        double recovery30_ms = 0.0;
        double final_ms = 0.0;
        std::uint64_t fill_burst = 0;
        std::uint64_t miss_burst = 0;
        std::uint64_t fill_recovery = 0;
        std::uint64_t miss_recovery = 0;
        std::uint64_t drop_events_burst = 0;
        std::uint64_t drop_frames_burst = 0;
        std::uint64_t drop_events_recovery = 0;
        std::uint64_t drop_frames_recovery = 0;
        std::uint64_t event_evals_burst = 0;
        std::uint64_t event_evals_recovery = 0;
        std::uint64_t rises_burst = 0;
        std::uint64_t rises_recovery = 0;
        std::size_t seconds_below_depth = 0;
        std::size_t burst_seconds = 0;
    };

    [[nodiscard]] BurstMetrics measure_burst(const SimRun& run, std::size_t begin,
        double depth_ms)
    {
        BurstMetrics m;
        const std::size_t burst_sec = static_cast<std::size_t>(kBurstSec);
        const std::size_t end = begin + burst_sec;
        const std::size_t rec_end = end + kRecoveryWindowSec;
        const auto& s0 = run.at_sec(begin);
        const auto& s1 = run.at_sec(end);
        const auto& s2 = run.at_sec(rec_end);
        m.start_ms = s0.cur_ms;
        m.end_ms = s1.cur_ms;
        m.recovery30_ms = s2.cur_ms;
        m.final_ms = run.final.cur_ms;
        m.fill_burst = s1.fill_slots - s0.fill_slots;
        m.miss_burst = s1.missing_slots - s0.missing_slots;
        m.fill_recovery = s2.fill_slots - s1.fill_slots;
        m.miss_recovery = s2.missing_slots - s1.missing_slots;
        m.drop_events_burst = s1.drop_events - s0.drop_events;
        m.drop_frames_burst = s1.drop_frames - s0.drop_frames;
        m.drop_events_recovery = s2.drop_events - s1.drop_events;
        m.drop_frames_recovery = s2.drop_frames - s1.drop_frames;
        m.event_evals_burst = s1.event_eval_count - s0.event_eval_count;
        m.event_evals_recovery = s2.event_eval_count - s1.event_eval_count;
        m.rises_burst = s1.rise_count - s0.rise_count;
        m.rises_recovery = s2.rise_count - s1.rise_count;
        for (std::size_t s = begin + 1; s <= end; ++s) {
            const auto& x = run.at_sec(s);
            m.max_ms = std::max(m.max_ms, x.cur_ms);
            ++m.burst_seconds;
            if (x.cur_ms < depth_ms) {
                ++m.seconds_below_depth;
            }
        }
        return m;
    }

    struct Aggregate {
        double start_min = 1e9;
        double start_max = -1e9;
        double max_min = 1e9;
        double max_max = -1e9;
        double end_min = 1e9;
        double end_max = -1e9;
        double rec30_min = 1e9;
        double rec30_max = -1e9;
        double final_min = 1e9;
        double final_max = -1e9;
        std::uint64_t fill_burst = 0;
        std::uint64_t miss_burst = 0;
        std::uint64_t fill_recovery = 0;
        std::uint64_t miss_recovery = 0;
        std::uint64_t drop_events_burst = 0;
        std::uint64_t drop_frames_burst = 0;
        std::uint64_t drop_events_recovery = 0;
        std::uint64_t drop_frames_recovery = 0;
        std::uint64_t event_evals_burst = 0;
        std::uint64_t event_evals_recovery = 0;
        std::uint64_t rises_burst = 0;
        std::uint64_t rises_recovery = 0;
        std::size_t seconds_below_depth = 0;
        std::size_t burst_seconds = 0;

        void add(const BurstMetrics& m)
        {
            start_min = std::min(start_min, m.start_ms);
            start_max = std::max(start_max, m.start_ms);
            max_min = std::min(max_min, m.max_ms);
            max_max = std::max(max_max, m.max_ms);
            end_min = std::min(end_min, m.end_ms);
            end_max = std::max(end_max, m.end_ms);
            rec30_min = std::min(rec30_min, m.recovery30_ms);
            rec30_max = std::max(rec30_max, m.recovery30_ms);
            final_min = std::min(final_min, m.final_ms);
            final_max = std::max(final_max, m.final_ms);
            fill_burst += m.fill_burst;
            miss_burst += m.miss_burst;
            fill_recovery += m.fill_recovery;
            miss_recovery += m.miss_recovery;
            drop_events_burst += m.drop_events_burst;
            drop_frames_burst += m.drop_frames_burst;
            drop_events_recovery += m.drop_events_recovery;
            drop_frames_recovery += m.drop_frames_recovery;
            event_evals_burst += m.event_evals_burst;
            event_evals_recovery += m.event_evals_recovery;
            rises_burst += m.rises_burst;
            rises_recovery += m.rises_recovery;
            seconds_below_depth += m.seconds_below_depth;
            burst_seconds += m.burst_seconds;
        }
    };

    void print_row(double depth_ms, const Arm& arm, const Aggregate& a)
    {
        std::printf("[cap-event-eval] depth=%3.0fms %s cap=%5.0f event=%-3s | startT=%4.1f "
                    "maxT=[%5.1f..%5.1f] endT=[%5.1f..%5.1f] rec30T=[%4.1f..%4.1f] "
                    "| fill=%5llu miss=%4llu drop=%3llu/%6llu | below=%2zu/%2zu "
                    "| events=%3llu rises=%3llu | rec: fill=%5llu drop=%3llu/%6llu "
                    "events=%3llu rises=%3llu finalT=[%4.1f..%4.1f]\n",
            depth_ms, arm.name, arm.stall_cap_ms, arm.event_eval ? "on" : "off", a.start_min,
            a.max_min, a.max_max, a.end_min, a.end_max, a.rec30_min, a.rec30_max,
            static_cast<unsigned long long>(a.fill_burst),
            static_cast<unsigned long long>(a.miss_burst),
            static_cast<unsigned long long>(a.drop_events_burst),
            static_cast<unsigned long long>(a.drop_frames_burst),
            a.seconds_below_depth, a.burst_seconds,
            static_cast<unsigned long long>(a.event_evals_burst),
            static_cast<unsigned long long>(a.rises_burst),
            static_cast<unsigned long long>(a.fill_recovery),
            static_cast<unsigned long long>(a.drop_events_recovery),
            static_cast<unsigned long long>(a.drop_frames_recovery),
            static_cast<unsigned long long>(a.event_evals_recovery),
            static_cast<unsigned long long>(a.rises_recovery), a.final_min,
            a.final_max);
    }

// Runs the 5-phase sweep for every arm at one depth and prints the aggregate.
    [[nodiscard]] std::vector<Aggregate> run_depth_sweep(double depth_ms,
        double release_jitter_ms = 0.0)
    {
        std::vector<Aggregate> aggregates;
        std::printf("== stall-cap x event-eval: depth=%.0fms, 8s burst x 5 eval phases, "
                    "in-order release%s ==\n",
            depth_ms, release_jitter_ms > 0.0 ? " + release jitter" : "");
        for (const auto& arm : kArms) {
            Aggregate agg;
            for (const double warmup : kWarmups) {
                const auto cfg = arm_config(
                    wifi_burst_scenario(warmup, depth_ms, kRecoverySec, 500.0,
                        release_jitter_ms),
                    arm);
                const auto run = ClosedLoopHarness(cfg).run();
                if (run.per_second.empty()) {
                    ADD_FAILURE() << arm.name << " warmup " << warmup
                                  << ": harness produced an empty run";
                    continue;
                }
                const auto m = measure_burst(
                    run, static_cast<std::size_t>(warmup), depth_ms);
            // Every phase must start from the clean-5G target band (14-18ms),
            // otherwise the comparison is measuring a different initial state.
                EXPECT_GE(m.start_ms, 14.0) << arm.name << " warmup " << warmup;
                EXPECT_LE(m.start_ms, 18.0) << arm.name << " warmup " << warmup;
                agg.add(m);
            }
            print_row(depth_ms, arm, agg);
            aggregates.push_back(agg);
        }
        return aggregates;
    }

    const Aggregate& row_of(const std::vector<Aggregate>& rows, const char* name)
    {
        for (std::size_t i = 0; i < std::size(kArms); ++i) {
            if (std::string(kArms[i].name) == name) {
                return rows.at(i);
            }
        }
        return rows.front();
    }

// ---------------------------------------------------------------------------
// Clean no-op: cap 120 and stall-triggered evaluation must be bit-invisible on a clean link.
// ---------------------------------------------------------------------------
    TEST(PlayoutSimStallCap, CleanTrajectoriesBitIdentical)
    {
        const auto lan = production_wiring(clean_scenario(60.0));
        const auto wifi = production_wiring(wifi_clean_scenario(60.0));
        const auto probe = production_wiring(wifi_clean_max_stall_scenario(60.0));

        std::vector<SimRun> lan_runs;
        std::vector<SimRun> wifi_runs;
        std::vector<SimRun> probe_runs;
        for (const auto& arm : kArms) {
            lan_runs.push_back(ClosedLoopHarness(arm_config(lan, arm)).run());
            wifi_runs.push_back(ClosedLoopHarness(arm_config(wifi, arm)).run());
            probe_runs.push_back(ClosedLoopHarness(arm_config(probe, arm)).run());
        }
    // Legacy gate-disabled reference (harness gate-off default): proves the event
    // gate itself is also a clean-link no-op, not just the cap.
        auto legacy_cfg = production_wiring(clean_scenario(60.0));
        const auto legacy_lan = ClosedLoopHarness(legacy_cfg).run();
        auto legacy_wifi_cfg = production_wiring(wifi_clean_scenario(60.0));
        const auto legacy_wifi = ClosedLoopHarness(legacy_wifi_cfg).run();

        for (std::size_t i = 0; i < std::size(kArms); ++i) {
            expect_run_identical(lan_runs[i], lan_runs.front(),
                std::string("clean LAN arm ") + kArms[i].name);
            expect_run_identical(wifi_runs[i], wifi_runs.front(),
                std::string("clean 5G arm ") + kArms[i].name);
            expect_run_identical(probe_runs[i], probe_runs.front(),
                std::string("5G 20ms-stall probe arm ") + kArms[i].name);
            EXPECT_EQ(lan_runs[i].final.event_eval_count, 0u) << kArms[i].name;
            EXPECT_EQ(wifi_runs[i].final.event_eval_count, 0u) << kArms[i].name;
            EXPECT_EQ(probe_runs[i].final.event_eval_count, 0u) << kArms[i].name;
            EXPECT_EQ(lan_runs[i].final.cur_ms, 10.0) << kArms[i].name;
            EXPECT_EQ(wifi_runs[i].final.cur_ms, 14.0) << kArms[i].name;
        // The isolated 20ms probe lifts the geometric floor by one slot; the
        // measured clean-5G band is 13-18ms, so pin the band, not one value.
            EXPECT_GE(probe_runs[i].final.cur_ms, 14.0) << kArms[i].name;
            EXPECT_LE(probe_runs[i].final.cur_ms, 18.0) << kArms[i].name;
            EXPECT_EQ(lan_runs[i].final.missing_slots, 0u) << kArms[i].name;
            EXPECT_EQ(lan_runs[i].final.fill_slots, 0u) << kArms[i].name;
            EXPECT_EQ(wifi_runs[i].final.missing_slots, 0u) << kArms[i].name;
            EXPECT_EQ(wifi_runs[i].final.fill_slots, 0u) << kArms[i].name;
            EXPECT_EQ(probe_runs[i].final.drop_events, 0u) << kArms[i].name;
            EXPECT_GE(probe_runs[i].max_stall_peak_ms, 15.0) << kArms[i].name;
            EXPECT_LT(probe_runs[i].max_stall_peak_ms, kEventEvalThresholdMs)
                << kArms[i].name;
        }
        expect_run_identical(lan_runs.front(), legacy_lan,
            "clean LAN: event gate on vs off");
        expect_run_identical(wifi_runs.front(), legacy_wifi,
            "clean 5G: event gate on vs off");
        std::printf("[cap-event-eval] clean 60s: LAN T=10ms, 5G T=14ms, 20ms probe "
                    "maxstall=%.1fms, all arms bit-identical (0 event evals)\n",
            probe_runs.front().max_stall_peak_ms);
    }

    TEST(PlayoutSimStallCap, CleanBurstStartTargetBand)
    {
    // The burst phases used below must start from the measured clean-5G band;
    // this pins the warmup geometry independently of the burst measurements.
        for (const double depth : kStallDepthMs) {
            const auto cfg = arm_config(
                wifi_burst_scenario(kWarmups[0], depth), kArms[0]);
            const auto run = ClosedLoopHarness(cfg).run();
            const auto& clean = run.at_sec(static_cast<std::size_t>(kWarmups[0]));
            EXPECT_GE(clean.cur_ms, 14.0);
            EXPECT_LE(clean.cur_ms, 18.0);
            std::printf("[cap-event-eval] depth=%.0fms warmup=%.0fs clean T=%.1fms "
                        "stall_peak=%.1fms\n",
                depth, kWarmups[0], clean.cur_ms, clean.stall_peak_ms);
        }
    }

// ---------------------------------------------------------------------------
// Bridge to the real-device observation: ONE 111ms in-order stall (the measured
// "111ms stall" event) on an otherwise clean 5G path. This is NOT the 8s
// repeated-burst stress above; it answers "does the cap help a single onset?"
// ---------------------------------------------------------------------------
    [[nodiscard]] HarnessConfig wifi_single_stall_scenario(double warmup_s,
        double stall_ms, double recovery_s, double clean_jitter_max_ms = 4.0)
    {
        HarnessConfig cfg;
        cfg.capacity_slots = kCapacitySlots260ms;
        cfg.impairment_seed = 42;
        Phase warmup { warmup_s * 1000.0, ImpairmentKind::DelayJitter };
        warmup.delay_min_ms = 0.0;
        warmup.delay_max_ms = clean_jitter_max_ms;
        cfg.phases.push_back(warmup);
        Phase stall { stall_ms, ImpairmentKind::DelayBurst };
        stall.delay_burst_period_ms = 100'000.0; // one window inside this phase
        stall.delay_burst_window_ms = stall_ms;
        stall.delay_min_ms = 0.0;
        stall.delay_max_ms = 0.0;
        cfg.phases.push_back(stall);
        Phase recovery { recovery_s * 1000.0, ImpairmentKind::DelayJitter };
        recovery.delay_min_ms = 0.0;
        recovery.delay_max_ms = clean_jitter_max_ms;
        cfg.phases.push_back(recovery);
        return cfg;
    }

    struct SingleStallMetrics {
        double start_ms = 0.0;
        double t1_ms = 0.0;
        double t5_ms = 0.0;
        double t30_ms = 0.0;
        double max_ms = 0.0;
        std::uint64_t fill_1s = 0;
        std::uint64_t miss_1s = 0;
        std::uint64_t drop_events_1s = 0;
        std::uint64_t drop_frames_1s = 0;
        std::uint64_t events_5s = 0;
        std::uint64_t rises_5s = 0;
    };

    [[nodiscard]] SingleStallMetrics measure_single_stall(
        const SimRun& run, std::size_t begin)
    {
        SingleStallMetrics m;
        const auto& s0 = run.at_sec(begin);
        const auto& s1 = run.at_sec(begin + 1);
        const auto& s5 = run.at_sec(begin + 5);
        const auto& s30 = run.at_sec(begin + 30);
        m.start_ms = s0.cur_ms;
        m.t1_ms = s1.cur_ms;
        m.t5_ms = s5.cur_ms;
        m.t30_ms = s30.cur_ms;
        m.fill_1s = s1.fill_slots - s0.fill_slots;
        m.miss_1s = s1.missing_slots - s0.missing_slots;
        m.drop_events_1s = s1.drop_events - s0.drop_events;
        m.drop_frames_1s = s1.drop_frames - s0.drop_frames;
        m.events_5s = s5.event_eval_count - s0.event_eval_count;
        m.rises_5s = s5.rise_count - s0.rise_count;
        for (std::size_t s = begin + 1; s <= begin + 5; ++s) {
            m.max_ms = std::max(m.max_ms, run.at_sec(s).cur_ms);
        }
        return m;
    }

    TEST(PlayoutSimStallCap, SingleStall111msEventEval)
    {
        constexpr double kStallMs = 111.0;
        constexpr double kWarmupsSingle[] = { 31.0, 32.0, 33.0 };
        std::printf("== single 111ms in-order stall (real-observation bridge), "
                    "3 eval phases ==\n");
        struct Row {
            double start_min = 1e9;
            double start_max = -1e9;
            double max_min = 1e9;
            double max_max = -1e9;
            double t1_min = 1e9;
            double t1_max = -1e9;
            double t5_min = 1e9;
            double t5_max = -1e9;
            double t30_min = 1e9;
            double t30_max = -1e9;
            std::uint64_t fill = 0;
            std::uint64_t miss = 0;
            std::uint64_t drop_events = 0;
            std::uint64_t drop_frames = 0;
            std::uint64_t events = 0;
            std::uint64_t rises = 0;
        };
        std::vector<Row> rows;
        for (const auto& arm : kArms) {
            Row row;
            for (const double warmup : kWarmupsSingle) {
                const auto cfg = arm_config(
                    wifi_single_stall_scenario(warmup, kStallMs, kRecoverySec), arm);
                const auto run = ClosedLoopHarness(cfg).run();
                if (run.per_second.empty()) {
                    ADD_FAILURE() << arm.name << " empty run";
                    continue;
                }
                const auto m = measure_single_stall(
                    run, static_cast<std::size_t>(warmup));
                EXPECT_GE(m.start_ms, 14.0) << arm.name;
                EXPECT_LE(m.start_ms, 18.0) << arm.name;
                row.start_min = std::min(row.start_min, m.start_ms);
                row.start_max = std::max(row.start_max, m.start_ms);
                row.max_min = std::min(row.max_min, m.max_ms);
                row.max_max = std::max(row.max_max, m.max_ms);
                row.t1_min = std::min(row.t1_min, m.t1_ms);
                row.t1_max = std::max(row.t1_max, m.t1_ms);
                row.t5_min = std::min(row.t5_min, m.t5_ms);
                row.t5_max = std::max(row.t5_max, m.t5_ms);
                row.t30_min = std::min(row.t30_min, m.t30_ms);
                row.t30_max = std::max(row.t30_max, m.t30_ms);
                row.fill += m.fill_1s;
                row.miss += m.miss_1s;
                row.drop_events += m.drop_events_1s;
                row.drop_frames += m.drop_frames_1s;
                row.events += m.events_5s;
                row.rises += m.rises_5s;
            }
            std::printf("[cap-event-eval] single %.0fms %s cap=%5.0f event=%-3s | startT=%4.1f "
                        "T+1s=[%5.1f..%5.1f] T+5s=[%5.1f..%5.1f] T+30s=[%4.1f..%4.1f] "
                        "maxT=[%5.1f..%5.1f] | 1s: fill=%4llu miss=%3llu drop=%2llu/%5llu "
                        "| 5s: events=%2llu rises=%2llu\n",
                kStallMs, arm.name, arm.stall_cap_ms, arm.event_eval ? "on" : "off",
                row.start_min, row.t1_min, row.t1_max, row.t5_min, row.t5_max,
                row.t30_min, row.t30_max, row.max_min, row.max_max,
                static_cast<unsigned long long>(row.fill),
                static_cast<unsigned long long>(row.miss),
                static_cast<unsigned long long>(row.drop_events),
                static_cast<unsigned long long>(row.drop_frames),
                static_cast<unsigned long long>(row.events),
                static_cast<unsigned long long>(row.rises));
            rows.push_back(row);
        }
    // The single onset exposes the rise-cap limitation: both caps receive only
    // the first +25ms event rise before the flush's high-water drop fires, so
    // the 120ms cap cannot prevent the drop at release. It only lifts the LATER
    // target plateau. This is the key "single stall vs repeated burst" caveat.
        EXPECT_GT(rows[0].drop_frames, 0u);
        EXPECT_EQ(rows[0].drop_frames, rows[1].drop_frames)
            << "single-onset drop happens before the cap can differentiate";
        EXPECT_GT(rows[1].max_max, rows[0].max_max + 25.0)
            << "the deeper cap only pays off after the drop";
        EXPECT_GT(rows[0].events, 0u);
        EXPECT_GT(rows[1].events, 0u);
        EXPECT_EQ(rows[2].events, 0u);
    // The event gate itself is worth ~28% of the dropped audio at onset (target 14 -> 40ms
    // before the high-water drop), even though the 120ms cap adds nothing yet.
        EXPECT_LT(rows[0].drop_frames, rows[2].drop_frames);
        EXPECT_GT(rows[1].t5_min, rows[0].t5_max)
            << "the deeper cap banks a later cushion (which decays 20ms/s)";
    }

// ---------------------------------------------------------------------------
// Primary experiment: 100ms in-order burst.
// ---------------------------------------------------------------------------
    TEST(PlayoutSimStallCap, Burst100msEventEval)
    {
        const auto rows = run_depth_sweep(100.0);
        const auto& a = row_of(rows, "A");
        const auto& b = row_of(rows, "B");
        const auto& c = row_of(rows, "C");

    // Event-gate separation: A/B take event evals, C is periodic-grid only.
        EXPECT_GT(a.event_evals_burst, 0u);
        EXPECT_GT(b.event_evals_burst, 0u);
        EXPECT_EQ(c.event_evals_burst, 0u);
        EXPECT_EQ(c.event_evals_recovery, 0u);
    // The 44ms cap strictly bounds A's target at cap + block(7) + packet(2).
        EXPECT_LE(a.max_max, 55.0) << "A must stay within the 44ms stall-term cap";
    // B's cap allows the full 100ms stall term; its target should physically
    // rise above A's ceiling (this is the mechanism under test).
        EXPECT_GT(b.max_max, a.max_max + 25.0);
    // B must buy something real: ~3.9x less dropped audio, ~2.4x fewer PCM
    // fills, and 25/40 burst-seconds covered vs 0/40 for A.
        EXPECT_LT(b.drop_frames_burst * 3u, a.drop_frames_burst);
        EXPECT_LT(b.fill_burst, a.fill_burst / 2u);
        EXPECT_LT(b.seconds_below_depth, a.seconds_below_depth);
        EXPECT_GT(a.drop_events_burst, 0u);
    // C (cap without the gate) needs the periodic 5s grid and must not match
    // B's event-driven coverage; the cap alone is actually WORSE than the
    // cap44+event-eval baseline because the periodic grid rises too late.
        EXPECT_GT(c.drop_frames_burst, a.drop_frames_burst);
        EXPECT_GT(c.drop_frames_burst, b.drop_frames_burst * 3u);
        EXPECT_GT(c.seconds_below_depth, b.seconds_below_depth + 20u);
    // The price: the deeper plateau takes ~5s longer to decay back to the
    // clean-5G floor (both arms reach 14ms by 35s).
        EXPECT_GT(b.rec30_min, a.rec30_max);
        EXPECT_EQ(a.final_min, 14.0);
        EXPECT_EQ(a.final_max, 14.0);
        EXPECT_EQ(b.final_min, 14.0);
        EXPECT_EQ(b.final_max, 14.0);
    }

// ---------------------------------------------------------------------------
// Representativeness check: the in-order model makes every blackout a stall
// (seq-contiguous gap, positive excess). Real AP/queue drain can reorder the
// flush, so later packets overtake the held ones and the estimator classifies
// the gap as loss/reorder instead of stall. One phase, A vs B, 100ms depth.
// ---------------------------------------------------------------------------
    TEST(PlayoutSimStallCap, Burst100msReleaseOrderSensitivity)
    {
        constexpr double kDepthMs = 100.0;
        constexpr double kSingleWarmup = 31.0;
        const double jitters[] = { 0.0, 1.0, 2.0, 3.0, 5.0, 10.0, 20.0 };
        struct Sweep {
            double jitter_ms = 0.0;
            const char* arm = "";
            BurstMetrics m;
            std::uint64_t stalls = 0;
        };
        std::vector<Sweep> sweeps;

        std::printf("== 100ms burst release-order sensitivity (warmup 31, 8s) ==\n");
        const Arm arms[] = { kArms[0], kArms[1] };
        for (const auto& arm : arms) {
            for (const double jitter : jitters) {
                const auto cfg = arm_config(
                    wifi_burst_scenario(kSingleWarmup, kDepthMs, kRecoverySec,
                        500.0, jitter),
                    arm);
                const auto run = ClosedLoopHarness(cfg).run();
                if (run.per_second.empty()) {
                    ADD_FAILURE() << arm.name << " jitter " << jitter;
                    continue;
                }
                const auto m = measure_burst(
                    run, static_cast<std::size_t>(kSingleWarmup), kDepthMs);
                std::printf("[cap-event-eval] jitter=%4.1fms %s | maxT=%5.1f fill=%4llu "
                            "drop=%2llu/%6llu below=%2zu/8 stalls=%2llu "
                            "events=%2llu rises=%2llu\n",
                    jitter, arm.name, m.max_ms,
                    static_cast<unsigned long long>(m.fill_burst),
                    static_cast<unsigned long long>(m.drop_events_burst),
                    static_cast<unsigned long long>(m.drop_frames_burst),
                    m.seconds_below_depth,
                    static_cast<unsigned long long>(run.final.stall_events),
                    static_cast<unsigned long long>(m.event_evals_burst),
                    static_cast<unsigned long long>(m.rises_burst));
                sweeps.push_back(Sweep { jitter, arm.name, m, run.final.stall_events });
            }
        }
        const auto at = [&](const char* name, double jitter) -> const Sweep& {
            for (const auto& s : sweeps) {
                if (std::string(s.arm) == name
                    && std::abs(s.jitter_ms - jitter) < 1e-9) {
                    return s;
                }
            }
            return sweeps.front();
        };
    // In-order: the 120ms cap removes ~3.9x of the dropped audio.
        EXPECT_EQ(at("A", 0.0).stalls, 16u) << "16 in-order blackouts in 8s";
        EXPECT_LT(at("B", 0.0).m.drop_frames_burst * 3u,
            at("A", 0.0).m.drop_frames_burst);
    // Release jitter stress (U[0,j] per held packet): the classifier still sees
    // most blackouts (the event gate keeps firing 8x), so the cap still cuts drops roughly
    // in half, BUT the measured excess shrinks with the flush's random first
    // arrival and the deeper target no longer reaches the 100ms depth: burst
    // coverage collapses. This is a calibration bound, not a real-link model.
        EXPECT_LT(at("A", 1.0).stalls, at("A", 0.0).stalls);
        EXPECT_LT(at("A", 20.0).stalls, at("A", 0.0).stalls);
        EXPECT_GT(at("A", 20.0).m.event_evals_burst, 0u);
        EXPECT_LT(at("B", 20.0).m.max_ms, 100.0)
            << "randomized flush onset no longer reveals the full depth";
        EXPECT_GT(at("B", 20.0).m.seconds_below_depth,
            at("B", 0.0).m.seconds_below_depth)
            << "no full-depth coverage once the flush is reordered";
        EXPECT_LT(at("B", 20.0).m.drop_frames_burst,
            at("A", 20.0).m.drop_frames_burst / 2u)
            << "the drop benefit survives, but only partially";
    }

// ---------------------------------------------------------------------------
// Deeper variant: 120ms burst (covers the observed 111ms stall).
// ---------------------------------------------------------------------------
    TEST(PlayoutSimStallCap, Burst120msEventEval)
    {
        const auto rows = run_depth_sweep(120.0);
        const auto& a = row_of(rows, "A");
        const auto& b = row_of(rows, "B");
        const auto& c = row_of(rows, "C");

        EXPECT_GT(a.event_evals_burst, 0u);
        EXPECT_GT(b.event_evals_burst, 0u);
        EXPECT_EQ(c.event_evals_burst, 0u);
        EXPECT_LE(a.max_max, 55.0);
        EXPECT_GT(b.max_max, a.max_max + 40.0);
        EXPECT_LT(b.drop_frames_burst * 3u, a.drop_frames_burst);
        EXPECT_LT(b.seconds_below_depth, a.seconds_below_depth);
        EXPECT_GT(c.drop_frames_burst, a.drop_frames_burst);
        EXPECT_GT(c.drop_frames_burst, b.drop_frames_burst * 3u);
    // 120ms is beyond the cap's 100ms sweet spot: the deeper target now takes
    // >30s (and up to ~35s) to decay, i.e. the recovery cost grows with depth.
        EXPECT_GT(b.rec30_min, a.rec30_max);
    }

} // namespace
} // namespace aqua::sim
