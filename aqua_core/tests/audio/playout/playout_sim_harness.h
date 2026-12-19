#ifndef AQUA_TESTS_AUDIO_PLAYOUT_SIM_HARNESS_H
#define AQUA_TESTS_AUDIO_PLAYOUT_SIM_HARNESS_H

// Deterministic virtual-clock closed-loop simulation harness (TEST-ONLY).
//
// Design: deterministic closed-loop harness covering the full window,
// loss-accounting delay and arrival-noise caliber, plus trajectory acceptance. This
// header wires the REAL
// production classes
//   JitterEstimator + PlayoutController + PacketStore (owned by the controller)
//   + StorePlaybackStage + SourceClockTracker
// into a closed loop driven by a single virtual clock. It does NOT reimplement
// any control law: rise/fall votes, target_ms_for, drift floor, PI rate loop,
// concealment and reanchor all run inside the production code, bit-identical.
//
// Architecture (mirrors ClientRuntime wiring, src/runtime/client_runtime.cpp):
//   * Sender model: packet i carries media_sequence=i, media_frame=i*F,
//     wire ts = ts_base + i*F, sent at t0 + i*packet_ns (uniform pacing).
//   * Network model: per-phase impairment (delay jitter U[min,max] per packet,
//     periodic burst loss, deterministic reorder). Delivery events are sorted
//     by delivery time (stable, ties keep send order).
//   * Arrival stamp (arrival-noise caliber): arrival_ns = delivery time + arrival_noise,
//     taken in DELIVERY order and clamped monotonic — this models the CURRENT
//     real-machine stamp at udp_client.cpp:200 (transport-strand handler,
//     INCLUDES arrival_noise). NOT the early-stamp caliber (cancelled).
//   * Push strand emulation (per arrival, in order):
//       estimator.observe -> tracker.observe/publish -> controller.push(u64)
//       -> controller.update_target(TargetInput, arrival_ns)
//     TargetInput.loss_events: production wiring feeds
//     estimates.loss_gap_events (client_runtime.cpp). The harness keeps
//     loss_events_from_loss_gap selectable: default OFF reproduces the legacy
//     wiring (= gap_events) so the reference goldens stay bit-identical;
//     ON = production loss-gap wiring. Production config = ON + delay 0 (the
//     reorder-backfill window now lives INSIDE the real estimator; adding hook
//     delay on top would double-delay the accounting).
//   * loss-accounting-delay hook: legacy modeling tool.
//     The loss counter fed to TargetInput can be delayed by
//     loss_accounting_delay_ms (default 0). The production estimator itself
//     defers loss_gap commitment by max(50ms, 3*ptime) and cancels in-window
//     reorder backfill, so the hook is only needed to model the legacy
//     external-delay approximation. The hook delays ACCOUNTING ONLY —
//     packets are pushed to the store immediately, playback/concealment
//     timing is unaffected.
//   * Audio-thread emulation (virtual device callback rhythm): every
//     pull_period_ns (= pull_frames / sample_rate, default 336 frames = 7ms,
//     the WASAPI minimum-period callback observed on the lab machine) calls
//     stage.pull(out, now_ns). The stage feeds note_bl_ewma_ms /
//     note_rate_saturated back into the controller exactly as in production.
//   * Control-thread emulation: every RUNTIME_CONTROL_POLL_INTERVAL (500ms,
//     the production poll_control cadence, aqua_capi.cpp control_main) recompute
//     the geometric floor from the measured arrival-gap P99 and callback geometry
//     (same formula as ClientRuntime::sync_geometric_floor) and publish it via
//     set_target_floor_ms. The floor grid is DECOUPLED from the 1Hz per-second
//     snapshot grid (a 1Hz floor would sample the
//     floor-driven fall dynamics at half the real-machine rate). Initial floor /
//     initial target mirror the runtime construction path (nominal 10ms engine,
//     startup-target 11ms, initial-target cap ratio 2/3).
//   * Event ordering: arrivals and pulls are merged by virtual time; on an
//     exact tie the arrival is processed first (deterministic convention).
//
// Determinism: NO wall clock anywhere. All clocks are virtual ns; all RNGs
// (impairment + arrival noise) are fixed-seed std::mt19937_64. Two runs with
// the same config produce bit-identical trajectories.
//
// Observability: per-second snapshots + one snapshot per REAL 5s target eval
// (the eval gate is mirrored for observation only). cur T comes from the
// controller's published state; `desired` is not published by the controller,
// so the harness recomputes it DIAGNOSTICALLY with the production pure function
// PlayoutPolicyConfig::target_ms_for and the exact inputs fed at that eval
// (block uses the mirrored pull-interval EWMA, which is exact for the constant
// virtual cadence). desired is exact at eval snapshots; between evals it is a
// diagnostic approximation.
//
// arrival_noise model (real-machine arrival-timestamp analysis):
// parametric lognormal body + rare uniform tail, calibrated from a
// real-machine measurement (293 windows):
//   p50 ~= 10us, p99 ~= 16-22us (model default 20us), conservative max ~= 298us
//   (measured global max). Toggleable (enabled=false reproduces a noiseless
//   ideal link). See ArrivalNoiseConfig below.

#include "aqua/audio/playback/playout/playout_config.h"
#include "aqua/audio/playback/playout/jitter_estimator.h"
#include "aqua/audio/playback/playout/playout_controller.h"
#include "aqua/audio/playback/playout/playout_policy.h"
#include "aqua/audio/playback/playout/playout_store_stage.h"
#include "aqua/audio/playback/playout/source_clock_tracker.h"
#include "aqua/audio/playback/playout/packet_store.h"
#include "aqua/net/udp/network_frame.h"
#include "aqua/runtime/runtime_state.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <memory>
#include <random>
#include <span>
#include <vector>

namespace aqua::sim {

inline constexpr std::uint64_t kNsPerSecond = 1'000'000'000ull;
inline constexpr std::uint64_t kNsPerMs = 1'000'000ull;

// ---------------------------------------------------------------------------
// arrival_noise parametric model (closure evidence).
// Caliber = real-machine CURRENT :200 strand stamp (includes arrival_noise).
// Calibration source: real-machine measurement, arrival-timestamp analysis
// (p99 ~= 16-22us << 0.5ms gate, global max 298us).
// ---------------------------------------------------------------------------
struct ArrivalNoiseConfig {
    bool enabled = false; // false = ideal noiseless arrivals (on/off toggle)
    std::uint64_t seed = 0x2715C0DEull; // fixed seed -> deterministic
    double p50_us = 10.0; // measured median ~10us
    double p99_us = 20.0; // measured p99 band 16-22us; default mid-band
    double max_us = 298.0; // conservative long-tail bound = measured global max
    // Rare heavy-tail events (CPU preemption / strand bursts). 0.05% of packets
    // draw uniformly from [p99, max]; at 500 pkt/s that is ~1 event / 4s,
    // matching the measured "p99 tiny, occasional few-hundred-us max" shape.
    double tail_probability = 0.0005;
};

class ArrivalNoiseModel {
public:
    explicit ArrivalNoiseModel(const ArrivalNoiseConfig& config) noexcept
        : config_(config)
        , rng_(config.seed)
        // Lognormal body: median = p50; sigma chosen so the 99th percentile of
        // the body lands on p99 (z_0.99 = 2.3263478740408408).
        , body_(std::log(config.p50_us),
              std::log(config.p99_us / config.p50_us) / 2.3263478740408408)
        , unit_(0.0, 1.0)
        , tail_(config.p99_us, config.max_us)
    {
    }

