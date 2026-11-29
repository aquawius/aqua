#include "app_settings.h"

#include "playout_presets.h"
#include "log_buffer.h"
#include "settings_io.h"
#include "ui_state.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <iterator>
#include <string>

// 客户端偏好持久化：只保存**用户偏好**（主题 / 字体 / 刷新率 / 连接参数 / 播放窗口
// 参数 / 日志视图），不保存运行期状态（会话、指标、日志缓冲、窗口开关）。
//
// 通用的 key=value 读写与目录规则在 common/settings_io.*（server 端共用同一份）；
// 本文件只负责 "UiState ↔ 键值表" 的映射与非法值回退。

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

namespace {
// 播放参数的持久化键（顺序与 playout_param_specs() 一一对应）。键名是格式，
// 不随 C++ 标识符改名。
constexpr const char* kPlayoutKeys[kPlayoutParamCount] = {
    "playout_capacity_ms",
    "playout_startup_target_ms",
    "playout_stall_peak_cap_ms",
    "playout_stall_peak_decay_ms_per_sec",
    "playout_stall_threshold_ms",
    "playout_fixed_target_ms",
    "playout_floor_target_ms",
    "playout_event_eval_threshold_ms",
    "playout_event_eval_interval_ms",
};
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
    s.log_capacity = kLogCapacityDefault;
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

    // settings_version：v3 起播放参数全部是显式毫秒值；v4 起网络预设与 Android
    // 同名同值。旧 v3 桌面预设按下表映射到 Android 档位，避免索引沿用造成静默换档。
    long settings_version = 1;
    (void)as_int("settings_version", settings_version);
    if (settings_version < 3) {
        log_buffer().append(kLogInfo,
            "settings: migrating to explicit millisecond playout values (settings_version=4)");
    } else if (settings_version < 4) {
        log_buffer().append(kLogInfo,
            "settings: aligning network presets with Android (settings_version=4)");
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
    as_bool("client_name_explicit", s.client_name_explicit);
    if (long v = 0; as_int("preset", v)) {
        if (settings_version < 4) {
            // 旧桌面 11 档 → Android 10 档；50/100 ms 没有对应档，归入公网。
            constexpr int kLegacyToAndroid[] = { 0, 1, 2, 3, 4, 5, 5, 5, 6, 7, 8 };
            s.preset_index = (v >= 0
                && v < static_cast<long>(std::size(kLegacyToAndroid)))
                ? kLegacyToAndroid[v]
                : 2;
        } else {
            s.preset_index = static_cast<int>(std::clamp<long>(v, 0, kPlayoutPresetCount - 1));
        }
    }
    as_bool("custom_config", s.custom_config);
    as_bool("auto_reconnect", s.auto_reconnect);
    if (long v = 0; as_int("reconnect_delay", v)) {
        s.reconnect_delay_s = static_cast<int>(std::clamp<long>(v, 1, 10));
    }

    // ---- 流请求 ----
    if (long v = 0; as_int("request_codec_index", v)) {
        s.request_codec_index = static_cast<int>(std::clamp<long>(v, 0, 2));
    }
    if (double v = 0.0; as_double("request_packet_ms", v)) {
        // GUI 与 Android 同一组档位：2.5/5/10/20 ms；2 ms 只在显式 PCM 下安全。
        const bool allowed = v == 0.0 || v == 2.5 || v == 5.0 || v == 10.0 || v == 20.0
            || (v == 2.0 && s.request_codec_index == 1);
        s.request_packet_ms = allowed ? v : 0.0;
    }
    if (long v = 0; as_int("request_opus_kbps", v)) {
        // 与 Android 客户端同一组档位；菜单外的旧值/手改值回到自动。
        constexpr long kMenu[] = { 0, 32, 64, 80, 96, 128, 160, 192, 256, 320 };
        const bool allowed = std::any_of(std::begin(kMenu), std::end(kMenu),
            [v](long candidate) { return v == candidate; });
        s.request_opus_kbps = allowed ? static_cast<int>(v) : 0;
    }

    // ---- 播放参数（显式毫秒值；v2 的 0 = 取默认按旧语义迁移）----
    {
        const PlayoutParamSpec (&specs)[kPlayoutParamCount] = playout_param_specs();
        double v = 0.0;
        for (int i = 0; i < kPlayoutParamCount; ++i) {
            if (as_double(kPlayoutKeys[i], v)) {
                // v2 的 0 在 capacity / startup / stall cap / decay 上表示"取默认"，
                // 不是显式的 0 哨兵；v3 起 0 有明确语义。
                if (settings_version < 3
                    && (i == 0 || i == 1 || i == 2 || i == 3) && v == 0.0) {
                    v = specs[i].default_value;
                }
                if (!std::isfinite(v) || v < specs[i].min || v > specs[i].max) {
                    v = specs[i].default_value;
                }
                playout_param_set(s.playout_custom, i, v);
            }
        }
    }
    as_bool("playout_rate_control", s.playout_rate_control);
    if (!as_bool("playout_concealment", s.playout_concealment) && settings_version < 3) {
        as_bool("jb_conceal", s.playout_concealment);
    }
    if (!as_bool("playout_splice", s.playout_splice) && settings_version < 3) {
        as_bool("jb_splice", s.playout_splice);
    }
    if (double v = 0.0; as_double("endpoint_padding_periods", v)) {
        s.endpoint_padding_periods = std::isfinite(v) ? v : 1.5;
    }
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
        s.log_capacity = static_cast<int>(std::clamp<long>(
            v, kLogCapacityMin, kLogCapacityMax));
    }
    if (const std::string* v = find("log_file")) {
        copy_cstr_utf8(s.log_file, sizeof(s.log_file), *v);
    }
}

