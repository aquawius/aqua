#include "ui_log_panel.h"

#include "app_style.h"
#include "ui_layout.h"
#include "ui_strings.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <format>
#include <string>
#include <vector>

// 运行日志面板：**基础日志显示**。
//
// 2026-10-18 简化：之前那版（连续重复折叠 / 逐段复刻 spdlog 终端配色 / 每行
// 4 次 Text + 3 次 SameLine）功能上很花，代价也实在：
//   · 折叠要给每一行现算"模板串"（把数字抹成 #），2000 行 × 每次快照；
//   · 2000 行全部提交给 ImGui，一行 8 次绘制调用 = 1.6 万次/帧。
// 日志本来只是"出问题时能翻"的东西，这里退回最朴素的写法：
//   · 一行日志 = 一次 Text（级别决定颜色），不拆段、不折叠；
//   · 用 ImGuiListClipper 只画视口里那几十行（这是性能的关键）；
//   · 快照仍带缓存：LogBuffer 的 version / 级别变了才重新拷贝。
// 功能保留：级别过滤、自动滚动（跟随尾部）、导出落盘、清空、等宽字号、
// 行级选择 + 右键菜单复制（选择存稳定序号，见 ui_log_panel.h）。
//
// client / server 共用：唯一的前端差异（导出目录 / 前缀 / 空列表文案）都在
// LogView 里，行为与排版完全一致。

namespace aqua::gui {
namespace {

// 显示色：与终端的观感对齐——trace 灰、debug 蓝、info 正文色、warn 黄、error 红。
// 面板整行染色，但**必须把这几个级别区分开**：trace/debug/info 全用正文色时，
// 扫日志分不出轻重。
    ImVec4 level_color(int level)
    {
    // 语义色跟随主题：浅色底上写死亮黄 / 亮红会糊成一片（对比度不足）。
        switch (level) {
        case kLogTrace:
            return ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
        case kLogDebug:
        // 用链接色（主题里就是"次级强调"的蓝），比写死 #6BA6FF 更稳。
            return ImGui::GetStyleColorVec4(ImGuiCol_TextLink);
        case kLogWarn:
            return semantic_warn();
        case kLogError:
            return semantic_error();
        default:
            return ImGui::GetStyleColorVec4(ImGuiCol_Text);
        }
    }

// 日志面板的 UI 线程私有状态。
    struct LogPanelState {
    // 缓存的**稳定序号**：通过级别过滤的行（collect_indices 填充）。只存序号，
    // 内容按需取（line_at），见 log_buffer.h 的说明。不能用 deque 下标：缓冲
    // 满了会 pop_front，两次加锁之间下标就全错位了。
        std::vector<std::uint64_t> indices;
        std::uint64_t version = 0;
        int level = -1;

    // ---- 跟随尾部（不是"每帧无脑滚到底"）----
    // 只在**来了新行**且**上一帧还在底部**时才吸底：手动上滚去看历史时不会被
    // 拽回去。stick 用上一帧的滚动位置判定（不用本帧的，否则内容一增长就会
    // 误判成"用户滚走了"而脱钩）。重新勾选时吸底一次 = "回到现在"。
        std::uint64_t shown_version = 0; // 上一帧渲染时的日志版本
        float last_y = 0.0f;             // 上一帧结束时的滚动位置
        float last_max_y = 0.0f;         // 上一帧结束时的最大滚动量
        bool autoscroll_last = true;     // 上一帧的勾选状态
        LogSelection selection;          // 行级选择（稳定序号口径）
    };