    // One noise draw in nanoseconds (0 when disabled). Deterministic given seed.
    [[nodiscard]] std::uint64_t sample_ns()
    {
        if (!config_.enabled) {
            return 0;
        }
        const double us = unit_(rng_) < config_.tail_probability ? tail_(rng_) : body_(rng_);
        const double clamped = std::clamp(us, 0.0, config_.max_us);
        return static_cast<std::uint64_t>(std::llround(clamped * 1000.0));
    }

    [[nodiscard]] const ArrivalNoiseConfig& config() const noexcept { return config_; }

private:
    ArrivalNoiseConfig config_;
    std::mt19937_64 rng_;
    std::lognormal_distribution<double> body_;
    std::uniform_real_distribution<double> unit_;
    std::uniform_real_distribution<double> tail_;
};

// ---------------------------------------------------------------------------
// Impairment phases (applied by SEND time; phase-relative packet index).
// ---------------------------------------------------------------------------
enum class ImpairmentKind {
    None, // clean uniform pacing
    Outage, // complete packet loss for the phase; sender media time keeps advancing
    DelayJitter, // per-packet extra delay ~ U[delay_min_ms, delay_max_ms]
                 // (proxy "set down delay 0 50" semantics)
    BurstLoss, // drop first burst_packets of every burst_period_packets window
    Reorder, // delay every reorder_every-th packet by reorder_delay_ms (zero loss)
    // TEST-ONLY congestion-burst model (repeated true stalls): packets sent
    // during a `delay_burst_window_ms` window every `delay_burst_period_ms` are
    // HELD UNTIL THE WINDOW CLOSES (release at window end + optional
    // delay_min..delay_max jitter), so arrival order still follows sequence
    // order. The stream therefore sees a blackout of ~window_ms (seq-contiguous
    // gap -> estimator stall, excess ~= window - ptime) followed by an in-order
    // flush of the held packets (frontier jump -> high-water drop when T is too
    // shallow). This is the shape measured on the 5G transient: repeated
    // ~45-50ms stalls plus bunched recovery. A per-packet fixed ADDITIVE delay
    // would let later packets overtake and be classified as pure loss (not
    // stall), which is why the hold-until-window-end semantics is used.
    DelayBurst,
};

struct Phase {
    double duration_ms = 0.0;
    ImpairmentKind kind = ImpairmentKind::None;
    double delay_min_ms = 0.0;
    double delay_max_ms = 0.0;
    std::uint32_t burst_packets = 0;
    std::uint32_t burst_period_packets = 0;
    std::uint32_t reorder_every = 0;
    double reorder_delay_ms = 0.0;
    // DelayBurst geometry (ignored by the other kinds).
    double delay_burst_period_ms = 0.0;
    double delay_burst_window_ms = 0.0;
};

// ---------------------------------------------------------------------------
// TEST-ONLY event-triggered target-evaluation experiment.
//
// Candidate production direction: when the estimator sees a stall peak above a
// threshold during a push, do not wait for the next 5s gate — evaluate (and let
// the real rise law act) immediately. This harness knob models only the EVAL
// PHASE: the decision itself still runs the REAL
// PlayoutController::update_target (same formula, same 25ms/eval rise cap, same
// fall gating). The controller consumes now_ns exclusively for the 5s gate and
// for trace timestamps, so an event eval is emulated by advancing the virtual
// eval clock by exactly one eval period (the controller then takes the normal
// `last_target_eval_ns_ = now` path). The real 5s gate is untouched.
//
// Semantics:
//   once_per_episode=true  (one-shot evaluation): at most one extra eval between
//                                 estimator drains (stall_peak returns to 0).
//   once_per_episode=false (repeated evaluation): repeated evals, rate-limited to
//                                 min_interval_ms of real time (>=1s in the
//                                 experiment), while stall_peak > threshold.
//   extra_evals_per_event=N (multi-step evaluation): N back-to-back evals in the
//                                 same push, i.e. "raise toward desired in one
//                                 step" with the production 25ms cap still applied
//                                 per eval (one fewer if the event coincides with a
//                                 periodic eval on the same push).
// Default disabled => bit-identical production trajectory.
// ---------------------------------------------------------------------------
struct EventEvalConfig {
    bool enabled = false;
    double stall_threshold_ms = 30.0;
    bool once_per_episode = true;
    double min_interval_ms = 1000.0;
    std::uint32_t extra_evals_per_event = 1;
};

struct HarnessConfig {
    // Production LAN PCM geometry:
    // PCM 2ch/48k, F=96 (2ms packet), cap=55 slots (110ms), 336-frame callback.
    std::uint32_t sample_rate = 48000;
    std::uint32_t frame_count = 96;
    std::uint32_t channels = 2;
    std::uint32_t capacity_slots = 55;
    std::uint32_t pull_frames = 336; // 7ms virtual device callback
    double base_owd_ms = 1.0; // constant path delay (cancels in diff statistics)
    std::uint64_t impairment_seed = 42; // fixed seed for delay-jitter draws
    ArrivalNoiseConfig noise; // parametric arrival noise (default OFF)
    // loss-accounting-delay hook (legacy modeling tool): 0 = production
    // timing (the backfill window lives inside the real estimator).
    // Nonzero only models the legacy external-delay approximation; do NOT
    // combine nonzero delay with loss_events_from_loss_gap=true (double delay).
    double loss_accounting_delay_ms = 0.0;
    // false = legacy wiring TargetInput.loss_events = gap_events (default,
    //         keeps reference goldens bit-identical).
    // true  = production wiring (= loss_gap_events, backfill-aware).
    bool loss_events_from_loss_gap = false;
    // TEST-ONLY steady-margin experiment: extra ms added on top of the geometric
    // floor published to the controller (initial seed AND every 500ms control-poll
    // sync). 0 (default) = current production floor, bit-identical.
    double target_floor_margin_ms = 0.0;
    // TEST-ONLY event-triggered eval experiment (default disabled).
    EventEvalConfig event_eval;
    // TEST-ONLY policy override for the stall term cap (ms). <0 (default) keeps
    // the production PlayoutPolicyConfig value (44ms) -> every existing
    // reference trajectory stays bit-identical. >=0 is passed through verbatim
    // (0 = stall term disabled, same semantics as the CLI option).
    double stall_cap_ms = -1.0;
    // TEST-ONLY: enable the REAL production stall-triggered event gate inside
    // PlayoutController (threshold > 0). Default 0/0 = gate disabled, exactly
    // the gate-disabled harness behavior every golden/acceptance trajectory was
    // locked against. This is NOT the same knob as EventEvalConfig above:
    // EventEvalConfig emulates the eval phase by advancing the eval clock,
    // while these fields set the production policy and let the controller's
    // own event_due path run (no eval-clock shift, 5s grid phase untouched).
    double production_event_eval_stall_threshold_ms = 0.0;
    double production_event_eval_min_interval_ms = 0.0;
    // TEST-ONLY: hash every pulled PCM buffer for pre/post-refactor output traces.
    bool record_output_digest = false;
    std::uint32_t ssrc = 0x51A0u;
    std::uint32_t ts_base = 1000; // wire RTP timestamp offset
    std::vector<Phase> phases;
};

// ---------------------------------------------------------------------------
// Observables. All counters are cumulative since run start unless noted.
// ---------------------------------------------------------------------------
struct SimSnapshot {
    std::uint64_t t_ns = 0; // virtual time relative to run start
    // control state (production published values)
    std::uint32_t cur_slots = 0;
    std::uint64_t target_frames = 0;
    double cur_ms = 0.0;
    std::uint64_t play_sequence = 0;
    std::uint64_t playhead_media = 0;
    audio::DropReason drop_reason = audio::DropReason::None;
    audio::PlayoutReanchorReason reanchor_reason = audio::PlayoutReanchorReason::None;
    // diagnostic recomputation (exact at eval snapshots, see header comment)
    std::uint32_t desired_slots = 0;
    double desired_ms = 0.0;
    double tail_p99_ms = -1.0;
    double stall_peak_ms = 0.0;
    double arrival_gap_p99_ms = -1.0;
    double drift_floor_ms = 0.0;
    double geometric_floor_ms = 0.0;
    // Independent attack-bought reserve cushion (ms), decays
    // to 0 over a 30s clean window. Published by the controller (u64 path only).
    double reserve_ms = 0.0;
    // actual buffer / rate loop (StorePlaybackStage + controller published)
    std::uint64_t lead_frames = 0;
    double lead_ms = 0.0;
    double bl_ewma_ms = 0.0;
    double ratio = 1.0;
    // estimator accounting
    std::uint64_t loss_events_fed = 0; // value actually fed to TargetInput (accounting-delayed)
    std::uint64_t gap_events = 0; // raw estimator counters (undelayed)
    std::uint64_t loss_gap_events = 0;
    std::uint64_t loss_gap_packets = 0;
    std::uint64_t missing_packets = 0;
    std::uint64_t stall_events = 0;
    std::uint64_t reordered = 0;
    std::uint64_t est_late = 0;
    std::uint64_t tail_samples = 0;
    // playback feedback (cumulative)
    std::uint64_t conceal_loss_slots = 0;
    std::uint64_t conceal_source_slots = 0;
    std::uint64_t missing_slots = 0; // pull-side holes (sum of per-pull deltas)
    std::uint64_t fill_slots = 0; // PCM concealment
    std::uint64_t plc_slots = 0; // Opus PLC (0 for PCM sessions)
    std::uint64_t silence_frames = 0;
    std::uint64_t late_rejects = 0;
    std::uint64_t oow_rejects = 0;
    std::uint64_t drop_events = 0;
    std::uint64_t drop_frames = 0; // cumulative frames skipped by DropToTarget
    std::uint64_t reanchors = 0;
    std::uint64_t epoch = 0;
    std::uint64_t target_changes = 0;
    // TEST-ONLY observability (never feeds back into a control decision):
    // REAL production stall-triggered event-eval counter (u16 / gate-off = 0), and target
    // rises/falls observed after each update_target call. `rise_count` counts
    // eval actions that INCREASED the published target, so it separates "the
    // gate fired" from "the gate fired AND the target actually rose".
    std::uint64_t event_eval_count = 0;
    std::uint64_t rise_count = 0;
    std::uint64_t fall_count = 0;
    audio::PlayoutState state = audio::PlayoutState::Prebuffer;
    bool evaluated = false; // snapshot taken immediately after a real 5s eval
};

struct SimRun {
    // per_second[k] = state just BEFORE relative time (k+1) seconds
    // (floor synced at the boundary on the 500ms control grid; see
    // drain_before in run()). Snapshots stay 1Hz regardless of floor cadence.
    std::vector<SimSnapshot> per_second;
    // one entry per real 5s target evaluation (inputs fresh, desired exact).
    std::vector<SimSnapshot> evals;
    SimSnapshot final;
    std::uint64_t packets_sent = 0;
    std::uint64_t packets_delivered = 0;
    std::uint64_t packets_lost = 0;
    std::uint64_t pulls = 0;
    std::uint64_t output_digest = 0; // FNV-1a over pulled PCM when enabled
    double last_dt_ms = 0.0; // stage PI dt of the last pull (virtual-clock proof)
    audio::JitterEstimates final_estimates;
    // Event-eval experiment observability (0 for the default/disabled config).
    std::uint64_t event_evals_requested = 0; // extra evals actually pushed
    std::uint64_t event_threshold_crossings = 0; // pushes with stall_peak > threshold
    // Peak stall observed at ANY arrival (the 1Hz snapshots can miss a spike that
    // decays within the sampling interval in the 30s-clean 5G probe).
    double max_stall_peak_ms = 0.0;

