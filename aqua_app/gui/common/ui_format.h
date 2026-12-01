#ifndef AQUA_APP_GUI_UI_FORMAT_H
#define AQUA_APP_GUI_UI_FORMAT_H

// 显示层格式化：字节 / 时长 / 采样率 / 声道 / 毫秒 / 速率。
//
// 放公共层的原因：这些是"同一个值在 client 与 server 上必须看起来一样"的东西。
// unit 规则也只在这里写一次——core 侧一律帧 / 槽 / ns，ms 与人类可读单位在边界
// 派生，UI 不各自定义一套换算。

#include <aqua/audio/audio_error.h>
#include <aqua/audio/audio_format.h>
#include <aqua/audio/codec/media_codec.h>
#include <imgui.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace aqua::gui {

// 等宽数值字号 = UI 基准字号 × 这个比例（指标 / 日志 / 统计值统一）。
inline constexpr float kMonoRatio = 0.875f;

// 等宽字号（传 UI 基准字号，不掺 DPI：PushFont 收的是未缩放基准值，
// FontScaleDpi 会再统一乘）。
float mono_size_for(int ui_font_size);

// 等宽数值和同行普通标签**共用基线**要往下挪的像素。
// ImGui 的文本是顶对齐的：两种字体 ascent 不同（16px 雅黑标签旁边的 14px
// Consolas 数值会浮高 4px），直接顶对齐看着就是"数字比标签高一点"。
float mono_baseline_dy_for(ImFont* mono, float mono_px);


// 字节数 → "512 B" / "1.5 KB" / "12.34 MB"（裸数字读不出量级）。
std::string format_bytes(std::uint64_t bytes);

// 秒 → "mm:ss"（≥1h 为 "h:mm:ss"）。状态栏与统计页共用。
std::string format_duration(double seconds);

// 采样率 → "48 kHz" / "44100 Hz"。
std::string format_sample_rate(int hz);

// 声道数 → "立体声" / "单声道" / "N 声道"。
std::string format_channels(int channels);

// 编码显示名（"PCM S16LE" … "PCM U8"）；未知返回 "-"。两端（遥测首行、统计页、
// 服务端表单/卡片）此前各有一份 switch，兜底值还分成 "—" 和 "-"，同一编码会在
// 两个窗口里显示成两种写法。这里是唯一定义。
const char* encoding_display_name(aqua::audio::AudioEncoding enc) noexcept;
// codec 显示名（"PCM" / "Opus"）。
const char* codec_display_name(aqua::audio::MediaCodecKind codec) noexcept;

// 编码下拉/表格的顺序表（顺序即 UI 顺序；默认下标 2 = PCM F32LE，core 的默认编码）。
struct EncodingChoice {
    aqua::audio::AudioEncoding encoding;
    const char* name;
};
inline constexpr EncodingChoice kEncodingChoices[] = {
    { aqua::audio::AudioEncoding::PCM_S16LE, "PCM S16LE" },
    { aqua::audio::AudioEncoding::PCM_S32LE, "PCM S32LE" },
    { aqua::audio::AudioEncoding::PCM_F32LE, "PCM F32LE" },
    { aqua::audio::AudioEncoding::PCM_S24LE, "PCM S24LE" },
    { aqua::audio::AudioEncoding::PCM_U8, "PCM U8" },
};
inline constexpr int kEncodingChoiceCount
    = static_cast<int>(sizeof(kEncodingChoices) / sizeof(kEncodingChoices[0]));

// 毫秒：< 10 ms 给两位小数，否则一位。诊断读数用——"0.0 ms" 这种没有信息量的
// 显示比不显示更糟（回调耗时常态就是 0.02 ms）。
std::string format_ms(double ms);

// 每秒速率：< 1000 给一位小数，否则 "12.4k" 这种紧凑写法。
std::string format_rate(double per_second);

// printf 风格 → std::string。全部 GUI/CLI 统计行格式化的唯一入口。
// 1024 缓冲（服务端统计行会拼多段计数）；vsnprintf 保证不越界，超长截尾。
// 历史上有三份拷贝（format_via 64B / text_of 512B / fmt_text 1024B），
// 其中 64B 那份会静默截掉长行。
std::string format_printf(const char* fmt, ...);

// 终态原因：音频错误优先于网络归因，None 才显示终止短原因（由 ClientRuntime 提供）。
std::string client_terminal_status(bool fatal, aqua::audio::AudioError audio_error,
    std::string_view terminal_reason);
std::string server_degraded_status(aqua::audio::AudioError audio_error);

} // namespace aqua::gui

#endif // AQUA_APP_GUI_UI_FORMAT_H
