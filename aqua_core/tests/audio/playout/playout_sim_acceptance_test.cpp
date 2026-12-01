// TRAJECTORY ACCEPTANCE — consolidated control-trajectory acceptance
// (TEST-ONLY, report-grade artifact).
//
// Configuration: production wiring (TargetInput.loss_events =
// estimates.loss_gap_events, reorder-backfill window inside the real estimator,
// zero accounting hook delay) + current control law (frames-exact fast attack
// 5ms/s = 25ms/eval cap, independent reserve decaying over a 30s CLEAN window,
// floor-driven fast fall with a 20ms/eval cap). The harness drives the REAL
// production classes bit-identically (playout_sim_harness.h).
//
// FALL CALIBER (do NOT drift):
//   * The floor-driven fall per-eval cap is 20ms. 4ms/s (=20ms/5s) is the CAP
//     UPPER BOUND, NOT the actual fall rate.
//   * The actual clean fall is rate-limited by fall_target = max(desired,
//     floor + reserve): the attack-bought reserve decays linearly over a 30s
//     clean window (6 evals), so the observed clean fall takes ~25s.
//   * "干净 30s" is measured FROM THE CLEAN WINDOW START (estimator
//     drained: stall_peak==0 && desired==floor, ~10s after the stimulus edge),
//     NOT from the stimulus edge. A dirty window does not decay the reserve.
//
// Two tests:
//   1. DelayStepTrajectoryMeetsTargets — consolidated acceptance artifact for the
//      three criteria with settled calibers (0->50ms climb <=10s ±1 slot;
//      clean-anchored 30s fall to floor±1 with reserve->0, no ratchet;
//      loss never ratchets T / fall is clean-gated and monotone). Same
//      direction as the PlayoutSimControlGolden suite,集中 as ONE auditable
//      acceptance run with a full trajectory dump.
//   2. ClimbConcealMissPerMinuteCharacterization — 爬升期 "conceal-miss <=1 次/分钟（预算）".
//      MEASUREMENT FIRST: the observed rate under the U[0,50] stimulus EXCEEDS
//      the budget by orders of magnitude (see the dump). This test is left as a
//      CHARACTERIZATION (prints the measured rates, no always-false hard
//      assert, budget NOT relaxed).
//      Root cause is the documented estimator-span under-coverage
//      (tail/gap histograms built
//      from the in-order subset underestimate the true U[0,50] span, so
//      desired ~18-19 slots = 36-38ms < 50ms -> late packets -> holes);
//      the control dynamics do not claim to fix estimator coverage.

#include "playout_sim_harness.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>

namespace aqua::sim {
namespace {

// Harness default geometry: F=96 @48k -> 2ms/slot.
    constexpr double kPacketMs = 2.0;

// Production wiring, mirrors the golden helper:
// loss_events = estimates.loss_gap_events (backfill-aware) with ZERO accounting
// hook delay — the max(50ms, 3*ptime) backfill window already lives INSIDE the
// production estimator; a nonzero hook delay would double-delay the account.
    HarnessConfig loss_wiring_config(HarnessConfig cfg)
    {
        cfg.loss_events_from_loss_gap = true; // production wiring
        cfg.loss_accounting_delay_ms = 0.0; // backfill window is inside the estimator
        return cfg;
    }

// Report-grade checkpoint dump: control trajectory + conceal/miss counters.
    void dump_checkpoints(const SimRun& run, std::initializer_list<std::size_t> seconds)
    {
        for (const auto s : seconds) {
            if (s > run.per_second.size()) {
                continue;
            }
            const auto& x = run.at_sec(s);
            std::printf("[acceptance t=%3zus] cur=%2u (%4.1fms) desired=%2u (%4.1fms) "
                        "tail=%5.1f stall=%5.1f gap99=%4.1f floor=%4.1f dfloor=%4.1f "
                        "reserve=%4.1f lead=%5.1f bl=%5.1f | late=%llu miss=%llu "
                        "fill=%llu sil=%llu drop=%llu\n",
                s, x.cur_slots, x.cur_ms, x.desired_slots, x.desired_ms,
                x.tail_p99_ms, x.stall_peak_ms, x.arrival_gap_p99_ms,
                x.geometric_floor_ms, x.drift_floor_ms, x.reserve_ms,
                x.lead_ms, x.bl_ewma_ms,
                static_cast<unsigned long long>(x.late_rejects),
                static_cast<unsigned long long>(x.missing_slots),
                static_cast<unsigned long long>(x.fill_slots),
                static_cast<unsigned long long>(x.silence_frames),
                static_cast<unsigned long long>(x.drop_events));
        }
    }

