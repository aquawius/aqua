// CONTROL GOLDEN TRAJECTORY — production reference for the current control law
// (TEST-ONLY).
//
// These goldens were the legacy slow-climb characterization baseline. The
// frames-exact control law has landed: fast attack 5ms/s (25ms/eval
// cap), independent reserve decaying over a 30s clean window, and floor-driven
// fast fall (20ms/eval cap, effective 4ms/s). The four trajectory goldens below
// were FLIPPED faithfully from the legacy "before" dumps to the current
// "after" dumps (each flip reason is documented inline). The three
// loss/reorder/lead goldens are direction anchors that stay GREEN unchanged
// (the current law preserves loss-decoupling, no ratchet, no OOW
// self-excitation) — verified, not flipped.
//
// Before/after reference (U[0,50] per-packet jitter stimulus, 2ms ptime):
//   DelayStep  t180: legacy cur=16 desired=18 (gap 2, NOT converged after 120s)
//                -> current cur=19 desired=18 (converged within ~10s of the step).
//   RiseCadence    : legacy +1 slot / 2 evals (10s), >=10 rises over 120s
//                -> current multi-slot fast attack, <=25ms/eval, converged ~10s.
//   RecoveryFall t210 (+30s): legacy cur=15 (slow -1/10s, far from floor)
//                -> current cur=5 (floor, reserve-gated fast fall within 30s).
//   NoiseOn        : legacy slow climb 15..17 -> current fast climb converged 19.
//
// Reference caliber: every golden run uses the
// production wiring via loss_wiring_config() — TargetInput.loss_events =
// estimates.loss_gap_events (backfill-aware) with zero accounting hook delay —
// and the harness floor sync runs at the production 500ms poll_control cadence.
//
// Real-machine direction anchors:
//   * arr2spk grows with T; cur drives to desired (fast, not +1/10s);
//   * fall to floor after jitter removal (<=30s, not ~120s);
//   * delay050 late rejects accumulate, tail/stall/gap_p99 all elevated.
// The virtual harness reproduces the same DYNAMICS; absolute desired differs
// because the proxy's per-packet U[0,50] draw is modeled exactly (independent
// draws), which is the documented stimulus semantics, not a constant OWD step.

#include "playout_sim_harness.h"

#include <gtest/gtest.h>

#include <bit>
#include <cstdint>
#include <cstdio>
#include <string_view>
#include <utility>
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
                        "reserve=%4.1f lead=%5.1fms bl=%5.1fms late=%llu fill=%llu drop=%llu\n",
                s, x.cur_slots, x.cur_ms, x.desired_slots, x.desired_ms,
                x.tail_p99_ms, x.stall_peak_ms, x.arrival_gap_p99_ms,
                x.geometric_floor_ms, x.drift_floor_ms, x.reserve_ms,
                x.lead_ms, x.bl_ewma_ms,
                static_cast<unsigned long long>(x.late_rejects),
                static_cast<unsigned long long>(x.fill_slots),
                static_cast<unsigned long long>(x.drop_events));
        }
    }

// Production wiring for the golden reference.
// loss_events = estimates.loss_gap_events (backfill-aware: in-window reorder
// backfill cancels transient gaps) with ZERO accounting hook delay — the
// max(50ms, 3*ptime) backfill window already lives INSIDE the production
// estimator, so a nonzero loss_accounting_delay_ms would double-delay the
// loss accounting. The reference law is the current frames-exact
// fast-attack/fast-fall control law.
    HarnessConfig loss_wiring_config(HarnessConfig cfg)
    {
        cfg.loss_events_from_loss_gap = true; // production wiring
        cfg.loss_accounting_delay_ms = 0.0; // backfill window is inside the estimator
        return cfg;
    }