    // Convenience: snapshot at relative second s (1-based; s=60 -> per_second[59]).
    [[nodiscard]] const SimSnapshot& at_sec(std::size_t s) const { return per_second.at(s - 1); }
    [[nodiscard]] std::uint64_t duration_ns() const { return per_second.size() * kNsPerSecond; }
};

// ---------------------------------------------------------------------------
// The closed-loop driver. Single-shot: construct with a config, call run().
// ---------------------------------------------------------------------------
class ClosedLoopHarness {
public:
    explicit ClosedLoopHarness(HarnessConfig config)
        : config_(std::move(config))
        , noise_(config_.noise)
    {
    }

    [[nodiscard]] SimRun run()
    {
        SimRun result;
        if (config_.record_output_digest) {
            result.output_digest = 0xCBF29CE484222325ull;
        }
        const auto& geo = config_;
        packet_ms_ = static_cast<double>(geo.frame_count) * 1000.0
            / static_cast<double>(geo.sample_rate);
        frame_bytes_ = geo.channels * 2u; // PCM_S16LE
        const std::uint64_t packet_ns = static_cast<std::uint64_t>(geo.frame_count)
            * kNsPerSecond / geo.sample_rate;
        const std::uint64_t pull_period_ns = static_cast<std::uint64_t>(geo.pull_frames)
            * kNsPerSecond / geo.sample_rate;
        const std::uint64_t t0 = kNsPerSecond; // nonzero: never hit now_ns==0 sentinels
        std::uint64_t duration_ns = 0;
        for (const auto& p : config_.phases) {
            duration_ns += static_cast<std::uint64_t>(std::llround(p.duration_ms * kNsPerMs));
        }
        const std::uint64_t total_packets = duration_ns / packet_ns;

        // ---- production construction path (mirrors ClientRuntime::start) ----
        const auto engine_frames = geo.sample_rate / 100; // nominal 10ms engine
        const auto geom0 = std::min<std::uint32_t>(
            audio::geometric_floor_slots(engine_frames, geo.frame_count, geo.sample_rate),
            geo.capacity_slots > 1 ? geo.capacity_slots - 1 : 0);
        geometric_floor_ms_ = static_cast<double>(geom0) * packet_ms_;
        const double initial_floor_ms
            = geometric_floor_ms_ + config_.target_floor_margin_ms;
        const auto startup_target_slots = aqua::audio::slots_for_ms_ceil(
            config::PLAYOUT_DEFAULT_STARTUP_TARGET_MS, geo.frame_count, geo.sample_rate);
        const auto target_cap = std::max<std::uint32_t>(1,
            static_cast<std::uint32_t>(static_cast<double>(geo.capacity_slots)
                * config::PLAYOUT_TARGET_CAPACITY_RATIO));
        const auto initial_slots = std::clamp(
            std::max(startup_target_slots, geom0 + 1u), 1u, target_cap);
        audio::PlayoutPolicyConfig policy;
        policy.initial_target_ms = static_cast<double>(initial_slots) * packet_ms_;
        policy.target_floor_ms = initial_floor_ms;
        // The production stall-triggered event gate is OFF by default in this harness: the
        // simulation can model event evaluation itself with the test-only
        // EventEvalConfig eval-clock offset (so the baseline arm stays a pure 5s grid),
        // and every golden/acceptance trajectory was locked against that grid.
        // Setting `production_event_eval_stall_threshold_ms > 0` opts into the
        // REAL controller gate instead (stall-cap/event-eval experiment); the two
        // mechanisms must not be enabled together (the emulation would
        // double-trigger the real gate), so the tests use one or the other.
        policy.event_eval_stall_threshold_ms
            = config_.production_event_eval_stall_threshold_ms;
        policy.event_eval_min_interval_ms
            = config_.production_event_eval_min_interval_ms;
        if (config_.stall_cap_ms >= 0.0) {
            policy.stall_cap_ms = config_.stall_cap_ms;
        }
        policy_ = policy;
        auto created = audio::PlayoutController::create(geo.capacity_slots, geo.frame_count,
            frame_bytes_, std::byte { 0 }, policy, audio::AudioEncoding::PCM_S16LE);
        if (!created) {
            return result; // creation failure surfaces as empty run (tests assert non-empty)
        }
        controller_ = std::move(*created);
        controller_->set_sample_rate(geo.sample_rate);
        // stall 门：Core 在连接期解析成最终毫秒值（auto = max(5×ptime, 15ms)）；
        // 组件只收毫秒门（不再传包周期倍数 + 地板）。
        const double stall_threshold_ms = std::max(
            config::ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS * packet_ms_,
            config::ESTIMATOR_STALL_FLOOR_MS);
        estimator_ = std::make_unique<audio::JitterEstimator>(geo.sample_rate, geo.frame_count,
            stall_threshold_ms, config::ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC);
        tracker_ = std::make_unique<audio::SourceClockTracker>(geo.sample_rate);
        controller_->set_source_clock(tracker_.get());
        audio::StorePlaybackConfig stage_config;
        stage_config.frame_bytes = frame_bytes_;
        stage_config.channels = geo.channels;
        stage_config.encoding = audio::AudioEncoding::PCM_S16LE;
        stage_config.packet_ms = packet_ms_;
        stage_config.sample_rate = geo.sample_rate;
        stage_config.rate_control = true;
        stage_config.actuator = audio::RateActuatorConfig { };
        stage_config.max_frames = audio::StreamResampler::kMaxFramesPerProcess;
        if (!stage_.configure(*controller_, stage_config)) {
            return result;
        }
        out_.resize(static_cast<std::size_t>(geo.pull_frames) * frame_bytes_);

        // ---- sender + network model: precompute delivery events ----
        struct Delivery {
            std::uint64_t raw_ns;
            std::uint64_t seq;
            std::uint64_t arrival_ns;
        };
        std::vector<Delivery> deliveries;
        deliveries.reserve(static_cast<std::size_t>(total_packets));
        std::mt19937_64 rng(config_.impairment_seed);
        std::uniform_real_distribution<double> unit(0.0, 1.0);
        // phase boundaries in ns + phase-relative packet counters
        std::vector<std::uint64_t> phase_end;
        std::vector<std::uint64_t> phase_index;
        {
            std::uint64_t acc = 0;
            for (const auto& p : config_.phases) {
                acc += static_cast<std::uint64_t>(std::llround(p.duration_ms * kNsPerMs));
                phase_end.push_back(acc);
                phase_index.push_back(0);
            }
        }
        const auto base_owd_ns = static_cast<std::uint64_t>(
            std::llround(config_.base_owd_ms * kNsPerMs));
        for (std::uint64_t i = 0; i < total_packets; ++i) {
            const std::uint64_t rel_send = i * packet_ns;
            std::size_t ph = 0;
            while (ph + 1 < phase_end.size() && rel_send >= phase_end[ph]) {
                ++ph;
            }
            const auto& phase = config_.phases.at(ph);
            const std::uint64_t idx = phase_index[ph]++;
            double extra_ms = 0.0;
            bool dropped = false;
            switch (phase.kind) {
            case ImpairmentKind::None:
                break;
            case ImpairmentKind::Outage:
                dropped = true;
                break;
            case ImpairmentKind::DelayJitter:
                extra_ms = phase.delay_min_ms
                    + (phase.delay_max_ms - phase.delay_min_ms) * unit(rng);
                break;
            case ImpairmentKind::BurstLoss:
                if (phase.burst_period_packets != 0
                    && idx % phase.burst_period_packets < phase.burst_packets) {
                    dropped = true;
                }
                break;
            case ImpairmentKind::Reorder:
                if (phase.reorder_every != 0 && idx % phase.reorder_every == 0) {
                    extra_ms = phase.reorder_delay_ms;
                }
                break;
            case ImpairmentKind::DelayBurst: {
                if (phase.delay_burst_period_ms > 0.0 && phase.delay_burst_window_ms > 0.0) {
                    const double phase_pos_ms
                        = std::fmod(static_cast<double>(idx) * packet_ms_,
                            phase.delay_burst_period_ms);
                    if (phase_pos_ms < phase.delay_burst_window_ms) {
                        // Hold until the window closes, then release in send order.
                        // The pos*1us/ms term models serialization inside the flush:
                        // arrival stamps stay strictly increasing, i.e. every packet
                        // consumes its own eval timestamp (equal timestamps are
                        // coalesced by the production eval gate, so 0ms ties would
                        // only under-count eval opportunities). <=45us, negligible.
                        extra_ms = phase.delay_burst_window_ms - phase_pos_ms
                            + phase_pos_ms * 0.001
                            + phase.delay_min_ms
                            + (phase.delay_max_ms - phase.delay_min_ms) * unit(rng);
                    }
                }
                break;
            }
            }
            ++result.packets_sent;
            if (dropped) {
                ++result.packets_lost;
                continue;
            }
            const std::uint64_t raw = t0 + rel_send + base_owd_ns
                + static_cast<std::uint64_t>(std::llround(extra_ms * kNsPerMs));
            deliveries.push_back(Delivery { raw, i, 0 });
        }
        std::stable_sort(deliveries.begin(), deliveries.end(),
            [](const Delivery& a, const Delivery& b) { return a.raw_ns < b.raw_ns; });
        // Arrival stamps in DELIVERY order (strand handler order), arrival-noise caliber:
        // stamp = delivery + arrival_noise, monotonic (single-threaded handler).
        std::uint64_t prev_stamp = 0;
        for (auto& d : deliveries) {
            const std::uint64_t stamp = d.raw_ns + noise_.sample_ns();
            d.arrival_ns = std::max(stamp, prev_stamp);
            prev_stamp = d.arrival_ns;
        }
        result.packets_delivered = deliveries.size();

        // ---- merged virtual-clock event loop ----
        const std::uint64_t loss_delay_ns = static_cast<std::uint64_t>(
            std::llround(config_.loss_accounting_delay_ms * kNsPerMs));
        std::size_t ai = 0;
        std::uint64_t next_pull = t0 + pull_period_ns;
        std::uint64_t next_sec = t0 + kNsPerSecond;
        // Floor sync runs on the PRODUCTION control-thread cadence
        // (RUNTIME_CONTROL_POLL_INTERVAL = 500ms), decoupled from the 1Hz
        // snapshot grid. The 500ms grid is aligned
        // with the 1s grid: every second floor sync coincides with a snapshot.
        const std::uint64_t floor_period_ns = static_cast<std::uint64_t>(
                                                  runtime::RUNTIME_CONTROL_POLL_INTERVAL.count())
            * kNsPerMs;
        std::uint64_t next_floor = t0 + floor_period_ns;
        const std::uint64_t end_ns = t0 + duration_ns;
        // Per-second snapshots capture the state JUST BEFORE each boundary
        // (drained before processing the first event at/after the boundary).
        // This keeps the sampled control trajectory invariant to us-level
        // arrival-stamp shifts (arrival noise): a 5s eval landing a few us either
        // side of a whole second must not change which bucket it is seen in.
        // Both grids drain in virtual-time order before the event; at a whole
        // second the floor sync runs BEFORE the snapshot, preserving the old
        // coupled-path boundary semantics (snapshot sees the fresh floor).
        const auto drain_before = [&](std::uint64_t event_ns) {
            for (;;) {
                const bool floor_due = next_floor < event_ns && next_floor <= end_ns;
                const bool sec_due = next_sec < event_ns && next_sec <= end_ns;
                if (!floor_due && !sec_due) {
                    break;
                }
                if (floor_due && (!sec_due || next_floor <= next_sec)) {
                    sync_geometric_floor(); // 500ms control-thread emulation
                    next_floor += floor_period_ns;
                } else {
                    result.per_second.push_back(make_snapshot(next_sec - t0, false));
                    next_sec += kNsPerSecond;
                }
            }
        };
        while (ai < deliveries.size() || next_pull <= end_ns) {
            const bool arrival_next = ai < deliveries.size()
                && (next_pull > end_ns || deliveries[ai].arrival_ns <= next_pull);
            const std::uint64_t event_ns = arrival_next ? deliveries[ai].arrival_ns : next_pull;
            drain_before(event_ns);
            if (arrival_next) {
                const auto& d = deliveries[ai++];
                on_arrival(d.seq, d.arrival_ns, loss_delay_ns, result);
            } else {
                on_pull(next_pull, result);
                next_pull += pull_period_ns;
            }
        }
        // Tail drain: end_ns + 1 makes the strict "<" grid conditions cover
        // every remaining floor/snapshot point at/before end_ns, in time order.
        drain_before(end_ns + 1);
        result.final = make_snapshot(duration_ns, false);
        result.last_dt_ms = stage_.last_dt_ms();
        result.final_estimates = estimator_->estimates();
        return result;
    }

private:
    struct AccountingEntry {
        std::uint64_t due_ns;
        std::uint64_t gap_events;
        std::uint64_t loss_gap_events;
    };

