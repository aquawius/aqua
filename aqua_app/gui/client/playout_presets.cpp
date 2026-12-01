#include "playout_presets.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <format>
#include <string>

namespace aqua::gui {
namespace {

// 预设表（毫秒口径，全部为显式值）。与 Android PlaybackPreset 同名同值；
// 改预设必须两端同步，避免桌面和手机在同一网络下得到不同播放窗口。
    struct PlayoutPresetRow {
        const char* label;
        const char* description;
        double capacity_ms;
        double startup_target_ms;
        double stall_peak_cap_ms;
        double stall_peak_decay_ms_per_sec;
        double stall_threshold_ms;
        double fixed_target_ms;
        double floor_target_ms;
        double event_eval_threshold_ms;
        double event_eval_interval_ms;
    };

    constexpr PlayoutPresetRow kPlayoutPresets[] = {
        { "极低延迟", "容量 58 / 起步 11 / 断流上限 15 ms。仅适合干净局域网；20 ms 包长可能被拒。",
            58.0, 11.0, 15.0, 10.0, -1.0, 0.0, 0.0, 30.0, 1000.0 },
        { "LAN", "容量 110 / 起步 18 / 断流上限 29 ms。有线或同网段直连。",
            110.0, 18.0, 29.0, 10.0, -1.0, 0.0, 0.0, 30.0, 1000.0 },
        { "WiFi 5GHz 延迟优先", "容量 110 / 起步 26 / 断流上限 36 ms。干净 5GHz 的首选，优先低延迟。",
            110.0, 26.0, 36.0, 10.0, -1.0, 0.0, 0.0, 30.0, 1000.0 },
        { "WiFi 5GHz 稳定优先", "容量 219 / 起步 50 / 断流上限 58 ms。5GHz 仍偶发突发时，用更高水位换连续。",
            219.0, 50.0, 58.0, 5.0, -1.0, 0.0, 0.0, 30.0, 1000.0 },
        { "WiFi 2.4GHz 稳定优先", "容量 320 / 起步 90 / 断流上限 60 ms。2.4GHz 实测需要明显更高水位。",
            320.0, 90.0, 60.0, 5.0, -1.0, 0.0, 0.0, 30.0, 1000.0 },
        { "公网", "容量 320 / 起步 110 / 断流上限 65 ms。跨地域、VPN、蜂窝网络。",
            320.0, 110.0, 65.0, 5.0, -1.0, 0.0, 0.0, 30.0, 1000.0 },
        { "弱网", "容量 400 / 起步 150 / target下限 150 / 断流上限 73 ms。移动网络边缘或拥塞 AP。",
            400.0, 150.0, 73.0, 5.0, -1.0, 0.0, 150.0, 30.0, 1000.0 },
        { "200 ms", "容量 438 / 起步 200 / target下限 200 / 断流上限 73 ms。能接受高延迟时使用。",
            438.0, 200.0, 73.0, 5.0, -1.0, 0.0, 200.0, 30.0, 1000.0 },
        { "恶劣", "容量 583 / 起步 250 / target下限 250 / 断流上限 88 ms。极差链路，延迟换连续，最后手段。",
            583.0, 250.0, 88.0, 3.0, -1.0, 0.0, 250.0, 30.0, 1000.0 },
        { "300 ms", "容量 700 / target下限 300 / 断流上限 100 ms。极限弱网；延迟不再作为约束。",
            700.0, 300.0, 100.0, 3.0, -1.0, 0.0, 300.0, 30.0, 1000.0 },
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
// headroom 数值引用 core 常量并格式化进文案：core 改值后 GUI 文案/数值不漂移；
// 依赖运行期 std::format，表本体因此是 const 而非 constexpr。
    const std::string kCapacityDesc = std::format(
        "环形缓冲的「容量」（吸收抖动与断流的本钱），不等于实际延迟；\n"
        "自动 target 的运行期上限是 T_max，取 capacity − ceil({:g}ms / ptime)。\n"
        "容量按会话 ptime 换算成槽后必须落在 4..1024 槽；毫秒口径与 ptime 解耦。",
        aqua::config::PLAYOUT_DEFAULT_TARGET_HEADROOM_MS);
    const std::string kFixedTargetDesc = std::format(
        "0 表示 自适应。>0 表示 固定 target：关闭全部自适应评估，按该毫秒值起步并保持。\n"
        "必须小于「容量 − {:g} ms」；固定模式下「起步目标」不参与。",
        aqua::config::PLAYOUT_DEFAULT_TARGET_HEADROOM_MS);
    const PlayoutParamSpec kParamSpecs[kPlayoutParamCount] = {
        { "缓冲容量", "ms", kCapacityDesc.c_str(),
            kPlayoutDefaultCapacityMs, 1.0, 2000.0, true },
        { "起步目标", "ms",
            "开播时 target 至少抬到这里（再与会话几何地板取大）。\n"
            "只影响开播，不是运行期硬下限；0 表示 只用几何地板。",
            kPlayoutDefaultStartupTargetMs, 0.0, 1000.0, true },
        { "断流应对上限", "ms",
            "一次断流（到达间隔突增）最多把 target 推多高；0 表示 关闭该机制。\n"
            "毫秒口径与 ptime 解耦：58 ms 在 2 ms / 5 ms 包下都是 58 ms。",
            kPlayoutDefaultStallPeakCapMs, 0.0, 500.0, true },
        { "断流记忆衰减", "ms/s",
            "断流峰值「被遗忘」的速度：每过 1 秒没有新断流，\n"
            "记住的峰值就减掉这么多；0 表示 永久保持（极值实验）。",
            kPlayoutDefaultStallPeakDecayMsPerSec, 0.0, 100.0, false },
        { "断流判定门槛", "ms",
            "到达间隔超过该值判为断流，该间隙不计入 J。\n"
            "-1 表示 自动（max(5 × 包时长, 15 ms)）；0 表示 关检测；>0 表示 精确毫秒门。",
            kPlayoutDefaultStallThresholdMs, -1.0, 300.0, true },
        { "固定目标", "ms", kFixedTargetDesc.c_str(),
            kPlayoutDefaultFixedTargetMs, 0.0, 1000.0, true },
        { "手工硬下限", "ms",
            "仅 u64 生产路径的持续 target 硬下限；0 表示 关闭。\n"
            "会持续抬高稳态延迟；必须严格小于 T_max，与固定目标互斥。",
            kPlayoutDefaultFloorTargetMs, 0.0, 1000.0, true },
        { "事件评估阈值", "ms",
            "一次 stall_peak 超过该值时立即评估 target（不等 5s 网格）；\n"
            "0 表示 关闭事件触发。仅自适应模式生效。",
            kPlayoutDefaultEventEvalThresholdMs, 0.0, 1000.0, true },
        { "事件评估间隔", "ms",
            "两次事件触发评估之间的最小真实间隔；阈值 >0 时必须 >0。\n"
            "只限速，不重排 5s 周期网格。",
            kPlayoutDefaultEventEvalIntervalMs, 0.0, 10000.0, true },
    };

    static_assert(static_cast<int>(sizeof(kParamSpecs) / sizeof(kParamSpecs[0]))
            == kPlayoutParamCount,
        "kPlayoutParamCount 与参数规格表长度不一致");

} // namespace

const PlayoutParamSpec (&playout_param_specs()) [kPlayoutParamCount] {
    return kParamSpecs;
}

PlayoutParams playout_effective(PlayoutParams raw)
{
    // 非有限值一律收敛到默认；其余按规格夹到编辑范围。0/-1 的哨兵语义保留。
    const auto clamp_value = [](double value, const PlayoutParamSpec& spec) {
        if (!std::isfinite(value)) {
            return spec.default_value;
        }
        return std::clamp(value, spec.min, spec.max);
    };
    raw.capacity_ms = clamp_value(raw.capacity_ms, kParamSpecs[0]);
    raw.startup_target_ms = clamp_value(raw.startup_target_ms, kParamSpecs[1]);
    raw.stall_peak_cap_ms = clamp_value(raw.stall_peak_cap_ms, kParamSpecs[2]);
    raw.stall_peak_decay_ms_per_sec
        = clamp_value(raw.stall_peak_decay_ms_per_sec, kParamSpecs[3]);
    raw.stall_threshold_ms = clamp_value(raw.stall_threshold_ms, kParamSpecs[4]);
    raw.fixed_target_ms = clamp_value(raw.fixed_target_ms, kParamSpecs[5]);
    raw.floor_target_ms = clamp_value(raw.floor_target_ms, kParamSpecs[6]);
    raw.event_eval_threshold_ms = clamp_value(raw.event_eval_threshold_ms, kParamSpecs[7]);
    raw.event_eval_interval_ms = clamp_value(raw.event_eval_interval_ms, kParamSpecs[8]);
    return raw;
}

double playout_param_get(const PlayoutParams& p, int index)
{
    switch (index) {
    case 0:
        return p.capacity_ms;
    case 1:
        return p.startup_target_ms;
    case 2:
        return p.stall_peak_cap_ms;
    case 3:
        return p.stall_peak_decay_ms_per_sec;
    case 4:
        return p.stall_threshold_ms;
    case 5:
        return p.fixed_target_ms;
    case 6:
        return p.floor_target_ms;
    case 7:
        return p.event_eval_threshold_ms;
    case 8:
        return p.event_eval_interval_ms;
    default:
        return 0.0;
    }
}

void playout_param_set(PlayoutParams& p, int index, double value)
{
    switch (index) {
    case 0:
        p.capacity_ms = static_cast<double>(std::llround(value));
        break;
    case 1:
        p.startup_target_ms = static_cast<double>(std::llround(value));
        break;
    case 2:
        p.stall_peak_cap_ms = static_cast<double>(std::llround(value));
        break;
    case 3:
        p.stall_peak_decay_ms_per_sec = value;
        break;
    case 4:
        p.stall_threshold_ms = static_cast<double>(std::llround(value));
        break;
    case 5:
        p.fixed_target_ms = static_cast<double>(std::llround(value));
        break;
    case 6:
        p.floor_target_ms = static_cast<double>(std::llround(value));
        break;
    case 7:
        p.event_eval_threshold_ms = static_cast<double>(std::llround(value));
        break;
    case 8:
        p.event_eval_interval_ms = static_cast<double>(std::llround(value));
        break;
    default:
        break;
    }
}

const char* playout_param_mode_label(int index, double value)
{
    switch (index) {
    case 1:
        return value == 0.0 ? "几何地板" : nullptr;
    case 2:
        return value == 0.0 ? "关闭" : nullptr;
    case 3:
        return value == 0.0 ? "永久" : nullptr;
    case 4:
        if (value < 0.0) {
            return "自动";
        }
        return value == 0.0 ? "关闭" : nullptr;
    case 5:
        return value == 0.0 ? "自适应" : nullptr;
    case 6:
        return value == 0.0 ? "关闭" : nullptr;
    case 7:
        return value == 0.0 ? "关闭" : nullptr;
    default:
        return nullptr;
    }
}

std::string playout_param_value_text(int index, double value)
{
    if (index < 0 || index >= kPlayoutParamCount) {
        return { };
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
    raw.floor_target_ms = row.floor_target_ms;
    raw.event_eval_threshold_ms = row.event_eval_threshold_ms;
    raw.event_eval_interval_ms = row.event_eval_interval_ms;
    return playout_effective(raw);
}

void playout_param_rows(int index, PlayoutParamRow (&out)[kPlayoutParamCount])
{
    const PlayoutParams p = playout_resolve(index);
    for (int i = 0; i < kPlayoutParamCount; ++i) {
        const PlayoutParamSpec& spec = kParamSpecs[i];
        out[i] = PlayoutParamRow { spec.name, spec.unit, spec.desc, playout_param_get(p, i) };
    }
}

std::string playout_preset_tooltip(int index)
{
    const PlayoutPresetRow& row = preset_row(index);
    PlayoutParamRow rows[kPlayoutParamCount];
    playout_param_rows(index, rows);

    std::string out;
    out.reserve(700);
    out += row.label;
    out += "\n";
    out += row.description;
    out += "\n\n";
    for (int i = 0; i < kPlayoutParamCount; ++i) {
        const PlayoutParamRow& r = rows[i];
        char line[128];
        std::snprintf(line, sizeof(line), "%s：%s\n", r.name,
            playout_param_value_text(i, r.value).c_str());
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