    LogPanelState& log_panel_state()
    {
        static LogPanelState state;
        return state;
    }

// 导出：当前缓冲整份写进前端给的"用户数据目录"下带时间戳的 .log。
// 面板里的缓冲是有界环形（2000 行），要留档就得落盘——这就是 CLI --log-file 的
// GUI 版。写完在面板里回一行写明完整路径：不然用户不知道导出成功了没有、存在哪。
    void export_log(const LogView& view)
    {
        if (view.export_dir.empty()) {
            log_buffer().append(kLogError, std::string(ui_text(UiStringId::LogPanelExportNoDir)));
            return;
        }
        const std::time_t now = std::time(nullptr);
        std::tm tm { };
#ifdef _WIN32
        localtime_s(&tm, &now);
#else
        localtime_r(&now, &tm);
#endif
        char name[96];
        std::snprintf(name, sizeof(name), "%s-%04d%02d%02d-%02d%02d%02d.log",
            view.export_prefix != nullptr ? view.export_prefix : "aqua",
            tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
        const std::string path = view.export_dir + name;
    // 先写盘再回日志行：写进去的内容不含"已导出"这行本身（否则文件比自己多一行）。
        if (log_buffer().save_to_file(path)) {
            log_buffer().append(kLogInfo, std::vformat(ui_text(UiStringId::LogPanelExportOk), std::make_format_args(path)));
        } else {
            log_buffer().append(kLogError, std::vformat(ui_text(UiStringId::LogPanelExportWriteFailed), std::make_format_args(path)));
        }
    }

// 把序号落在 [first, last] 区间（序号升序）的行按渲染格式拷进剪贴板；
// 返回实际复制行数（已被环形挤出 / 被过滤的序号不计）。
    int copy_sequence_range(LogBuffer& log, const std::vector<std::uint64_t>& indices,
        std::uint64_t first, std::uint64_t last)
    {
        std::string out;
        int copied = 0;
        for (const auto seq : indices) {
            if (seq < first) {
                continue;
            }
            if (seq > last) {
                break;
            }
            LogLine line;
            if (!log.line_at(seq, line)) {
                continue;
            }
            if (copied != 0) {
                out += '\n';
            }
            out += format_log_line(line);
            ++copied;
        }
        ImGui::SetClipboardText(out.c_str());
        return copied;
    }

} // namespace

std::string format_log_line(const LogLine& line)
{
    return std::format("[{}] [{}] [{}] {}", line.stamp, line.logger, line.level_text, line.text);
}

void LogSelection::mouse_down(std::uint64_t seq) noexcept
{
    anchor = seq;
    current = seq;
    active = true;
    dragging = true;
}

void LogSelection::mouse_drag(std::uint64_t seq) noexcept
{
    if (dragging) {
        current = seq;
    }
}

void LogSelection::mouse_up() noexcept
{
    dragging = false;
}

void LogSelection::select_only(std::uint64_t seq) noexcept
{
    if (!contains(seq)) {
        anchor = seq;
        current = seq;
        active = true;
    }
}

void LogSelection::clear() noexcept
{
    anchor = 0;
    current = 0;
    active = false;
    dragging = false;
}

// ---- 运行日志面板 ----
// 结构：Borders 盒子内自上而下 = 工具栏一行 + 日志列表（吃满剩余高度）。
void draw_log_panel(LogView& view)
{
    // 日志是"一眼扫一屏"的东西，全局留白（14,12）对它太奢侈：外框收到 (10,8)。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 8.0f));
    // 返回值 = 本帧面板是否可见（窗口被压到没有剩余高度时为 false）：false 时
    // 只跳过内容，EndChild 仍然要调——子窗口在 BeginChild 里已经压栈了。
    if (!ImGui::BeginChild("##log_panel", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders)) {
        ImGui::EndChild();
        ImGui::PopStyleVar();
        return;
    }

    // ---- 工具栏：级别过滤 / 自动滚动 / ……… / 导出 / 清空 ----
    // GUI 不提供 Trace（kGuiMinLogLevel）：下拉项从 Debug 开始，下标 = 级别 - 下限。

    if (view.min_level < kGuiMinLogLevel) {
        view.min_level = kGuiMinLogLevel;
    }
    if (view.min_level > kLogError) {
        view.min_level = kLogError;
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(ui_text(UiStringId::LogPanelLevelLabel).data());
    ImGui::SameLine();
    ImGui::SetNextItemWidth(96.0f);
    if (ImGui::BeginCombo("##log_level", kLogLevelNames[view.min_level - kGuiMinLogLevel])) {
        for (int i = kGuiMinLogLevel; i <= kLogError; ++i) {
            const bool selected = (i == view.min_level);
            if (ImGui::Selectable(kLogLevelNames[i - kGuiMinLogLevel], selected)) {
                view.min_level = i;
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", ui_text(UiStringId::LogPanelLevelTooltip).data());
    }
    ImGui::SameLine(0.0f, 18.0f);
    ImGui::Checkbox(ui_text(UiStringId::LogPanelAutoscroll).data(), &view.autoscroll);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", ui_text(UiStringId::LogPanelAutoscrollTooltip).data());
    }

    // 右侧：导出… + 清空（右对齐，与工具栏同一行；导出在左、清空贴右缘）。
    const ImGuiStyle& st = ImGui::GetStyle();
    const float cw = ImGui::CalcTextSize(ui_text(UiStringId::LogPanelClear).data()).x + st.FramePadding.x * 2.0f;
    const float ew = ImGui::CalcTextSize(ui_text(UiStringId::LogPanelExport).data()).x + st.FramePadding.x * 2.0f;
    same_line_right(cw + st.ItemSpacing.x + ew);
    if (ImGui::Button(ui_text(UiStringId::LogPanelExport).data())) {
        export_log(view);
    }
    if (ImGui::IsItemHovered()) {
        const std::string prefix = (view.export_prefix != nullptr ? view.export_prefix : "aqua");
        ImGui::SetTooltip("%s", std::vformat(ui_text(UiStringId::LogPanelExportTooltip), std::make_format_args(prefix)).c_str());
    }
    ImGui::SameLine(0.0f, st.ItemSpacing.x);
    if (ImGui::Button(ui_text(UiStringId::LogPanelClear).data())) {
        log_buffer().clear();
        log_panel_state().selection.clear(); // 序号全部失效，选择不能留
    }
    if (ImGui::IsItemHovered()) {
        // 容量可配（kLogCapacityMin..Max）：文案按当前生效值生成，不写死。
        const int cap = static_cast<int>(log_buffer().capacity());
        ImGui::SetTooltip("%s", std::vformat(ui_text(UiStringId::LogPanelClearTooltip), std::make_format_args(cap)).c_str());
    }

    // ---- 日志列表 ----
    LogBuffer& log = log_buffer();
    LogPanelState& state = log_panel_state();
    const std::uint64_t ver = log.version();
    if (ver != state.version || state.level != view.min_level) {
        // 只收集"通过过滤的行下标"，不拷内容：内容等 clipper 报到哪一行再取哪一行。
        log.collect_indices(view.min_level, state.indices);
        state.version = ver;
        state.level = view.min_level;
    }
    const int visible_count = static_cast<int>(state.indices.size());

    // 工具栏最后一个控件提交后光标已在下一行，列表直接从当前光标开始
    // （不要再 NewLine：会多推一行文本高度，见 2026-10-16 的教训）。
    // AlwaysUseWindowPadding 必须给：**没有边框的 child 默认不套 WindowPadding**
    // （imgui.h 的说明），日志正文会直接贴在列表左上角，看着像没有留白。
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
    // 只收**列表相对于边框的留白**（14,12 → 8,5）；行距保持主题默认——
    // 压到 1px 日志会挤成一片反而难读。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 5.0f));
    const float list_h = ImGui::GetContentRegionAvail().y;
    // BeginChild 只有在 list_h > 24 时才会被调用（短路求值），因此 EndChild
    // 的配对条件就是同一个 list_h 判断，而**不是** BeginChild 的返回值：
    // ImGui 要求 BeginChild/EndChild 无条件成对（imgui.h: "Begin and BeginChild
    // are the only odd ones out"）。被子窗口裁剪掉时 BeginChild 返回 false，
    // 若把 EndChild 写在 if 内就会漏掉一次 → Debug 断言 Mismatched
    // BeginChild/EndChild，Release 下窗口栈错位、整页 UI 失配且不自愈。
    const bool list_open = list_h > 24.0f && ImGui::BeginChild("##log_lines", ImVec2(0.0f, list_h), ImGuiChildFlags_AlwaysUseWindowPadding);
    if (list_open) {
        ImGui::PushFont(view.mono_font, static_cast<float>(view.font_size));
        if (visible_count == 0) {
            ImGui::TextDisabled("%s", view.empty_hint != nullptr ? view.empty_hint : ui_text(UiStringId::LogPanelEmptyHint).data());
        } else {
            // 只画视口里的行：2000 行缓冲也只提交几十个 Text，而且**只拷这几十行**
            // （下标在 collect_indices 里一次扫完，字符串拷贝按需）。
            // 行高固定 = 单行（不换行），所以 clipper 的等高分块是准的；
            // 超宽的行按窗口裁剪（日志正文基本都在一屏内）。
            const float line_h = ImGui::GetTextLineHeightWithSpacing();
            // 首行顶部的屏幕坐标（已含当前滚动量）：固定行高下 mouse Y → 行号的换算原点。
            const ImVec2 list_origin = ImGui::GetCursorScreenPos();
            ImGuiListClipper clipper;
            // 显式给行高（日志是固定单行、不换行）。不传的话 clipper 会用"第一项
            // 提交后光标下移的距离"反推行高；而视口第一行可能刚被环形缓冲挤出
            // （line_at 返回 false，下面的 continue 不提交任何控件），clipper 就会
            // 报 "Failed to calculate item height" 并在 Debug 下断言 / abort。
            // Trace 级别每秒数千行、缓冲一满就几乎必现（server/client 共用本文件）。
            clipper.Begin(visible_count, line_h);
            const ImU32 sel_bg = ImGui::GetColorU32(ImGuiCol_TextSelectedBg);
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    LogLine line;
                    if (!log.line_at(state.indices[static_cast<std::size_t>(i)], line)) {
                        continue; // 收集序号与读取之间这行已被挤出（极罕见）
                    }
                    // 选中高亮：背景必须在 Text 之前画，否则盖住字形。
                    if (state.selection.contains(state.indices[static_cast<std::size_t>(i)])) {
                        const ImVec2 p = ImGui::GetCursorScreenPos();
                        ImGui::GetWindowDrawList()->AddRectFilled(p,
                            ImVec2(p.x + ImGui::GetContentRegionAvail().x, p.y + line_h),
                            sel_bg);
                    }
                    ImGui::TextColored(level_color(line.level), "[%s] [%s] [%s] %s",
                        line.stamp.c_str(), line.logger.c_str(), line.level_text.c_str(),
                        line.text.c_str());
                    // 单行不换行（clipper 的等高分块要求行高固定），超宽的行按
                    // 窗口右缘裁掉——悬停看全文，信息不丢。
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("%s", line.text.c_str());
                    }
                }
            }

            // ---- 行级选择：悬停行号按固定行高反算 ----
            // 不用逐行 IsItemHovered：item 矩形只有文本体，跨行距 / 列表下方空白
            // 拖动时悬停会断，选择会卡住。行高固定，mouse Y → 行号是精确换算，
            // 空白处也能把选择延伸到最后一行。
            int hover_pos = -1;
            if (ImGui::IsWindowHovered()) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_TextInput);
                const float dy = ImGui::GetMousePos().y - list_origin.y;
                if (dy >= 0.0f) {
                    hover_pos = static_cast<int>(dy / line_h);
                    if (hover_pos >= visible_count) {
                        hover_pos = visible_count - 1;
                    }
                }
            }
            if (hover_pos >= 0) {
                const std::uint64_t hover_seq = state.indices[static_cast<std::size_t>(hover_pos)];
                if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    state.selection.mouse_down(hover_seq);
                }
                if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                    state.selection.mouse_drag(hover_seq);
                }
                if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                    state.selection.select_only(hover_seq);
                }
            }
            if (ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                state.selection.mouse_up();
            }
        }
        ImGui::PopFont();

        // 右键菜单：OpenPopup 与 BeginPopup 必须在同一 ID 栈（本内层 child）里，
        // 否则弹窗 ID 对不上、永远打不开。不用外层 EndChild 之后的
        // BeginPopupContextItem：嵌套 child 下"外层 child 作为 item"的悬停判定
        // 不可靠，实测菜单弹不出来。面板不设任何键盘快捷键（与全 GUI 一致）。
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Right) && ImGui::IsWindowHovered()) {
            ImGui::OpenPopup("##log_ctx");
        }
        if (ImGui::BeginPopup("##log_ctx")) {
            const bool has_sel = !state.selection.empty();
            if (ImGui::MenuItem(ui_text(UiStringId::LogPanelCopySelected).data(), nullptr, false, has_sel)) {
                const int copied = copy_sequence_range(log, state.indices,
                    state.selection.begin(), state.selection.end());
                log.append(kLogInfo, std::vformat(ui_text(UiStringId::LogPanelCopiedCount), std::make_format_args(copied)));
            }
            const int shown = visible_count;
            if (ImGui::MenuItem(std::vformat(ui_text(UiStringId::LogPanelCopyAll),
                                    std::make_format_args(shown))
                                    .c_str(),
                    nullptr, false, visible_count > 0)) {
                const int copied = copy_sequence_range(log, state.indices, 0, UINT64_MAX);
                log.append(kLogInfo, std::vformat(ui_text(UiStringId::LogPanelCopiedCount), std::make_format_args(copied)));
            }
            if (ImGui::MenuItem(ui_text(UiStringId::LogPanelClearSelection).data(), nullptr, false, has_sel)) {
                state.selection.clear();
            }
            ImGui::EndPopup();
        }

        // 跟随尾部：见 LogPanelState 的注释。
        const bool grew = (ver != state.shown_version);
        const bool at_bottom = (state.last_y >= state.last_max_y - 2.0f);
        if (view.autoscroll && !state.autoscroll_last) {
            ImGui::SetScrollHereY(1.0f); // 重新勾选：立刻回到最新
            state.last_y = ImGui::GetScrollMaxY();
        } else if (view.autoscroll && grew && at_bottom) {
            ImGui::SetScrollHereY(1.0f);
            state.last_y = ImGui::GetScrollMaxY(); // 下一帧按"已在底部"判定
        } else {
            state.last_y = ImGui::GetScrollY();
        }
        state.last_max_y = ImGui::GetScrollMaxY();
        state.shown_version = ver;
        state.autoscroll_last = view.autoscroll;
    }
    if (list_h > 24.0f) {
        ImGui::EndChild(); // 与上面的 BeginChild 严格配对（不看返回值）
    }
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();

    ImGui::EndChild();
    ImGui::PopStyleVar();
}

} // namespace aqua::gui
