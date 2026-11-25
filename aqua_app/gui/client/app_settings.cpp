#include "app_settings.h"

#include "playout_presets.h"
#include "log_buffer.h"
#include "settings_io.h"
#include "ui_state.h"

#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <string>

// 客户端偏好持久化：只保存**用户偏好**（主题 / 字体 / 刷新率 / 连接参数 / 播放窗口
// 参数 / 日志视图），不保存运行期状态（会话、指标、日志缓冲、窗口开关）。
//
// 通用的 key=value 读写与目录规则在 common/settings_io.*（server 端共用同一份）；
// 本文件只负责"UiState ↔ 键值表"的映射与范围钳制。

namespace aqua::gui {
namespace {

void appendf(std::string& out, const char* fmt, ...)
{
    // 先量长度再按需扩容：固定 256 字节缓冲会静默截断长值（client_name / 设备 id
    // 都在这个文件里写），截断时行尾的 \n 也会一起丢掉，下一行就被粘上来。
    va_list args;
    va_start(args, fmt);
    va_list measure;
    va_copy(measure, args);
    const int need = std::vsnprintf(nullptr, 0, fmt, measure);
    va_end(measure);
    if (need > 0) {
        const std::size_t at = out.size();
        out.resize(at + static_cast<std::size_t>(need) + 1);
        std::vsnprintf(out.data() + at, static_cast<std::size_t>(need) + 1, fmt, args);
        out.resize(at + static_cast<std::size_t>(need));
    }
    va_end(args);
}

} // namespace

std::string data_dir()
{
    return settings_data_dir("aqua-client");
}

std::string settings_path()
{
    return settings_file_path("aqua-client");
}

void load_settings(UiState& s)
{
    const std::vector<SettingEntry> entries = read_settings(settings_path());
    if (entries.empty()) {
        return; // 首次启动 / 空文件：全用默认值
    }
    const auto find = [&entries](const char* key) -> const std::string* {
        return find_setting(entries, key);
    };
    const auto as_int = [&find](const char* key, long& out) {
        const std::string* v = find(key);
        return v != nullptr && parse_setting_int(*v, out);
    };
    const auto as_double = [&find](const char* key, double& out) {
        const std::string* v = find(key);
        return v != nullptr && parse_setting_double(*v, out);
    };
    const auto as_bool = [&find](const char* key, bool& out) {
        const std::string* v = find(key);
        return v != nullptr && parse_setting_bool(*v, out);
    };

    // settings_version：v2 起播放参数使用毫秒键。读取路径仍逐键"新键优先、旧键
    // 回退"；版本号只用于确认文件代际，旧文件首次启动时提示一次迁移。
    long settings_version = 1;
    (void)as_int("settings_version", settings_version);
    if (settings_version < 2) {
        log_buffer().append(kLogInfo,
            "settings: migrating legacy jb_* playout keys to milliseconds (settings_version=2)");
    }

    // ---- 外观 ----
    if (long v = 0; as_int("theme", v)) {
        s.theme = static_cast<Theme>(std::clamp<long>(v, 0, 2));
    }
    if (long v = 0; as_int("density", v)) {
        s.density = static_cast<Density>(std::clamp<long>(v, 0, 2));
    }
    if (double v = 0.0; as_double("rounding", v)) {
        s.rounding = static_cast<float>(std::clamp(v, 0.0, 10.0));
    }
    if (long v = 0; as_int("font_size", v)) {
        s.font_size = static_cast<int>(std::clamp<long>(v, 12, 24));
    }
    if (long v = 0; as_int("frame_rate", v)) {
        s.frame_rate_mode = static_cast<int>(std::clamp<long>(v, 0, kFrameRateModeCount - 1));
    }

    // ---- 连接参数 ----
    // 设备选择刻意不持久化：WASAPI / AAudio 的 endpoint id 跨进程不稳定，
    // 存下标下次指向另一台设备，比"不记住"更糟。
    if (const std::string* v = find("server_ip")) {
        copy_cstr_utf8(s.server_ip, sizeof(s.server_ip), *v);
    }
    if (const std::string* v = find("server_port")) {
        copy_cstr_utf8(s.server_port, sizeof(s.server_port), *v);
    }
    if (const std::string* v = find("udp_port")) {
        copy_cstr_utf8(s.udp_port, sizeof(s.udp_port), *v);
    }
    if (const std::string* v = find("client_name")) {
        copy_cstr_utf8(s.client_name, sizeof(s.client_name), *v);
    }
    if (long v = 0; as_int("preset", v)) {
        s.preset_index = static_cast<int>(std::clamp<long>(v, 0, kPlayoutPresetCount - 1));
    }
    as_bool("custom_config", s.custom_config);
    as_bool("auto_reconnect", s.auto_reconnect);
    if (long v = 0; as_int("reconnect_delay", v)) {
        s.reconnect_delay_s = static_cast<int>(std::clamp<long>(v, 1, 10));
    }

    // ---- 播放参数（毫秒口径；settings_version=2 起使用新键）----
    // 新键优先；新键缺失时回退旧 jb_* 并做一次性换算：
    //   · 旧容量 / 起步 / stall 上限是槽，非 0 才按 kLegacyPlayoutSlotMs 换算；
    //     旧 0 = 旧版的"取 core 默认"，落到新的毫秒默认，不是 0 ms。
    //   · 旧 stall 衰减本来就是 ms/s，直接保留；旧 0 = 默认 20 ms/s。
    //   · 旧 stall 门槛是包周期，没有包时长无法换算，一律落成 auto（-1），不猜毫秒。
    //   · 旧 underrun penalty 已无实现，忽略。
    // 范围取与滑条同一张规格表；坏值 / 非有限值在解析层已被拒绝。
    {
        const PlayoutParamSpec (&specs)[kPlayoutParamCount] = playout_param_specs();
        const auto set_param = [&s, &specs](int index, double value) {
            playout_param_set(s.playout_custom, index,
                std::clamp(value, specs[index].min, specs[index].max));
        };
        double v = 0.0;
        if (as_double("playout_capacity_ms", v)) {
            set_param(0, v);
        } else if (as_double("jb_capacity", v)) {
            set_param(0, v > 0.0 ? v * kLegacyPlayoutSlotMs : kPlayoutDefaultCapacityMs);
        }
        if (as_double("playout_startup_target_ms", v)) {
            set_param(1, v);
        } else if (as_double("jb_min_target", v)) {
            set_param(1, v > 0.0 ? v * kLegacyPlayoutSlotMs : kPlayoutDefaultStartupTargetMs);
        }
        if (as_double("playout_stall_peak_cap_ms", v)) {
            set_param(2, v);
        } else if (as_double("jb_stall_peak_cap", v)) {
            set_param(2, v > 0.0 ? v * kLegacyPlayoutSlotMs : kPlayoutDefaultStallPeakCapMs);
        }
        if (as_double("playout_stall_peak_decay_ms_per_sec", v)) {
            set_param(3, v);
        } else if (as_double("jb_stall_decay", v)) {
            set_param(3, v > 0.0 ? v : kPlayoutDefaultStallPeakDecayMsPerSec);
        }
        if (as_double("playout_stall_threshold_ms", v)) {
            set_param(4, v);
        } else if (as_double("jb_stall_threshold", v)) {
            set_param(4, kPlayoutDefaultStallThresholdMs); // 旧包周期值 → auto
        }
        if (as_double("playout_fixed_target_ms", v)) {
            set_param(5, v);
        }
    }
    // 旧 jb_adaptive=0 = 历史固定 4 槽。GUI 不猜它等于几毫秒，原样保留为兼容标志；
    // 用户设置 fixed_target_ms > 0 后毫秒目标优先，标志失效。
    if (bool legacy_fixed = false; as_bool("playout_legacy_fixed_four_slots", legacy_fixed)) {
        s.playout_legacy_fixed_four_slots = legacy_fixed;
    } else if (bool adaptive = true; as_bool("jb_adaptive", adaptive)) {
        s.playout_legacy_fixed_four_slots = !adaptive;
    }
    if (s.playout_custom.fixed_target_ms > 0.0) {
        s.playout_legacy_fixed_four_slots = false;
    }
    as_bool("jb_conceal", s.playout_concealment);
    as_bool("jb_splice", s.playout_splice);
    as_bool("jb_trace", s.playout_packet_trace);
    if (long v = 0; as_int("playback_buffer_frames", v)) {
        s.playback_buffer_frames = static_cast<int>(std::clamp<long>(v, 0, 8192));
    }

    // ---- 日志视图 ----
    if (long v = 0; as_int("log_level", v)) {
        // GUI 不提供 Trace：旧 ini 里的 0 也夹到 Debug。
        s.log_min_level = static_cast<int>(std::clamp<long>(v, kGuiMinLogLevel, kLogError));
    }
    as_bool("log_autoscroll", s.log_autoscroll);
    if (long v = 0; as_int("log_font_size", v)) {
        s.log_font_size = static_cast<int>(std::clamp<long>(v, 10, 20));
    }
    if (long v = 0; as_int("log_capacity", v)) {
        s.log_capacity = static_cast<int>(std::clamp<long>(v, 200, 10000));
    }
}

bool save_settings(const UiState& s)
{
    // 旧 jb_* 播放键保留一版原文（不更新）：降级不保证，但至少不主动删掉旧值。
    // jb_conceal / jb_splice / jb_trace 仍在用，由本函数重写，不在此列。
    std::string legacy_playout;
    const auto is_legacy_playout_key = [](const std::string& key) {
        return key == "jb_capacity" || key == "jb_min_target"
            || key == "jb_stall_peak_cap" || key == "jb_stall_decay"
            || key == "jb_stall_threshold" || key == "jb_underrun_penalty"
            || key == "jb_adaptive";
    };
    for (const SettingEntry& entry : read_settings(settings_path())) {
        if (is_legacy_playout_key(entry.key)) {
            appendf(legacy_playout, "%s=%s\n", entry.key.c_str(), entry.value.c_str());
        }
    }

    std::string text;
    text.reserve(1024);
    appendf(text, "# aqua_client_gui settings (auto-generated; safe to edit by hand)\n");
    appendf(text, "settings_version=2\n");
    appendf(text, "theme=%d\n", static_cast<int>(s.theme));
    appendf(text, "density=%d\n", static_cast<int>(s.density));
    appendf(text, "rounding=%.1f\n", static_cast<double>(s.rounding));
    appendf(text, "font_size=%d\n", s.font_size);
    appendf(text, "frame_rate=%d\n", s.frame_rate_mode);

    appendf(text, "server_ip=%s\n", s.server_ip);
    appendf(text, "server_port=%s\n", s.server_port);
    appendf(text, "udp_port=%s\n", s.udp_port);
    appendf(text, "client_name=%s\n", s.client_name);
    appendf(text, "preset=%d\n", s.preset_index);
    appendf(text, "custom_config=%d\n", s.custom_config ? 1 : 0);
    appendf(text, "auto_reconnect=%d\n", s.auto_reconnect ? 1 : 0);
    appendf(text, "reconnect_delay=%d\n", s.reconnect_delay_s);

    // 播放参数（毫秒口径）。键名是持久化格式，不要随 C++ 标识符改名；
    // 旧 jb_capacity / jb_min_target / ... 仅在读取时作一次性回退。
    constexpr const char* kKeys[kPlayoutParamCount] = {
        "playout_capacity_ms",
        "playout_startup_target_ms",
        "playout_stall_peak_cap_ms",
        "playout_stall_peak_decay_ms_per_sec",
        "playout_stall_threshold_ms",
        "playout_fixed_target_ms",
    };
    for (int i = 0; i < kPlayoutParamCount; ++i) {
        appendf(text, "%s=%g\n", kKeys[i], playout_param_get(s.playout_custom, i));
    }
    // 旧 jb_adaptive=0 的兼容标志：新界面没有入口重新打开它，只在迁移后保留一次。
    appendf(text, "playout_legacy_fixed_four_slots=%d\n",
        s.playout_legacy_fixed_four_slots ? 1 : 0);
    appendf(text, "jb_conceal=%d\n", s.playout_concealment ? 1 : 0);
    appendf(text, "jb_splice=%d\n", s.playout_splice ? 1 : 0);
    appendf(text, "jb_trace=%d\n", s.playout_packet_trace ? 1 : 0);
    appendf(text, "playback_buffer_frames=%d\n", s.playback_buffer_frames);

    appendf(text, "log_level=%d\n", s.log_min_level);
    appendf(text, "log_autoscroll=%d\n", s.log_autoscroll ? 1 : 0);
    appendf(text, "log_font_size=%d\n", s.log_font_size);
    appendf(text, "log_capacity=%d\n", s.log_capacity);

    // 旧键原样附在末尾（不更新）：只保证一版内不被抹掉，降级不保证。
    if (!legacy_playout.empty()) {
        appendf(text, "\n# legacy jb_* playout keys kept for one release (not updated; "
                      "downgrade not guaranteed)\n");
        text += legacy_playout;
    }

    const std::string path = settings_path();
    if (!write_settings_atomic(path, text)) {
        log_buffer().append(kLogWarn, "failed to save settings: cannot write " + path);
        return false;
    }
    return true;
}

} // namespace aqua::gui