    [[nodiscard]] std::uint32_t floor_slots_of(const SimSnapshot& x)
    {
        return static_cast<std::uint32_t>(std::llround(x.geometric_floor_ms / kPacketMs));
    }

// ---------------------------------------------------------------------------
// TEST 1 — consolidated trajectory acceptance (three settled criteria).
// ---------------------------------------------------------------------------
    TEST(PlayoutSimAcceptance, DelayStepTrajectoryMeetsTargets)
    {
    // Stimulus: 60s clean warmup, 120s per-packet U[0,50]ms delay jitter
    // (proxy "set down delay 0 50" semantics — NOT a constant OWD shift, which
    // produces no sustained desired under the jitter-driven law), 120s clean
    // recovery. Production wiring + current control law.
        const auto run = ClosedLoopHarness(loss_wiring_config(delay_step_scenario(60.0, 120.0, 120.0))).run();
        ASSERT_EQ(run.per_second.size(), 300u);
        std::printf("== consolidated control trajectory (production wiring) ==\n");
        dump_checkpoints(run, { 1, 30, 60, 65, 70, 75, 80, 90, 120, 150, 180, 185, 190, 195, 200, 205, 210, 215, 220, 240, 270, 300 });

    // T_max = cap(55) − ceil(20ms / 2ms ptime) = 55 − 10 = 45 slots.
    // （历史上这里写的是 cap×2/3 = 36，那是**起步** target 的上限，不是运行期上限。）
        constexpr std::uint32_t max_target_slots = 55u - 10u;

    // ---- Criterion 1 (climb): 0->50ms climb, cur enters desired±1 slot
    // within ceil(gap_ms/25ms)*5s = 10s (frames-exact, ptime independent).
    // Step at t60 -> converged by t70. ±1 slot absorbs derived display
    // quantization only (target_slots = ceil(frames/F)), not eval count.
        EXPECT_EQ(run.at_sec(60).cur_slots, 5u); // warmup settled at the clean floor
        std::size_t converged_sec = 0;
        for (std::size_t s = 61; s <= 70; ++s) {
            const auto& x = run.at_sec(s);
            if (x.cur_slots <= x.desired_slots + 1u && x.cur_slots + 1u >= x.desired_slots) {
                converged_sec = s;
                break;
            }
        }
        ASSERT_NE(converged_sec, 0u) << "climb must enter desired±1 within 10s of the step";
        std::printf("[acceptance] criterion1 climb: converged at t=%zus (step t60, %zus <= 10s)\n",
            converged_sec, converged_sec - 60);
        EXPECT_LE(converged_sec, 70u);
        const auto& t70 = run.at_sec(70);
        EXPECT_LE(t70.cur_slots, t70.desired_slots + 1u);
        EXPECT_GE(t70.cur_slots + 1u, t70.desired_slots);
        EXPECT_GE(run.at_sec(180).desired_slots, 15u); // jitter really demands a deep buffer
    // Monotone climb while the window is dirty: fall is CLEAN-GATED,
    // so T never falls during the jitter phase (no sawtooth).
        for (std::size_t s = 61; s <= 180; ++s) {
            EXPECT_GE(run.at_sec(s).cur_slots, run.at_sec(s - 1).cur_slots) << "second " << s;
        }

    // ---- Criterion 2 (clean fall): clean 30s fall, measured FROM THE
    // CLEAN WINDOW START. Dynamic anchor = first second after the stimulus
    // edge where the estimator has drained (stall_peak==0) AND desired has
    // snapped to the geometric floor. The reserve's 30s linear decay (6 evals)
    // starts here; the actual fall is reserve-rate-limited (~25s observed),
    // NOT 4ms/s (that is the 20ms/eval cap upper bound, rarely binding).
        std::size_t clean_sec = 0;
        for (std::size_t s = 181; s <= 240; ++s) {
            const auto& x = run.at_sec(s);
            if (x.stall_peak_ms == 0.0 && x.desired_slots == floor_slots_of(x)) {
                clean_sec = s;
                break;
            }
        }
        ASSERT_NE(clean_sec, 0u) << "estimator drains and desired snaps to floor after recovery";
        const auto floor_slots = floor_slots_of(run.at_sec(clean_sec));
        std::printf("[acceptance] criterion2 clean anchor: t=%zus (stimulus edge t180, drain +%zus), floor=%u slots\n",
            clean_sec, clean_sec - 180, floor_slots);
    // Measured fall completion: first second at/after the anchor with cur <= floor+1.
        std::size_t fall_done_sec = 0;
        for (std::size_t s = clean_sec; s <= clean_sec + 30; ++s) {
            if (run.at_sec(s).cur_slots <= floor_slots + 1u) {
                fall_done_sec = s;
                break;
            }
        }
        ASSERT_NE(fall_done_sec, 0u) << "clean fall must reach floor+1 within 30s of the clean anchor";
        std::printf("[acceptance] criterion2 fall: floor+1 reached at t=%zus = clean anchor +%zus "
                    "(reserve-limited ~25s, NOT the 4ms/s cap)\n",
            fall_done_sec, fall_done_sec - clean_sec);
        EXPECT_LE(fall_done_sec - clean_sec, 30u);
    // Hard gate: at clean anchor + 30s, cur is back at floor±1.
        const auto& at_clean30 = run.at_sec(clean_sec + 30);
        EXPECT_LE(at_clean30.cur_slots, floor_slots + 1u);
        EXPECT_GE(at_clean30.cur_slots + 1u, floor_slots);
    // Reserve: attack bought a cushion; it decays to 0 over the
    // clean window — NO permanent ratchet. Peak > 0, zero by anchor+30 and
    // at stimulus edge + 120s.
        double reserve_peak = 0.0;
        for (const auto& x : run.per_second) {
            reserve_peak = std::max(reserve_peak, x.reserve_ms);
        }
        std::printf("[acceptance] criterion2 reserve: peak=%.1fms, anchor+30=%.1fms, t300=%.1fms\n",
            reserve_peak, at_clean30.reserve_ms, run.at_sec(300).reserve_ms);
        EXPECT_GT(reserve_peak, 0.0) << "fast attack bought a reserve cushion";
        EXPECT_DOUBLE_EQ(at_clean30.reserve_ms, 0.0) << "reserve fully decayed 30s into the clean window";
        EXPECT_DOUBLE_EQ(run.at_sec(300).reserve_ms, 0.0) << "no permanent reserve ratchet at +120s";

    // ---- Criterion 3: no ratchet anywhere. Fall is
    // clean-gated and monotone once the estimator has drained; T stays bounded
    // by T_max for the WHOLE run; no OOW self-excitation.
        for (std::size_t s = clean_sec + 1; s <= 300; ++s) {
            EXPECT_LE(run.at_sec(s).cur_slots, run.at_sec(s - 1).cur_slots) << "second " << s;
        }
        EXPECT_LE(run.at_sec(300).cur_slots, floor_slots + 1u);
        EXPECT_LT(run.at_sec(300).cur_slots, run.at_sec(180).cur_slots);
        for (std::size_t s = 1; s <= 300; ++s) {
            EXPECT_LE(run.at_sec(s).cur_slots, max_target_slots) << "second " << s;
        }
        EXPECT_EQ(run.final.oow_rejects, 0u); // no OOW self-excitation

    // ---- Criterion 3, loss leg ("loss 段 T 不升"): pure burst loss
    // never drives rise (loss_events only gates the clean window) and never
    // trips the stall gate (diff ~= 0). T stays at the floor;
    // holes are concealed, not dropped/reanchored.
        const auto loss_run = ClosedLoopHarness(loss_wiring_config(burst_loss_scenario(60.0, 60.0, 10, 5000))).run();
        ASSERT_EQ(loss_run.per_second.size(), 120u);
        std::printf("== loss leg (burst 10/5000, production wiring) ==\n");
        dump_checkpoints(loss_run, { 60, 70, 90, 120 });
        EXPECT_EQ(loss_run.packets_lost, 60u);
        EXPECT_EQ(loss_run.final.loss_gap_events, 6u);
        EXPECT_EQ(loss_run.final.stall_events, 0u);
        EXPECT_DOUBLE_EQ(loss_run.final.stall_peak_ms, 0.0);
        for (std::size_t s = 56; s <= 120; ++s) {
            EXPECT_EQ(loss_run.at_sec(s).cur_slots, 5u) << "loss second " << s; // T does NOT rise on loss
        }
    // Re-baselined 65→63: u64 continuous rate authority pinned to ±300ppm
    // (inaudible) shifts frontier-touch conceal beats by 2 slots. Invariants
    // unchanged — loss concealed, T no ratchet, zero drop/reanchor.
        EXPECT_EQ(loss_run.final.missing_slots, 63u);
        EXPECT_EQ(loss_run.final.fill_slots, 63u);
        EXPECT_EQ(loss_run.final.conceal_loss_slots, 63u);
        EXPECT_EQ(loss_run.final.drop_events, 0u);
        EXPECT_EQ(loss_run.final.reanchors, 0u);
        EXPECT_DOUBLE_EQ(loss_run.final.reserve_ms, 0.0); // loss buys no reserve
    }

// ---------------------------------------------------------------------------
// TEST 2 — 爬升期 "conceal-miss <=1 次/分钟（预算）".
//
// MISS CALIBER (source-anchored, defensible per-minute accounting):
//   * FACT counter = SimSnapshot.missing_slots = sum of per-pull
//     StorePlaybackResult.missing_slots (playout_controller.cpp:1529/1533/
//     1538/1642): slots with no packet at the playhead when it passed. In a
//     PCM session every such slot is concealed by repeat-last-slot+fade fill
//     (fill_slots ⊆ missing_slots, :1537-1540/:1611-1613) — hence
//     "conceal-miss". Production publishes EXACTLY this counter as the "miss"
//     diagnostic (snapshot_view.cpp:415 .rate("miss", po.missing_slots)),
//     so this is the same caliber as the real-machine baseline logs.
//   * BUDGET unit "次" = one audible concealment EVENT = one contiguous hole
//     episode. Under the U[0,50] independent per-packet draws each late
//     packet creates one isolated 1-slot (2ms) hole, so episode count ≈
//     Δlate_rejects ≈ Δmissing_slots (empirically fill ≈ late + a few
//     frontier-touch slots). The harness exposes cumulative counters at 1Hz
//     only (per-pull episode segmentation is not observable without changing
//     the harness, which the acceptance harness forbids), so we report THREE per-minute
//     measures that bracket the event rate:
//       - miss slots/min  = Δmissing_slots/min  (UPPER bound on episodes/min,
//         every episode touches >=1 slot; also the production miss caliber);
//       - late rejects/min = Δlate_rejects/min  (≈ episode rate for scattered
//         single-slot holes);
//       - miss-active seconds/min = seconds with Δmissing_slots>0 (coarse
//         proxy: >=1 episode per active second; boundary-spanning episodes
//         may double-count, multiple episodes within a second collapse).
//     silence_frames (Starved/no-content silence) is reported separately as
//     the hard-silence measure, distinct from PCM fill concealment.
//
// VERDICT (measured, deterministic seed 42): the budget is EXCEEDED by orders
// of magnitude in EVERY jitter minute under ALL THREE measures (first minute
// ~3.1e3 slots/min, second minute ~1.5e2 slots/min; even the quietest minute
// is >>1/min). This test therefore stays a
// CHARACTERIZATION: it prints the measured rates and pins only sanity anchors
// (stimulus produces misses; fill ⊆ miss; clean recovery adds ZERO misses).
// There is deliberately NO <=1/min assertion here (it would be always-false)
// and the budget has NOT been relaxed. The acceptance verdict remains open.
// Root cause = estimator-span under-coverage,
// outside the control-dynamics scope.
// ---------------------------------------------------------------------------
    TEST(PlayoutSimAcceptance, ClimbConcealMissPerMinuteCharacterization)
    {
        const auto run = ClosedLoopHarness(loss_wiring_config(delay_step_scenario(60.0, 120.0, 120.0))).run();
        ASSERT_EQ(run.per_second.size(), 300u);

        std::printf("== climb-phase conceal-miss characterization (budget <=1/min, NOT asserted) ==\n");
        std::printf("[acceptance] caliber: miss=missing_slots (production 'miss' diagnostic, snapshot_view.cpp:415); "
                    "event≈late_reject (isolated 2ms hole); active-sec=coarse episode proxy\n");

    // Per-second climb dump (t60..90): cumulative counters + per-second deltas.
        std::printf("[acceptance] per-second climb (t60 step -> t90 settled):\n");
        for (std::size_t s = 60; s <= 90; ++s) {
            const auto& x = run.at_sec(s);
            const auto& p = run.at_sec(s - 1);
            std::printf("[acceptance t=%3zus] cur=%2u miss=%llu(+%llu) fill=%llu(+%llu) "
                        "late=%llu(+%llu) sil=%llu(+%llu)\n",
                s, x.cur_slots,
                static_cast<unsigned long long>(x.missing_slots),
                static_cast<unsigned long long>(x.missing_slots - p.missing_slots),
                static_cast<unsigned long long>(x.fill_slots),
                static_cast<unsigned long long>(x.fill_slots - p.fill_slots),
                static_cast<unsigned long long>(x.late_rejects),
                static_cast<unsigned long long>(x.late_rejects - p.late_rejects),
                static_cast<unsigned long long>(x.silence_frames),
                static_cast<unsigned long long>(x.silence_frames - p.silence_frames));
        }

    // Per-minute accounting over the jitter phase (t60..180) + the 10s climb
    // window + the clean recovery tail (t180..300).
        struct Window {
            const char* name;
            std::size_t begin; // snapshot second at window start (state BEFORE begin)
            std::size_t end; // snapshot second at window end
        };
        const Window windows[] = {
            { "climb 10s [60,70)", 60, 70 },
            { "jitter minute1 [60,120)", 60, 120 },
            { "jitter minute2 [120,180)", 120, 180 },
            { "recovery [180,300)", 180, 300 },
        };
        double worst_slots_per_min = 0.0;
        for (const auto& w : windows) {
            const auto& a = run.at_sec(w.begin);
            const auto& b = run.at_sec(w.end);
            const auto d_miss = b.missing_slots - a.missing_slots;
            const auto d_fill = b.fill_slots - a.fill_slots;
            const auto d_late = b.late_rejects - a.late_rejects;
            const auto d_sil = b.silence_frames - a.silence_frames;
            std::size_t active_sec = 0;
            for (std::size_t s = w.begin + 1; s <= w.end; ++s) {
                if (run.at_sec(s).missing_slots > run.at_sec(s - 1).missing_slots) {
                    ++active_sec;
                }
            }
            const double minutes = static_cast<double>(w.end - w.begin) / 60.0;
            const double slots_per_min = static_cast<double>(d_miss) / minutes;
            const double late_per_min = static_cast<double>(d_late) / minutes;
            const double active_per_min = static_cast<double>(active_sec) / minutes;
            std::printf("[acceptance] %-26s dmiss=%5llu dfill=%5llu dlate=%5llu dsil=%6llu "
                        "active_sec=%3zu | miss/min=%8.1f late/min=%8.1f active/min=%5.1f "
                        "(budget <=1/min)\n",
                w.name,
                static_cast<unsigned long long>(d_miss),
                static_cast<unsigned long long>(d_fill),
                static_cast<unsigned long long>(d_late),
                static_cast<unsigned long long>(d_sil),
                active_sec, slots_per_min, late_per_min, active_per_min);
            if (w.begin < 180) { // jitter-phase minutes only (recovery is clean)
                worst_slots_per_min = std::max(worst_slots_per_min, slots_per_min);
            }
        // Sanity anchors (NOT the budget): counters monotone, fill ⊆ miss.
            EXPECT_GE(b.missing_slots, a.missing_slots);
            EXPECT_GE(b.fill_slots, a.fill_slots);
            EXPECT_GE(b.late_rejects, a.late_rejects);
            EXPECT_LE(d_fill, d_miss);
            if (w.begin >= 180) {
            // Clean-gated fall produces ZERO new misses (characterization fact
            // supporting clean-gated fall, not a relaxation of the climb budget).
                EXPECT_EQ(d_miss, 0u) << "clean recovery must not add conceal-miss";
                EXPECT_EQ(d_late, 0u);
            }
        }

    // Whole-run sanity: the stimulus really produces conceal-miss (otherwise
    // the characterization would be vacuous), and PCM fill covers the holes.
        EXPECT_GT(run.final.missing_slots, 0u);
        EXPECT_GT(run.final.late_rejects, 0u);
        EXPECT_LE(run.final.fill_slots, run.final.missing_slots);
    // Re-baselined 2→8: with u64 continuous rate authority pinned to ±300ppm
    // (inaudible), the rate loop can no longer drain the buffer fast on target
    // falls, so the discrete DropToTarget path takes over (the intended
    // "target goes discrete, rate only handles drift" separation). OOW stays 0
    // and clean recovery adds zero miss — no self-excitation, no budget relaxation.
        EXPECT_EQ(run.final.drop_events, 8u); // discrete falls dominate under inaudible rate authority
        EXPECT_EQ(run.final.oow_rejects, 0u); // no OOW self-excitation

        std::printf("[acceptance] VERDICT: climb-phase budget <=1 conceal-miss/min is EXCEEDED "
                    "(worst jitter minute %.1f miss-slots/min ≈ %.0fx budget; even the quietest "
                    "jitter minute is >>1/min under all three measures). Characterization only — "
                    "NO budget assertion pinned, budget NOT relaxed. Verdict remains open. "
                    "Root cause: estimator-span under-coverage, not control dynamics.\n",
            worst_slots_per_min, worst_slots_per_min);
    }

} // namespace
} // namespace aqua::sim