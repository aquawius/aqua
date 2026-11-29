#include "server_settings.h"

#include "log_buffer.h"
#include "server_ui_state.h"
#include "settings_io.h"
#include "ui_prefs.h"

#include <aqua/runtime/server_runtime.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace aqua::gui {
namespace {

constexpr const char* kAppId = "aqua-server";

bool has_current_settings_version(const std::vector<SettingEntry>& entries)
{
    const std::string* value = find_setting(entries, "settings_version");
    long version = 0;
    return value != nullptr && parse_setting_int(*value, version) && version == 1;
}

void appendf(std::string& out, const char* fmt, ...)
{
    // 先量长度再按需要扩容：固定 256 字节缓冲会把长 device id / 主机地址悄悄
    // 截断（vsnprintf 截断时仍返回"本该写多长"，旧代码没看返回值）。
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

// GUI 的 5 档过滤级别 → 命令行参数的级别。Trace 在 GUI 里不存在，夹到 Debug。
int gui_log_level_of(aqua::LogLevel level)
{
    switch (level) {
    case aqua::LogLevel::Trace:
    case aqua::LogLevel::Debug:
        return kLogDebug;
    case aqua::LogLevel::Info:
        return kLogInfo;
    case aqua::LogLevel::Warn:
        return kLogWarn;
    default:
        return kLogError;
    }
}

// Opus 的产品档位（与 core 的 is_product_opus_packet_duration_ms 同一条菜单）。
// 存档/手改出现菜单外的值时落到最近档位，避免把非法值带进启动路径。
constexpr double kOpusPacketMsMenu[] = { 2.5, 5.0, 10.0, 20.0 };

double snap_opus_packet_ms(double value)
{
    double best = kOpusPacketMsMenu[0];
    double best_distance = std::fabs(value - best);
    for (const double candidate : kOpusPacketMsMenu) {
        const double distance = std::fabs(value - candidate);
        if (distance < best_distance) {
            best = candidate;
            best_distance = distance;
        }
    }
    return best;
}

} // namespace

ServerCliOverrides detect_server_cli_overrides(int argc, char** argv)
{
    ServerCliOverrides out;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = (argv[i] != nullptr)
            ? std::string_view(argv[i]) : std::string_view {};
        if (arg.size() < 3 || arg.substr(0, 2) != "--") {
            continue;
        }
        const std::size_t eq = arg.find('=');
        const std::string_view name = arg.substr(2,
            eq == std::string_view::npos ? std::string_view::npos : eq - 2);

        if (name == "tcp-port") {
            out.tcp_port = true;
        } else if (name == "bind-ipv4") {
            out.ipv4 = true;
        } else if (name == "bind-ipv6") {
            out.ipv6 = true;
        } else if (name == "udp-port") {
            out.udp_port = true;
        } else if (name == "capture-source") {
            out.capture_source = true;
        } else if (name == "capture-device") {
            out.capture_device = true;
        } else if (name == "request-audio-encoding" || name == "request-audio-channels"
            || name == "request-audio-sample-rate") {
            out.audio_format = true;
        } else if (name == "audio-packet-frames") {
            out.audio_packet_frames = true;
        } else if (name == "default-codec") {
            out.codec = true;
        } else if (name == "default-pcm-packet-duration-ms") {
            out.pcm_packet_ms = true;
        } else if (name == "default-opus-packet-duration-ms") {
            out.opus_packet_ms = true;
        } else if (name == "default-opus-bitrate-kbps") {
            out.opus_bitrate = true;
        } else if (name == "allow-pcm-connection") {
            out.allow_pcm = true;
        } else if (name == "allow-opus-connection") {
            out.allow_opus = true;
        } else if (name == "session-timeout-ms") {
            out.session_timeout = true;
        } else if (name == "session-reap-interval-ms") {
            out.session_reap_interval = true;
        } else if (name == "log-level") {
            out.log_level = true;
        } else if (name == "log-file") {
            out.log_file = true;
        }
    }
    return out;
}

std::string server_data_dir()
{
    return settings_data_dir(kAppId);
}

