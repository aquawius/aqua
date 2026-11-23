#ifndef AQUA_APP_GUI_PLAYOUT_PRESETS_H
#define AQUA_APP_GUI_PLAYOUT_PRESETS_H

// 网络预设（播放窗口档位）与参数规格的单一数据源。
// 预设表按**物理量（毫秒）**校准；Android 旧预设表的历史槽值只作为换算来源
// （kLegacyPlayoutSlotMs），GUI 不再用槽表达这些参数。
// 本模块同时是 UiState → ClientRuntimeConfig playout_* 字段的映射落点。
//
// 单位口径：GUI 的播放参数一律以**毫秒**表达，直链 core 的毫秒字段：
//   capacity_ms                 → playout_capacity_ms
//   startup_target_ms           → playout_startup_target_ms（只影响起步 target）
//   stall_peak_cap_ms           → playout_stall_peak_cap_ms（一次大 stall 的 target 上限）
//   stall_peak_decay_ms_per_sec → estimator_stall_peak_decay_ms_per_sec
//   stall_threshold_ms          → estimator_stall_threshold_ms（-1 = auto，0 = 关）
//   fixed_target_ms             → playout_fixed_target_ms（0 = 自适应）
// GUI 不再写 playout_capacity_slots / playout_startup_target_slots /
// playout_stall_peak_cap_slots / estimator_stall_threshold_packets——那些是 C ABI
// 的兼容字段，写它们会让毫秒口径在 GUI 里失效。旧 jb_adaptive=0 的"历史固定
// 4 槽"只作为迁移兼容标志保留（见 UiState::playout_legacy_fixed_four_slots）。

#include <string>

namespace aqua::gui {

// core 默认值（自定义值里字段为 0 = 不显式设置、取这些默认）。
// 与 aqua_core 的播放窗口默认参数保持一致，改动时两边同步。
constexpr double kPlayoutDefaultCapacityMs = 110.0;            // 容量（ms）
constexpr double kPlayoutDefaultStartupTargetMs = 11.0;        // 起步 target 抬升（ms）
constexpr double kPlayoutDefaultStallPeakCapMs = 44.0;         // stall 峰值上限（ms）
constexpr double kPlayoutDefaultStallPeakDecayMsPerSec = 20.0; // stall 峰值回落（ms/s）
constexpr double kPlayoutDefaultStallThresholdMs = -1.0;       // stall 门：-1 = auto
constexpr double kPlayoutDefaultFixedTargetMs = 0.0;           // 固定 target：0 = 自适应

// 旧 GUI 槽口径 → 毫秒的唯一换算因子：1000 × 175 / 48000 = 3.645833... ms/槽
// （PCM 默认 F=175 @48 kHz）。只用于读取旧 settings.ini / 解释旧预设表，绝不把
// 旧槽数直接当成毫秒数。
constexpr double kLegacyPlayoutSlotMs = 1000.0 * 175.0 / 48000.0;

// 档位总数（inline constexpr + cpp 内 static_assert 与表长对齐）。
inline constexpr int kPlayoutPresetCount = 11;

// 一次连接实际使用的 6 个播放参数（已解析：未显式设置的值已回落 core 默认）。
// 会话层映射 ClientRuntimeConfig 时用这个，不用自己再解析一遍。
// 「自定义配置」模式下 UiState::playout_custom 存的是**原始值**（0 = core 默认，
// 断流门 -1 = auto），组装连接配置时过一遍 playout_effective() 再交给会话层。
struct PlayoutParams {
    double capacity_ms = kPlayoutDefaultCapacityMs;
    double startup_target_ms = kPlayoutDefaultStartupTargetMs;
    double stall_peak_cap_ms = kPlayoutDefaultStallPeakCapMs;
    double stall_peak_decay_ms_per_sec = kPlayoutDefaultStallPeakDecayMsPerSec;
    double stall_threshold_ms = kPlayoutDefaultStallThresholdMs;
    double fixed_target_ms = kPlayoutDefaultFixedTargetMs;
};

// 参数规格：编辑（设置→高级的滑条）与展示（预设 tooltip / 只读值）共用一份，
// 保证滑条范围、默认值、文案三处永远讲同一套话。
struct PlayoutParamSpec {
    const char* name;     // 人话标签
    const char* unit;     // 单位（"ms" / "ms/s"）
    const char* desc;     // 口径说明（悬浮提示；可含换行）
    double default_value; // core 默认；原始值等于 unset_value 时取它
    double min;           // 编辑下限
    double max;           // 编辑上限
    bool integer;         // 整数参数（用 SliderInt）
    double unset_value;   // 原始值等于它 = 未显式设置/取默认（0 或 -1 = auto）
};

inline constexpr int kPlayoutParamCount = 6;

// 6 个参数的规格，顺序固定：容量 / 起步目标 / 断流应对上限 / 断流记忆衰减 /
// 断流判定门槛 / 固定目标（与 PlayoutParams 字段一一对应）。
const PlayoutParamSpec (&playout_param_specs())[kPlayoutParamCount];

// 原始值 → 有效值：未设置字段回落 core 默认，非有限/负值收敛到安全值。
// 预设解析与自定义配置共用。stall 门保留 -1 = auto / 0 = 关的哨兵语义。
PlayoutParams playout_effective(PlayoutParams raw);

// 按下标（与 playout_param_specs() 同一顺序）读写 PlayoutParams 的单个字段。
// 设置→高级的 6 条滑条靠它统一驱动，省掉 6 段重复的 widget 代码；
// 越界下标安全（get 返回 0 = core 默认，set 忽略）。
double playout_param_get(const PlayoutParams& p, int index);
void playout_param_set(PlayoutParams& p, int index, double value);

// 值本身是模式名时的显示文本：fixed_target_ms 0 = "自适应"、stall_threshold_ms
// -1 = "自动" / 0 = "关闭"；其余返回 nullptr（按数字显示）。
const char* playout_param_mode_label(int index, double value);

// 参数值的人话文本（模式名，或 "%g 单位"）：tooltip / 只读行共用。
std::string playout_param_value_text(int index, double value);

// 档位显示名（越界下标回落第 0 档）。
const char* playout_preset_label(int index);

// 解析档位 → 完整参数（未设置字段取 core 默认）。
PlayoutParams playout_resolve(int index);

// 一个参数的可展示行：滑条 tooltip 与设置→高级 tab 共用，保证两处口径一致。
struct PlayoutParamRow {
    const char* name;   // 参数名
    const char* unit;   // 单位
    const char* desc;   // 一句话口径说明
    double value;       // 解析后的有效值
    bool explicit_set;  // false = 取 core 默认
};

// 解析档位 → 6 个可展示行。
void playout_param_rows(int index, PlayoutParamRow (&out)[kPlayoutParamCount]);

// 悬浮提示全文：档位名 + 6 个参数（含"（core 默认）"标注）+ 生效时机。
std::string playout_preset_tooltip(int index);

} // namespace aqua::gui

#endif // AQUA_APP_GUI_PLAYOUT_PRESETS_H