// FLIP (DelayStepSlowClimbNotConvergedAt120s). The golden stimulus:
// 60s clean warmup (T settles 11 -> 5 slots), then 120s of per-packet U[0,50]ms
// delay jitter. The legacy law climbed +1 slot/10s and was STILL 2 slots below
// desired at 120s (real C/D "120s not converged"). The current law (fast
// attack 5ms/s, frames-exact): cur closes the gap within ~10s of the step and
// tracks desired thereafter. Before t180 cur=16/desired=18 -> after cur=19/desired=18.
    TEST(PlayoutSimControlGolden, DelayStepFastClimbConvergesWithin10s)
    {
        const auto run = ClosedLoopHarness(loss_wiring_config(delay_step_scenario(60.0, 120.0))).run();
        ASSERT_EQ(run.per_second.size(), 180u);
        dump_checkpoints(run, { 1, 30, 60, 65, 70, 75, 80, 90, 120, 150, 180 });

    // Warmup: clean floor settled before the step (step-relative t=0).
        EXPECT_EQ(run.at_sec(60).cur_slots, 5u);
    // Current fast attack: within 10s of the step (abs t=70) cur has already
    // jumped most of the way to desired (the legacy law was still ~6 slots here).
        const auto& t70 = run.at_sec(70);
        EXPECT_GE(t70.cur_slots, 12u) << "fast attack: >=7 slots climbed in 10s (legacy +1)";
        EXPECT_LE(t70.cur_slots, t70.desired_slots + 1u) << "within ±1 slot of desired by 10s";
    // Converged (±1 slot) well before the 120s window ends — the flip:
    // the legacy golden asserted desired-cur >= 2 at 180s; the current golden
    // asserts the gap is closed.
        const auto& t90 = run.at_sec(90);
        EXPECT_LE(t90.cur_slots, t90.desired_slots + 1u);
        EXPECT_GE(t90.cur_slots + 1u, t90.desired_slots);
        const auto& end = run.at_sec(180);
        EXPECT_GE(end.desired_slots, 15u); // jitter really demands a deep buffer
    // Current-law defining property: cur tracks desired (gap <= 1 slot), NOT
    // the legacy persistent >=2 slot deficit. (cur may sit 1 slot above desired when
    // desired dips and the jitter-driven anti-sawtooth slow release holds T.)
        EXPECT_LE(end.cur_slots, end.desired_slots + 1u);
        EXPECT_GE(end.cur_slots + 1u, end.desired_slots);
    // Monotone climb during the jitter phase (no sawtooth, no fall while the
    // window is dirty — fall is clean-gated).
        for (std::size_t s = 61; s <= 180; ++s) {
            EXPECT_GE(run.at_sec(s).cur_slots, run.at_sec(s - 1).cur_slots) << "second " << s;
        }
    // Estimator sees the jitter: tail/stall/gap all elevated (B2 direction).
        EXPECT_GT(end.tail_p99_ms, 10.0);
        EXPECT_GT(end.arrival_gap_p99_ms, 5.0);
        EXPECT_GT(end.stall_events, 0u);
    }

// FLIP (RiseCadenceIsExactlyOneSlotPerTwoEvals). The legacy golden pinned
// the +1 slot / 2 evals (10s) slew-rate limiter (>=10 rises spread over 120s).
// The current law replaces it with frames-exact fast attack: each 5s
// eval rises by
// min(gap_frames, 25ms*rate/1000) — multi-slot at 2ms ptime, capped at 25ms
// (<=13 slots ±1 quantization), converging in ~2 evals per 50ms of gap.
    TEST(PlayoutSimControlGolden, RiseCadenceIsFastAttackFramesExact)
    {
        const auto run = ClosedLoopHarness(loss_wiring_config(delay_step_scenario(60.0, 120.0))).run();
        dump_checkpoints(run, { 60, 65, 70, 75, 80, 90, 120, 180 });
    // Collect eval indices where cur actually rose.
        std::vector<std::size_t> rises;
        bool saw_multi_slot_rise = false;
        for (std::size_t i = 1; i < run.evals.size(); ++i) {
            if (run.evals[i].cur_slots > run.evals[i - 1].cur_slots) {
                rises.push_back(i);
                const auto delta = run.evals[i].cur_slots - run.evals[i - 1].cur_slots;
            // 25ms/eval cap at 2ms ptime = 12.5 slots -> <=13 with ±1 derived
            // quantization tolerance. Frames-exact, NOT whole-slot +1.
                EXPECT_LE(delta, 13u) << "rise " << i << " exceeds 25ms/eval attack cap";
                if (delta > 1u) {
                    saw_multi_slot_rise = true;
                }
            }
        }
        ASSERT_GE(rises.size(), 2u);
        EXPECT_TRUE(saw_multi_slot_rise) << "fast attack signature: multi-slot rise (legacy was +1)";
    // Rises are concentrated in the first ~30s of the step (fast convergence),
    // NOT spread across the whole 120s jitter window as the legacy +1/10s law.
        const auto first_rise_rel = run.evals[rises.front()].t_ns;
        const auto last_rise_rel = run.evals[rises.back()].t_ns;
        EXPECT_GE(first_rise_rel, 60 * kNsPerSecond);
        EXPECT_LE(first_rise_rel, 72 * kNsPerSecond) << "first rise within ~12s of the step";
        EXPECT_LE(last_rise_rel - first_rise_rel, 40 * kNsPerSecond)
            << "climb completes in ~tens of seconds, not 120s";
    // Consecutive evals (5s) during the active climb, not the legacy 10s cadence.
        bool saw_consecutive_eval_rise = false;
        for (std::size_t k = 1; k < rises.size(); ++k) {
            if (rises[k] - rises[k - 1] == 1u) {
                saw_consecutive_eval_rise = true;
            }
        }
        EXPECT_TRUE(saw_consecutive_eval_rise) << "fast attack rises on consecutive 5s evals";
    }