    [[nodiscard]] std::vector<std::byte> payload_for(std::uint64_t seq) const
    {
        std::vector<std::byte> data(static_cast<std::size_t>(config_.frame_count) * frame_bytes_);
        for (std::size_t i = 0; i < data.size(); ++i) {
            data[i] = static_cast<std::byte>((seq * 17 + i) & 0xFF);
        }
        return data;
    }

    void sync_geometric_floor()
    {
        const auto gap_p99 = estimator_->estimates().arrival_gap_p99_ms;
        std::uint32_t capture_block_frames = 0;
        if (gap_p99 >= 0.0) {
            capture_block_frames = static_cast<std::uint32_t>(
                gap_p99 * static_cast<double>(config_.sample_rate) / 1000.0);
        }
        const auto floor = audio::geometric_floor_slots(config_.pull_frames,
            config_.frame_count, config_.sample_rate, capture_block_frames);
        const double base_floor_ms = static_cast<double>(floor) * packet_ms_;
        // Display/observation keeps the raw geometric floor (same caliber as the
        // production snapshot); the TEST-ONLY margin is added to the EFFECTIVE
        // floor = max(geometric, drift) so "+4ms" really means +4ms on top of the
        // floor the controller would use in this second.
        geometric_floor_ms_ = base_floor_ms;
        const double published_floor_ms = config_.target_floor_margin_ms > 0.0
            ? std::max(base_floor_ms, controller_->drift_floor_ms())
                + config_.target_floor_margin_ms
            : base_floor_ms;
        controller_->set_target_floor_ms(published_floor_ms);
    }

