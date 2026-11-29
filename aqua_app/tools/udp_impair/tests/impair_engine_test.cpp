#include "impair_engine.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace {

using namespace aqua::impair;

constexpr Direction Down = Direction::Down;
constexpr Direction Up = Direction::Up;

std::vector<Event> process_one(ImpairEngine& e, Direction d, std::uint64_t id, double now, std::size_t size = 100)
{
    return e.process(d, id, size, now);
}

std::uint64_t count_kind(const std::vector<Event>& events, EventKind kind)
{
    std::uint64_t n = 0;
    for (const auto& ev : events) {
        if (ev.kind == kind) {
            ++n;
        }
    }
    return n;
}

TEST(ImpairEngineLoss, SeededDeterminism)
{
    ImpairEngine a(42);
    ImpairEngine b(42);
    ImpairEngine c(43);
    a.set_loss(Down, 0.3);
    b.set_loss(Down, 0.3);
    c.set_loss(Down, 0.3);
    a.set_delay(Down, 10.0, 5.0);
    b.set_delay(Down, 10.0, 5.0);
    c.set_delay(Down, 10.0, 5.0);
    bool differs_from_other_seed = false;
    for (std::uint64_t i = 1; i <= 1000; ++i) {
        const double now = static_cast<double>(i) * 10.0;
        const auto ea = process_one(a, Down, i, now);
        const auto eb = process_one(b, Down, i, now);
        const auto ec = process_one(c, Down, i, now);
        ASSERT_EQ(ea.size(), eb.size());
        for (std::size_t k = 0; k < ea.size(); ++k) {
            EXPECT_EQ(ea[k].kind, eb[k].kind);
            EXPECT_DOUBLE_EQ(ea[k].due_ms, eb[k].due_ms);
        }
        if (ea.size() != ec.size() || (ea.size() == 1 && ea[0].kind != ec[0].kind)) {
            differs_from_other_seed = true;
        }
    }
    EXPECT_TRUE(differs_from_other_seed);
}

TEST(ImpairEngineLoss, ProbabilityBoundaries)
{
    ImpairEngine e(7);
    e.set_loss(Down, 0.0);
    for (std::uint64_t i = 1; i <= 10000; ++i) {
        const auto ev = process_one(e, Down, i, static_cast<double>(i));
        ASSERT_EQ(ev.size(), 1u);
        EXPECT_EQ(ev[0].kind, EventKind::Send);
    }
    EXPECT_EQ(e.counters(Down).drop_loss, 0u);

    e.set_loss(Down, 1.0);
    for (std::uint64_t i = 1; i <= 10000; ++i) {
        const auto ev = process_one(e, Down, i, static_cast<double>(i));
        ASSERT_EQ(ev.size(), 1u);
        EXPECT_EQ(ev[0].kind, EventKind::DropLoss);
    }
    EXPECT_EQ(e.counters(Down).drop_loss, 10000u);
}

TEST(ImpairEngineLoss, LawOfLargeNumbers)
{
    ImpairEngine e(123);
    const double p = 0.3;
    e.set_loss(Down, p);
    constexpr std::uint64_t n = 100000;
    for (std::uint64_t i = 1; i <= n; ++i) {
        process_one(e, Down, i, static_cast<double>(i));
    }
    const auto drops = static_cast<double>(e.counters(Down).drop_loss);
    const double sigma = std::sqrt(static_cast<double>(n) * p * (1.0 - p));
    EXPECT_NEAR(drops, static_cast<double>(n) * p, 3.0 * sigma);
}

TEST(ImpairEngineLoss, DirectionsIndependent)
{
    ImpairEngine e(9);
    e.set_loss(Down, 1.0);
    for (std::uint64_t i = 1; i <= 100; ++i) {
        const auto down = process_one(e, Down, i, static_cast<double>(i));
        const auto up = process_one(e, Up, i, static_cast<double>(i));
        EXPECT_EQ(down[0].kind, EventKind::DropLoss);
        EXPECT_EQ(up[0].kind, EventKind::Send);
    }
    EXPECT_EQ(e.counters(Up).drop_loss, 0u);
}

