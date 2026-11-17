#include "control.h"
#include "impair_engine.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

namespace {

using namespace aqua::impair;

struct HandlerFixture : ::testing::Test {
    ImpairEngine engine { 42 };
    std::vector<std::uint64_t> discarded;
    int reset_calls = 0;
    CommandHandler handler { engine,
        [this](const std::vector<std::uint64_t>& ids) { discarded.insert(discarded.end(), ids.begin(), ids.end()); },
        [this] { ++reset_calls; } };

    std::vector<std::string> cmd(const std::string& line, double now = 0.0)
    {
        return handler.handle(line, now);
    }
};

TEST_F(HandlerFixture, SetLossRoundTrip)
{
    EXPECT_EQ(cmd("set down loss 0.01"), std::vector<std::string> { "OK" });
    EXPECT_DOUBLE_EQ(engine.config(Direction::Down).loss_p, 0.01);
    EXPECT_DOUBLE_EQ(engine.config(Direction::Up).loss_p, 0.0);
    EXPECT_EQ(cmd("set up loss 0.5"), std::vector<std::string> { "OK" });
    EXPECT_DOUBLE_EQ(engine.config(Direction::Up).loss_p, 0.5);
}

TEST_F(HandlerFixture, AllModelsAccepted)
{
    EXPECT_EQ(cmd("set down delay 20 5"), std::vector<std::string> { "OK" });
    EXPECT_EQ(cmd("set down delay 20"), std::vector<std::string> { "OK" });
    EXPECT_EQ(cmd("ramp down delay 0 50 10"), std::vector<std::string> { "OK" });
    EXPECT_EQ(cmd("set down burst 0.3 200"), std::vector<std::string> { "OK" });
    EXPECT_EQ(cmd("set down reorder 10 15"), std::vector<std::string> { "OK" });
    EXPECT_EQ(cmd("set down rate 400000"), std::vector<std::string> { "OK" });
    EXPECT_EQ(cmd("set down dup 0.1"), std::vector<std::string> { "OK" });
    const auto& cfg = engine.config(Direction::Down);
    EXPECT_TRUE(cfg.burst);
    EXPECT_TRUE(cfg.reorder);
    EXPECT_TRUE(cfg.rate);
    EXPECT_EQ(cfg.reorder_every_nth, 10u);
    EXPECT_DOUBLE_EQ(cfg.rate_bytes_per_sec, 400000.0);
}

TEST_F(HandlerFixture, ErrPathsKeepHandlerUsable)
{
    const std::vector<std::string> bad_lines {
        "",
        "bogus",
        "set",
        "set sideways loss 0.1",
        "set down loss",
        "set down loss 1.5",
        "set down loss -0.1",
        "set down loss abc",
        "set down loss 0.1 extra",
        "set down burst 0.3 0",
        "set down delay -1",
        "set down reorder 0 10",
        "set down rate 0",
        "set down nosuchmodel 1",
        "ramp down delay 0 50 0",
        "ramp down nosuch 0 50 10",
        "clear",
        "clear both",
        "stats extra",
    };
    for (const auto& line : bad_lines) {
        const auto reply = cmd(line);
        if (line.empty()) {
            EXPECT_TRUE(reply.empty()) << line;
            continue;
        }
        ASSERT_EQ(reply.size(), 1u) << line;
        EXPECT_EQ(reply[0].rfind("ERR ", 0), 0u) << line;
    }
    // ERR 之后连接/处理器仍可用。
    EXPECT_EQ(cmd("set down loss 0.2"), std::vector<std::string> { "OK" });
}

TEST_F(HandlerFixture, StatsTwoJsonLines)
{
    engine.process(Direction::Down, 1, 100, 0.0);
    const auto reply = cmd("stats");
    ASSERT_EQ(reply.size(), 2u);
    EXPECT_NE(reply[0].find(R"("dir":"down")"), std::string::npos);
    EXPECT_NE(reply[0].find(R"("rx":1)"), std::string::npos);
    EXPECT_NE(reply[1].find(R"("dir":"up")"), std::string::npos);
}

TEST_F(HandlerFixture, ClearAndReset)
{
    cmd("set down loss 1");
    engine.process(Direction::Down, 1, 100, 0.0);
    EXPECT_EQ(cmd("clear down"), std::vector<std::string> { "OK" });
    EXPECT_DOUBLE_EQ(engine.config(Direction::Down).loss_p, 0.0);
    EXPECT_EQ(engine.counters(Direction::Down).rx, 1u); // clear 不清计数

    EXPECT_EQ(cmd("reset"), std::vector<std::string> { "OK" });
    EXPECT_EQ(engine.counters(Direction::Down).rx, 0u);
    EXPECT_EQ(reset_calls, 1);
}

TEST_F(HandlerFixture, RateChangeAndClearDiscardQueuedIds)
{
    cmd("set down rate 10000");
    for (std::uint64_t i = 1; i <= 15; ++i) {
        engine.process(Direction::Down, i, 1000, 0.0);
    }
    // 10 包立即放行，5 包排队。改速率应丢弃排队包并通知 relay。
    EXPECT_EQ(cmd("set down rate 20000"), std::vector<std::string> { "OK" });
    ASSERT_EQ(discarded.size(), 5u);
    EXPECT_EQ(discarded[0], 11u);
    EXPECT_EQ(discarded[4], 15u);

    discarded.clear();
    for (std::uint64_t i = 16; i <= 40; ++i) {
        engine.process(Direction::Down, i, 1000, 0.0);
    }
    EXPECT_EQ(cmd("clear down"), std::vector<std::string> { "OK" });
    EXPECT_FALSE(discarded.empty());

    discarded.clear();
    cmd("set down rate 10000");
    for (std::uint64_t i = 41; i <= 52; ++i) {
        engine.process(Direction::Down, i, 1000, 0.0);
    }
    EXPECT_EQ(cmd("reset"), std::vector<std::string> { "OK" });
    EXPECT_EQ(discarded.size(), 2u); // 满桶放行 10 包，2 包排队被 reset 丢弃
    EXPECT_EQ(reset_calls, 1);
}

TEST_F(HandlerFixture, RampSetsCurrentDelay)
{
    cmd("ramp down delay 0 50 10", 1000.0);
    EXPECT_DOUBLE_EQ(engine.current_delay_ms(Direction::Down, 1000.0), 0.0);
    EXPECT_DOUBLE_EQ(engine.current_delay_ms(Direction::Down, 6000.0), 25.0);
    EXPECT_DOUBLE_EQ(engine.current_delay_ms(Direction::Down, 11000.0), 50.0);
}

} // namespace