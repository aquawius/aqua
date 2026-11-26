#include "playout_presets.h"

#include <cmath>
#include <cstdio>
#include <string>

namespace aqua::gui {
namespace {

// 预设表（毫秒口径）。旧表是槽口径，换算因子见 kLegacyPlayoutSlotMs：
//   capacity / startup / stall cap 的旧非 0 槽数 × 3.645833 ms/槽，取整到 ms；
//   旧 0 = 取 core 默认（容量 110 / 起步 11 / stall 上限 44 / 衰减 20），不是 0 ms；
//   旧 stall 门槛 0 = 旧版的"取 core 默认"（5 个包周期），这里改为 core 默认的
//   auto（-1），与 CLI 零参数一致；旧包周期数值本身不换算。
//   旧欠载惩罚已无实现，整项删除。
// 例：旧「极低延迟」16 槽 = 58.33 → 58 ms；旧「50 ms」14 槽 = 51.04 → 51 ms。
// 字段为 0 = 不显式设置、取 core 默认；stall 门槛的 unset 哨兵是 -1（auto）。
struct PlayoutPresetRow {
    const char* label;
    const char* short_hint;
    double capacity_ms = 0.0;
    double startup_target_ms = 0.0;
    double stall_peak_cap_ms = 0.0;
    double stall_peak_decay_ms_per_sec = 0.0;
    double stall_threshold_ms = kPlayoutDefaultStallThresholdMs;
    double fixed_target_ms = 0.0;
};

constexpr PlayoutPresetRow kPlayoutPresets[] = {
    // 「极低延迟」的断流上限跟 Android 同名档对齐为 15 ms。若只把容量压到 58 ms
    // 而断流上限留默认 44 ms，在 2 ms ptime 下 44 ms 已超过 T_max（58 ms 容量 →
    // 38 ms），上限永远不起作用，还会让设置页出现"上限高于运行期结构上限"的
    // 自相矛盾。15 ms 在常见 ptime 下都低于 T_max；衰减仍取 core 默认 20 ms/s。
    { "极低延迟", "容量 58 ms", 58.0, 0.0, 15.0 },
    { "LAN", "起步 18 ms", 0.0, 18.0, 29.0, 10.0 },
    { "Wi-Fi", "起步 26 ms", 0.0, 26.0, 36.0, 10.0 },
    { "Wi-Fi 稳定", "起步 33 ms", 0.0, 33.0, 44.0, 10.0 },
    { "Wi-Fi 拥挤", "起步 44 ms", 0.0, 44.0, 51.0, 10.0 },
    { "公网", "容量 219 ms", 219.0, 44.0, 58.0, 5.0 },
    { "50 ms", "起步 51 ms", 219.0, 51.0, 58.0, 5.0 },
    { "100 ms", "起步 98 ms", 219.0, 98.0, 58.0, 5.0 },
    { "弱网", "容量 292 ms", 292.0, 117.0, 58.0, 5.0 },
    { "200 ms", "起步 201 ms", 438.0, 201.0, 73.0, 5.0 },
    { "恶劣", "容量 583 ms", 583.0, 292.0, 88.0, 3.0 },
};

static_assert(static_cast<int>(sizeof(kPlayoutPresets) / sizeof(kPlayoutPresets[0])) == kPlayoutPresetCount,
    "kPlayoutPresetCount 与预设表长度不一致");

const PlayoutPresetRow& preset_row(int index)
{
    if (index < 0 || index >= kPlayoutPresetCount) {
        index = 0; // 越界回落第 0 档（UI 下标由 UiState 夹住，这里双保险）
    }
    return kPlayoutPresets[index];
}

// 参数规格表（定义见 playout_presets.h 的 PlayoutParamSpec）。
// 文案对齐 core 注释与 CLI help；改语义时三处一起改。
constexpr PlayoutParamSpec kParamSpecs[kPlayoutParamCount] = {
    { "缓冲容量", "ms",
      "环形缓冲的「容量」（吸收抖动与断流的本钱），不等于实际延迟；\n"
      "自动 target 的运行期上限是 T_max = capacity − ceil(20ms / ptime)\n"
      "（默认 110ms / 2ms 包 ⇒ 90ms），2/3 只约束起步 target。\n"
      "容量按会话 ptime 换算成槽后必须落在 4..1024 槽：\n"
      "太小会被拒（如 58ms 在 20ms 包下只有 3 槽），太大也会被拒\n"
      "（2ms 包下 2048ms 已是 1024 槽上限）。毫秒口径与 ptime 解耦。\n"
      "0 = 默认 110 ms。",
      kPlayoutDefaultCapacityMs, 0.0, 2000.0, true, 0.0 },
    { "起步目标", "ms",
      "自动 target 的起步抬升量：开播时 target 至少抬到这里\n"
      "（再与会话几何地板取大）。只影响开播，不是运行期硬下限。\n"
      "0 = 默认 11 ms。",
      kPlayoutDefaultStartupTargetMs, 0.0, 1000.0, true, 0.0 },
    { "断流应对上限", "ms",
      "一次断流（到达间隔突增）最多把 target 推多高。\n"
      "毫秒口径与 ptime 解耦：58 ms 在 2 ms / 5 ms 包下都是 58 ms。\n"
      "0 = 默认 44 ms（本界面 0 = 默认，不是关闭）。",
      kPlayoutDefaultStallPeakCapMs, 0.0, 500.0, true, 0.0 },
    { "断流记忆衰减", "ms/s",
      "断流峰值「被遗忘」的速度：每过 1 秒没有新断流，\n"
      "记住的峰值就减掉这么多。\n"
      "0 = 默认 20 ms/s（本界面 0 = 默认，不是永久保持）。",
      kPlayoutDefaultStallPeakDecayMsPerSec, 0.0, 100.0, false, 0.0 },
    { "断流判定门槛", "ms",
      "到达间隔超过该值判为断流，该间隙不计入 J。\n"
      "-1 = 自动（默认，max(5 × 包时长, 15 ms)）；\n"
      "0 = 关检测（所有间隙计入 J）；>0 = 精确毫秒门。",
      kPlayoutDefaultStallThresholdMs, -1.0, 300.0, true, -1.0 },
    { "固定目标", "ms",
      "0 = 自适应（默认）。>0 = 固定 target：关闭全部自适应评估，\n"
      "按该毫秒值起步并保持。必须小于「容量 − 20 ms」；\n"
      "固定模式下「起步目标」不参与。",
      kPlayoutDefaultFixedTargetMs, 0.0, 1000.0, true, 0.0 },
};

} // namespace

const PlayoutParamSpec (&playout_param_specs())[kPlayoutParamCount]
{
    return kParamSpecs;
}

PlayoutParams playout_effective(PlayoutParams raw)
{
    // 默认值只有 kParamSpecs 一份：preset / UI / 持久化迁移都从这里取。
    // 非有限值一律收敛到默认：GUI 自己写出来的值不会非有限，但手改的
    // settings.ini / 旧版本文件可能带 NaN，不能让它一路进 core。
    if (!std::isfinite(raw.capacity_ms) || raw.capacity_ms <= 0.0) {
        raw.capacity_ms = kParamSpecs[0].default_value;
    }
    if (!std::isfinite(raw.startup_target_ms) || raw.startup_target_ms < 0.0) {
        raw.startup_target_ms = kParamSpecs[1].default_value;
    } else if (raw.startup_target_ms == 0.0) {
        // GUI 的 0 = 取 core 默认（不是 core 的"只用几何地板"）。
        raw.startup_target_ms = kParamSpecs[1].default_value;
    }
    if (!std::isfinite(raw.stall_peak_cap_ms) || raw.stall_peak_cap_ms <= 0.0) {
        raw.stall_peak_cap_ms = kParamSpecs[2].default_value;
    }
    if (!std::isfinite(raw.stall_peak_decay_ms_per_sec)
        || raw.stall_peak_decay_ms_per_sec <= 0.0) {
        raw.stall_peak_decay_ms_per_sec = kParamSpecs[3].default_value;
    }
    // stall 门：< 0 = auto（保留 -1 哨兵），0 = 关，>0 = 精确毫秒。
    if (!std::isfinite(raw.stall_threshold_ms) || raw.stall_threshold_ms < 0.0) {
        raw.stall_threshold_ms = kParamSpecs[4].default_value;
    }
    // 固定 target：0 = 自适应，负值/非有限 = 回到自适应。
    if (!std::isfinite(raw.fixed_target_ms) || raw.fixed_target_ms < 0.0) {
        raw.fixed_target_ms = kParamSpecs[5].default_value;
    }
    return raw;
}

// 下标 ↔ 字段的唯一映射（顺序 = kParamSpecs = PlayoutParams 字段声明顺序）。
// 加参数时：先改 kParamSpecs，再在这里补 case，两处顺序必须一致。
double playout_param_get(const PlayoutParams& p, int index)
{
    switch (index) {
    case 0: return p.capacity_ms;
    case 1: return p.startup_target_ms;
    case 2: return p.stall_peak_cap_ms;
    case 3: return p.stall_peak_decay_ms_per_sec;
    case 4: return p.stall_threshold_ms;
    case 5: return p.fixed_target_ms;
    default: return 0.0;
    }
}

void playout_param_set(PlayoutParams& p, int index, double value)
{
    switch (index) {
    case 0: p.capacity_ms = static_cast<double>(std::llround(value)); break;
    case 1: p.startup_target_ms = static_cast<double>(std::llround(value)); break;
    case 2: p.stall_peak_cap_ms = static_cast<double>(std::llround(value)); break;
    case 3: p.stall_peak_decay_ms_per_sec = value; break;
    case 4: p.stall_threshold_ms = static_cast<double>(std::llround(value)); break;
    case 5: p.fixed_target_ms = static_cast<double>(std::llround(value)); break;
    default: break;
    }
}

const char* playout_param_mode_label(int index, double value)
{
    if (index == 4) {
        if (value < 0.0) {
            return "自动";
        }
        if (value == 0.0) {
            return "关闭";
        }
        return nullptr;
    }
    if (index == 5 && value == 0.0) {
        return "自适应";
    }
    return nullptr;
}

std::string playout_param_value_text(int index, double value)
{
    if (index < 0 || index >= kPlayoutParamCount) {
        return {};
    }
    const PlayoutParamSpec& spec = kParamSpecs[index];
    if (const char* mode = playout_param_mode_label(index, value); mode != nullptr) {
        return mode;
    }
    char buf[64];
    if (spec.integer) {
        std::snprintf(buf, sizeof(buf), "%d %s", static_cast<int>(std::llround(value)), spec.unit);
    } else {
        std::snprintf(buf, sizeof(buf), "%g %s", value, spec.unit);
    }
    return buf;
}

const char* playout_preset_label(int index)
{
    return preset_row(index).label;
}

PlayoutParams playout_resolve(int index)
{
    const PlayoutPresetRow& row = preset_row(index);
    PlayoutParams raw;
    raw.capacity_ms = row.capacity_ms;
    raw.startup_target_ms = row.startup_target_ms;
    raw.stall_peak_cap_ms = row.stall_peak_cap_ms;
    raw.stall_peak_decay_ms_per_sec = row.stall_peak_decay_ms_per_sec;
    raw.stall_threshold_ms = row.stall_threshold_ms;
    raw.fixed_target_ms = row.fixed_target_ms;
    return playout_effective(raw);
}

void playout_param_rows(int index, PlayoutParamRow (&out)[kPlayoutParamCount])
{
    const PlayoutPresetRow& row = preset_row(index);
    const PlayoutParams p = playout_resolve(index);

    struct Source {
        double value; // 表内原值（等于 spec.unset_value = 未显式设置）
        double resolved;
    };
    const Source sources[kPlayoutParamCount] = {
        { row.capacity_ms, p.capacity_ms },
        { row.startup_target_ms, p.startup_target_ms },
        { row.stall_peak_cap_ms, p.stall_peak_cap_ms },
        { row.stall_peak_decay_ms_per_sec, p.stall_peak_decay_ms_per_sec },
        { row.stall_threshold_ms, p.stall_threshold_ms },
        { row.fixed_target_ms, p.fixed_target_ms },
    };

    for (int i = 0; i < kPlayoutParamCount; ++i) {
        const PlayoutParamSpec& spec = kParamSpecs[i];
        out[i] = PlayoutParamRow { spec.name, spec.unit, spec.desc,
            sources[i].resolved, sources[i].value != spec.unset_value };
    }
}

std::string playout_preset_tooltip(int index)
{
    const PlayoutPresetRow& row = preset_row(index);
    PlayoutParamRow rows[kPlayoutParamCount];
    playout_param_rows(index, rows);

    std::string out;
    out.reserve(500);
    out += row.label;
    out += "（";
    out += row.short_hint;
    out += "）\n";
    for (int i = 0; i < kPlayoutParamCount; ++i) {
        const PlayoutParamRow& r = rows[i];
        char line[128];
        std::snprintf(line, sizeof(line), "%s：%s%s\n",
            r.name, playout_param_value_text(i, r.value).c_str(),
            r.explicit_set ? "" : "（core 默认）");
        out += line;
    }
    out += "\n改动于下次连接生效。";
    if (index == 0) {
        out += "\n注意：58 ms 在 20 ms 打包时长下只换算成 3 槽，低于 core 的 4 槽下限，"
               "连接会被拒绝；本档要求更短的 ptime（2/5/10 ms）。";
    }
    return out;
}

} // namespace aqua::gui