TEST(ImpairEngineBurst, BadStateMeanDuration)
{
    ImpairEngine e(2024);
    const double mean_ms = 100.0;
    e.set_burst(Down, 0.5, mean_ms, 0.0);
    constexpr int steps = 300000;
    double run_sum = 0.0;
    int run_count = 0;
    int current_run = 0;
    int bad_steps = 0;
    for (int i = 0; i < steps; ++i) {
        process_one(e, Down, static_cast<std::uint64_t>(i + 1), static_cast<double>(i));
        if (e.burst_bad(Down)) {
            ++current_run;
            ++bad_steps;
        } else if (current_run > 0) {
            run_sum += static_cast<double>(current_run);
            ++run_count;
            current_run = 0;
        }
    }
    ASSERT_GT(run_count, 500);
    const double mean_run = run_sum / static_cast<double>(run_count);
    EXPECT_NEAR(mean_run, mean_ms, mean_ms * 0.10);
    const double duty = static_cast<double>(bad_steps) / static_cast<double>(steps);
    EXPECT_NEAR(duty, 0.5, 0.05);
}

TEST(ImpairEngineBurst, ZeroProbabilityNeverDrops)
{
    ImpairEngine e(5);
    e.set_burst(Down, 0.0, 50.0, 0.0);
    for (std::uint64_t i = 1; i <= 10000; ++i) {
        const auto ev = process_one(e, Down, i, static_cast<double>(i));
        EXPECT_EQ(ev[0].kind, EventKind::Send);
    }
    EXPECT_EQ(e.counters(Down).drop_loss, 0u);
}

TEST(ImpairEngineDelay, DueRangeAndOrder)
{
    ImpairEngine e(11);
    e.set_delay(Down, 20.0, 5.0);
    double prev_due = -1.0;
    for (std::uint64_t i = 1; i <= 1000; ++i) {
        const double now = static_cast<double>(i) * 10.0;
        const auto ev = process_one(e, Down, i, now);
        ASSERT_EQ(ev.size(), 1u);
        EXPECT_GE(ev[0].due_ms, now + 20.0);
        EXPECT_LE(ev[0].due_ms, now + 25.0);
        EXPECT_GT(ev[0].due_ms, prev_due);
        prev_due = ev[0].due_ms;
    }
    EXPECT_EQ(e.counters(Down).delayed, 1000u);
}

TEST(ImpairEngineDelay, ZeroDelaySendsInline)
{
    ImpairEngine e(1);
    const auto ev = process_one(e, Down, 1, 500.0);
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_DOUBLE_EQ(ev[0].due_ms, 500.0);
    EXPECT_EQ(e.counters(Down).delayed, 0u);
}

TEST(ImpairEngineDelay, ExtremeFiniteValuesAreBoundedBeforeScheduling)
{
    ImpairEngine e(11);
    const double huge = std::numeric_limits<double>::max();
    e.set_delay(Down, huge, huge);
    e.set_reorder(Down, 1, huge);
    EXPECT_DOUBLE_EQ(e.config(Down).delay_base_ms, kMaxDelayMs);
    EXPECT_DOUBLE_EQ(e.config(Down).delay_jitter_ms, kMaxDelayMs);
    EXPECT_DOUBLE_EQ(e.config(Down).reorder_hold_ms, kMaxDelayMs);

    const auto ev = process_one(e, Down, 1, 100.0);
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_DOUBLE_EQ(ev[0].due_ms, 100.0 + kMaxDelayMs);
    EXPECT_TRUE(std::isfinite(ev[0].due_ms));

    // 连虚拟时间戳也饱和，不能把 inf 的 due_ms 传给 relay 的 chrono 转换。
    const auto at_max_time = process_one(e, Down, 2, huge);
    ASSERT_EQ(at_max_time.size(), 1u);
    EXPECT_DOUBLE_EQ(at_max_time[0].due_ms, huge);
}