// DIRECTION ANCHOR — stays GREEN unchanged (verified, not flipped).
// Real-machine direction: arr2spk (lead/BL) grows with T; late rejects accumulate;
// rate loop bounded; no OOW self-excitation. The current law reaches desired
// faster, so lead/BL grow even more — the directional assertions still hold.
    TEST(PlayoutSimControlGolden, LeadAndBlFollowTargetUpwardLateRejectsAccumulate)
    {
        const auto run = ClosedLoopHarness(loss_wiring_config(delay_step_scenario(60.0, 120.0))).run();
        dump_checkpoints(run, { 60, 120, 180 });
        const auto& before = run.at_sec(60);
        const auto& after = run.at_sec(180);
    // Real-machine direction: arr2spk (lead/BL) grows with T, 30->40ms class motion.
        EXPECT_GT(after.bl_ewma_ms, before.bl_ewma_ms + 5.0);
        EXPECT_GT(after.lead_ms, before.lead_ms + 5.0);
    // BL tracks the rising setpoint (PI lag bounded, no runaway).
        EXPECT_NEAR(after.bl_ewma_ms, after.cur_ms, 8.0);
    // Real-machine direction: jittered packets arrive behind the playhead -> Late.
        EXPECT_GT(after.late_rejects, 0u);
        EXPECT_GT(after.late_rejects, before.late_rejects);
    // Rate loop stays inside the +/-1% actuator authority.
        EXPECT_GE(after.ratio, 0.99);
        EXPECT_LE(after.ratio, 1.01);
    // No timeline collapse: no OOW self-excitation (must stay absent).
        EXPECT_EQ(after.oow_rejects, 0u);
    }

// FLIP (NoiseOnDoesNotChangeSlowClimb). Closure on the golden stimulus:
// with the calibrated arrival noise ON, the climb dynamics are unchanged. The
// legacy golden asserted the slow climb (15..17 at 180s, gap >=2). The current
// fast attack converges identically with noise ON (noise p99 ~20us << 0.5ms
// gate; a few extra late drops, but the control trajectory is unchanged).
    TEST(PlayoutSimControlGolden, NoiseOnDoesNotChangeFastClimb)
    {
        auto cfg = loss_wiring_config(delay_step_scenario(60.0, 120.0));
        cfg.noise.enabled = true;
        const auto run = ClosedLoopHarness(cfg).run();
        ASSERT_EQ(run.per_second.size(), 180u);
        dump_checkpoints(run, { 60, 90, 120, 180 });
        EXPECT_EQ(run.at_sec(60).cur_slots, 5u);
    // Fast climb converges with noise ON, same as the noiseless golden.
        const auto& t90 = run.at_sec(90);
        EXPECT_LE(t90.cur_slots, t90.desired_slots + 1u);
        EXPECT_GE(t90.cur_slots + 1u, t90.desired_slots);
        const auto& end = run.at_sec(180);
        EXPECT_GE(end.cur_slots, 15u);
        EXPECT_LE(end.cur_slots, end.desired_slots + 1u);
        EXPECT_GE(end.cur_slots + 1u, end.desired_slots);
        for (std::size_t s = 61; s <= 180; ++s) {
            EXPECT_GE(run.at_sec(s).cur_slots, run.at_sec(s - 1).cur_slots) << "second " << s;
        }
    }