bool save_settings(UiState& s)
{
    std::string text;
    text.reserve(1400);
    appendf(text, "# aqua_client_gui settings (auto-generated; safe to edit by hand)\n");
    appendf(text, "settings_version=4\n");
    appendf(text, "theme=%d\n", static_cast<int>(s.theme));
    appendf(text, "density=%d\n", static_cast<int>(s.density));
    appendf(text, "rounding=%.1f\n", static_cast<double>(s.rounding));
    appendf(text, "font_size=%d\n", s.font_size);
    appendf(text, "frame_rate=%d\n", s.frame_rate_mode);

    appendf(text, "server_ip=%s\n", s.server_ip);
    appendf(text, "server_port=%s\n", s.server_port);
    appendf(text, "udp_port=%s\n", s.udp_port);
    appendf(text, "client_name=%s\n", s.client_name);
    appendf(text, "client_name_explicit=%d\n", s.client_name_explicit ? 1 : 0);
    appendf(text, "preset=%d\n", s.preset_index);
    appendf(text, "custom_config=%d\n", s.custom_config ? 1 : 0);
    appendf(text, "auto_reconnect=%d\n", s.auto_reconnect ? 1 : 0);
    appendf(text, "reconnect_delay=%d\n", s.reconnect_delay_s);

    appendf(text, "request_codec_index=%d\n", s.request_codec_index);
    appendf(text, "request_packet_ms=%g\n", s.request_packet_ms);
    appendf(text, "request_opus_kbps=%d\n", s.request_opus_kbps);

    // 9 个显式毫秒播放参数（0/-1 是 core 的真实哨兵，不再表示"取默认"）。
    for (int i = 0; i < kPlayoutParamCount; ++i) {
        appendf(text, "%s=%g\n", kPlayoutKeys[i], playout_param_get(s.playout_custom, i));
    }
    appendf(text, "playout_rate_control=%d\n", s.playout_rate_control ? 1 : 0);
    appendf(text, "playout_concealment=%d\n", s.playout_concealment ? 1 : 0);
    appendf(text, "playout_splice=%d\n", s.playout_splice ? 1 : 0);
    appendf(text, "endpoint_padding_periods=%g\n", s.endpoint_padding_periods);
    appendf(text, "playback_buffer_frames=%d\n", s.playback_buffer_frames);

    appendf(text, "log_level=%d\n", s.log_min_level);
    appendf(text, "log_autoscroll=%d\n", s.log_autoscroll ? 1 : 0);
    appendf(text, "log_font_size=%d\n", s.log_font_size);
    appendf(text, "log_capacity=%d\n", static_cast<int>(std::clamp(
        s.log_capacity, kLogCapacityMin, kLogCapacityMax)));
    appendf(text, "log_file=%s\n", s.log_file);

    const std::string path = settings_path();
    if (settings_file_content_equals(path, text)) {
        s.settings_error.clear();
        return true;
    }
    std::string error;
    if (!write_settings_atomic(path, text, &error)) {
        s.settings_error = "设置保存失败：" + error + "\n路径：" + path;
        log_buffer().append(kLogWarn, s.settings_error);
        return false;
    }
    s.settings_error.clear();
    return true;
}

} // namespace aqua::gui
