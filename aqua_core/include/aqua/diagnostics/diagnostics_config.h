#ifndef AQUA_DIAGNOSTICS_DIAGNOSTICS_CONFIG_H
#define AQUA_DIAGNOSTICS_DIAGNOSTICS_CONFIG_H

// 诊断层的节奏常量（唯一一处；数值口径见 doc/configuration.md §5）。
//
// 本文件只放"多久采一次/打一次"这类节奏，不放字段语义（字段契约在
// client_diagnostics_snapshot.h / server_diagnostics_snapshot.h，读法在
// doc/diagnostics.md，日志点位见 §8）。
//
// 为什么单独成文件而不是留在 runtime_config.h：诊断是独立关注点，它的节奏
// 被 CLI 的两个 main 使用，与 runtime 的生命周期无关；混在 runtime_config.h
// 里会让"改诊断密度"看起来像在动运行期参数。

#include <chrono>
#include <cstdint>

namespace aqua::config {

// 诊断快照与输出节奏：CLI 的 diag 线程按此周期刷新一次聚合快照并打一行。
// 与运行期的 control poll（RUNTIME_CONTROL_POLL_INTERVAL，500ms）是两条独立
// 的节奏：poll 负责终态裁决，本值只负责"多久看一眼"。
inline constexpr std::chrono::milliseconds DIAGNOSTICS_SNAPSHOT_INTERVAL { 1000 };

// 热路径错误日志的节流间隔：首条即时，此后同一类错误至多每间隔打一条
// （附累计次数）。同步日志不能刷屏 RT/pacing 路径——逐包打会淹没第一现场，
// 也会把调度抖动打进音频链路。
inline constexpr std::int64_t LOG_THROTTLE_INTERVAL_NS = 1'000'000'000;

// push 拒绝汇总日志的节流周期（ms）。首次拒绝立即打，之后最多每本周期一行；
// 行内给出与上次打印之间的增量（累计计数器的差分）。同样是**日志节奏**。
inline constexpr double LOG_REJECT_INTERVAL_MS = 1000.0;

} // namespace aqua::config

#endif // AQUA_DIAGNOSTICS_DIAGNOSTICS_CONFIG_H
