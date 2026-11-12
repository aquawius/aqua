// 延迟账本的算术与语义：`sum + unaccounted == total`。
//
// 这几条用例锁的是"账本不会撒谎"：
//   - 参考值（dec*）不计入 sum，否则嵌套在别的段内部的量会被重复计算；
//   - 未埋点（—）不计入 sum，否则"不知道"会被当成"零延迟"，让未归因假性变小；
//   - 没有独立总和时 total 就是 sum，且 unaccounted 必须为 0（此时不该报"未归因"）。

#include "aqua/diagnostics/latency_ledger.h"

#include <gtest/gtest.h>

namespace {

using aqua::diagnostics::LatencyLedger;

TEST(LatencyLedgerTest, StagesSumAndCheckAgainstTheMeasuredTotal)
{
    LatencyLedger ledger;
    ledger.add("store", 12.0);
    ledger.add("ep", 4.0);
    ledger.set_total(16.5);

    EXPECT_DOUBLE_EQ(ledger.sum_ms(), 16.0);
    EXPECT_DOUBLE_EQ(ledger.total_ms(), 16.5);
    EXPECT_DOUBLE_EQ(ledger.unaccounted_ms(), 0.5) << "差的 0.5 ms 就是「有环节没记账」";
}

TEST(LatencyLedgerTest, InformationStagesAreShownButNotCounted)
{
    LatencyLedger ledger;
    // 解码发生在 store 等待内部：单列出来给人看，但不能加进和里。
    ledger.add_info("dec", 1.5);
    ledger.add("store", 10.0);
    ledger.set_total(11.5);

    EXPECT_DOUBLE_EQ(ledger.sum_ms(), 10.0);
    EXPECT_DOUBLE_EQ(ledger.unaccounted_ms(), 1.5)
        << "把 info 当成 0 会让未归因假性变大；把它加进和会让未归因变负。";
    ASSERT_EQ(ledger.count(), 2u);
    EXPECT_FALSE(ledger.stages()[0].counted);
    EXPECT_TRUE(ledger.stages()[1].counted);
}

TEST(LatencyLedgerTest, UnknownStagesAreNotTreatedAsZero)
{
    LatencyLedger ledger;
    ledger.add_unknown("blk"); // 后端不提供采集时间戳：不知道，不是 0
    ledger.add("store", 8.0);
    ledger.set_total(8.0);

    EXPECT_DOUBLE_EQ(ledger.sum_ms(), 8.0);
    EXPECT_DOUBLE_EQ(ledger.unaccounted_ms(), 0.0);
    ASSERT_EQ(ledger.count(), 2u);
    EXPECT_FALSE(ledger.stages()[0].known);
}

TEST(LatencyLedgerTest, WithoutAnIndependentTotalTheSumIsTheTotal)
{
    LatencyLedger ledger;
    ledger.add("a", 1.0);
    ledger.add("b", 2.5);

    EXPECT_FALSE(ledger.total_measured());
    EXPECT_DOUBLE_EQ(ledger.total_ms(), 3.5);
    EXPECT_DOUBLE_EQ(ledger.unaccounted_ms(), 0.0)
        << "没有独立测量时报「未归因」没有意义";
}

TEST(LatencyLedgerTest, ClearResetsEverything)
{
    LatencyLedger ledger;
    ledger.add("a", 1.0);
    ledger.set_total(2.0);
    ledger.clear();

    EXPECT_TRUE(ledger.empty());
    EXPECT_EQ(ledger.count(), 0u);
    EXPECT_FALSE(ledger.total_measured());
    EXPECT_DOUBLE_EQ(ledger.sum_ms(), 0.0);
}

TEST(LatencyLedgerTest, OverflowingTheStageListIsIgnoredRatherThanCorrupting)
{
    LatencyLedger ledger;
    for (std::size_t i = 0; i < aqua::diagnostics::kMaxLedgerStages + 5; ++i) {
        ledger.add("x", 1.0);
    }
    EXPECT_EQ(ledger.count(), aqua::diagnostics::kMaxLedgerStages);
    EXPECT_DOUBLE_EQ(ledger.sum_ms(),
        static_cast<double>(aqua::diagnostics::kMaxLedgerStages));
}

} // namespace