TEST(ImpairEngineRamp, ExtremeFiniteValuesAreBounded)
{
    ImpairEngine e(3);
    const double huge = std::numeric_limits<double>::max();
    e.set_ramp(Down, -huge, huge, huge, 0.0);
    EXPECT_DOUBLE_EQ(e.config(Down).ramp_from_ms, 0.0);
    EXPECT_DOUBLE_EQ(e.config(Down).ramp_to_ms, kMaxDelayMs);
    EXPECT_DOUBLE_EQ(e.config(Down).ramp_dur_s, kMaxRampDurationS);
    EXPECT_DOUBLE_EQ(e.current_delay_ms(Down, kMaxRampDurationS * 500.0), 30000.0);
    EXPECT_DOUBLE_EQ(e.current_delay_ms(Down, kMaxRampDurationS * 1000.0), kMaxDelayMs);
    EXPECT_TRUE(std::isfinite(e.current_delay_ms(Down, huge)));
}

TEST(ImpairEngineRamp, EndpointValues)
{
    ImpairEngine e(3);
    e.set_ramp(Down, 0.0, 50.0, 10.0, 1000.0);
    EXPECT_DOUBLE_EQ(e.current_delay_ms(Down, 1000.0), 0.0);
    EXPECT_DOUBLE_EQ(e.current_delay_ms(Down, 6000.0), 25.0);
    EXPECT_DOUBLE_EQ(e.current_delay_ms(Down, 11000.0), 50.0);
    EXPECT_DOUBLE_EQ(e.current_delay_ms(Down, 60000.0), 50.0);

    const auto early = process_one(e, Down, 1, 1000.0);
    EXPECT_DOUBLE_EQ(early[0].due_ms, 1000.0);
    const auto mid = process_one(e, Down, 2, 6000.0);
    EXPECT_DOUBLE_EQ(mid[0].due_ms, 6025.0);
    const auto late = process_one(e, Down, 3, 21000.0);
    EXPECT_DOUBLE_EQ(late[0].due_ms, 21050.0);
}

TEST(ImpairEngineRamp, SetDelayCancelsRamp)
{
    ImpairEngine e(3);
    e.set_ramp(Down, 0.0, 50.0, 10.0, 0.0);
    e.set_delay(Down, 7.0, 0.0);
    EXPECT_DOUBLE_EQ(e.current_delay_ms(Down, 5000.0), 7.0);
}

TEST(ImpairEngineReorder, NthPacketOvertaken)
{
    ImpairEngine e(8);
    e.set_reorder(Down, 3, 15.0);
    const double now = 100.0;
    const auto e1 = process_one(e, Down, 1, now);
    const auto e2 = process_one(e, Down, 2, now);
    const auto e3 = process_one(e, Down, 3, now);
    const auto e4 = process_one(e, Down, 4, now);
    EXPECT_DOUBLE_EQ(e1[0].due_ms, now);
    EXPECT_DOUBLE_EQ(e2[0].due_ms, now);
    EXPECT_DOUBLE_EQ(e3[0].due_ms, now + 15.0);
    EXPECT_DOUBLE_EQ(e4[0].due_ms, now);
    EXPECT_LT(e4[0].due_ms, e3[0].due_ms);
    EXPECT_EQ(e.counters(Down).reordered, 1u);
    process_one(e, Down, 5, now);
    process_one(e, Down, 6, now);
    EXPECT_EQ(e.counters(Down).reordered, 2u);
}

TEST(ImpairEngineDup, CopiesAndLossOrder)
{
    ImpairEngine e(4);
    e.set_dup(Down, 1.0);
    for (std::uint64_t i = 1; i <= 100; ++i) {
        const auto ev = process_one(e, Down, i, static_cast<double>(i));
        ASSERT_EQ(ev.size(), 2u);
        EXPECT_EQ(ev[0].kind, EventKind::Send);
        EXPECT_EQ(ev[1].kind, EventKind::Send);
        EXPECT_DOUBLE_EQ(ev[0].due_ms, ev[1].due_ms);
    }
    EXPECT_EQ(e.counters(Down).dup, 100u);

    // dup -> loss：丢包把原包与副本一起丢（按原始包计一次 drop_loss）。
    e.set_loss(Down, 1.0);
    const auto ev = process_one(e, Down, 101, 101.0);
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].kind, EventKind::DropLoss);
    EXPECT_EQ(e.counters(Down).drop_loss, 1u);
}

