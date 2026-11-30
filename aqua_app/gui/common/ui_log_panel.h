#ifndef AQUA_APP_GUI_UI_LOG_PANEL_H
#define AQUA_APP_GUI_UI_LOG_PANEL_H

// 运行日志面板（client / server 共用的同一份实现）。
//
// 与具体前端解耦的方式：面板只认 **LogView**（级别过滤 / 自动滚动 / 字号 / 等宽
// 字体 / 导出前缀），不认 UiState——server 端没有 UiState，而日志面板在两边必须
// 长得一模一样（同一行格式、同一套跟随尾部语义）。

#include "log_buffer.h"

#include <imgui.h>

#include <cstdint>
#include <string>

namespace aqua::gui {

struct LogView {
    int min_level = kLogInfo;      // 过滤级别（同时驱动 core 的日志级别，前端负责下发）
    bool autoscroll = true;        // 跟随尾部
    int font_size = 14;            // 日志正文字号（px，10–20）
    ImFont* mono_font = nullptr;   // 等宽字体；空 = 用当前字体
    std::string export_dir;        // 导出目录（带尾分隔符）；空 = 不可导出
    const char* export_prefix = "aqua"; // 导出文件名：<prefix>-YYYYMMDD-HHMMSS.log
    const char* empty_hint = nullptr; // 空 = 面板回退目录文案 LogPanelEmptyHint
};

// 一行日志的渲染文本：面板显示与剪贴板共用同一格式
// （`[stamp] [logger] [level] text`，与终端 spdlog 行字段一致）。
[[nodiscard]] std::string format_log_line(const LogLine& line);

// 行级选择（右键复制的数据源）。存**稳定序号**（LogBuffer 的 sequence，
// 不是可见行号）：追加新行与环形挤出让选择继续有效；只有「清空」重置它。
// 纯逻辑、不依赖 ImGui，可单测；拖动/命中判定由面板按固定行高换算后喂进来。
struct LogSelection {
    std::uint64_t anchor = 0;  // 拖动起点行
    std::uint64_t current = 0; // 拖动终点行（未拖动时与起点同行）
    bool active = false;       // 是否存在选择
    bool dragging = false;     // 左键按住、随悬停扩展中

    void mouse_down(std::uint64_t seq) noexcept;
    void mouse_drag(std::uint64_t seq) noexcept;
    void mouse_up() noexcept;
    // 右键落在选择外：把选择改成那一行；落在选择内：保持原选择（方便整段复制）。
    void select_only(std::uint64_t seq) noexcept;
    void clear() noexcept;
    [[nodiscard]] bool empty() const noexcept { return !active; }
    [[nodiscard]] std::uint64_t begin() const noexcept { return anchor < current ? anchor : current; }
    [[nodiscard]] std::uint64_t end() const noexcept { return anchor < current ? current : anchor; }
    [[nodiscard]] bool contains(std::uint64_t seq) const noexcept
    {
        return active && seq >= begin() && seq <= end();
    }
};

// 在"窗口内容区"里画一个吃满剩余高度的日志面板（自带边框与工具栏）。
// 调用方负责先 Begin 主窗口 / 内容 child；本函数内部 BeginChild/EndChild 成对。
void draw_log_panel(LogView& view);

} // namespace aqua::gui

#endif // AQUA_APP_GUI_UI_LOG_PANEL_H
