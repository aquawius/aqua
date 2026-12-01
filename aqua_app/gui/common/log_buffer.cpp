#include "log_buffer.h"
#include "aqua/logger/logger.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <limits>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace aqua::gui {

int clamp_gui_log_level(int level) noexcept
{
    return level < kGuiMinLogLevel ? kGuiMinLogLevel : level;
}

// 本地时间 "YYYY-MM-DD HH:MM:SS.mmm"——与 spdlog 的 %+ 默认格式（full_formatter）
// 完全一致，面板里那一行因此与终端输出逐字符对齐。
// localtime_s / localtime_r 二选一（前者 MSVC 安全版、后者 POSIX，参数顺序不同）。
std::string log_stamp(std::chrono::system_clock::time_point tp)
{
    const std::time_t t = std::chrono::system_clock::to_time_t(tp);
    std::tm tm { };
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        tp.time_since_epoch())
                        .count()
        % 1000;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d",
        tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
        tm.tm_hour, tm.tm_min, tm.tm_sec, static_cast<int>(ms));
    return buf;
}

const char* LogBuffer::level_name(int level)
{
    switch (level) {
    case kLogTrace:
        return "trace";
    case kLogDebug:
        return "debug";
    case kLogWarn:
        return "warning";
    case kLogError:
        return "error";
    default:
        return "info";
    }
}

void LogBuffer::append(int level, std::string text)
{
    LogLine line;
    line.stamp = log_stamp(std::chrono::system_clock::now());
    line.logger = "aqua_gui";
    line.level = level;
    line.level_text = level_name(level);
    line.text = std::move(text);
    append_line(std::move(line));
}

void LogBuffer::append_line(LogLine line)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (lines_.size() >= capacity_) {
        lines_.pop_front();
        ++first_sequence_; // 最旧行的序号随之作废
    }
    lines_.push_back(std::move(line));
    ++next_sequence_;
    ++version_;
}

void LogBuffer::clear()
{
    std::lock_guard<std::mutex> lock(mutex_);
    lines_.clear();
    first_sequence_ = next_sequence_;
    ++version_;
}

void LogBuffer::set_capacity(std::size_t lines)
{
    std::lock_guard<std::mutex> lock(mutex_);
    capacity_ = std::clamp<std::size_t>(lines,
        static_cast<std::size_t>(kLogCapacityMin),
        static_cast<std::size_t>(kLogCapacityMax));
    while (lines_.size() > capacity_) {
        lines_.pop_front();
        ++first_sequence_;
    }
    // 自增 version：面板缓存的是"过滤后的行下标"，行数一变旧下标就全错位，
    // 必须让它重取（否则会显示错行，直到下一次日志写入才纠正）。
    ++version_;
}

std::size_t LogBuffer::capacity() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return capacity_;
}

void LogBuffer::collect_indices(int min_level, std::vector<std::uint64_t>& out) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    out.clear();
    out.reserve(lines_.size());
    for (std::size_t i = 0; i < lines_.size(); ++i) {
        if (lines_[i].level >= min_level) {
            out.push_back(first_sequence_ + static_cast<std::uint64_t>(i));
        }
    }
}

bool LogBuffer::line_at(std::uint64_t sequence, LogLine& out) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    // 序号不在当前窗口里：要么这行已经被挤出，要么缓冲被 clear() 过。
    if (sequence < first_sequence_ || sequence >= next_sequence_) {
        return false;
    }
    const std::size_t index = static_cast<std::size_t>(sequence - first_sequence_);
    if (index >= lines_.size()) {
        return false;
    }
    out = lines_[index];
    return true;
}

namespace {

    std::FILE* open_log_file(const std::string& path)
    {
#ifdef _WIN32
    // UI 目录与文件名来自 SDL，契约是 UTF-8；CRT 的窄字符 fopen 在 Windows
    // 按 ACP 解释路径，中文/emoji 文件名会失败或写到错误位置。
        if (path.empty() || path.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            return nullptr;
        }
        const int required = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
            path.data(), static_cast<int>(path.size()), nullptr, 0);
        if (required <= 0) {
            return nullptr;
        }
        std::wstring wide(static_cast<std::size_t>(required), L'\0');
        if (::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data(),
                static_cast<int>(path.size()), wide.data(), required)
            != required) {
            return nullptr;
        }
        return _wfopen(wide.c_str(), L"w");
#else
        return std::fopen(path.c_str(), "w");
#endif
    }

} // namespace

bool LogBuffer::save_to_file(const std::string& path) const
{
    std::deque<LogLine> lines;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lines = lines_;
    }
    if (std::FILE* f = open_log_file(path); f != nullptr) {
        bool ok = true;
        for (const LogLine& line : lines) {
            // 前缀保持原有流格式；正文按显式长度写，spdlog 的 payload 也是
            // 长度感知的，内嵌 NUL 不能让它后面的 UTF-8 字节凭空消失。
            if (std::fprintf(f, "[%s] [%s] [%s] ", line.stamp.c_str(),
                    line.logger.c_str(), line.level_text.c_str())
                    < 0
                || std::fwrite(line.text.data(), 1, line.text.size(), f) != line.text.size()
                || std::fputc('\n', f) == EOF) {
                ok = false;
                break;
            }
        }
        if (std::fclose(f) != 0) {
            ok = false;
        }
        return ok;
    }
    return false;
}

std::uint64_t LogBuffer::version() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return version_;
}

void apply_log_runtime_settings(int gui_level, int capacity)
{
    // GUI 不提供 Trace：即使旧 ini 或别的入口写进 0，也夹到 Debug 再下发。
    static int applied_level = -1;
    const int level = clamp_gui_log_level(gui_level);
    if (level != applied_level) {
        applied_level = level;
        using aqua::LogLevel;
        const LogLevel lv = (level == kLogDebug) ? LogLevel::Debug
            : (level == kLogWarn)                ? LogLevel::Warn
            : (level == kLogError)               ? LogLevel::Error
                                                 : LogLevel::Info;
        aqua::set_log_level(lv);
    }

    // 行数上限：改了就当场生效（缩小会裁掉最旧的行）。
    static int applied_capacity = -1;
    if (capacity != applied_capacity) {
        applied_capacity = capacity;
        log_buffer().set_capacity(static_cast<std::size_t>(
            std::clamp(capacity, kLogCapacityMin, kLogCapacityMax)));
    }
}
LogBuffer& log_buffer()
{
    static LogBuffer buffer;
    return buffer;
}

} // namespace aqua::gui