TEST(ImpairEngineRate, TokenBucketPacing)
{
    ImpairEngine e(6);
    // 桶深 = 1s 量 = 50000B：50 包立即放行，50 包排队恰好满桶（不溢出）。
    e.set_rate(Down, 50000.0, 0.0);
    std::uint64_t sent = 0;
    for (std::uint64_t i = 1; i <= 100; ++i) {
        sent += count_kind(process_one(e, Down, i, 0.0, 1000), EventKind::Send);
    }
    EXPECT_EQ(sent, 50u);
    EXPECT_EQ(e.counters(Down).drop_rate, 0u);
    ASSERT_TRUE(e.next_drain_ms(Down).has_value());
    EXPECT_NEAR(*e.next_drain_ms(Down), 20.0, 0.5); // 下一包 1000B 需 20ms

    for (int t = 200; t <= 1000; t += 200) {
        sent += count_kind(e.drain(Down, static_cast<double>(t)), EventKind::Send);
        const double expected = 50.0 + static_cast<double>(t) / 20.0;
        EXPECT_NEAR(static_cast<double>(sent), expected, 1.0);
    }
    EXPECT_EQ(sent, 100u);
    EXPECT_FALSE(e.next_drain_ms(Down).has_value());
}

TEST(ImpairEngineRate, OverflowDropsOldest)
{
    ImpairEngine e(6);
    e.set_rate(Down, 10000.0, 0.0);
    std::vector<std::uint64_t> dropped_ids;
    std::uint64_t immediate = 0;
    for (std::uint64_t i = 1; i <= 30; ++i) {
        const auto ev = process_one(e, Down, i, 0.0, 1000);
        immediate += count_kind(ev, EventKind::Send);
        for (const auto& event : ev) {
            if (event.kind == EventKind::DropRate) {
                dropped_ids.push_back(event.id);
            }
        }
    }
    EXPECT_EQ(immediate, 10u);
    ASSERT_EQ(dropped_ids.size(), 10u);
    for (std::size_t k = 0; k < dropped_ids.size(); ++k) {
        EXPECT_EQ(dropped_ids[k], 11 + k); // 丢的是最旧的排队包 11..20
    }
    EXPECT_EQ(e.counters(Down).drop_rate, 10u);

    const auto released = e.drain(Down, 1000.0);
    ASSERT_EQ(released.size(), 10u);
    for (std::size_t k = 0; k < released.size(); ++k) {
        EXPECT_EQ(released[k].id, 21 + k);
    }
}

TEST(ImpairEngineRate, ExtremeFiniteValuesAreBoundedAndDrainHintStaysFinite)
{
    ImpairEngine e(6);
    const double huge = std::numeric_limits<double>::max();
    e.set_rate(Down, huge, 0.0);
    EXPECT_DOUBLE_EQ(e.config(Down).rate_bytes_per_sec, kMaxRateBytesPerSec);
    e.set_rate(Down, std::numeric_limits<double>::denorm_min(), 0.0);
    EXPECT_DOUBLE_EQ(e.config(Down).rate_bytes_per_sec, kMinRateBytesPerSec);

    // 1B/s 的桶深装不下非空 UDP 包，必须明确丢弃而不是留下极大/无穷 drain 时间。
    const auto ev = process_one(e, Down, 1, 0.0, 100);
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_EQ(ev[0].kind, EventKind::DropRate);
    EXPECT_FALSE(e.next_drain_ms(Down).has_value());

    e.set_rate(Up, 1000.0, 0.0);
    for (std::uint64_t i = 1; i <= 11; ++i) {
        process_one(e, Up, i, 0.0, 100);
    }
    const auto hint = e.next_drain_ms(Up);
    ASSERT_TRUE(hint.has_value());
    EXPECT_TRUE(std::isfinite(*hint));
    EXPECT_NEAR(*hint, 100.0, 1e-9);
}

