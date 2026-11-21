// TEMPORARY refactor sentinel (TEST-ONLY) — removed before the refactor closes.
//
// Purpose: the existing suite pins the playout control law mostly with range
// assertions (+/-1 slot, >=/<=), so a mis-edited constant during a large
// rename/move campaign can slip through. This test serializes the FULL
// deterministic simulation trace at maximum precision and can diff it against a
// recorded golden, which turns "logic unchanged" into a bit-level check.
//
// Usage:
//   AQUA_TRACE_OUT=<path>    write the full-matrix trace to <path>
//   AQUA_TRACE_GOLDEN=<path> compare the full-matrix trace against <path> and fail on diff
//   (neither set)            run one short scenario only, so the normal suite
//                            stays fast and this test never fails on its own.
//
// Determinism comes from the harness itself: virtual clocks only, fixed seeds.

#include "playout_sim_harness.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace aqua::sim {
namespace {

// Production wiring reference (mirrors the golden tests): loss_events fed from
// the backfill-aware loss_gap counter, zero extra accounting delay.
HarnessConfig loss_wiring(HarnessConfig cfg)
{
    cfg.loss_events_from_loss_gap = true;
    cfg.loss_accounting_delay_ms = 0.0;
    return cfg;
}

void append_snapshot(std::ostringstream& out, const char* label, const SimSnapshot& x)
{
    // Doubles print at %.17g so any change in the computed value — including a
    // last-bit difference — shows up in the diff.
    out << label << " t_ns=" << x.t_ns
        << " cur_slots=" << x.cur_slots
        << " cur_ms=" << x.cur_ms
        << " desired_slots=" << x.desired_slots
        << " desired_ms=" << x.desired_ms
        << " tail_p99_ms=" << x.tail_p99_ms
        << " stall_peak_ms=" << x.stall_peak_ms
        << " arrival_gap_p99_ms=" << x.arrival_gap_p99_ms
        << " drift_floor_ms=" << x.drift_floor_ms
        << " geometric_floor_ms=" << x.geometric_floor_ms
        << " reserve_ms=" << x.reserve_ms
        << " lead_frames=" << x.lead_frames
        << " lead_ms=" << x.lead_ms
        << " bl_ewma_ms=" << x.bl_ewma_ms
        << " ratio=" << x.ratio
        << " loss_events_fed=" << x.loss_events_fed
        << " gap_events=" << x.gap_events
        << " loss_gap_events=" << x.loss_gap_events
        << " loss_gap_packets=" << x.loss_gap_packets
        << " missing_packets=" << x.missing_packets
        << " stall_events=" << x.stall_events
        << " reordered=" << x.reordered
        << " est_late=" << x.est_late
        << " tail_samples=" << x.tail_samples
        << " conceal_loss=" << x.conceal_loss_slots
        << " conceal_source=" << x.conceal_source_slots
        << " missing_slots=" << x.missing_slots
        << " fill_slots=" << x.fill_slots
        << " plc_slots=" << x.plc_slots
        << " silence_frames=" << x.silence_frames
        << " late_rejects=" << x.late_rejects
        << " oow_rejects=" << x.oow_rejects
        << " drop_events=" << x.drop_events
        << " reanchors=" << x.reanchors
        << " epoch=" << x.epoch
        << " target_changes=" << x.target_changes
        << " state=" << static_cast<int>(x.state)
        << " evaluated=" << (x.evaluated ? 1 : 0)
        << '\n';
}

void append_run(std::ostringstream& out, const std::string& scenario, const SimRun& run)
{
    out << "#run " << scenario
        << " packets_sent=" << run.packets_sent
        << " packets_delivered=" << run.packets_delivered
        << " packets_lost=" << run.packets_lost
        << " pulls=" << run.pulls
        << " last_dt_ms=" << run.last_dt_ms
        << '\n';
    for (std::size_t i = 0; i < run.per_second.size(); ++i) {
        append_snapshot(out, ("sec " + scenario + ' ' + std::to_string(i + 1)).c_str(),
            run.per_second[i]);
    }
    for (std::size_t i = 0; i < run.evals.size(); ++i) {
        append_snapshot(out, ("eval " + scenario + ' ' + std::to_string(i)).c_str(),
            run.evals[i]);
    }
    append_snapshot(out, ("final " + scenario).c_str(), run.final);
}

std::string build_trace(const std::vector<std::pair<std::string, HarnessConfig>>& scenarios)
{
    std::ostringstream out;
    out.precision(17);
    for (const auto& [name, cfg] : scenarios) {
        append_run(out, name, ClosedLoopHarness(cfg).run());
    }
    return out.str();
}

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
const char* env_or_null(const char* name)
{
    return std::getenv(name);
}
#ifdef _MSC_VER
#pragma warning(pop)
#endif

// Fixed scenario matrix. Every entry is deterministic; the names are part of
// the golden contract, so renaming one is a golden change.
std::vector<std::pair<std::string, HarnessConfig>> full_matrix()
{
    std::vector<std::pair<std::string, HarnessConfig>> m;
    m.emplace_back("clean120", loss_wiring(clean_scenario(120.0)));
    m.emplace_back("legacy_wiring_clean120", clean_scenario(120.0));
    m.emplace_back("delaystep_full", loss_wiring(delay_step_scenario(60.0, 120.0, 120.0)));
    m.emplace_back("delaystep_jitter20", loss_wiring(delay_step_scenario(60.0, 120.0, 120.0, 20.0)));
    {
        auto noisy = loss_wiring(delay_step_scenario(60.0, 120.0, 120.0));
        noisy.noise.enabled = true;
        m.emplace_back("delaystep_noison", std::move(noisy));
    }
    m.emplace_back("burstloss", loss_wiring(burst_loss_scenario(60.0, 60.0, 10, 5000)));
    m.emplace_back("reorder", loss_wiring(reorder_scenario(60.0, 60.0, 7, 6.0)));
    m.emplace_back("clean300", loss_wiring(clean_scenario(300.0)));
    return m;
}

TEST(PlayoutSimTraceOracle, WritesAndOrComparesWhenRequested)
{
    const char* out_path = env_or_null("AQUA_TRACE_OUT");
    const char* golden_path = env_or_null("AQUA_TRACE_GOLDEN");

    if (out_path == nullptr && golden_path == nullptr) {
        // No oracle requested: keep the normal suite fast, but still prove the
        // harness produces a stable trace.
        auto trace = build_trace({ { "smoke30", loss_wiring(clean_scenario(30.0)) } });
        EXPECT_GT(trace.size(), 1000u);
        EXPECT_NE(trace.find("final smoke30"), std::string::npos);
        return;
    }

    const auto trace = build_trace(full_matrix());
    EXPECT_FALSE(trace.empty());

    if (out_path != nullptr) {
        const std::filesystem::path p(out_path);
        if (p.has_parent_path()) {
            std::filesystem::create_directories(p.parent_path());
        }
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(f.is_open()) << "cannot write " << out_path;
        f << trace;
        f.close();
    }

    if (golden_path != nullptr) {
        std::ifstream f(std::filesystem::path(golden_path), std::ios::binary);
        ASSERT_TRUE(f.is_open()) << "cannot read golden " << golden_path;
        std::ostringstream ss;
        ss << f.rdbuf();
        const std::string golden = ss.str();
        if (golden != trace) {
            // Locate the first differing line to make the failure actionable.
            std::size_t line = 1;
            auto gi = golden.begin();
            auto ti = trace.begin();
            while (gi != golden.end() && ti != trace.end() && *gi == *ti) {
                if (*ti == '\n') {
                    ++line;
                }
                ++gi;
                ++ti;
            }
            ADD_FAILURE() << "trace differs from golden at line " << line
                          << " (golden bytes=" << golden.size()
                          << ", current bytes=" << trace.size() << ')';
        }
    }
}

} // namespace
} // namespace aqua::sim