// FLIP (RecoveryFallIsSlowNotThirtySeconds). Real-machine direction: after the
// jitter is removed the target falls back to the floor. The legacy law was
// floor-driven -1 slot/10s, so +30s after recovery cur was still ~15 slots
// (far from floor) and the descent took the whole ~120s window. The current
// law (fast fall 20ms/eval cap + reserve decaying over a 30s CLEAN
// window): cur tracks floor+reserve and returns to floor±1 within 30s of the
// CLEAN window starting. The clean window begins once the estimator drains
// (tail/stall -> 0, ~10s after the stimulus step at t180), so "干净 30s
// 回落" is measured from that clean anchor, not from the stimulus edge. Before
// t210 cur=15 (legacy) -> the current fall is reserve-gated: cur=7 at t210
// (~20s clean), floor by ~t220 (30s clean).
    TEST(PlayoutSimControlGolden, RecoveryFallFastToFloorWithin30s)
    {
        const auto run = ClosedLoopHarness(loss_wiring_config(delay_step_scenario(60.0, 120.0, 120.0))).run();
        ASSERT_EQ(run.per_second.size(), 300u);
        dump_checkpoints(run, { 180, 185, 190, 195, 200, 205, 210, 215, 220, 240, 270, 300 });
        const auto& peak = run.at_sec(180);
        const auto& plus120 = run.at_sec(300);
        EXPECT_GE(peak.cur_slots, 15u);
    // Clean-window anchor: first second after the stimulus step where the
    // estimator has drained (stall_peak==0) and desired has snapped to the floor
    // (5 slots = 10ms). The reserve's 30s clean decay is measured from here.
        std::size_t clean_sec = 0;
        for (std::size_t s = 181; s <= 210; ++s) {
            if (run.at_sec(s).stall_peak_ms == 0.0 && run.at_sec(s).desired_slots == 5u) {
                clean_sec = s;
                break;
            }
        }
        ASSERT_NE(clean_sec, 0u) << "estimator drains and desired snaps to floor after recovery";
    // Within 30s of the CLEAN window, cur T is back at floor±1 (floor=5).
        const auto& at_clean30 = run.at_sec(clean_sec + 30);
        EXPECT_LE(at_clean30.cur_slots, 6u) << "clean 30s fall reaches floor+1";
        EXPECT_GE(at_clean30.cur_slots, 4u) << "does not undershoot floor-1";
    // +120s: pinned at the floor (no sawtooth, no ratchet).
        EXPECT_LE(plus120.cur_slots, 6u);
        EXPECT_LT(plus120.cur_slots, peak.cur_slots);
        EXPECT_EQ(run.at_sec(200).desired_slots, 5u);
        EXPECT_DOUBLE_EQ(run.at_sec(200).stall_peak_ms, 0.0);
    // Reserve: the attack bought a cushion above the floor at peak;
    // it decays to 0 over the clean recovery window — NO permanent ratchet.
        EXPECT_GT(peak.reserve_ms, 0.0) << "fast attack bought a reserve cushion at peak";
        EXPECT_DOUBLE_EQ(plus120.reserve_ms, 0.0) << "reserve fully decayed after 30s clean (no ratchet)";
    // Monotone non-increasing after the estimator has drained (~190s on).
        for (std::size_t s = 191; s <= 300; ++s) {
            EXPECT_LE(run.at_sec(s).cur_slots, run.at_sec(s - 1).cur_slots) << "second " << s;
        }
    }

