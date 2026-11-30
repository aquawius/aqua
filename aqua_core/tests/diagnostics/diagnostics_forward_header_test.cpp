#include "aqua/diagnostics/client_diagnostics_snapshot.h"
#include "aqua/diagnostics/latency_ledger.h"
#include "aqua/diagnostics/lead_trend.h"
#include "aqua/diagnostics/server_diagnostics_snapshot.h"

#include <gtest/gtest.h>

#include <chrono>

namespace {

static_assert(aqua::diagnostics::ClientDiagnosticsSnapshot::kDiagFormat == 1);
static_assert(aqua::diagnostics::ServerDiagnosticsSnapshot::kDiagFormat == 1);

TEST(DiagnosticsForwardHeaderTest, LegacyPathsRemainSourceCompatible)
{
    aqua::diagnostics::LeadTrend trend;
    aqua::diagnostics::LatencyLedger ledger;
    EXPECT_NO_THROW(trend.sample(std::chrono::steady_clock::now(), 12.0));
    EXPECT_NO_THROW(ledger.add("stage", 1.0));
    EXPECT_DOUBLE_EQ(ledger.sum_ms(), 1.0);
}

} // namespace
