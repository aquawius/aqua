#ifndef AQUA_APP_GUI_PLAYOUT_PRESETS_H
#define AQUA_APP_GUI_PLAYOUT_PRESETS_H

// 网络预设（播放窗口档位）与参数规格的单一数据源。
// 预设表按**物理量（毫秒）**校准；GUI 不再用槽或包周期表达这些参数。
// 本模块同时是 UiState → ClientRuntimeConfig playout_* 字段的映射落点。
//
// 单位口径：GUI 的播放参数一律以**毫秒**表达，直链 core 的毫秒字段。
// 9 个参数与 CLI 一一对应：
//   capacity_ms                 → playout_capacity_ms
//   startup_target_ms           → playout_startup_target_ms（0 = 只用几何地板）
//   stall_peak_cap_ms           → playout_stall_peak_cap_ms（0 = 关闭该机制）
//   stall_peak_decay_ms_per_sec → estimator_stall_peak_decay_ms_per_sec（0 = 永久）
//   stall_threshold_ms          → estimator_stall_threshold_ms（<0 = auto，0 = 关）
//   fixed_target_ms             → playout_fixed_target_ms（0 = 自适应）
//   floor_target_ms             → playout_floor_target_ms（0 = 关闭）
//   event_eval_threshold_ms     → event_eval_stall_peak_ms（0 = 关闭事件触发）
//   event_eval_interval_ms      → playout_event_eval_min_interval_ms
// GUI 不再写槽/包周期覆盖字段；这里的值都是**显式值**，不再用 0 表示"取默认"。
// 预设表负责把档位解析成这 9 个显式值。

#include <aqua/config/playout_config.h>

#include <string>

namespace aqua::gui {

// core 默认值直接从 core 常量取，避免 GUI 与 policy 默认值漂移。
constexpr double kPlayoutDefaultCapacityMs = aqua::config::PLAYOUT_DEFAULT_CAPACITY_MS;
constexpr double kPlayoutDefaultStartupTargetMs = aqua::config::PLAYOUT_DEFAULT_STARTUP_TARGET_MS;
constexpr double kPlayoutDefaultStallPeakCapMs = aqua::config::PLAYOUT_DEFAULT_STALL_CAP_MS;
constexpr double kPlayoutDefaultStallPeakDecayMsPerSec
    = aqua::config::ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC;
constexpr double kPlayoutDefaultStallThresholdMs
    = aqua::config::ESTIMATOR_STALL_THRESHOLD_AUTO_MS;
constexpr double kPlayoutDefaultFixedTargetMs = 0.0;
constexpr double kPlayoutDefaultFloorTargetMs = 0.0;
constexpr double kPlayoutDefaultEventEvalThresholdMs
    = aqua::config::PLAYOUT_EVENT_EVAL_STALL_PEAK_MS;
constexpr double kPlayoutDefaultEventEvalIntervalMs
    = aqua::config::PLAYOUT_EVENT_EVAL_MIN_INTERVAL_MS;

// 档位总数（inline constexpr + cpp 内 static_assert 与表长对齐）。
inline constexpr int kPlayoutPresetCount = 10;

// 一次连接实际使用的 9 个播放参数（全部是显式毫秒值；0/-1 的哨兵语义与 CLI 相同）。
struct PlayoutParams {
    double capacity_ms = kPlayoutDefaultCapacityMs;
    double startup_target_ms = kPlayoutDefaultStartupTargetMs;
    double stall_peak_cap_ms = kPlayoutDefaultStallPeakCapMs;
    double stall_peak_decay_ms_per_sec = kPlayoutDefaultStallPeakDecayMsPerSec;
    double stall_threshold_ms = kPlayoutDefaultStallThresholdMs;
    double fixed_target_ms = kPlayoutDefaultFixedTargetMs;
    double floor_target_ms = kPlayoutDefaultFloorTargetMs;
    double event_eval_threshold_ms = kPlayoutDefaultEventEvalThresholdMs;
    double event_eval_interval_ms = kPlayoutDefaultEventEvalIntervalMs;
};

// 参数规格：编辑（设置→高级的滑条）与展示（预设 tooltip / 只读值）共用一份。
struct PlayoutParamSpec {
    const char* name;     // 人话标签
    const char* unit;     // 单位（"ms" / "ms/s"）
    const char* desc;     // 口径说明（悬浮提示；可含换行）
    double default_value; // core 默认
    double min;           // 编辑下限
    double max;           // 编辑上限
    bool integer;         // 整数参数（用 SliderInt）
};

inline constexpr int kPlayoutParamCount = 9;

// 9 个参数的规格，顺序固定：容量 / 起步目标 / 断流应对上限 / 断流记忆衰减 /
// 断流判定门槛 / 固定目标 / 手工硬下限 / 事件评估阈值 / 事件评估间隔。
const PlayoutParamSpec (&playout_param_specs())[kPlayoutParamCount];

// 逐项收敛：非有限值回到默认，并把值夹到规格范围；0/-1 哨兵语义保持不变。
PlayoutParams playout_effective(PlayoutParams raw);

// 按下标读写 PlayoutParams 的单个字段。
double playout_param_get(const PlayoutParams& p, int index);
void playout_param_set(PlayoutParams& p, int index, double value);

// 值本身是模式名时的显示文本：startup 0="几何地板"、stall cap 0="关闭"、
// decay 0="永久"、stall threshold <0="自动"/0="关闭"、fixed 0="自适应"、
// floor 0="关闭"、event threshold 0="关闭"；其余返回 nullptr（按数字显示）。
const char* playout_param_mode_label(int index, double value);

// 参数值的人话文本（模式名，或 "%g 单位"）：tooltip / 只读行共用。
std::string playout_param_value_text(int index, double value);

// 档位显示名（越界下标回落第 0 档）。
const char* playout_preset_label(int index);

// 解析档位 → 完整显式参数。
PlayoutParams playout_resolve(int index);

// 一个参数的可展示行：滑条 tooltip 与设置→高级 tab 共用。
struct PlayoutParamRow {
    const char* name;   // 参数名
    const char* unit;   // 单位
    const char* desc;   // 一句话口径说明
    double value;       // 有效值
};

// 解析档位 → 9 个可展示行。
void playout_param_rows(int index, PlayoutParamRow (&out)[kPlayoutParamCount]);

// 悬浮提示全文：档位名 + 9 个参数（含模式名）+ 生效时机。
std::string playout_preset_tooltip(int index);

} // namespace aqua::gui

#endif // AQUA_APP_GUI_PLAYOUT_PRESETS_H
