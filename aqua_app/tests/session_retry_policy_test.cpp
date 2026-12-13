#include "session_retry_policy.h"

#include <gtest/gtest.h>

#include <chrono>

namespace aqua::gui {
namespace {

    using namespace std::chrono_literals;

    [[nodiscard]] std::chrono::milliseconds uptime(int ms) { return std::chrono::milliseconds { ms }; }

    // 退避序列：base、2×base、4×base… 封顶 15s。这条序列直接决定"用户要等多久"，
    // 也是与 Android 侧同口径的部分。
    TEST(SessionRetryPolicyTest, BackoffDoublesFromTheConfiguredBase)
    {
        EXPECT_EQ(reconnect_backoff_seconds(3, 1), 3);
        EXPECT_EQ(reconnect_backoff_seconds(3, 2), 6);
        EXPECT_EQ(reconnect_backoff_seconds(3, 3), 12);
        EXPECT_EQ(reconnect_backoff_seconds(3, 4), 15); // 24 → 封顶
        EXPECT_EQ(reconnect_backoff_seconds(3, 5), 15);
        EXPECT_EQ(reconnect_backoff_seconds(3, 20), 15);
    }

    TEST(SessionRetryPolicyTest, BackoffRespectsTheSettingsRange)
    {
        // 设置 → 连接只开放 1..10 秒；两端都验一遍。
        EXPECT_EQ(reconnect_backoff_seconds(1, 1), 1);
        EXPECT_EQ(reconnect_backoff_seconds(1, 2), 2);
        EXPECT_EQ(reconnect_backoff_seconds(1, 4), 8);
        EXPECT_EQ(reconnect_backoff_seconds(1, 5), 15);

        EXPECT_EQ(reconnect_backoff_seconds(10, 1), 10);
        EXPECT_EQ(reconnect_backoff_seconds(10, 2), 15); // 20 → 封顶
    }

    // 非法 base 在策略内部夹到 1：调用方不必再校验一次（也不能靠"永远传合法值"）。
    TEST(SessionRetryPolicyTest, BackoffClampsNonPositiveBaseToOneSecond)
    {
        EXPECT_EQ(reconnect_backoff_seconds(0, 1), 1);
        EXPECT_EQ(reconnect_backoff_seconds(-5, 1), 1);
        EXPECT_EQ(reconnect_backoff_seconds(0, 3), 4);
    }

    // attempt <= 0 表示"还没重连过"：退避就等于 base（循环不执行）。
    TEST(SessionRetryPolicyTest, NonPositiveAttemptFallsBackToTheBase)
    {
        EXPECT_EQ(reconnect_backoff_seconds(3, 0), 3);
        EXPECT_EQ(reconnect_backoff_seconds(7, -2), 7);
    }

    // 产品值：20 次 ≈ 4 分钟后停在 Failed，交给用户决定（Android 侧同值）。
    TEST(SessionRetryPolicyTest, AttemptCapAndDelayCapAreTheDocumentedProductValues)
    {
        EXPECT_EQ(kMaxReconnectAttempts, 20);
        EXPECT_EQ(kMaxReconnectDelaySeconds, 15);
        EXPECT_EQ(kStableSessionDuration, 10s);
    }

    // 健康会话（跑够 10s）才清零：否则"服务端 1 秒后崩"会让退避永远停在第 1 档。
    TEST(SessionRetryPolicyTest, HealthySessionResetsTheAttemptCounter)
    {
        EXPECT_EQ(reconnect_attempt_after_disconnect(7, uptime(10'000)), 0);
        EXPECT_EQ(reconnect_attempt_after_disconnect(7, uptime(15'000)), 0);
    }

    // 瞬时失败（不足 10s）保留计数：否则二十次"各自成功过一下"的会话之后
    // 第 21 次断开会被误判成"20 次重连均失败"并永久放弃（这也是
    // reconnect_attempt == 0 那条"首次失败不重试"分支被架空的原因）。
    TEST(SessionRetryPolicyTest, ShortSessionKeepsTheAttemptCounter)
    {
        EXPECT_EQ(reconnect_attempt_after_disconnect(7, uptime(9'999)), 7);
        EXPECT_EQ(reconnect_attempt_after_disconnect(7, uptime(0)), 7);
        EXPECT_EQ(reconnect_attempt_after_disconnect(0, uptime(500)), 0);
    }

} // namespace
} // namespace aqua::gui
