#ifndef AQUA_CONFIG_CAPTURE_CONFIG_H
#define AQUA_CONFIG_CAPTURE_CONFIG_H

// 采集模块的常量。结构定义在 aqua/audio/capture/audio_capture_config.h。
// 本文件只允许常量。

#include <chrono>
#include <cstdint>

namespace aqua::config {

// 采集错误驱动 restart 预算：10s 窗口内最多 3 次，耗尽即 Fatal
// （采集无法提供所请求的声源）。对称 PLAYBACK_MAX_ERROR_RESTARTS。
inline constexpr std::chrono::seconds CAPTURE_RETRY_WINDOW { 10 };
inline constexpr unsigned CAPTURE_MAX_ERROR_RESTARTS = 3;
// 默认设备跟随额度（与错误预算完全独立）：
// 用户改系统默认设备不是设备丢失；耗尽只暂停本窗口的跟随
// ，当前设备上的流继续跑，绝不 Fatal。
// 对称 PLAYBACK_FOLLOW_WINDOW / PLAYBACK_MAX_FOLLOWS。
inline constexpr std::chrono::seconds CAPTURE_FOLLOW_WINDOW { 10 };
inline constexpr unsigned CAPTURE_MAX_FOLLOWS = 3;

// CaptureTimeline 的 QPC 缺口判定与单次跳变上限。
inline constexpr std::uint64_t CAPTURE_GAP_THRESHOLD_NS = 1'000'000;
inline constexpr std::uint64_t CAPTURE_MAX_SKIP_NS = 1'000'000'000;

} // namespace aqua::config

#endif // AQUA_CONFIG_CAPTURE_CONFIG_H
