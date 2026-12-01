#include "ui_format.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>

namespace aqua::gui {

std::string format_printf(const char* fmt, ...)
{
    // 1024：服务端统计页个别行会拼多段计数（采集事件 + 时间线 + 端点）。
    // 更长的行截尾（vsnprintf 保证不越界），但不会像旧 format_via 的 64B
    // 那样把正常行腰斩。
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    return buf;
}

float mono_size_for(int ui_font_size)
{
    return static_cast<float>(ui_font_size) * kMonoRatio;
}

float mono_baseline_dy_for(ImFont* mono, float mono_px)
{
    if (mono == nullptr) {
        return 0.0f;
    }
    // 先量等宽字体的 ascent（push 一下即可，baked 数据是惰性烘焙 + 缓存的）。
    ImGui::PushFont(mono, mono_px);
    const float mono_ascent = ImGui::GetFontBaked()->Ascent;
    ImGui::PopFont();
    const float label_ascent = ImGui::GetFontBaked()->Ascent;
    const float dy = label_ascent - mono_ascent;
    return (dy > 0.0f) ? dy : 0.0f;
}

std::string format_bytes(std::uint64_t bytes)
{
    if (bytes < 1024) {
        return format_printf("%llu B", static_cast<unsigned long long>(bytes));
    }
    if (bytes < 1024 * 1024) {
        return format_printf("%.1f KB", static_cast<double>(bytes) / 1024.0);
    }
    return format_printf("%.2f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
}

std::string format_duration(double seconds)
{
    // NaN/inf 不能进 static_cast<int>（后者是 UB）。uptime 正常不会是这两个值，
    // 但本函数也被统计页拿来格式化"最老会话年龄"这类来自诊断的值。
    if (!std::isfinite(seconds) || seconds <= 0.0) {
        return "00:00";
    }
    // 上限一年：再大也不该溢出 int（"%d" 是 32 位小时数）。
    const int total = static_cast<int>(std::min(seconds, 86400.0 * 365.0));
    if (total < 3600) {
        return format_printf("%02d:%02d", total / 60, total % 60);
    }
    return format_printf("%d:%02d:%02d", total / 3600, (total / 60) % 60, total % 60);
}

std::string format_sample_rate(int hz)
{
    if (hz <= 0) {
        return "-";
    }
    if (hz % 1000 == 0) {
        return format_printf("%d kHz", hz / 1000);
    }
    return format_printf("%.1f kHz", static_cast<double>(hz) / 1000.0);
}

std::string format_channels(int channels)
{
    switch (channels) {
    case 0:
        return "-";
    case 1:
        return "单声道";
    case 2:
        return "立体声";
    default:
        return format_printf("%d 声道", channels);
    }
}

const char* encoding_display_name(aqua::audio::AudioEncoding enc) noexcept
{
    switch (enc) {
    case aqua::audio::AudioEncoding::PCM_S16LE:
        return "PCM S16LE";
    case aqua::audio::AudioEncoding::PCM_S32LE:
        return "PCM S32LE";
    case aqua::audio::AudioEncoding::PCM_F32LE:
        return "PCM F32LE";
    case aqua::audio::AudioEncoding::PCM_S24LE:
        return "PCM S24LE";
    case aqua::audio::AudioEncoding::PCM_U8:
        return "PCM U8";
    case aqua::audio::AudioEncoding::INVALID:
        break;
    }
    return "-";
}

const char* codec_display_name(aqua::audio::MediaCodecKind codec) noexcept
{
    return codec == aqua::audio::MediaCodecKind::Opus ? "Opus" : "PCM";
}
std::string format_ms(double ms)
{
    if (!std::isfinite(ms)) {
        return "-";
    }
    if (std::fabs(ms) < 10.0) {
        return format_printf("%.2f ms", ms);
    }
    return format_printf("%.1f ms", ms);
}

std::string format_rate(double per_second)
{
    if (!std::isfinite(per_second) || per_second < 0.0) {
        return "-";
    }
    if (per_second >= 10000.0) {
        return format_printf("%.1fk", per_second / 1000.0);
    }
    if (per_second >= 1000.0) {
        return format_printf("%.2fk", per_second / 1000.0);
    }
    if (per_second >= 100.0) {
        return format_printf("%.0f", per_second);
    }
    return format_printf("%.1f", per_second);
}

std::string client_terminal_status(bool fatal, aqua::audio::AudioError audio_error,
    std::string_view terminal_reason)
{
    if (fatal) {
        return "播放链不可恢复，会话已停止";
    }
    if (audio_error != aqua::audio::AudioError::None) {
        return std::string("播放后端错误（")
            + aqua::audio::audio_error_name(audio_error)
            + "），会话已停止；详见运行日志";
    }
    if (!terminal_reason.empty()) {
        return std::string(terminal_reason);
    }
    return "网络/控制面中断，会话已停止；详见运行日志";
}

std::string server_degraded_status(aqua::audio::AudioError audio_error)
{
    if (audio_error != aqua::audio::AudioError::None) {
        return std::string("采集/音频后端错误（")
            + aqua::audio::audio_error_name(audio_error)
            + "），服务已停止；详见运行日志";
    }
    return "网络/控制面死亡，服务已停止；详见运行日志";
}

} // namespace aqua::gui