// DIRECTION ANCHOR — stays GREEN unchanged (verified, not flipped).
// Burst loss (pure loss, diff~=0): loss_gap classification, concealment fills
// the holes, and — since the loss fast-attack was removed — T does NOT
// ratchet up on loss alone. The current law preserves this: loss_events never
// drives rise and fall is clean-gated, so T stays at
// the floor.
    TEST(PlayoutSimControlGolden, BurstLossConcealsWithoutTargetRatchet)
    {
        const auto run = ClosedLoopHarness(loss_wiring_config(burst_loss_scenario(60.0, 60.0, 10, 5000))).run();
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
    // accounting, deterministic for this seed/geometry: 63 concealed slots.
    // Re-baselined 65→63 when u64 continuous rate authority was pinned to
    // ±300ppm (inaudible): the slower rate drain shifts the frontier-touch
    // boundary beats by 2 slots. Protective invariants unchanged — pure loss
    // is concealed, T never ratchets, zero drop/reanchor/late-reject.
        EXPECT_EQ(run.final.missing_slots, 63u);
        EXPECT_EQ(run.final.fill_slots, 63u);
        EXPECT_EQ(run.final.conceal_loss_slots, 63u);
        EXPECT_GT(run.final.silence_frames, 0u); // Starved hold beats during bursts
        EXPECT_EQ(run.final.drop_events, 0u);
        EXPECT_EQ(run.final.reanchors, 0u);
        EXPECT_EQ(run.final.late_rejects, 0u);
    }

