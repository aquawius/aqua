// Harness core tests (TEST-ONLY).
//
// Covers: virtual-clock closed-loop sanity (clean settle + full-window
// semantics), determinism (fixed seeds, zero wall clock), arrival_noise
// parametric calibration + closure evidence (noise ON/OFF control
// trajectories identical on clean link), the legacy loss-accounting-delay
// hook, and production-wiring acceptance (backfill window timing, production
// wiring switch, loss-free trajectory bit-identity).
//
// All production classes are the REAL ones (JitterEstimator / PlayoutController
// / PacketStore / StorePlaybackStage / SourceClockTracker); the harness only
// drives them with a virtual clock. No production control law is reimplemented.

#include "playout_sim_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <vector>

namespace aqua::sim {
namespace {

// Compare the control-relevant trajectory of two runs field-by-field.
// PI micro-state (lead/bl_ewma/ratio) is intentionally NOT compared for
// noise ON/OFF: us-level arrival shifts can reorder an arrival vs a pull
// on the same virtual instant, which perturbs the PI integrator in the
// last bits without touching any control decision (<< 0.5ms gate).
    void expect_same_control_trajectory(const SimRun& a, const SimRun& b)
    {
        ASSERT_EQ(a.per_second.size(), b.per_second.size());
        for (std::size_t i = 0; i < a.per_second.size(); ++i) {
            const auto& x = a.per_second[i];
            const auto& y = b.per_second[i];
            EXPECT_EQ(x.cur_slots, y.cur_slots) << "second " << (i + 1);
            EXPECT_EQ(x.desired_slots, y.desired_slots) << "second " << (i + 1);
            EXPECT_EQ(x.conceal_loss_slots, y.conceal_loss_slots) << "second " << (i + 1);
            EXPECT_EQ(x.missing_slots, y.missing_slots) << "second " << (i + 1);
            EXPECT_EQ(x.fill_slots, y.fill_slots) << "second " << (i + 1);
            EXPECT_EQ(x.late_rejects, y.late_rejects) << "second " << (i + 1);
            EXPECT_EQ(x.oow_rejects, y.oow_rejects) << "second " << (i + 1);
            EXPECT_EQ(x.drop_events, y.drop_events) << "second " << (i + 1);
            EXPECT_EQ(x.reanchors, y.reanchors) << "second " << (i + 1);
            EXPECT_EQ(x.target_changes, y.target_changes) << "second " << (i + 1);
        }
        ASSERT_EQ(a.evals.size(), b.evals.size());
        for (std::size_t i = 0; i < a.evals.size(); ++i) {
            EXPECT_EQ(a.evals[i].cur_slots, b.evals[i].cur_slots) << "eval " << i;
            EXPECT_EQ(a.evals[i].desired_slots, b.evals[i].desired_slots) << "eval " << i;
            EXPECT_DOUBLE_EQ(a.evals[i].desired_ms, b.evals[i].desired_ms) << "eval " << i;
            EXPECT_DOUBLE_EQ(a.evals[i].tail_p99_ms, b.evals[i].tail_p99_ms) << "eval " << i;
            EXPECT_DOUBLE_EQ(a.evals[i].stall_peak_ms, b.evals[i].stall_peak_ms) << "eval " << i;
        }
    }

// Full bit-level determinism check (same config, same seeds -> identical runs).
    void expect_identical_runs(const SimRun& a, const SimRun& b)
    {
        expect_same_control_trajectory(a, b);
        ASSERT_EQ(a.per_second.size(), b.per_second.size());
        for (std::size_t i = 0; i < a.per_second.size(); ++i) {
            EXPECT_DOUBLE_EQ(a.per_second[i].bl_ewma_ms, b.per_second[i].bl_ewma_ms);
            EXPECT_DOUBLE_EQ(a.per_second[i].ratio, b.per_second[i].ratio);
            EXPECT_EQ(a.per_second[i].lead_frames, b.per_second[i].lead_frames);
            EXPECT_EQ(a.per_second[i].t_ns, b.per_second[i].t_ns);
        }
        EXPECT_EQ(a.packets_sent, b.packets_sent);
        EXPECT_EQ(a.packets_delivered, b.packets_delivered);
        EXPECT_EQ(a.pulls, b.pulls);
        EXPECT_DOUBLE_EQ(a.last_dt_ms, b.last_dt_ms);
    }

