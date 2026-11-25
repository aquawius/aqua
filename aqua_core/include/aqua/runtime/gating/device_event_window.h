#ifndef AQUA_RUNTIME_GATING_DEVICE_EVENT_WINDOW_H
#define AQUA_RUNTIME_GATING_DEVICE_EVENT_WINDOW_H

// doc/architecture.md §8.4「门与静止」之一：设备快照通知的 1s 合并窗口。
// 从 client_runtime.h 抽出，与 PushGate / ResyncQuiescence 同族。

#include "aqua/audio/devices/audio_device.h"
#include "aqua/config/runtime_config.h"

#include <chrono>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace aqua::runtime {

// 设备事件合并窗口（设备事务离开网络 ioc，替代旧 asio steady_timer 合并）。
// notify_devices_changed 在任意线程 record 快照：**首份通知钉死 1s deadline**，
// 窗口内后续通知只覆盖快照、不重置 deadline（蓝牙连接风暴常伴随多次 add/remove，
// 到期只决策一次，最新快照胜出）。控制线程在 poll_control 里 take_due 统一消费。
// 跨线程状态全部由 mutex_ 守护；临界区只有快照 move 与标量读写，不做设备事务。
// now 参数缺省取真实 steady_clock，测试可注入假时钟确定性覆盖合并时序。
class DeviceEventMergeWindow {
public:
    // 合并窗口时长（doc/devices_and_switching.md §6.1：1s，最新快照胜出）。
    static constexpr auto kDeviceEventMergeWindow = config::DEVICE_EVENT_MERGE_WINDOW;

    void record(std::vector<audio::AudioDeviceId> present_ids,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
    {
        std::lock_guard lock(mutex_);
        pending_ids_ = std::move(present_ids);
        if (!pending_) {
            pending_ = true;
            deadline_ = now + kDeviceEventMergeWindow;
        }
    }

    // 到期消费：返回最新快照并清空 pending（一次性决策）；未到期/无事件返回
    // nullopt。空 vector 是合法快照（设备全空），与"无事件"（nullopt）可区分。
    [[nodiscard]] std::optional<std::vector<audio::AudioDeviceId>> take_due(
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
    {
        std::lock_guard lock(mutex_);
        if (!pending_ || now < deadline_) {
            return std::nullopt;
        }
        pending_ = false;
        return std::optional<std::vector<audio::AudioDeviceId>>(std::move(pending_ids_));
    }

    // stop 路径取消挂起窗口（对称旧 device_event_timer_.cancel()）：不决策。
    void cancel() noexcept
    {
        std::lock_guard lock(mutex_);
        pending_ = false;
        pending_ids_.clear();
    }

private:
    std::mutex mutex_;
    bool pending_ = false;
    std::vector<audio::AudioDeviceId> pending_ids_;
    std::chrono::steady_clock::time_point deadline_ { };
};

} // namespace aqua::runtime

#endif // AQUA_RUNTIME_GATING_DEVICE_EVENT_WINDOW_H
