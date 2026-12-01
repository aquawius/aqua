// DeviceEventMergeWindow：设备快照通知的 1s 合并时序（假时钟注入，确定性）。
//
// 首份通知钉死 deadline / 窗口内只覆盖快照 / 到期一次性决策 /
// 决策后重新开窗 / cancel 不决策 / 空快照与"无事件"可区分。

#include "aqua/runtime/gating/device_event_window.h"

#include <gtest/gtest.h>

#include <chrono>
#include <initializer_list>
#include <vector>

namespace {

using aqua::audio::AudioDeviceId;
using aqua::runtime::DeviceEventMergeWindow;
using namespace std::chrono_literals;

std::vector<AudioDeviceId> ids(std::initializer_list<const char*> values)
{
    std::vector<AudioDeviceId> out;
    out.reserve(values.size());
    for (const auto* v : values) {
        out.emplace_back(v);
    }
    return out;
}

} // namespace

// ---- DeviceEventMergeWindow：合并时序（假时钟）----

// 首份通知钉死 1s deadline；窗口内后续通知只覆盖快照、不重置 deadline；
// 到期一次性决策且最新快照胜出（蓝牙风暴合并语义，与旧 ioc timer 等价）。
TEST(DeviceEventMergeWindowTest, FirstNotifyFixesDeadlineLaterOverridesIds)
{
    DeviceEventMergeWindow window;
    const auto t0 = std::chrono::steady_clock::now();

    window.record(ids({ "android:1" }), t0);
    // 窗口内（含第二份通知之后）不决策。
    EXPECT_FALSE(window.take_due(t0 + 900ms).has_value());
    window.record(ids({ "android:2", "android:3" }), t0 + 500ms);
    // 第二份通知**没有**把 deadline 推到 t0+500ms+1s：t0+1s 即到期。
    EXPECT_FALSE(window.take_due(t0 + 999ms).has_value());
    auto due = window.take_due(t0 + 1000ms);
    ASSERT_TRUE(due.has_value());
    EXPECT_EQ(*due, ids({ "android:2", "android:3" }));
}

// 到期消费是一次性的：pending 清空后再次 take_due 无事件；
// 下一份通知重新开一个完整窗口（新 deadline）。
TEST(DeviceEventMergeWindowTest, SingleDecisionThenRearmsOnNextNotify)
{
    DeviceEventMergeWindow window;
    const auto t0 = std::chrono::steady_clock::now();

    window.record(ids({ "a" }), t0);
    ASSERT_TRUE(window.take_due(t0 + 1000ms).has_value());
    EXPECT_FALSE(window.take_due(t0 + 5000ms).has_value());

    window.record(ids({ "b" }), t0 + 2000ms);
    EXPECT_FALSE(window.take_due(t0 + 2900ms).has_value());
    auto due = window.take_due(t0 + 3000ms);
    ASSERT_TRUE(due.has_value());
    EXPECT_EQ(*due, ids({ "b" }));
}

// stop 路径 cancel：挂起快照被丢弃，到期不决策（对称旧 timer.cancel()）。
TEST(DeviceEventMergeWindowTest, CancelDropsPendingSnapshot)
{
    DeviceEventMergeWindow window;
    const auto t0 = std::chrono::steady_clock::now();

    window.record(ids({ "a" }), t0);
    window.cancel();
    EXPECT_FALSE(window.take_due(t0 + 2000ms).has_value());
    // cancel 后仍可重新开窗。
    window.record(ids({ "b" }), t0 + 3000ms);
    auto due = window.take_due(t0 + 4000ms);
    ASSERT_TRUE(due.has_value());
    EXPECT_EQ(*due, ids({ "b" }));
}

// 空快照（设备全空，C API 的 nullptr/0 形态）是合法事件，
// 与"无事件"（nullopt）必须可区分。
TEST(DeviceEventMergeWindowTest, EmptySnapshotIsDistinctFromNoEvent)
{
    DeviceEventMergeWindow window;
    const auto t0 = std::chrono::steady_clock::now();

    window.record({ }, t0);
    auto due = window.take_due(t0 + 1000ms);
    ASSERT_TRUE(due.has_value());
    EXPECT_TRUE(due->empty());
    EXPECT_FALSE(window.take_due(t0 + 2000ms).has_value());
}

// 合并窗口时长契约：1s。
TEST(DeviceEventMergeWindowTest, MergeWindowIsOneSecond)
{
    EXPECT_EQ(DeviceEventMergeWindow::kDeviceEventMergeWindow,
        std::chrono::seconds(1));
}
