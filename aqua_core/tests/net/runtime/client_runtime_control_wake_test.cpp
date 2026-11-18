// WP-C C-2b（C5 客户端线程边界）：控制唤醒原语 + 设备事件合并窗口。
//
// 覆盖两层：
//   1. DeviceEventMergeWindow 单元级合并时序（假时钟注入，确定性）：
//      首份通知钉死 deadline / 窗口内只覆盖快照 / 到期一次性决策 /
//      决策后重新开窗 / cancel 不决策 / 空快照与"无事件"可区分。
//   2. ClientRuntime 的 wake_control / wait_control_wake 原语与
//      notify_devices_changed → 唤醒的接线（不依赖 ioc.run()——旧实现
//      必须跑 ioc 才能派发，新实现记录 + condvar 唤醒即完成）。
// Running 态的完整设备事务回归属 playback_manager_test / e2e（需要真实
// 音频设备与控制面连接，本 harness 不 start）。

#include "aqua/runtime/client_runtime.h"

#include <asio.hpp>
#include <gtest/gtest.h>

#include <chrono>
#include <thread>
#include <vector>

namespace {

using aqua::audio::AudioDeviceId;
using aqua::runtime::DeviceEventMergeWindow;
using namespace std::chrono_literals;

aqua::runtime::ClientRuntimeConfig make_valid_config()
{
    aqua::runtime::ClientRuntimeConfig cfg;
    cfg.rpc_ip = "127.0.0.1";
    cfg.rpc_port = 50052;
    cfg.client_name = "test-client";
    return cfg;
}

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

    window.record({}, t0);
    auto due = window.take_due(t0 + 1000ms);
    ASSERT_TRUE(due.has_value());
    EXPECT_TRUE(due->empty());
    EXPECT_FALSE(window.take_due(t0 + 2000ms).has_value());
}

// 合并窗口时长契约：1s（playback_switching_design.md §5）。
TEST(DeviceEventMergeWindowTest, MergeWindowIsOneSecond)
{
    EXPECT_EQ(DeviceEventMergeWindow::kDeviceEventMergeWindow,
        std::chrono::seconds(1));
}

// ---- ClientRuntime：控制唤醒原语 ----

// 无事件时 wait_control_wake 超时返回 false（周期 tick 路径）。
TEST(ClientRuntimeControlWakeTest, WaitTimesOutWithoutWake)
{
    asio::io_context io;
    aqua::runtime::ClientRuntime runtime(io, make_valid_config());

    const auto start = std::chrono::steady_clock::now();
    EXPECT_FALSE(runtime.wait_control_wake(20ms));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    EXPECT_GE(elapsed.count(), 15); // 确实等满了超时（宽松下界防调度抖动）
}

// wake 后 wait 立即返回 true；标志被消费（第二次 wait 超时 false）。
// 多次 wake 合并为一次唤醒（condvar 标志语义，不排队计数）。
TEST(ClientRuntimeControlWakeTest, WakeReturnsImmediatelyAndConsumesFlag)
{
    asio::io_context io;
    aqua::runtime::ClientRuntime runtime(io, make_valid_config());

    runtime.wake_control();
    runtime.wake_control(); // 合并：不产生第二次唤醒
    const auto start = std::chrono::steady_clock::now();
    EXPECT_TRUE(runtime.wait_control_wake(2000ms));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    EXPECT_LT(elapsed.count(), 500);
    EXPECT_FALSE(runtime.wait_control_wake(10ms));
}

// 跨线程即时唤醒：另一线程（模拟 backend/平台回调线程）置 wake，
// 等待中的控制线程立刻返回 true——恢复延迟不等 500ms tick。
TEST(ClientRuntimeControlWakeTest, CrossThreadWakeIsImmediate)
{
    asio::io_context io;
    aqua::runtime::ClientRuntime runtime(io, make_valid_config());

    std::jthread waker([&runtime] {
        std::this_thread::sleep_for(30ms);
        runtime.wake_control();
    });
    const auto start = std::chrono::steady_clock::now();
    EXPECT_TRUE(runtime.wait_control_wake(5000ms));
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    EXPECT_LT(elapsed.count(), 1000); // 远小于超时；≈30ms + 调度
}

// notify_devices_changed 的唤醒接线**不再依赖 ioc.run()**（C5：旧实现
// post 到 ioc，ioc 不跑则永远不派发；新实现记录快照 + condvar 唤醒）。
// Created 态（未连接）调用安全：快照记录为基线，决策由 poll_control 兜底。
TEST(ClientRuntimeControlWakeTest, NotifyDevicesChangedWakesWithoutRunningIoc)
{
    asio::io_context io; // 有意不 run()
    aqua::runtime::ClientRuntime runtime(io, make_valid_config());

    runtime.notify_devices_changed(ids({ "android:2", "android:3" }));
    EXPECT_TRUE(runtime.wait_control_wake(1000ms));
    // 标志已消费。
    EXPECT_FALSE(runtime.wait_control_wake(10ms));
}

// 挂起设备事件期间 poll_control 安全（非 Running 决策为 no-op）：
// 窗口未到期不消费、到期消费不崩溃、终态裁决不受影响；stop 后仍安全。
TEST(ClientRuntimeControlWakeTest, PollControlServicesDeviceEventSafelyWhenNotRunning)
{
    asio::io_context io;
    aqua::runtime::ClientRuntime runtime(io, make_valid_config());

    runtime.notify_devices_changed(ids({ "android:2" }));
    // 窗口未到期：立即 poll 不决策，状态不变。
    EXPECT_EQ(runtime.poll_control(), aqua::runtime::ClientRuntime::ControlPoll::Continue);
    EXPECT_EQ(runtime.state(), aqua::runtime::RuntimeState::Created);
    // 到期后 poll：take_due 消费快照，非 Running 决策 no-op，不崩溃。
    std::this_thread::sleep_for(
        DeviceEventMergeWindow::kDeviceEventMergeWindow + 50ms);
    EXPECT_EQ(runtime.poll_control(), aqua::runtime::ClientRuntime::ControlPoll::Continue);
    EXPECT_EQ(runtime.state(), aqua::runtime::RuntimeState::Created);
    // stop 取消挂起窗口后再 notify/poll 仍安全（幂等 teardown 路径）。
    runtime.stop();
    runtime.notify_devices_changed(ids({ "android:4" }));
    EXPECT_EQ(runtime.poll_control(), aqua::runtime::ClientRuntime::ControlPoll::Continue);
}