    TEST(PlayoutSimHarness, CleanSettlesToFloorWithoutConcealment)
    {
        auto run = ClosedLoopHarness(clean_scenario(60.0)).run();
        ASSERT_EQ(run.per_second.size(), 60u);
        EXPECT_EQ(run.packets_sent, 30000u);
        EXPECT_EQ(run.packets_delivered, 30000u);
        EXPECT_EQ(run.packets_lost, 0u);

    // Construction mirrors ClientRuntime: nominal 10ms engine -> initial floor
    // 10 slots (20ms), initial target = max(min 11ms->6, floor+1=11) = 11 slots (22ms).
    // The current control law (floor-driven fast fall, 20ms/eval cap,
    // frames-exact): the first eval immediately closes the 1-slot gap to the
    // initial 20ms floor (11 -> 10); the 500ms floor sync (gap_p99=2ms -> floor 5
    // slots/10ms) then lets the next eval close the remaining 10ms gap in ONE beat
    // (10ms <= 20ms cap) -> settled at the floor by ~5-10s. The legacy law was
    // -1 slot/10s (8 at 30s, 5 at ~55s); the clean fall is now fast but still
    // bounded (<=20ms/beat) and concealment-free.
        EXPECT_EQ(run.per_second.front().cur_slots, 10u);
        EXPECT_EQ(run.at_sec(1).geometric_floor_ms, 10.0);
        EXPECT_EQ(run.at_sec(10).cur_slots, 5u);
        EXPECT_EQ(run.at_sec(30).cur_slots, 5u);
        EXPECT_EQ(run.at_sec(60).cur_slots, 5u);
        EXPECT_EQ(run.final.cur_ms, 10.0);
    // Clean link: no concealment, no holes, no drops, no reanchors, ever.
        EXPECT_EQ(run.final.missing_slots, 0u);
        EXPECT_EQ(run.final.fill_slots, 0u);
        EXPECT_EQ(run.final.plc_slots, 0u);
        EXPECT_EQ(run.final.conceal_loss_slots, 0u);
        EXPECT_EQ(run.final.conceal_source_slots, 0u);
        EXPECT_EQ(run.final.late_rejects, 0u);
        EXPECT_EQ(run.final.oow_rejects, 0u);
        EXPECT_EQ(run.final.drop_events, 0u);
        EXPECT_EQ(run.final.reanchors, 0u);
        EXPECT_EQ(run.final.gap_events, 0u);
        EXPECT_EQ(run.final.stall_events, 0u);
    // Steady state: desired pinned at the floor, lead/BL track T (10ms).
        EXPECT_EQ(run.final.desired_slots, 5u);
        EXPECT_NEAR(run.final.lead_ms, 10.0, 3.0);
        EXPECT_NEAR(run.final.bl_ewma_ms, 10.0, 3.0);
        EXPECT_NEAR(run.final.ratio, 1.0, 0.01);
        EXPECT_EQ(run.final.state, audio::PlayoutState::Content);
    // Drift floor: clean zero-drift, both tiers 400ppm -> 4+2+block(2)+2 = 10ms.
        EXPECT_DOUBLE_EQ(run.final.drift_floor_ms, 10.0);
    }