    void on_arrival(std::uint64_t seq, std::uint64_t arrival_ns,
        std::uint64_t loss_delay_ns, SimRun& result)
    {
        const auto ts = static_cast<std::uint32_t>(config_.ts_base + seq * config_.frame_count);
        estimator_->observe(seq, ts, config_.ssrc, static_cast<std::int64_t>(arrival_ns));
        const auto est = estimator_->estimates();
        tracker_->observe(seq, ts, config_.ssrc, static_cast<std::int64_t>(arrival_ns));
        tracker_->publish(controller_->play_sequence() * config_.frame_count, 0,
            est.gap_events, controller_->late_deficit());
        const auto payload = payload_for(seq);
        (void)controller_->push(seq, seq * config_.frame_count, ts, config_.ssrc,
            aqua::net::kRtpPayloadTypePcm, payload, arrival_ns);
        // loss-accounting-delay hook: queue the counter snapshot, feed the latest
        // entry whose due time has passed. delay=0 -> due==arrival -> identical
        // to current production timing. Playback (push above) is NOT delayed.
        accounting_.push_back(AccountingEntry { arrival_ns + loss_delay_ns,
            est.gap_events, est.loss_gap_events });
        while (!accounting_.empty() && accounting_.front().due_ns <= arrival_ns) {
            fed_ = accounting_.front();
            accounting_.pop_front();
        }
        audio::PlayoutController::TargetInput input;
        input.tail_p99_ms = est.tail_p99_ms;
        input.stall_peak_ms = est.stall_peak_ms;
        input.loss_events = config_.loss_events_from_loss_gap ? fed_.loss_gap_events
                                                              : fed_.gap_events;
        input.arrival_gap_p99_ms = est.arrival_gap_p99_ms;
        input.lead_frames = controller_->lead_frames();
        input.late_deficit = controller_->late_deficit();
        input.rate_saturated = controller_->rate_saturated();
        input.conceal_loss_slots = controller_->conceal_loss_slots();
        last_input_ = input;
        last_est_ = est;
        result.max_stall_peak_ms = std::max(result.max_stall_peak_ms, est.stall_peak_ms);
        // Mirror the production 5s eval gate for OBSERVATION only (snapshot
        // timing); the decision itself runs inside update_target. The eval clock
        // is shifted by eval_clock_offset_ns_ only by the TEST-ONLY event-eval
        // experiment (offset stays 0 by default -> production-identical).
        const auto eval_now_ns = arrival_ns + eval_clock_offset_ns_;
        const bool evaluated = last_eval_clock_ns_ == 0
            || eval_now_ns < last_eval_clock_ns_
            || (eval_now_ns > last_eval_clock_ns_
                && eval_now_ns - last_eval_clock_ns_
                    >= config::PLAYOUT_TARGET_EVAL_PERIOD_NS);
        const auto target_before = controller_->target_slots();
        controller_->update_target(input, eval_now_ns);
        note_target_motion(target_before);
        if (evaluated) {
            last_eval_clock_ns_ = eval_now_ns;
            result.evals.push_back(make_snapshot(arrival_ns - kNsPerSecond, true));
        }
        maybe_event_evals(input, arrival_ns, evaluated, result);
    }

