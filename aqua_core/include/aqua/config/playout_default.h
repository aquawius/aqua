#ifndef AQUA_CONFIG_PLAYOUT_DEFAULT_H
#define AQUA_CONFIG_PLAYOUT_DEFAULT_H

// playout（自适应 target / 评估节奏）的产品默认值。
// 结构边界（最小/最大容量槽数、2/3 起步比例）仍留在 playout_config.h。

#include <cstdint>

namespace aqua::config {

// 历史固定 target 模式下的起步槽数；自适应模式由几何地板 + startup-target 注入。
inline constexpr std::uint32_t PLAYOUT_DEFAULT_INITIAL_TARGET_SLOTS = 4;

// PlayoutPolicyConfig 的默认值（controller 单独使用/测试未显式给值时）。
inline constexpr double PLAYOUT_DEFAULT_INITIAL_TARGET_MS = 30.0;
inline constexpr std::uint32_t PLAYOUT_DEFAULT_REANCHOR_AFTER_REJECTS = 3;
inline constexpr double PLAYOUT_DEFAULT_REANCHOR_COOLDOWN_MS = 56.0;
inline constexpr double PLAYOUT_DEFAULT_MAX_PLC_MS = 50.0;
inline constexpr double PLAYOUT_DEFAULT_PCM_FILL_MS = 50.0;
inline constexpr double PLAYOUT_DEFAULT_PCM_FADE_MS = 1.33;
inline constexpr double PLAYOUT_DEFAULT_CAPTURE_BLOCK_MS = 10.0;
inline constexpr double PLAYOUT_DEFAULT_STALL_CAP_MS = 44.0;
inline constexpr std::uint32_t PLAYOUT_DEFAULT_RESTART_GAP_MS = 100;
inline constexpr double PLAYOUT_DEFAULT_RESTART_LEAD_MS = 15.0;
inline constexpr double PLAYOUT_DEFAULT_LATE_REANCHOR_MS = 100.0;
inline constexpr double PLAYOUT_DEFAULT_TARGET_HEADROOM_MS = 20.0;
inline constexpr double PLAYOUT_DEFAULT_DRIFT_FLOOR_TC_MS = 10000.0;
inline constexpr double PLAYOUT_DEFAULT_DRIFT_FF_ERROR_BOUND = 0.0004;
inline constexpr double PLAYOUT_DEFAULT_DRIFT_COLD_BOUND = 0.0004;
inline constexpr double PLAYOUT_DEFAULT_DRIFT_FLOOR_MARGIN_MS = 2.0;
inline constexpr double PLAYOUT_DEFAULT_MAX_RISE_RATE_MS_PER_S = 5.0;
inline constexpr double PLAYOUT_DEFAULT_MAX_FALL_STEP_MS = 20.0;
inline constexpr double PLAYOUT_DEFAULT_TARGET_RESERVE_DECAY_MS = 30000.0;

// JitterEstimator 的默认 stall 阈值（包周期倍数）与组件单独使用时的毫秒默认值。
inline constexpr double ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS = 5.0;
inline constexpr double ESTIMATOR_COMPONENT_DEFAULT_STALL_THRESHOLD_MS = 50.0;
// auto = max(packet cycles, floor)；任意负值都表示 auto。
inline constexpr double ESTIMATOR_STALL_THRESHOLD_AUTO_MS = -1.0;

// target 评估周期：5s（秒级慢变设定值）。
inline constexpr std::uint64_t PLAYOUT_TARGET_EVAL_PERIOD_NS = 5'000'000'000;

// stall 事件触发评估的峰值阈值：高于干净 5G 的 18.9ms，低于拥塞瞬态 ~45ms。
inline constexpr double PLAYOUT_EVENT_EVAL_STALL_PEAK_MS = 30.0;

// 两次事件评估的最小真实时间间隔；<=0 = 关闭事件触发。
inline constexpr double PLAYOUT_EVENT_EVAL_MIN_INTERVAL_MS = 1000.0;

// 容量/起步 target 的默认毫秒值（与 ptime 解耦）。
inline constexpr double PLAYOUT_DEFAULT_CAPACITY_MS = 110.0;
inline constexpr double PLAYOUT_DEFAULT_STARTUP_TARGET_MS = 11.0;

} // namespace aqua::config

#endif // AQUA_CONFIG_PLAYOUT_DEFAULT_H
