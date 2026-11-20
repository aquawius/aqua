// P2 PRE-B GOLDEN BASELINE — post-A2 production reference (TEST-ONLY,
// design/p2_control_design.md §4.1/§5.2/§3.3).
//
// Pins the CURRENT (pre-B) slow-climb control dynamics as characterization
// tests, so WP-B has a golden "before" trajectory to diff against. These
// assertions describe TODAY'S production control law and are EXPECTED to be
// rewritten by WP-B (post-B targets: 0->50ms converge in ~10s, clean fall to
// floor in 30s). Do NOT "fix" the production law to make the post-B targets
// pass here — that is WP-B's job, gated on this baseline.
//
// Reference caliber (B 前置, design §6 open item 5 + §3.3): every golden run
// uses the POST-A2 production wiring via post_a2() — TargetInput.loss_events =
// estimates.loss_gap_events (S10-aware) with zero accounting hook delay — and
// the harness floor sync runs at the production 500ms poll_control cadence.
// The control law itself is still PRE-B (slow +1 slot/10s climb, slow fall).
// This is the post-A2 pre-B reference WP-B flips against; the harness DEFAULT
// wiring stays pre-A2 (loss_events_from_loss_gap=false) for the legacy S10
// hook leg / PlayoutSimPostA2 controls, which are NOT routed through post_a2().
//
// Real-machine direction anchors (design/adaptive_latency_baseline.md §9):
//   C: arr2spk 30->40ms, target +1 slot/10s, 120s not converged;
//   D: cur 5->16 slots over 120s of "delay 0 50", desired ~20 not reached;
//   E: fall 40->14ms over ~120s after jitter removal;
//   B2: delay050 late rejects accumulate, tail/stall/gap_p99 all elevated.
// The virtual harness reproduces the same DYNAMICS (slow rise +1/10s, gap to
// desired at 120s, slow floor-driven fall); absolute desired differs because
// the proxy's per-packet U[0,50] draw is modeled exactly (independent draws),
// which is the documented stimulus semantics, not a constant OWD step.

#include "playout_sim_harness.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <vector>