    // TEST-ONLY event-triggered evaluation (see EventEvalConfig). Feeds the REAL
    // update_target, advancing only the eval clock to the next 5s-gate boundary.
    // `regular_evaluated` coalesces an event that lands on the same push as a
    // periodic eval (the decision already used the fresh stall input); the
    // remaining extra_evals_per_event-1 chained evals still run for multi-step.
    void maybe_event_evals(const audio::PlayoutController::TargetInput& input,
        std::uint64_t arrival_ns, bool regular_evaluated, SimRun& result)
    {
        const auto& ev = config_.event_eval;
        if (!ev.enabled) {
            return;
        }
        const double peak = last_est_.stall_peak_ms;
        if (peak <= 0.0) {
            event_episode_fired_ = false; // estimator drained: next episode rearms
        }
        if (peak <= ev.stall_threshold_ms) {
            return;
        }
        ++result.event_threshold_crossings;
        if (ev.once_per_episode) {
            if (event_episode_fired_) {
                return;
            }
            event_episode_fired_ = true;
        } else {
            const auto min_interval_ns = static_cast<std::uint64_t>(
                std::llround(ev.min_interval_ms * kNsPerMs));
            if (last_event_eval_arrival_ns_ != 0
                && arrival_ns - last_event_eval_arrival_ns_ < min_interval_ns) {
                return;
            }
        }
        last_event_eval_arrival_ns_ = arrival_ns;
        const auto wanted = std::max(1u, ev.extra_evals_per_event);
        const auto count = regular_evaluated && wanted > 0 ? wanted - 1u : wanted;
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto target_ns
                = last_eval_clock_ns_ + config::PLAYOUT_TARGET_EVAL_PERIOD_NS;
            // Move the eval clock exactly onto the next gate boundary so the real
            // controller takes its normal eval path; subsequent arrivals are then
            // gated 5s from this shifted boundary.
            eval_clock_offset_ns_ += target_ns - (arrival_ns + eval_clock_offset_ns_);
            const auto target_before = controller_->target_slots();
            controller_->update_target(input, target_ns);
            note_target_motion(target_before);
            last_eval_clock_ns_ = target_ns;
            ++result.event_evals_requested;
            result.evals.push_back(make_snapshot(arrival_ns - kNsPerSecond, true));
        }
    }

    // TEST-ONLY observation: count target rises/falls caused by an eval action
    // (the update_target call just returned; the published slot view is exact).
    void note_target_motion(std::uint32_t before) noexcept
    {
        const auto after = controller_->target_slots();
        if (after > before) {
            ++rise_total_;
        } else if (after < before) {
            ++fall_total_;
        }
    }

    void on_pull(std::uint64_t now_ns, SimRun& result)
    {
        const auto r = stage_.pull(std::span<std::byte>(out_), now_ns);
        if (config_.record_output_digest) {
            for (const auto byte : out_) {
                result.output_digest ^= std::to_integer<unsigned char>(byte);
                result.output_digest *= 0x100000001B3ull;
            }
        }
        ++result.pulls;
        missing_total_ += r.missing_slots;
        fill_total_ += r.fill_slots;
        plc_total_ += r.plc_slots;
        silence_total_ += r.silence_frames;
        late_total_ += r.late;
        oow_total_ += r.out_of_window;
        // Mirror the controller's pull-interval EWMA (constant virtual cadence
        // -> exact) so the diagnostic desired recomputation matches production.
        if (last_pull_ns_ != 0 && now_ns > last_pull_ns_) {
            const double interval_ms = static_cast<double>(now_ns - last_pull_ns_) / kNsPerMs;
            pull_ewma_ms_ = pull_ewma_ms_ <= 0.0 ? interval_ms
                                                 : 0.9 * pull_ewma_ms_ + 0.1 * interval_ms;
        }
        last_pull_ns_ = now_ns;
    }

    // Diagnostic desired recomputation using the production pure formula and
    // the exact fed inputs. NOT a control path — the controller alone decides.
    [[nodiscard]] std::pair<std::uint32_t, double> desired_diag() const
    {
        const double measured_block = last_input_.arrival_gap_p99_ms >= 0.0
            ? last_input_.arrival_gap_p99_ms
            : policy_.capture_block_ms;
        const double block = std::max(measured_block, pull_ewma_ms_);
        const double max_target_ms = static_cast<double>(controller_->max_target_slots())
            * packet_ms_;
        const double eff_floor = std::min(
            std::max(geometric_floor_ms_, controller_->drift_floor_ms())
                + config_.target_floor_margin_ms,
            max_target_ms);
        const double target_ms = policy_.target_ms_for(last_input_.tail_p99_ms,
            last_input_.stall_peak_ms, block, packet_ms_, max_target_ms, eff_floor);
        const auto desired = std::min(
            std::max(1u, static_cast<std::uint32_t>(std::ceil(target_ms / packet_ms_))),
            controller_->max_target_slots());
        return { desired, target_ms };
    }

