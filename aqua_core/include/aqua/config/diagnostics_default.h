#ifndef AQUA_CONFIG_DIAGNOSTICS_DEFAULT_H
#define AQUA_CONFIG_DIAGNOSTICS_DEFAULT_H

// 诊断/日志节奏的产品默认值。

#include <chrono>
#include <cstdint>

namespace aqua::config {

// 诊断快照刷新间隔。
inline constexpr std::chrono::milliseconds DIAGNOSTICS_SNAPSHOT_INTERVAL { 1000 };

// 热路径错误日志节流。
inline constexpr std::int64_t LOG_THROTTLE_INTERVAL_NS = 1'000'000'000;

// push 拒绝汇总日志节流（ms）。
inline constexpr double LOG_REJECT_INTERVAL_MS = 1000.0;

} // namespace aqua::config

#endif // AQUA_CONFIG_DIAGNOSTICS_DEFAULT_H