std::string server_log_file_setting()
{
    const auto entries = read_settings(settings_file_path(kAppId));
    if (!has_current_settings_version(entries)) {
        return {};
    }
    if (const std::string* v = find_setting(entries, "log_file"); v != nullptr) {
        return *v;
    }
    return {};
}

void load_server_settings(ServerUiState& s, const aqua::runtime::ServerRuntimeConfig& cli,
    const ServerCliOverrides& overrides, aqua::LogLevel cli_log_level)
{
    // 旧配置没有 log_capacity 时也必须回到服务端默认值，不能沿用调用方预置值。
    s.log_capacity = kLogCapacityDefault;
    // 命令行显式给了 --log-level：它赢过存档，而且要在这里就写进表单——主循环
    // 每帧用 ui.log.min_level 下发级别，默认 Info 会在第一帧把启动时设置的
    // Debug/Warn 覆盖掉。放在读档之前，ini 不存在时同样生效。
    if (overrides.log_level) {
        s.log.min_level = gui_log_level_of(cli_log_level);
        s.log_level_from_cli = true;
    }
    const std::vector<SettingEntry> entries = read_settings(settings_file_path(kAppId));
    if (entries.empty()) {
        return;
    }
    if (!has_current_settings_version(entries)) {
        log_buffer().append(kLogWarn,
            "settings: unsupported or missing settings_version; using defaults");
        return;
    }
    const auto find = [&entries](const char* key) -> const std::string* {
        return find_setting(entries, key);
    };
    const auto as_int = [&find](const char* key, long& out) {
        const std::string* v = find(key);
        return v != nullptr && parse_setting_int(*v, out);
    };
    const auto as_uint32 = [&find](const char* key, std::uint32_t& out) {
        const std::string* v = find(key);
        return v != nullptr && parse_setting_uint32(*v, out);
    };
    const auto as_double = [&find](const char* key, double& out) {
        const std::string* v = find(key);
        return v != nullptr && parse_setting_double(*v, out);
    };
    const auto as_bool = [&find](const char* key, bool& out) {
        const std::string* v = find(key);
        return v != nullptr && parse_setting_bool(*v, out);
    };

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

    // ---- 日志面板 ----
    if (!overrides.log_level) {
        if (long v = 0; as_int("log_level", v)) {
            // GUI 不提供 Trace：旧 ini 里的 0 也夹到 Debug。
            s.log.min_level = static_cast<int>(std::clamp<long>(v, kGuiMinLogLevel, kLogError));
        }
    }
    as_bool("log_autoscroll", s.log.autoscroll);
    if (long v = 0; as_int("log_font_size", v)) {
        s.log.font_size = static_cast<int>(std::clamp<long>(v, 10, 20));
    }
    if (long v = 0; as_int("log_capacity", v)) {
        s.log_capacity = static_cast<int>(std::clamp<long>(
            v, kLogCapacityMin, kLogCapacityMax));
    }
    if (!overrides.log_file) {
        if (const std::string* v = find("log_file")) {
            copy_cstr_utf8(s.log_file, sizeof(s.log_file), *v);
        }
    }

    // ---- 服务参数表单：记住上次用的那套 ----
    // 规则（见文件头）：命令行**显式传过**的字段不碰。判据是 overrides（扫 argv
    // 得到的选项名集合），不是"值 != 默认值"——显式传默认值时那两者无法区分。
    const auto as_text = [&find](const char* key, char* dst, std::size_t cap) {
        if (const std::string* v = find(key); v != nullptr && !v->empty()) {
            copy_cstr_utf8(dst, cap, *v);
        }
    };

    if (!overrides.tcp_port) {
        as_text("tcp_port", s.tcp_port, sizeof(s.tcp_port));
    }
    if (!overrides.udp_port) {
        as_text("udp_port", s.udp_port, sizeof(s.udp_port));
    }
    if (!overrides.ipv4) {
        as_text("ipv4", s.ipv4, sizeof(s.ipv4));
        as_bool("ipv4_enabled", s.ipv4_enabled);
    }
    if (!overrides.ipv6) {
        as_text("ipv6", s.ipv6, sizeof(s.ipv6));
        as_bool("ipv6_enabled", s.ipv6_enabled);
    }
    // 采集来源与设备是同一个选择的两半，必须成组恢复。任一半被 CLI 显式覆盖
    // 时，存档里的另一半没有经过新方向复验，不能拼回来；两半都显式或都未显式
    // 时则保持原有优先级（CLI 赢，否则沿用存档）。
    if (!overrides.capture_source && !overrides.capture_device) {
        if (long v = 0; as_int("capture_source", v)) {
            s.capture_source = (v == 1) ? 1 : 0;
        }
        if (!cli.capture.route.is_pinned()) {
            as_bool("pin_device", s.pin_device);
            if (const std::string* v = find("pinned_device_id"); v != nullptr && !v->empty()) {
                s.pinned_device_id = *v;
            }
        }
    }
    if (!overrides.audio_format && !cli.format.has_value()) {
        as_bool("follow_format", s.follow_format);
        // 显式格式值始终读回（即使当前是跟随设备）：切回自定义时恢复上次那套。
        if (long v = 0; as_int("sample_rate", v)) {
            s.sample_rate = static_cast<int>(std::clamp<long>(v, 1, 768000));
        }
        if (long v = 0; as_int("channels", v)) {
            s.channels = static_cast<int>(std::clamp<long>(v, 1, 64));
        }
        // 0–4 = ui_server 里 kEncodings 的项数；越界值交给 encoding_index_of 兜底。
        if (long v = 0; as_int("encoding_index", v)) {
            s.encoding_index = static_cast<int>(std::clamp<long>(v, 0, 4));
        }
    }

    // ---- 默认编码 / 允许协商的编码 / 默认打包时长 / 会话节奏 ----
    // codec 不属于采集格式，不受 follow_format 影响；CLI 显式给过就不读档。
    // 先读 allow：命令行可能显式关掉了某个编码，这时存档里的"默认编码=被关掉
    // 的那一个"不能原样带进来（会造出一个 CLI 本来就拒绝的组合）。
    if (!overrides.allow_pcm) {
        as_bool("allow_pcm", s.allow_pcm);
    }
    if (!overrides.allow_opus) {
        as_bool("allow_opus", s.allow_opus);
    }
    if (!overrides.codec) {
        if (long v = 0; as_int("codec_index", v)) {
            const bool saved_opus = (v == 1);
            if ((saved_opus && s.allow_opus) || (!saved_opus && s.allow_pcm)) {
                s.codec_index = saved_opus ? 1 : 0;
            }
        }
    }
    if (!overrides.pcm_packet_ms) {
        if (double v = 0.0; as_double("default_pcm_packet_ms", v)
            && std::isfinite(v) && v > 0.0 && v <= 100.0) {
            s.default_pcm_packet_ms = v;
        }
    }
    if (!overrides.opus_packet_ms) {
        if (double v = 0.0; as_double("default_opus_packet_ms", v)
            && std::isfinite(v) && v > 0.0 && v <= 100.0) {
            // 产品菜单之外的旧值/手改值不静默生效：落到最近的合法档位。
            s.default_opus_packet_ms = snap_opus_packet_ms(v);
        }
    }
    if (!overrides.opus_bitrate) {
        if (long v = 0; as_int("default_opus_kbps", v)) {
            // GUI 与 Android 客户端同一组 Opus 码率档位；非法旧值落到最近档位。
            constexpr std::uint32_t kMenu[] = { 32, 64, 80, 96, 128, 160, 192, 256, 320 };
            std::uint32_t best = 160;
            long long best_gap = std::numeric_limits<long long>::max();
            for (std::uint32_t candidate : kMenu) {
                // 先 widened 再相减：LONG_MIN 等极端旧值不能触发有符号溢出。
                const long long gap = std::abs(
                    static_cast<long long>(v) - static_cast<long long>(candidate));
                if (gap < best_gap) {
                    best_gap = gap;
                    best = candidate;
                }
            }
            s.default_opus_kbps = best;
        }
    }
    if (!overrides.session_timeout) {
        if (std::uint32_t v = 0; as_uint32("session_timeout_ms", v)) {
            s.session_timeout_ms = std::max<std::uint32_t>(1U, v);
        }
    }
    if (!overrides.session_reap_interval) {
        if (std::uint32_t v = 0; as_uint32("session_reap_interval_ms", v)) {
            s.session_reap_interval_ms = std::max<std::uint32_t>(1U, v);
        }
    }

    // 默认编码必须始终被允许（CLI 的校验也是这条）。存档里如果是一个
    // "默认编码被关掉"的旧组合，修正为允许，而不是把非法状态带进表单。
    if (s.codec_index == 1) {
        s.allow_opus = true;
    } else {
        s.allow_pcm = true;
    }
    if (!s.allow_pcm && !s.allow_opus) {
        s.allow_pcm = true;
        s.allow_opus = true;
    }
}

