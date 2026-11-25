#ifndef AQUA_CONFIG_PLAYBACK_CONFIG_H
#define AQUA_CONFIG_PLAYBACK_CONFIG_H

// 回放模块的常量。结构定义在 aqua/audio/playback/audio_playback_config.h。
// 本文件只允许常量。

#include <chrono>

namespace aqua::config {

// 设备丢失/跟随/路由 settle 的重试预算。
inline constexpr std::chrono::seconds PLAYBACK_RETRY_WINDOW { 10 };
inline constexpr unsigned PLAYBACK_MAX_ERROR_RESTARTS = 3;
inline constexpr std::chrono::seconds PLAYBACK_FOLLOW_WINDOW { 10 };
inline constexpr unsigned PLAYBACK_MAX_FOLLOWS = 3;
inline constexpr std::chrono::milliseconds PLAYBACK_FOLLOW_COALESCE { 200 };
inline constexpr std::chrono::milliseconds PLAYBACK_ROUTE_SETTLE_WINDOW { 400 };
inline constexpr std::chrono::milliseconds PLAYBACK_SETTLE_RETRY_INTERVAL { 200 };
inline constexpr std::chrono::seconds PLAYBACK_SETTLE_WINDOW { 5 };
inline constexpr unsigned PLAYBACK_MAX_SETTLE_RESTARTS = 8;

// 链末回滚的有界重试（tick pacing）。
inline constexpr unsigned PLAYBACK_SWITCH_RETRY_ATTEMPTS = 4;
inline constexpr std::chrono::milliseconds PLAYBACK_SWITCH_RETRY_BACKOFF { 200 };

} // namespace aqua::config

#endif // AQUA_CONFIG_PLAYBACK_CONFIG_H