    [[nodiscard]] SimSnapshot make_snapshot(std::uint64_t rel_ns, bool evaluated) const
    {
        SimSnapshot s;
        s.t_ns = rel_ns;
        s.cur_slots = controller_->target_slots();
        s.target_frames = controller_->target_frames();
        s.cur_ms = static_cast<double>(s.cur_slots) * packet_ms_;
        s.play_sequence = controller_->play_sequence();
        s.playhead_media = controller_->playhead_media();
        s.drop_reason = controller_->last_drop_reason();
        s.reanchor_reason = controller_->last_reanchor_reason();
        const auto [desired, desired_ms] = desired_diag();
        s.desired_slots = desired;
        s.desired_ms = desired_ms;
        s.tail_p99_ms = last_est_.tail_p99_ms;
        s.stall_peak_ms = last_est_.stall_peak_ms;
        s.arrival_gap_p99_ms = last_est_.arrival_gap_p99_ms;
        s.drift_floor_ms = controller_->drift_floor_ms();
        s.geometric_floor_ms = geometric_floor_ms_;
        s.reserve_ms = controller_->target_reserve_ms();
        s.lead_frames = controller_->lead_frames();
        s.lead_ms = static_cast<double>(s.lead_frames) * 1000.0
            / static_cast<double>(config_.sample_rate);
        s.bl_ewma_ms = stage_.bl_ewma();
        s.ratio = stage_.last_ratio();
        s.loss_events_fed = config_.loss_events_from_loss_gap ? fed_.loss_gap_events
                                                              : fed_.gap_events;
        s.gap_events = last_est_.gap_events;
        s.loss_gap_events = last_est_.loss_gap_events;
        s.loss_gap_packets = last_est_.loss_gap_packets;
        s.missing_packets = last_est_.missing_packets;
        s.stall_events = last_est_.stall_events;
        s.reordered = last_est_.reordered;
        s.est_late = last_est_.late;
        s.tail_samples = last_est_.tail_samples;
        s.conceal_loss_slots = controller_->conceal_loss_slots();
        s.conceal_source_slots = controller_->conceal_source_slots();
        s.missing_slots = missing_total_;
        s.fill_slots = fill_total_;
        s.plc_slots = plc_total_;
        s.silence_frames = silence_total_;
        s.late_rejects = late_total_;
        s.oow_rejects = oow_total_;
        s.drop_events = controller_->drop_events();
        s.drop_frames = controller_->drop_frames();
        s.reanchors = controller_->reanchor_count();
        s.epoch = controller_->epoch();
        s.target_changes = controller_->target_changes();
        s.event_eval_count = controller_->event_eval_count();
        s.rise_count = rise_total_;
        s.fall_count = fall_total_;
        s.state = controller_->state();
        s.evaluated = evaluated;
        return s;
    }

    HarnessConfig config_;
    ArrivalNoiseModel noise_;
    double packet_ms_ = 0.0;
    std::uint32_t frame_bytes_ = 4;
    audio::PlayoutPolicyConfig policy_;
    std::unique_ptr<audio::PlayoutController> controller_;
    std::unique_ptr<audio::JitterEstimator> estimator_;
    std::unique_ptr<audio::SourceClockTracker> tracker_;
    audio::StorePlaybackStage stage_;
    std::vector<std::byte> out_;
    // observation mirrors (never feed back into production decisions)
    std::uint64_t last_eval_clock_ns_ = 0; // eval-clock now_ns of the last real eval
    std::uint64_t eval_clock_offset_ns_ = 0; // TEST-ONLY event-eval pacing offset
    std::uint64_t last_event_eval_arrival_ns_ = 0;
    bool event_episode_fired_ = false;
    std::uint64_t last_pull_ns_ = 0;
    // TEST-ONLY observation counters (see SimSnapshot).
    std::uint64_t rise_total_ = 0;
    std::uint64_t fall_total_ = 0;
    double pull_ewma_ms_ = 0.0;
    double geometric_floor_ms_ = 0.0;
    audio::PlayoutController::TargetInput last_input_;
    audio::JitterEstimates last_est_;
    // loss-accounting delay queue
    std::deque<AccountingEntry> accounting_;
    AccountingEntry fed_ { 0, 0, 0 };
    // cumulative pull-side counters
    std::uint64_t missing_total_ = 0;
    std::uint64_t fill_total_ = 0;
    std::uint64_t plc_total_ = 0;
    std::uint64_t silence_total_ = 0;
    std::uint64_t late_total_ = 0;
    std::uint64_t oow_total_ = 0;
};

// ---------------------------------------------------------------------------
// Scenario builders (parameterized, deterministic).
// ---------------------------------------------------------------------------

// (b) clean: uniform pacing, no impairment.
[[nodiscard]] inline HarnessConfig clean_scenario(double duration_s)
{
    HarnessConfig cfg;
    cfg.phases.push_back(Phase { duration_s * 1000.0, ImpairmentKind::None });
    return cfg;
}

// (a) 0->50ms delay step: clean warmup, then per-packet U[0,50]ms delay jitter
// (real proxy "set down delay 0 50" semantics matching the measurement
// runs), optional clean recovery tail.
[[nodiscard]] inline HarnessConfig delay_step_scenario(double warmup_s = 60.0,
    double jitter_s = 120.0, double recovery_s = 0.0, double jitter_max_ms = 50.0)
{
    HarnessConfig cfg;
    cfg.phases.push_back(Phase { warmup_s * 1000.0, ImpairmentKind::None });
    Phase jitter { jitter_s * 1000.0, ImpairmentKind::DelayJitter };
    jitter.delay_min_ms = 0.0;
    jitter.delay_max_ms = jitter_max_ms;
    cfg.phases.push_back(jitter);
    if (recovery_s > 0.0) {
        cfg.phases.push_back(Phase { recovery_s * 1000.0, ImpairmentKind::None });
    }
    return cfg;
}

// (a2) TEST-ONLY congestion burst: 8s of repeated true stalls (packets sent
// during a `stall_ms`-wide window every period_ms are held until the window
// closes, then released in order; optional release jitter in [0,jitter_ms]).
// Reproduces the measured 5G transient shape: a blackout of ~stall_ms followed
// by an in-order flush of the held packets (conceal on the way down,
// high-water/drop on the way up). A one-off path-OWD-step shape is covered
// separately by delay_plateau_scenario().
[[nodiscard]] inline HarnessConfig congestion_burst_scenario(double warmup_s = 30.0,
    double burst_s = 8.0, double recovery_s = 45.0, double stall_ms = 45.0,
    double period_ms = 500.0, double release_jitter_ms = 0.0)
{
    HarnessConfig cfg;
    cfg.phases.push_back(Phase { warmup_s * 1000.0, ImpairmentKind::None });
    Phase burst { burst_s * 1000.0, ImpairmentKind::DelayBurst };
    burst.delay_burst_period_ms = period_ms;
    burst.delay_burst_window_ms = stall_ms;
    burst.delay_min_ms = 0.0; // release jitter min
    burst.delay_max_ms = release_jitter_ms; // release jitter max
    cfg.phases.push_back(burst);
    if (recovery_s > 0.0) {
        cfg.phases.push_back(Phase { recovery_s * 1000.0, ImpairmentKind::None });
    }
    return cfg;
}

// (a3) TEST-ONLY sustained path-delay plateau (all packets +delay_ms for
// plateau_s). Unlike the periodic burst this is a single OWD step: one stall at
// the onset and one reorder/flush at the trailing edge.
[[nodiscard]] inline HarnessConfig delay_plateau_scenario(double warmup_s = 30.0,
    double plateau_s = 8.0, double recovery_s = 45.0, double delay_ms = 48.0)
{
    HarnessConfig cfg;
    cfg.phases.push_back(Phase { warmup_s * 1000.0, ImpairmentKind::None });
    Phase plateau { plateau_s * 1000.0, ImpairmentKind::DelayJitter };
    plateau.delay_min_ms = delay_ms;
    plateau.delay_max_ms = delay_ms + 5.0;
    cfg.phases.push_back(plateau);
    if (recovery_s > 0.0) {
        cfg.phases.push_back(Phase { recovery_s * 1000.0, ImpairmentKind::None });
    }
    return cfg;
}