    TEST(PlayoutSimHarness, VirtualClockAndFullWindowSemantics)
    {
        auto run = ClosedLoopHarness(clean_scenario(12.0)).run();
    // PI dt comes from the virtual now_ns, exactly the 336-frame callback period.
        EXPECT_DOUBLE_EQ(run.last_dt_ms, 7.0);
    // 12s / 7ms = 1714 pulls (floor); virtual grid, no wall-clock jitter.
        EXPECT_EQ(run.pulls, 12'000'000'000ull / 7'000'000ull);
    // Full-window semantics: 12s * 500pkt/s = 6000 samples > 2048 window.
        EXPECT_EQ(run.final.tail_samples, config::ESTIMATOR_TAIL_WINDOW_PACKETS);
        EXPECT_EQ(run.final_estimates.tail_samples, config::ESTIMATOR_TAIL_WINDOW_PACKETS);
    // Eval gate: first arrival evaluates immediately, then every >= 5s.
        ASSERT_GE(run.evals.size(), 3u);
        EXPECT_LT(run.evals.front().t_ns, 100'000'000ull); // ~1ms after start
        for (std::size_t i = 1; i < run.evals.size(); ++i) {
            EXPECT_GE(run.evals[i].t_ns - run.evals[i - 1].t_ns, 5 * kNsPerSecond);
            EXPECT_TRUE(run.evals[i].evaluated);
        }
    // Per-second snapshots exist for every virtual second.
        ASSERT_EQ(run.per_second.size(), 12u);
        for (std::size_t i = 0; i < run.per_second.size(); ++i) {
            EXPECT_EQ(run.per_second[i].t_ns, (i + 1) * kNsPerSecond);
        }
    }

    TEST(PlayoutSimHarness, DeterministicAcrossRepeatedRuns)
    {
        const auto clean = clean_scenario(45.0);
        const auto a = ClosedLoopHarness(clean).run();
        const auto b = ClosedLoopHarness(clean).run();
        expect_identical_runs(a, b);

        auto noisy = delay_step_scenario(30.0, 40.0);
        noisy.noise.enabled = true;
        const auto c = ClosedLoopHarness(noisy).run();
        const auto d = ClosedLoopHarness(noisy).run();
        expect_identical_runs(c, d);
    }

// ---------------------------------------------------------------------------
// arrival_noise model: calibration evidence.
// Measured (293 windows): p50 ~10us, p99 16-22us, global max 298us.
// ---------------------------------------------------------------------------
    TEST(PlayoutSimArrivalNoise, CalibrationMatchesMeasuredDistribution)
    {
        ArrivalNoiseConfig cfg;
        cfg.enabled = true;
        ArrivalNoiseModel model(cfg);
        constexpr std::size_t kSamples = 200000;
        std::vector<double> us;
        us.reserve(kSamples);
        for (std::size_t i = 0; i < kSamples; ++i) {
            us.push_back(static_cast<double>(model.sample_ns()) / 1000.0);
        }
        std::sort(us.begin(), us.end());
        const double p50 = us[kSamples / 2];
        const double p99 = us[static_cast<std::size_t>(0.99 * kSamples)];
        const double max = us.back();
        std::printf("[noise-calibration] p50=%.2fus p99=%.2fus max=%.2fus\n", p50, p99, max);
        EXPECT_GE(p50, 8.0);
        EXPECT_LE(p50, 12.0);
        EXPECT_GE(p99, 16.0);
        EXPECT_LE(p99, 22.0);
    // Conservative bound = measured global max; the rare tail must actually
    // reach into the few-hundred-us regime (not a truncated body).
        EXPECT_LE(max, 298.0);
        EXPECT_GE(max, 250.0);
    // p99 is two orders of magnitude below the 0.5ms gating threshold.
        EXPECT_LT(p99, 500.0);
    }

    TEST(PlayoutSimArrivalNoise, FixedSeedDeterminismAndToggle)
    {
        ArrivalNoiseConfig cfg;
        cfg.enabled = true;
        ArrivalNoiseModel a(cfg);
        ArrivalNoiseModel b(cfg);
        for (int i = 0; i < 1000; ++i) {
            EXPECT_EQ(a.sample_ns(), b.sample_ns());
        }
        ArrivalNoiseConfig other = cfg;
        other.seed += 1;
        ArrivalNoiseModel c(other);
        bool differs = false;
        for (int i = 0; i < 100; ++i) {
            differs = differs || (a.sample_ns() != c.sample_ns());
        }
        EXPECT_TRUE(differs);
        ArrivalNoiseConfig off;
        ArrivalNoiseModel d(off);
        for (int i = 0; i < 100; ++i) {
            EXPECT_EQ(d.sample_ns(), 0u);
        }
    }

// Closure evidence: on a clean link the us-level arrival noise cannot
// move any 1ms histogram bucket, so every control decision (T trajectory,
// desired, conceal/miss accounting) is IDENTICAL with noise ON vs OFF.
    TEST(PlayoutSimArrivalNoise, CleanLinkControlTrajectoryUnchangedByNoise)
    {
        auto off = clean_scenario(60.0);
        auto on = off;
        on.noise.enabled = true;
        const auto a = ClosedLoopHarness(off).run();
        const auto b = ClosedLoopHarness(on).run();
        expect_same_control_trajectory(a, b);
        EXPECT_EQ(b.final.cur_slots, 5u);
    }

// ---------------------------------------------------------------------------
// Loss-accounting timing. The backfill window lives INSIDE the
// production estimator (deferred loss_gap commitment, max(50ms, 3*ptime)); the
// loss_accounting_delay_ms hook remains as a legacy modeling tool for the
// external-delay approximation.
// ---------------------------------------------------------------------------
    namespace {

// Clean 24.98s, then a 5-packet burst right before the 25s eval boundary,
// then clean again. The gap event lands at ~24.991s; the eval at ~25.001s
// sees gap_events immediately but loss_gap_events only after the 50ms
// backfill window expires (~25.041s) — i.e. at the NEXT eval (~30s).
        HarnessConfig loss_accounting_timing_scenario()
        {
            HarnessConfig cfg;
            cfg.phases.push_back(Phase { 24980.0, ImpairmentKind::None });
            Phase loss { 20.0, ImpairmentKind::BurstLoss };
            loss.burst_packets = 5;
            loss.burst_period_packets = 100000;
            cfg.phases.push_back(loss);
            cfg.phases.push_back(Phase { 40000.0, ImpairmentKind::None });
            return cfg;
        }

        const SimSnapshot& eval_near(const SimRun& run, double sec)
        {
            const auto target = static_cast<std::uint64_t>(sec * kNsPerSecond);
            const auto it = std::find_if(run.evals.begin(), run.evals.end(),
                [&](const SimSnapshot& s) {
                    return s.t_ns >= target && s.t_ns < target + 200 * kNsPerMs;
                });
            EXPECT_NE(it, run.evals.end()) << "no eval near " << sec << "s";
            return it == run.evals.end() ? run.final : *it;
        }

    } // namespace

// The production estimator defers loss_gap commitment by the backfill window
// itself: with the production wiring (switch ON, delay 0 — hook delay would
// double-delay) the ~25s eval sees gap_events immediately but
// loss_events_fed == 0 (gap still pending); the ~30s eval sees the committed
// loss. A legacy leg pins that the external hook still reproduces the same
// one-eval shift on the gap_events wiring (switch OFF, delay 50).
    TEST(PlayoutSimLossAccountingHook, BackfillWindowDelaysLossVisibilityByOneEval)
    {
    // Production config: loss_events = loss_gap_events, no hook delay.
        auto cfg_loss_wiring = loss_accounting_timing_scenario();
        cfg_loss_wiring.loss_events_from_loss_gap = true;
        const auto wired = ClosedLoopHarness(cfg_loss_wiring).run();
        EXPECT_GE(wired.final.gap_events, 1u);
        EXPECT_EQ(wired.final.loss_gap_events, 1u) << "burst committed after window expiry";
        EXPECT_EQ(wired.final.loss_gap_packets, 5u);
        const auto& wired_25 = eval_near(wired, 25.0);
        EXPECT_GE(wired_25.gap_events, 1u) << "gap counter is immediate/full";
        EXPECT_EQ(wired_25.loss_events_fed, 0u) << "50ms window not expired at ~25.001s eval";
        EXPECT_GE(eval_near(wired, 30.0).loss_events_fed, 1u) << "committed by the next eval";

    // Legacy hook leg (gap_events wiring + external 50ms delay): same shift.
        auto cfg0 = loss_accounting_timing_scenario();
        auto cfg50 = cfg0;
        cfg50.loss_accounting_delay_ms = 50.0;
        const auto immediate = ClosedLoopHarness(cfg0).run();
        const auto delayed = ClosedLoopHarness(cfg50).run();
        EXPECT_GE(immediate.final.gap_events, 1u);
        EXPECT_EQ(delayed.final.gap_events, immediate.final.gap_events);
        EXPECT_EQ(delayed.final.loss_gap_events, immediate.final.loss_gap_events);
        const auto& e0 = eval_near(immediate, 25.0);
        const auto& e50 = eval_near(delayed, 25.0);
        EXPECT_GE(e0.loss_events_fed, 1u);
        EXPECT_EQ(e50.loss_events_fed, 0u);
        EXPECT_GE(e50.gap_events, 1u); // raw counter already saw it (accounting-only delay)
        EXPECT_GE(eval_near(delayed, 30.0).loss_events_fed, 1u);
        EXPECT_GE(eval_near(immediate, 30.0).loss_events_fed, 1u);
    }

    TEST(PlayoutSimLossAccountingHook, PlaybackTimingUnaffectedByAccountingDelay)
    {
        auto cfg0 = loss_accounting_timing_scenario();
        auto cfg50 = cfg0;
        cfg50.loss_accounting_delay_ms = 50.0;
        const auto immediate = ClosedLoopHarness(cfg0).run();
        const auto delayed = ClosedLoopHarness(cfg50).run();
        ASSERT_EQ(immediate.per_second.size(), delayed.per_second.size());
    // Push/playback is NOT delayed: holes, concealment and rejects are
    // bit-identical per virtual second between delay=0 and delay=50.
        for (std::size_t i = 0; i < immediate.per_second.size(); ++i) {
            const auto& x = immediate.per_second[i];
            const auto& y = delayed.per_second[i];
            EXPECT_EQ(x.missing_slots, y.missing_slots) << "second " << (i + 1);
            EXPECT_EQ(x.fill_slots, y.fill_slots) << "second " << (i + 1);
            EXPECT_EQ(x.conceal_loss_slots, y.conceal_loss_slots) << "second " << (i + 1);
            EXPECT_EQ(x.late_rejects, y.late_rejects) << "second " << (i + 1);
            EXPECT_EQ(x.drop_events, y.drop_events) << "second " << (i + 1);
        }
        EXPECT_GE(immediate.final.fill_slots, 5u); // the 5-packet hole was concealed
    }

    TEST(PlayoutSimLossAccountingHook, LossEventsSourceDefaultsToCurrentGapEventsWiring)
    {
    // Legacy wiring (kept as harness default for reference-golden continuity):
    // loss_events = gap_events. The reorder scenario pollutes gap_events with
    // transient reorder gaps while no packet is actually lost.
        auto cfg = reorder_scenario(20.0, 20.0);
        const auto current = ClosedLoopHarness(cfg).run();
        EXPECT_GT(current.final.gap_events, 100u);
        EXPECT_EQ(current.final.loss_events_fed, current.final.gap_events);
        EXPECT_EQ(current.final.missing_slots, 0u); // nothing actually lost
    // Production wiring: feed loss_gap_events instead. The backfill
    // window cancels every in-window reorder gap (~6ms << 50ms), so the fed
    // loss counter stays ~0 while gap_events keeps the full record.
        auto cfg_loss_wiring = cfg;
        cfg_loss_wiring.loss_events_from_loss_gap = true;
        const auto wired = ClosedLoopHarness(cfg_loss_wiring).run();
        EXPECT_EQ(wired.final.loss_events_fed, wired.final.loss_gap_events);
        EXPECT_EQ(wired.final.loss_gap_events, 0u) << "zero-loss reorder is not loss";
        EXPECT_EQ(wired.final.loss_gap_packets, 0u);
        EXPECT_GT(wired.final.gap_events, 100u) << "gap full/immediate account unchanged";
        EXPECT_GT(wired.final.reordered, 100u);
        EXPECT_EQ(wired.final.missing_slots, 0u);
    }

// ---------------------------------------------------------------------------
// Production-wiring hard acceptance: on loss-free trajectories (clean /
// delay-only) the production wiring switch must not move ANY control bit —
// loss_gap_events == 0 == gap_events there, so the fed counter is identical
// and the whole trajectory is bit-identical between legacy (switch OFF) and
// production (switch ON) wiring.
// ---------------------------------------------------------------------------
    TEST(PlayoutSimLossWiring, CleanTrajectoryBitIdenticalAcrossWiringSwitch)
    {
        auto off = clean_scenario(60.0);
        auto on = off;
        on.loss_events_from_loss_gap = true; // production wiring, delay 0
        const auto a = ClosedLoopHarness(off).run();
        const auto b = ClosedLoopHarness(on).run();
        expect_identical_runs(a, b);
        EXPECT_EQ(a.final.gap_events, 0u);
        EXPECT_EQ(b.final.loss_gap_events, 0u);
        EXPECT_EQ(b.final.loss_events_fed, 0u);
    }

    TEST(PlayoutSimLossWiring, DelayStepFeedsZeroLossUnderLossWiring)
    {
    // U[0,50]ms delay jitter reorders deliveries (transient seq gaps), but no
    // packet is lost: every backfill lands within delay_spread - ptime <= 48ms
    // < 50ms window, so the committed loss account stays 0 while gap_events
    // keeps the full immediate record. The fed loss counter must be 0 at
    // EVERY eval — delay alone can never pollute the clean window.
        auto off = delay_step_scenario(30.0, 30.0);
        auto on = off;
        on.loss_events_from_loss_gap = true;
        const auto a = ClosedLoopHarness(off).run();
        const auto b = ClosedLoopHarness(on).run();
        EXPECT_GT(a.final.gap_events, 0u) << "jitter reorder produces transient gaps";
        EXPECT_EQ(b.final.gap_events, a.final.gap_events) << "estimator account is wiring-independent";
        EXPECT_EQ(b.final.reordered, a.final.reordered);
        EXPECT_EQ(b.final.loss_gap_events, 0u) << "delay-only: all gaps backfill in-window";
        EXPECT_EQ(b.final.loss_gap_packets, 0u);
        EXPECT_GT(b.final.stall_events, 0u) << "the delay jitter is still seen as stall";
        for (const auto& s : b.evals) {
            EXPECT_EQ(s.loss_events_fed, 0u) << "eval at " << s.t_ns / kNsPerSecond << "s";
        }
    // Production wiring is itself deterministic (same config -> identical run).
        const auto b2 = ClosedLoopHarness(on).run();
        expect_identical_runs(b, b2);
    }

} // namespace
} // namespace aqua::sim