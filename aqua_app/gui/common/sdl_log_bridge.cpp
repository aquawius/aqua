// SDL3 日志流 → aqua logger / 调试器输出字符串的桥。
//
// 两个 GUI 按窗口子系统链接（WIN32_EXECUTABLE，见 aqua_app/CMakeLists.txt）：双击
// 启动没有控制台，SDL_Log 默认写的 stderr 用户一个字也看不到；从终端启动时
// attach_parent_console 能接回父控制台，但那只覆盖 stderr 这条物理流，日志文件与
// 「运行日志」页依然拿不到 SDL 的话（字体回退、截图结果、SDL_Init 失败详情）。
//
// 契约：
//   · install_sdl_log_bridge() 在 main 顶部、SDL_Init 之前调用，替换 SDL 的输出函数；
//   · logger 就绪（init_logger + install_gui_log_sink）之前的条目进有界早环，
//     同时永远转发 OutputDebugStringA（调试器 / DebugView 随时可见）；
//   · drain_sdl_log_bridge() 在 sink 挂好后调用：早环按原序补进 logger，之后直接转发；
//   · 级别映射：verbose/debug → Debug，info → Info，warn → Warn，error/critical → Error；
//   · 正文加 "sdl: " 前缀，日志里一眼能分出这条来自 SDL 而不是 aqua 自己。
//
// 线程：SDL 允许任意线程 SDL_Log，早环与就绪标志由一把锁保护；转发调用在锁外
// （logger 自身线程安全，启动窗口实际单线程，顺序由 swap 点保证）。

#include "sdl_log_bridge.h"

#include <aqua/logger/logger.h>

#include <SDL3/SDL.h>

#ifdef _WIN32
#include <windows.h> // OutputDebugStringA
#endif

#include <cstddef>
#include <deque>
#include <mutex>
#include <string>
#include <utility>

namespace aqua::gui {
namespace {

    struct EarlyLine {
        aqua::LogLevel level = aqua::LogLevel::Info;
        std::string text;
    };

// 早环上限只是防"logger 永远没就绪 yet SDL 狂刷"把内存吃满；启动窗口极短，
// 实际只攒几条，满了丢最旧（与 LogBuffer 的环形语义一致）。
    constexpr std::size_t kMaxEarlyLines = 128;

    std::mutex g_mutex;
    bool g_active = false; // drain 之后：直接转发 logger
    std::deque<EarlyLine> g_early;

    aqua::LogLevel map_priority(SDL_LogPriority priority) noexcept
    {
        switch (priority) {
        case SDL_LOG_PRIORITY_VERBOSE:
        case SDL_LOG_PRIORITY_DEBUG:
            return aqua::LogLevel::Debug;
        case SDL_LOG_PRIORITY_WARN:
            return aqua::LogLevel::Warn;
        case SDL_LOG_PRIORITY_ERROR:
        case SDL_LOG_PRIORITY_CRITICAL:
            return aqua::LogLevel::Error;
        case SDL_LOG_PRIORITY_INFO:
        default:
            return aqua::LogLevel::Info;
        }
    }

    void forward(aqua::LogLevel level, const std::string& text)
    {
        switch (level) {
        case aqua::LogLevel::Trace:
        case aqua::LogLevel::Debug:
            aqua::log_debug(text);
            break;
        case aqua::LogLevel::Info:
            aqua::log_info(text);
            break;
        case aqua::LogLevel::Warn:
            aqua::log_warn(text);
            break;
        case aqua::LogLevel::Error:
        case aqua::LogLevel::Fatal:
            aqua::log_error(text);
            break;
        }
    }

    void SDLCALL sdl_log_output(void* userdata, int category, SDL_LogPriority priority,
        const char* message)
    {
        (void)userdata;
        (void)category;
        if (message == nullptr) {
            return;
        }
        const aqua::LogLevel level = map_priority(priority);
        const std::string text = "sdl: " + std::string(message);
#ifdef _WIN32
    // 双击启动没有控制台、logger 就绪前也没有文件：这条流是唯一始终在场的观察者。
        ::OutputDebugStringA((text + "\n").c_str());
#endif
        bool active = false;
        {
            std::lock_guard lock(g_mutex);
            active = g_active;
            if (!active) {
                if (g_early.size() >= kMaxEarlyLines) {
                    g_early.pop_front();
                }
                g_early.push_back(EarlyLine { level, text });
            }
        }
        if (active) {
            forward(level, text);
        }
    }

} // namespace

void install_sdl_log_bridge()
{
    SDL_SetLogOutputFunction(&sdl_log_output, nullptr);
}

void drain_sdl_log_bridge()
{
    std::deque<EarlyLine> pending;
    {
        std::lock_guard lock(g_mutex);
        g_active = true;
        pending.swap(g_early);
    }
    for (const auto& line : pending) {
        forward(line.level, line.text);
    }
}

} // namespace aqua::gui