// DIRECTION ANCHOR — stays GREEN unchanged (verified, not flipped).
// Reorder-backfill characterization: zero-loss reorder still shows up in the
// immediate full gap account, but the deferred loss account cancels every
// in-window backfill (~6ms << 50ms) -> loss_gap_events/packets stay 0. Playback
// loses nothing and T does not ratchet. Production wiring feeds
// loss_gap_events (=0); loss_events still only gates the clean window, never
// drives rise.
    TEST(PlayoutSimControlGolden, ReorderBackfillsLossAccountingButNotPlayback)
    {
        const auto run = ClosedLoopHarness(loss_wiring_config(reorder_scenario(60.0, 60.0, 7, 6.0))).run();
        ASSERT_EQ(run.per_second.size(), 120u);
        dump_checkpoints(run, { 60, 90, 120 });
        EXPECT_EQ(run.packets_lost, 0u);
        EXPECT_EQ(run.packets_delivered, run.packets_sent);
    // ~30000/7 delayed packets in the reorder phase -> thousands of transient
    // gaps in the immediate full account...
        EXPECT_GT(run.final.reordered, 1000u);
        EXPECT_GT(run.final.gap_events, 1000u);
    // ...but every gap backfills inside the 50ms window -> zero committed loss.
        EXPECT_EQ(run.final.loss_gap_events, 0u);
        EXPECT_EQ(run.final.loss_gap_packets, 0u);
        EXPECT_EQ(run.final.stall_events, 0u);
    // Production wiring feeds loss_gap_events (= 0): reorder is not loss.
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

    namespace {

        constexpr std::uint64_t kFnvOffset = 0xCBF29CE484222325ull;
        constexpr std::uint64_t kFnvPrime = 0x100000001B3ull;

        void mix_u64(std::uint64_t& hash, std::uint64_t value) noexcept
        {
            for (unsigned i = 0; i < 8; ++i) {
                hash ^= (value >> (i * 8u)) & 0xFFu;
                hash *= kFnvPrime;
            }
        }

        void mix_double(std::uint64_t& hash, double value) noexcept
        {
            mix_u64(hash, std::bit_cast<std::uint64_t>(value));
        }

        template <typename Enum>
        void mix_enum(std::uint64_t& hash, Enum value) noexcept
        {
            mix_u64(hash, std::to_underlying(value));
        }

        void mix_snapshot(std::uint64_t& hash, const SimSnapshot& s) noexcept
        {
            mix_u64(hash, s.t_ns);
            mix_u64(hash, s.cur_slots);
            mix_u64(hash, s.target_frames);
            mix_double(hash, s.cur_ms);
            mix_u64(hash, s.play_sequence);
            mix_u64(hash, s.playhead_media);
            mix_enum(hash, s.drop_reason);
            mix_enum(hash, s.reanchor_reason);
            mix_u64(hash, s.desired_slots);
            mix_double(hash, s.desired_ms);
            mix_double(hash, s.tail_p99_ms);
            mix_double(hash, s.stall_peak_ms);
            mix_double(hash, s.arrival_gap_p99_ms);
            mix_double(hash, s.drift_floor_ms);
            mix_double(hash, s.geometric_floor_ms);
            mix_double(hash, s.reserve_ms);
            mix_u64(hash, s.lead_frames);
            mix_double(hash, s.lead_ms);
            mix_double(hash, s.bl_ewma_ms);
            mix_double(hash, s.ratio);
            mix_u64(hash, s.loss_events_fed);
            mix_u64(hash, s.gap_events);
            mix_u64(hash, s.loss_gap_events);
            mix_u64(hash, s.loss_gap_packets);
            mix_u64(hash, s.missing_packets);
            mix_u64(hash, s.stall_events);
            mix_u64(hash, s.reordered);
            mix_u64(hash, s.est_late);
            mix_u64(hash, s.tail_samples);
            mix_u64(hash, s.conceal_loss_slots);
            mix_u64(hash, s.conceal_source_slots);
            mix_u64(hash, s.missing_slots);
            mix_u64(hash, s.fill_slots);
            mix_u64(hash, s.plc_slots);
            mix_u64(hash, s.silence_frames);
            mix_u64(hash, s.late_rejects);
            mix_u64(hash, s.oow_rejects);
            mix_u64(hash, s.drop_events);
            mix_u64(hash, s.drop_frames);
            mix_u64(hash, s.reanchors);
            mix_u64(hash, s.epoch);
            mix_u64(hash, s.target_changes);
            mix_u64(hash, s.event_eval_count);
            mix_u64(hash, s.rise_count);
            mix_u64(hash, s.fall_count);
            mix_enum(hash, s.state);
            mix_u64(hash, s.evaluated ? 1u : 0u);
        }

        [[nodiscard]] std::uint64_t trace_digest(const SimRun& run)
        {
            std::uint64_t hash = kFnvOffset;
            mix_u64(hash, run.per_second.size());
            for (const auto& snapshot : run.per_second) {
                mix_snapshot(hash, snapshot);
            }
            mix_u64(hash, run.evals.size());
            for (const auto& snapshot : run.evals) {
                mix_snapshot(hash, snapshot);
            }
            mix_snapshot(hash, run.final);
            mix_u64(hash, run.packets_sent);
            mix_u64(hash, run.packets_delivered);
            mix_u64(hash, run.packets_lost);
            mix_u64(hash, run.pulls);
            mix_u64(hash, run.output_digest);
            mix_double(hash, run.last_dt_ms);
            mix_u64(hash, run.event_evals_requested);
            mix_u64(hash, run.event_threshold_crossings);
            mix_double(hash, run.max_stall_peak_ms);
            return hash;
        }

    } // namespace

    TEST(PlayoutSimRefactorGolden, RecordedControlAndPlaybackTraceIsStable)
    {
        const auto expect_trace = [](const char* name, HarnessConfig config,
                                      std::uint64_t expected) {
            config.record_output_digest = true;
            const auto run = ClosedLoopHarness(std::move(config)).run();
            ASSERT_FALSE(run.per_second.empty());
            const auto actual = trace_digest(run);
            std::printf("[sim-digest] %s=%016llx\n", name,
                static_cast<unsigned long long>(actual));
            SCOPED_TRACE(name);
            EXPECT_EQ(actual, expected);
        };

        expect_trace("clean", loss_wiring_config(clean_scenario(20.0)),
            0x71186ECF3EBF0DE5ull);
        expect_trace("delay-recovery",
            loss_wiring_config(delay_step_scenario(20.0, 30.0, 20.0)),
            0x1797716804EDC2FFull);
        expect_trace("burst-loss",
            loss_wiring_config(burst_loss_scenario(10.0, 20.0, 10, 5000)),
            0x53C6EAB7005974F2ull);
        expect_trace("reorder",
            loss_wiring_config(reorder_scenario(10.0, 20.0, 7, 6.0)),
            0x0B8C3E11A146DE18ull);
        expect_trace("congestion-burst",
            loss_wiring_config(congestion_burst_scenario(10.0, 5.0, 15.0)),
            0x034F79D3A1DED475ull);
        expect_trace("delay-plateau",
            loss_wiring_config(delay_plateau_scenario(10.0, 5.0, 15.0)),
            0x90942FFF188FF321ull);
    }

} // namespace
} // namespace aqua::sim