// (a4) TEST-ONLY 5G-like clean link: small per-packet delay jitter, no stalls at
// the 15ms stall gate (max arrival gap = ptime + jitter_max << 15ms). Raises the
// measured arrival-gap P99 so the geometric floor settles around 14ms, matching
// the measured 5G steady-state target; used to confirm margin/event thresholds
// do not move a clean link.
[[nodiscard]] inline HarnessConfig wifi_clean_scenario(double duration_s = 60.0,
    double jitter_max_ms = 4.0)
{
    return delay_step_scenario(0.0, duration_s, 0.0, jitter_max_ms);
}

// (a5) TEST-ONLY clean-link max-stall probe: 5G-like jitter plus ONE isolated
// ~20ms blackout (all 10 packets sent in a 20ms window are held 20ms; the
// resulting arrival gap is ~20ms -> stall excess ~18ms, the measured clean-5G
// max). Stall peak stays below the 30ms event threshold, so event-triggered eval
// must not fire.
[[nodiscard]] inline HarnessConfig wifi_clean_max_stall_scenario(double duration_s = 60.0,
    double jitter_max_ms = 4.0, double stall_ms = 20.0)
{
    HarnessConfig cfg;
    const double probe_at_ms = duration_s * 500.0; // half way
    Phase before { probe_at_ms, ImpairmentKind::DelayJitter };
    before.delay_min_ms = 0.0;
    before.delay_max_ms = jitter_max_ms;
    cfg.phases.push_back(before);
    Phase probe { stall_ms, ImpairmentKind::DelayBurst };
    probe.delay_burst_period_ms = 10'000.0; // single window inside this phase
    probe.delay_burst_window_ms = stall_ms;
    probe.delay_min_ms = 0.0;
    probe.delay_max_ms = 0.0;
    cfg.phases.push_back(probe);
    Phase tail { duration_s * 1000.0 - probe_at_ms - stall_ms, ImpairmentKind::DelayJitter };
    tail.delay_min_ms = 0.0;
    tail.delay_max_ms = jitter_max_ms;
    cfg.phases.push_back(tail);
    return cfg;
}

// (c) burst loss: clean warmup, then periodic bursts of consecutive drops
// (pure loss: sender timeline keeps advancing, diff ~= 0 -> loss_gap, no stall).
[[nodiscard]] inline HarnessConfig burst_loss_scenario(double warmup_s = 60.0,
    double loss_s = 60.0, std::uint32_t burst_packets = 10,
    std::uint32_t burst_period_packets = 5000)
{
    HarnessConfig cfg;
    cfg.phases.push_back(Phase { warmup_s * 1000.0, ImpairmentKind::None });
    Phase loss { loss_s * 1000.0, ImpairmentKind::BurstLoss };
    loss.burst_packets = burst_packets;
    loss.burst_period_packets = burst_period_packets;
    cfg.phases.push_back(loss);
    return cfg;
}

// Wi-Fi recovery transition: clean playback -> complete outage -> intermittent
// weak-link delivery -> a jittery transition -> clean recovery. Packet sequence,
// RTP timestamp and SSRC remain continuous throughout; only network delivery is
// impaired, matching a sender that keeps transmitting while Wi-Fi reconnects.
[[nodiscard]] inline HarnessConfig wifi_recovery_scenario(double warmup_s = 20.0,
    double outage_s = 3.0, double burst_loss_s = 4.0, double jitter_s = 4.0,
    double recovery_s = 35.0)
{
    HarnessConfig cfg;
    cfg.phases.push_back(Phase { warmup_s * 1000.0, ImpairmentKind::None });
    cfg.phases.push_back(Phase { outage_s * 1000.0, ImpairmentKind::Outage });
    // 16ms bursts of loss in each 40ms period (40% loss), deterministic and
    // phase-relative. This lets some current packets through during recovery.
    Phase weak_loss { burst_loss_s * 1000.0, ImpairmentKind::BurstLoss };
    weak_loss.burst_packets = 8;
    weak_loss.burst_period_packets = 20;
    cfg.phases.push_back(weak_loss);
    Phase transition { jitter_s * 1000.0, ImpairmentKind::DelayJitter };
    transition.delay_min_ms = 0.0;
    transition.delay_max_ms = 35.0;
    cfg.phases.push_back(transition);
    cfg.phases.push_back(Phase { recovery_s * 1000.0, ImpairmentKind::None });
    return cfg;
}

// Two independent long gaps with clean playback between them. This catches
// recovery state that appears correct once but remains poisoned for a later
// outage (for example, stale frontier/hold state or a one-shot recovery latch).
[[nodiscard]] inline HarnessConfig repeated_outage_recovery_scenario(
    double warmup_s = 15.0, double outage_s = 2.0, double between_s = 10.0,
    double final_recovery_s = 25.0)
{
    HarnessConfig cfg;
    cfg.phases.push_back(Phase { warmup_s * 1000.0, ImpairmentKind::None });
    cfg.phases.push_back(Phase { outage_s * 1000.0, ImpairmentKind::Outage });
    cfg.phases.push_back(Phase { between_s * 1000.0, ImpairmentKind::None });
    cfg.phases.push_back(Phase { outage_s * 1000.0, ImpairmentKind::Outage });
    cfg.phases.push_back(Phase { final_recovery_s * 1000.0, ImpairmentKind::None });
    return cfg;
}

// A short transmit-path queue survives the outage and releases old UDP packets
// after the clean link is already carrying newer packets. The fixed delay is
// intentionally bounded; this models a brief link-layer retry/driver backlog,
// not UDP retransmission by the application.
[[nodiscard]] inline HarnessConfig wifi_delayed_flush_scenario(double warmup_s = 15.0,
    double outage_s = 2.0, double flush_s = 0.5, double flush_delay_ms = 180.0,
    double recovery_s = 20.0)
{
    HarnessConfig cfg;
    cfg.phases.push_back(Phase { warmup_s * 1000.0, ImpairmentKind::None });
    cfg.phases.push_back(Phase { outage_s * 1000.0, ImpairmentKind::Outage });
    Phase flush { flush_s * 1000.0, ImpairmentKind::DelayJitter };
    flush.delay_min_ms = flush_delay_ms;
    flush.delay_max_ms = flush_delay_ms;
    cfg.phases.push_back(flush);
    cfg.phases.push_back(Phase { recovery_s * 1000.0, ImpairmentKind::None });
    return cfg;
}

// (d) reorder: clean warmup, then every Nth packet delayed (zero loss).
// With N=7 and +6ms at 2ms ptime the delayed packet lands 3 positions late —
// inside the estimator 64-packet reorder window, transient seq gaps appear.
[[nodiscard]] inline HarnessConfig reorder_scenario(double warmup_s = 60.0,
    double reorder_s = 60.0, std::uint32_t every = 7, double delay_ms = 6.0)
{
    HarnessConfig cfg;
    cfg.phases.push_back(Phase { warmup_s * 1000.0, ImpairmentKind::None });
    Phase reorder { reorder_s * 1000.0, ImpairmentKind::Reorder };
    reorder.reorder_every = every;
    reorder.reorder_delay_ms = delay_ms;
    cfg.phases.push_back(reorder);
    return cfg;
}

} // namespace aqua::sim

#endif // AQUA_TESTS_AUDIO_PLAYOUT_SIM_HARNESS_H