namespace aqua::sim {
namespace {

void dump_checkpoints(const SimRun& run, std::initializer_list<std::size_t> seconds)
{
    for (const auto s : seconds) {
        if (s > run.per_second.size()) {
            continue;
        }
        const auto& x = run.at_sec(s);
        std::printf("[sim t=%3zus] cur=%2u slots (%4.1fms) desired=%2u (%4.1fms) "
                    "tail=%5.1f stall=%5.1f gap99=%4.1f floor=%4.1f dfloor=%4.1f "
                    "lead=%5.1fms bl=%5.1fms late=%llu fill=%llu drop=%llu\n",
            s, x.cur_slots, x.cur_ms, x.desired_slots, x.desired_ms,
            x.tail_p99_ms, x.stall_peak_ms, x.arrival_gap_p99_ms,
            x.geometric_floor_ms, x.drift_floor_ms,
            x.lead_ms, x.bl_ewma_ms,
            static_cast<unsigned long long>(x.late_rejects),
            static_cast<unsigned long long>(x.fill_slots),
            static_cast<unsigned long long>(x.drop_events));
    }
}

// Post-A2 production wiring for the pre-B golden reference (design §3.3).
// loss_events = estimates.loss_gap_events (S10-aware: in-window reorder
// backfill cancels transient gaps) with ZERO accounting hook delay — the
// max(50ms, 3*ptime) backfill window already lives INSIDE the production
// estimator, so a nonzero s10_accounting_delay_ms would double-delay the
// loss accounting. The control law stays PRE-B; only the estimator wiring is
// aligned to production (the 500ms floor cadence is aligned harness-wide).
HarnessConfig post_a2(HarnessConfig cfg)
{
    cfg.loss_events_from_loss_gap = true; // §3.3 production wiring
    cfg.s10_accounting_delay_ms = 0.0; // S10 window is inside the estimator
    return cfg;
}

// The golden stimulus: 60s clean warmup (T settles 11 -> 5 slots), then 120s
// of per-packet U[0,50]ms delay jitter (proxy "set down delay 0 50").
TEST(PlayoutSimPreBGolden, DelayStepSlowClimbNotConvergedAt120s)
{
    const auto run = ClosedLoopHarness(post_a2(delay_step_scenario(60.0, 120.0))).run();
    ASSERT_EQ(run.per_second.size(), 180u);
    dump_checkpoints(run, { 1, 30, 60, 70, 90, 120, 150, 180 });

    // Warmup: clean floor settled before the step (step-relative t=0).
    EXPECT_EQ(run.at_sec(60).cur_slots, 5u);
    // Desired reacts within seconds (tail window fills), but cur can only
    // climb +1 slot per 2 evals (10s). Step-relative checkpoints:
    //   t=30s  (abs 90):  ~7 slots   (real D: climbing, far from desired)
    //   t=60s  (abs 120): ~10 slots
    //   t=120s (abs 180): ~17 slots = 5 + 12 rises, still NOT at desired.
    EXPECT_GE(run.at_sec(90).cur_slots, 6u);
    EXPECT_LE(run.at_sec(90).cur_slots, 8u);
    EXPECT_GE(run.at_sec(120).cur_slots, 9u);
    EXPECT_LE(run.at_sec(120).cur_slots, 11u);
    EXPECT_GE(run.at_sec(180).cur_slots, 15u);
    EXPECT_LE(run.at_sec(180).cur_slots, 17u);
    // PRE-B defining property: after 120s of jitter the target has NOT
    // reached desired (real C/D: 120s not converged). Post-B must close
    // this gap in ~10s (design §5.2) — this assertion flips then.
    const auto& end = run.at_sec(180);
    EXPECT_GT(end.desired_slots, end.cur_slots);
    EXPECT_GE(end.desired_slots - end.cur_slots, 2u);
    EXPECT_GE(end.desired_slots, 15u); // jitter really demands a deep buffer
    // Monotone climb during the jitter phase (no sawtooth, no fall).
    for (std::size_t s = 61; s <= 180; ++s) {
        EXPECT_GE(run.at_sec(s).cur_slots, run.at_sec(s - 1).cur_slots) << "second " << s;
    }
    // Estimator sees the jitter: tail/stall/gap all elevated (B2 direction).
    EXPECT_GT(end.tail_p99_ms, 10.0);
    EXPECT_GT(end.arrival_gap_p99_ms, 5.0);
    EXPECT_GT(end.stall_events, 0u);
}

TEST(PlayoutSimPreBGolden, RiseCadenceIsExactlyOneSlotPerTwoEvals)
{
    const auto run = ClosedLoopHarness(post_a2(delay_step_scenario(60.0, 120.0))).run();
    dump_checkpoints(run, { 60, 70, 90, 120, 150, 180 });
    // Collect eval indices where cur actually rose.
    std::vector<std::size_t> rises;
    for (std::size_t i = 1; i < run.evals.size(); ++i) {
        if (run.evals[i].cur_slots > run.evals[i - 1].cur_slots) {
            rises.push_back(i);
            EXPECT_EQ(run.evals[i].cur_slots, run.evals[i - 1].cur_slots + 1u);
        }
    }
    ASSERT_GE(rises.size(), 10u);
    // Every rise is exactly 2 evals apart (~10s): the +1 slot/10s law.
    for (std::size_t k = 1; k < rises.size(); ++k) {
        const auto dt = run.evals[rises[k]].t_ns - run.evals[rises[k - 1]].t_ns;
        EXPECT_GE(dt, 9'990'000'000ull) << "rise " << k;
        EXPECT_LE(dt, 10'010'000'000ull) << "rise " << k;
        EXPECT_EQ(rises[k] - rises[k - 1], 2u) << "rise " << k;
    }
    // First rise lands within ~15s of the step (2 evals after desired jumps).
    const auto first_rise_rel = run.evals[rises.front()].t_ns;
    EXPECT_GE(first_rise_rel, 60 * kNsPerSecond);
    EXPECT_LE(first_rise_rel, 76 * kNsPerSecond);
}

TEST(PlayoutSimPreBGolden, LeadAndBlFollowTargetUpwardLateRejectsAccumulate)
{
    const auto run = ClosedLoopHarness(post_a2(delay_step_scenario(60.0, 120.0))).run();
    dump_checkpoints(run, { 60, 120, 180 });
    const auto& before = run.at_sec(60);
    const auto& after = run.at_sec(180);
    // Real C direction: arr2spk (lead/BL) grows with T, 30->40ms class motion.
    EXPECT_GT(after.bl_ewma_ms, before.bl_ewma_ms + 5.0);
    EXPECT_GT(after.lead_ms, before.lead_ms + 5.0);
    // BL tracks the rising setpoint (PI lag bounded, no runaway).
    EXPECT_NEAR(after.bl_ewma_ms, after.cur_ms, 8.0);
    // Real B2 direction: jittered packets arrive behind the playhead -> Late.
    EXPECT_GT(after.late_rejects, 0u);
    EXPECT_GT(after.late_rejects, before.late_rejects);
    // Rate loop stays inside the +/-1% actuator authority.
    EXPECT_GE(after.ratio, 0.99);
    EXPECT_LE(after.ratio, 1.01);
    // No timeline collapse: no OOW self-excitation (C7 must stay dead).
    EXPECT_EQ(after.oow_rejects, 0u);
}

// 1.5c closure on the golden stimulus: with the calibrated arrival noise ON,
// the pre-B slow climb is unchanged (noise p99 ~20us << 0.5ms gate; any 1ms
// bucket flip at the tail quantile cannot change the +1/10s climb dynamics).
TEST(PlayoutSimPreBGolden, NoiseOnDoesNotChangeSlowClimb)
{
    auto cfg = post_a2(delay_step_scenario(60.0, 120.0));
    cfg.noise.enabled = true;
    const auto run = ClosedLoopHarness(cfg).run();
    ASSERT_EQ(run.per_second.size(), 180u);
    dump_checkpoints(run, { 60, 90, 120, 180 });
    EXPECT_EQ(run.at_sec(60).cur_slots, 5u);
    EXPECT_GE(run.at_sec(180).cur_slots, 15u);
    EXPECT_LE(run.at_sec(180).cur_slots, 17u);
    const auto& end = run.at_sec(180);
    EXPECT_GE(end.desired_slots - end.cur_slots, 2u);
    for (std::size_t s = 61; s <= 180; ++s) {
        EXPECT_GE(run.at_sec(s).cur_slots, run.at_sec(s - 1).cur_slots) << "second " << s;
    }
}

// Real E direction: after the jitter is removed the fall is SLOW (floor-driven
// -1 slot/10s). Pre-B contrast: 30s after recovery the target is still high;
// post-B (§5.2) must be at floor +/-1 within 30s — this assertion flips then.
TEST(PlayoutSimPreBGolden, RecoveryFallIsSlowNotThirtySeconds)
{
    const auto run = ClosedLoopHarness(post_a2(delay_step_scenario(60.0, 120.0, 120.0))).run();
    ASSERT_EQ(run.per_second.size(), 300u);
    dump_checkpoints(run, { 180, 190, 210, 240, 270, 300 });
    const auto& peak = run.at_sec(180);
    const auto& plus30 = run.at_sec(210);
    const auto& plus120 = run.at_sec(300);
    EXPECT_GE(peak.cur_slots, 15u);
    // +30s after recovery: still far from the floor (pre-B slow fall).
    EXPECT_GE(plus30.cur_slots, 12u);
    EXPECT_GT(plus30.cur_slots, 6u);
    // +120s: near the floor but the descent took the whole window (E: 40->14ms
    // over ~120s; here ~34ms -> ~12ms over 120s, same -1/10s dynamics).
    EXPECT_LE(plus120.cur_slots, 8u);
    EXPECT_LT(plus120.cur_slots, peak.cur_slots);
    // Desired snaps back to the floor quickly once the tail window drains
    // (the slowness is in the VOTES, not in the estimator).
    EXPECT_EQ(run.at_sec(200).desired_slots, 5u);
    EXPECT_DOUBLE_EQ(run.at_sec(200).stall_peak_ms, 0.0);
    // Monotone non-increasing after the estimator has drained (~190s on).
    for (std::size_t s = 191; s <= 300; ++s) {
        EXPECT_LE(run.at_sec(s).cur_slots, run.at_sec(s - 1).cur_slots) << "second " << s;
    }
}

// Burst loss (pure loss, diff~=0): loss_gap classification, concealment fills
// the holes, and — since P1 C7 removed the loss fast-attack — T does NOT
// ratchet up on loss alone. Characterizes the current loss/delay decoupling.
TEST(PlayoutSimPreBGolden, BurstLossConcealsWithoutTargetRatchet)
{
    const auto run = ClosedLoopHarness(post_a2(burst_loss_scenario(60.0, 60.0, 10, 5000))).run();
    ASSERT_EQ(run.per_second.size(), 120u);
    dump_checkpoints(run, { 60, 70, 90, 120 });
    // 6 bursts x 10 packets = 60 lost, each burst one gap event.
    EXPECT_EQ(run.packets_lost, 60u);
    EXPECT_EQ(run.final.gap_events, 6u);
    EXPECT_EQ(run.final.loss_gap_events, 6u);
    EXPECT_EQ(run.final.loss_gap_packets, 60u);
    EXPECT_EQ(run.final.missing_packets, 60u);
    // Pure loss never trips the stall gate (diff ~= 0, no excess).
    EXPECT_EQ(run.final.stall_events, 0u);
    EXPECT_DOUBLE_EQ(run.final.stall_peak_ms, 0.0);
    // No ratchet: T stays at the clean floor for the whole loss phase.
    for (std::size_t s = 56; s <= 120; ++s) {
        EXPECT_EQ(run.at_sec(s).cur_slots, 5u) << "second " << s;
    }
    // The holes are concealed (PCM fill), not dropped/reanchored. Each 10-slot
    // hole contributes 10 concealed slots, plus up to 1 extra frontier-touch
    // slot when the hole (20ms) outlives the live lead (~10ms): the playhead
    // reaches the frozen frontier mid-pull and the Starved boundary beat
    // conceals one more slot (+336 silence frames). Current production
    // accounting, deterministic for this seed/geometry: 5 bursts x 11 + 1 x 10.
    EXPECT_EQ(run.final.missing_slots, 65u);
    EXPECT_EQ(run.final.fill_slots, 65u);
    EXPECT_EQ(run.final.conceal_loss_slots, 65u);
    EXPECT_GT(run.final.silence_frames, 0u); // Starved hold beats during bursts
    EXPECT_EQ(run.final.drop_events, 0u);
    EXPECT_EQ(run.final.reanchors, 0u);
    EXPECT_EQ(run.final.late_rejects, 0u);
}

// S10 characterization, UPDATED for P2 A2 (backfill window landed in the
// production estimator): zero-loss reorder still shows up in the immediate
// full gap account (§9: gap_events/missing_packets unchanged), but the
// deferred loss account now cancels every in-window backfill (~6ms << 50ms)
// -> loss_gap_events/packets stay 0. Playback loses nothing and T does not
// ratchet. This golden now runs the POST-A2 §3.3 production wiring (post_a2:
// loss_events = loss_gap_events = 0), so the fed loss counter is 0 rather than
// the polluted gap_events. The T trajectory is unchanged: loss_events only
// gates the drift-floor clean window, already pinned at its 400ppm minimum
// (10ms) in this zero-stall run, so loss_clean true-vs-false moves nothing.
TEST(PlayoutSimPreBGolden, ReorderBackfillsLossAccountingButNotPlayback)
{
    const auto run = ClosedLoopHarness(post_a2(reorder_scenario(60.0, 60.0, 7, 6.0))).run();
    ASSERT_EQ(run.per_second.size(), 120u);
    dump_checkpoints(run, { 60, 90, 120 });
    EXPECT_EQ(run.packets_lost, 0u);
    EXPECT_EQ(run.packets_delivered, run.packets_sent);
    // ~30000/7 delayed packets in the reorder phase -> thousands of transient
    // gaps in the immediate full account (unchanged by A2, §9)...
    EXPECT_GT(run.final.reordered, 1000u);
    EXPECT_GT(run.final.gap_events, 1000u);
    // ...but every gap backfills inside the 50ms window -> zero committed loss
    // (pre-A2 defect "loss_gap_events > 1000" is fixed; this is the A2 flip).
    EXPECT_EQ(run.final.loss_gap_events, 0u);
    EXPECT_EQ(run.final.loss_gap_packets, 0u);
    EXPECT_EQ(run.final.stall_events, 0u);
    // Post-A2 §3.3 wiring feeds loss_gap_events (= 0): reorder is not loss.
    // The fed counter flips from the polluted gap_events (>1000) to 0; the T
    // trajectory below is unchanged (loss_events only gates the drift-floor
    // clean window, already at its 400ppm minimum in this zero-stall run).
    EXPECT_EQ(run.final.loss_events_fed, run.final.loss_gap_events);
    EXPECT_EQ(run.final.loss_events_fed, 0u);
    // Playback is untouched: every packet lands inside the window, no holes.
    EXPECT_EQ(run.final.missing_slots, 0u);
    EXPECT_EQ(run.final.fill_slots, 0u);
    EXPECT_EQ(run.final.conceal_loss_slots, 0u);
    EXPECT_EQ(run.final.late_rejects, 0u);
    EXPECT_EQ(run.final.oow_rejects, 0u);
    EXPECT_EQ(run.final.drop_events, 0u);
    EXPECT_EQ(run.final.reanchors, 0u);
    // And no target ratchet from the polluted loss counter.
    for (std::size_t s = 56; s <= 120; ++s) {
        EXPECT_EQ(run.at_sec(s).cur_slots, 5u) << "second " << s;
    }
}

} // namespace
} // namespace aqua::sim