bool save_server_settings(ServerUiState& s)
{
    std::string text;
    text.reserve(768);
    appendf(text, "# aqua_server_gui settings (auto-generated; safe to edit by hand)\n");
    appendf(text, "settings_version=1\n");
    appendf(text, "theme=%d\n", static_cast<int>(s.theme));
    appendf(text, "density=%d\n", static_cast<int>(s.density));
    appendf(text, "rounding=%.1f\n", static_cast<double>(s.rounding));
    appendf(text, "font_size=%d\n", s.font_size);
    appendf(text, "frame_rate=%d\n", s.frame_rate_mode);
    // 一次性的命令行 --log-level 不写回：否则下次不带参数启动会继承这次的级别。
    if (!s.log_level_from_cli) {
        appendf(text, "log_level=%d\n", s.log.min_level);
    }
    appendf(text, "log_autoscroll=%d\n", s.log.autoscroll ? 1 : 0);
    appendf(text, "log_font_size=%d\n", s.log.font_size);
    appendf(text, "log_capacity=%d\n", static_cast<int>(std::clamp(
        s.log_capacity, kLogCapacityMin, kLogCapacityMax)));
    appendf(text, "log_file=%s\n", s.log_file);

    // ---- 服务参数表单（"上次的表单"；优先级见文件头）----

    appendf(text, "tcp_port=%s\n", s.tcp_port);
    appendf(text, "ipv4=%s\n", s.ipv4);
    appendf(text, "ipv6=%s\n", s.ipv6);
    appendf(text, "ipv4_enabled=%d\n", s.ipv4_enabled ? 1 : 0);
    appendf(text, "ipv6_enabled=%d\n", s.ipv6_enabled ? 1 : 0);
    appendf(text, "udp_port=%s\n", s.udp_port);
    appendf(text, "capture_source=%d\n", s.capture_source);
    appendf(text, "pin_device=%d\n", s.pin_device ? 1 : 0);
    // 设备 id 里可以有逗号 / 等号 / 中文（WASAPI 是 GUID，AAudio 是十六进制串，
    // 稳妥起见不假设字符集）——本格式是整行 key=value，只要值里不换行就安全。
    appendf(text, "pinned_device_id=%s\n", s.pinned_device_id.c_str());
    appendf(text, "follow_format=%d\n", s.follow_format ? 1 : 0);
    // 即使当前跟随设备也保存显式格式：用户切回「自定义」时应当拿回上次那套，
    // 而不是回到硬编码默认值。
    appendf(text, "sample_rate=%d\n", s.sample_rate);
    appendf(text, "channels=%d\n", s.channels);
    appendf(text, "encoding_index=%d\n", s.encoding_index);
    appendf(text, "codec_index=%d\n", s.codec_index);
    appendf(text, "allow_pcm=%d\n", s.allow_pcm ? 1 : 0);
    appendf(text, "allow_opus=%d\n", s.allow_opus ? 1 : 0);
    // double 的 round-trip 精度：%.3f 会把 2.4999 改成 2.500，保存前后 core
    // 解析出的 F 可能不同（例如 48 kHz 下 119 → 120）。
    appendf(text, "default_pcm_packet_ms=%.17g\n", s.default_pcm_packet_ms);
    appendf(text, "default_opus_packet_ms=%.17g\n", s.default_opus_packet_ms);
    appendf(text, "default_opus_kbps=%u\n", s.default_opus_kbps);
    appendf(text, "session_timeout_ms=%u\n", static_cast<unsigned>(s.session_timeout_ms));
    appendf(text, "session_reap_interval_ms=%u\n", static_cast<unsigned>(s.session_reap_interval_ms));

    const std::string path = settings_file_path(kAppId);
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
