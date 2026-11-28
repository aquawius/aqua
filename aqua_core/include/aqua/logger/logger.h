#ifndef AQUA_LOGGER_LOGGER_H
#define AQUA_LOGGER_LOGGER_H

#include <exception>
#include <optional>
#include <spdlog/spdlog.h>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace aqua {
// 日志统一走 spdlog 默认 logger。sink 由 init_logger() 按平台选好：
//   - Android：换成 logcat sink（tag=aqua），因为 app 进程的 stdout 指向 /dev/null；
//   - Windows 等其他平台：spdlog 默认的 stdout 彩色 sink。
// pattern 均为 spdlog 默认格式。main 启动时先调用 init_logger()，
// 再调用 set_log_level(default_log_level()) 设定级别。

enum class LogLevel {
    Trace,
    Debug,
    Info,
    Warn,
    Error,
    Fatal,
};

// Logger contract: all std::string/std::string_view messages passed to this API
// must already be UTF-8. Callers must normalize platform/system errors with
// format_system_error_message() and exception text with format_exception_message()
// before logging; the log_* functions do not guess the source encoding of arbitrary
// message strings.

// 初始化日志系统：把 spdlog 默认 logger 替换为当前平台的输出 sink
// （Android 为 logcat sink，其余平台为 stdout 彩色 sink），pattern 用默认格式。
// 必须在任何 log_* 调用之前由 main 启动时调用一次。
// 初始化日志系统，可选 tee 到 log_file（非空时**启动即截断**，一次运行一个文件）。
// 文件与控制台拿到同一条流：级别仍由 set_log_level(--log-level) 统一决定，
// 因此"安静控制台 + 完整文件"只需把 stdout 重定向掉（例如 `> NUL`），
// 不必再记一套 per-sink 级别。
// 文件打不开不抛异常：退回纯控制台并打一条 warn（日志系统本身不能拖垮启动）。
void init_logger(std::string_view log_file = { });

// 默认日志级别。开发/用户构建均默认为 Info；Debug/Trace 仅在 CLI 显式启用时输出。
// 由 main 在启动时调用 set_log_level(default_log_level())。
LogLevel default_log_level();

// 接受 trace/debug/info/warn/warning/error/fatal/critical，返回 std::nullopt 表示无效输入。
std::optional<LogLevel> string_to_log_level_enum(std::string_view name);

// Stable textual name used by diagnostics/CLI debug output.
const char* log_level_name(LogLevel level) noexcept;

// Normalize a platform/system error message to Aqua's UTF-8 logging contract.
// On Windows, the numeric error code is rendered through FormatMessageW and then
// converted to UTF-8, avoiding ACP/code-page mojibake. On other platforms the
// native std::error_code message is returned.
[[nodiscard]] std::string format_system_error_message(const std::error_code& ec);

// Normalize a std::exception message to Aqua's UTF-8 diagnostic contract.
// std::system_error is rendered from its error_code; other narrow messages are
// preserved when already valid UTF-8, converted from the Windows ANSI code page
// when possible, and escaped as ASCII \\xNN bytes otherwise.
[[nodiscard]] std::string format_exception_message(const std::exception& e);

// 把字符串转义成可安全放进 `key="..."` 的单行日志值：反斜杠与双引号前加反斜杠，
// CR/LF/TAB 转成可见的 \\n/\\r/\\t，其余 ASCII 控制字符及 U+0080..U+009F 转成 \\xNN。
// 普通 UTF-8 字节保持不变；只改日志文本，不改变被记录的值本身。
// 所有"由引号包起来的自由文本值"都应先过它
// （err= / message= / detail= / file= / name= / device= / address= 等），否则值里
// 的 `"` 会提前终止 k=v 解析，控制字符则会伪造新日志行或终端转义序列。
[[nodiscard]] inline std::string log_quote(std::string_view text)
{
    std::string out;
    out.reserve(text.size() + 2);
    constexpr char kHex[] = "0123456789ABCDEF";
    const auto append_hex = [&out, &kHex](unsigned char ch) {
        out += "\\x";
        out.push_back(kHex[ch >> 4]);
        out.push_back(kHex[ch & 0x0Fu]);
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto ch = static_cast<unsigned char>(text[i]);
        if (ch == '\\' || ch == '"') {
            out.push_back('\\');
            out.push_back(static_cast<char>(ch));
        } else if (ch == '\n') {
            out += "\\n";
        } else if (ch == '\r') {
            out += "\\r";
        } else if (ch == '\t') {
            out += "\\t";
        } else if (ch < 0x20u || ch == 0x7Fu) {
            append_hex(ch);
        } else if (ch == 0xC2u && i + 1 < text.size()
            && static_cast<unsigned char>(text[i + 1]) >= 0x80u
            && static_cast<unsigned char>(text[i + 1]) <= 0x9Fu) {
            // C1 控制字符的 UTF-8 编码是 C2 80..C2 9F；不要误伤其它字符的续字节。
            append_hex(static_cast<unsigned char>(text[++i]));
        } else {
            out.push_back(static_cast<char>(ch));
        }
    }
    return out;
}

void set_log_level(LogLevel level);

// 同步排空 logger 的 sink（noexcept，永不抛）。
// 调用时机：main return 前显式调用一次（CLI 的 LogDrain 在 worker join 后调用）。
// 同步 logger 下每次调用返回前即写完，本函数只是把 sink 缓冲刷到底
// （console sink 基本是 no-op，留作显式的关机语义锚点）。调用后仍可继续打日志。
void shutdown_logger() noexcept;

void log_trace(std::string_view message);
void log_debug(std::string_view message);
void log_info(std::string_view message);
void log_warn(std::string_view message);
void log_error(std::string_view message);
void log_fatal(std::string_view message);

template <typename... Args>
void log_trace_fmt(spdlog::format_string_t<Args...> fmt, Args&&... args)
{
    if (const auto logger = spdlog::default_logger_raw()) {
        logger->log(spdlog::level::trace, fmt, std::forward<Args>(args)...);
    }
}

template <typename... Args>
void log_debug_fmt(spdlog::format_string_t<Args...> fmt, Args&&... args)
{
    if (const auto logger = spdlog::default_logger_raw()) {
        logger->log(spdlog::level::debug, fmt, std::forward<Args>(args)...);
    }
}

template <typename... Args>
void log_info_fmt(spdlog::format_string_t<Args...> fmt, Args&&... args)
{
    if (const auto logger = spdlog::default_logger_raw()) {
        logger->log(spdlog::level::info, fmt, std::forward<Args>(args)...);
    }
}

template <typename... Args>
void log_warn_fmt(spdlog::format_string_t<Args...> fmt, Args&&... args)
{
    if (const auto logger = spdlog::default_logger_raw()) {
        logger->log(spdlog::level::warn, fmt, std::forward<Args>(args)...);
    }
}

template <typename... Args>
void log_error_fmt(spdlog::format_string_t<Args...> fmt, Args&&... args)
{
    if (const auto logger = spdlog::default_logger_raw()) {
        logger->log(spdlog::level::err, fmt, std::forward<Args>(args)...);
    }
}

template <typename... Args>
void log_fatal_fmt(spdlog::format_string_t<Args...> fmt, Args&&... args)
{
    if (const auto logger = spdlog::default_logger_raw()) {
        logger->log(spdlog::level::critical, fmt, std::forward<Args>(args)...);
    }
}

bool log_level_enabled(LogLevel level) noexcept;

} // namespace aqua

#endif // AQUA_LOGGER_LOGGER_H