TEST(ImpairEngineRate, ByteBoundDropsOldestAtHighRate)
{
    ImpairEngine e(6);
    constexpr std::size_t packet_size = 65507;
    constexpr double rate = static_cast<double>(kMaxPendingBytesPerDirection);
    e.set_rate(Down, rate, 0.0);
    std::uint64_t immediate = 0;
    std::uint64_t dropped = 0;
    for (std::uint64_t i = 1; i <= 300; ++i) {
        const auto ev = process_one(e, Down, i, 0.0, packet_size);
        immediate += count_kind(ev, EventKind::Send);
        dropped += count_kind(ev, EventKind::DropRate);
    }
    EXPECT_EQ(immediate, 128u); // 初始 1s 桶先放行 128 个最大 UDP payload
    EXPECT_EQ(dropped, 44u); // 队列最多再保留 128 个，超出丢最旧
    EXPECT_EQ(e.counters(Down).drop_rate, 44u);
    EXPECT_EQ(count_kind(e.drain(Down, 1000.0), EventKind::Send), 128u);
}

TEST(ImpairEngineRate, PacketCountBoundDropsOldest)
{
    ImpairEngine e(6);
    constexpr double rate = static_cast<double>(kMaxPendingPacketsPerDirection);
    e.set_rate(Down, rate, 0.0); // 1B 包：先放行 8192，再容纳 8192，之后丢最旧
    std::uint64_t immediate = 0;
    std::uint64_t dropped = 0;
    for (std::uint64_t i = 1; i <= 2 * kMaxPendingPacketsPerDirection + 1; ++i) {
        const auto ev = process_one(e, Down, i, 0.0, 1);
        immediate += count_kind(ev, EventKind::Send);
        dropped += count_kind(ev, EventKind::DropRate);
    }
    EXPECT_EQ(immediate, kMaxPendingPacketsPerDirection);
    EXPECT_EQ(dropped, 1u);
    EXPECT_EQ(e.counters(Down).drop_rate, 1u);
    EXPECT_TRUE(e.next_drain_ms(Down).has_value());
}

TEST(ImpairEngineRate, DelayAppliedAfterRate)
{
    ImpairEngine e(6);
    e.set_rate(Down, 10000.0, 0.0);
    e.set_delay(Down, 5.0, 0.0);
    const auto ev = process_one(e, Down, 1, 100.0, 1000);
    ASSERT_EQ(ev.size(), 1u);
    EXPECT_DOUBLE_EQ(ev[0].due_ms, 105.0);
}

TEST(ImpairEngineReset, ReseedAndZeroCounters)
{
    ImpairEngine e(77);
    e.set_loss(Down, 0.4);
    std::vector<EventKind> first;
    for (std::uint64_t i = 1; i <= 500; ++i) {
        first.push_back(process_one(e, Down, i, static_cast<double>(i))[0].kind);
    }
    EXPECT_GT(e.counters(Down).rx, 0u);
    e.reset();
    EXPECT_EQ(e.counters(Down).rx, 0u);
    EXPECT_EQ(e.counters(Down).drop_loss, 0u);
    EXPECT_DOUBLE_EQ(e.config(Down).loss_p, 0.0);

    e.set_loss(Down, 0.4);
    for (std::uint64_t i = 1; i <= 500; ++i) {
        const auto ev = process_one(e, Down, i, static_cast<double>(i));
        EXPECT_EQ(ev[0].kind, first[i - 1]);
    }
}

TEST(ImpairEngineClear, KeepsCountersDropsImpairments)
{
    ImpairEngine e(2);
    e.set_loss(Down, 1.0);
    process_one(e, Down, 1, 1.0);
    EXPECT_EQ(e.counters(Down).drop_loss, 1u);
    e.clear(Down);
    const auto ev = process_one(e, Down, 2, 2.0);
    EXPECT_EQ(ev[0].kind, EventKind::Send);
    EXPECT_EQ(e.counters(Down).rx, 2u);
    EXPECT_EQ(e.counters(Down).drop_loss, 1u);
}

TEST(ImpairEngineStats, JsonFields)
{
    ImpairEngine e(1);
    e.set_delay(Down, 12.5, 0.0);
    process_one(e, Down, 1, 0.0);
    e.note_tx(Down);
    const auto json = e.stats_json(Down, 0.0);
    EXPECT_NE(json.find(R"("dir":"down")"), std::string::npos);
    EXPECT_NE(json.find(R"("rx":1)"), std::string::npos);
    EXPECT_NE(json.find(R"("tx":1)"), std::string::npos);
    EXPECT_NE(json.find(R"("delay_cur_ms":12.500)"), std::string::npos);
}

} // namespace