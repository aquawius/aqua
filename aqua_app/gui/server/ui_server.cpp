#include "ui_server_internal.h"

#include "app_style.h"
#include "log_buffer.h"
#include "server_session.h"
#include "ui_format.h"
#include "ui_layout.h"

#include <aqua/logger/logger.h>

#include <aqua_app/cli/cli_version.h>

#include <imgui.h>

#include <algorithm>
#include <cfloat>
#include <cstdarg>
#include <string>

namespace aqua::gui {
namespace server_ui_detail {

std::string fmt_text(const char* fmt, ...)
{
    // 1024：统计页个别行会拼多段计数（采集事件 + 时间线 + 端点），512 可能截尾。
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    return buf;
}

} // namespace server_ui_detail

namespace {
using namespace server_ui_detail;

ImVec4 phase_color(ServerPhase phase)
{
    switch (phase) {
    case ServerPhase::Running:
        return ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
    case ServerPhase::Failed:
        return semantic_error();
    case ServerPhase::Starting:
    case ServerPhase::Stopping:
        return semantic_warn();
    case ServerPhase::Idle:
    default:
        return ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
    }
}

void setup_main_window_rect()
{
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float menu_bar_h = ImGui::GetFrameHeight();
    const float top = (vp->WorkPos.y > menu_bar_h) ? vp->WorkPos.y : menu_bar_h;
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x, top));
    ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x, vp->WorkPos.y + vp->WorkSize.y - top));
}

void draw_service_page(ServerUiState& s)
{
    // 页面整体可滚动：窗口被拖矮时不至于把最后一张表裁掉。
    ImGui::BeginChild("##service_scroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);

    // 三张卡之间的缝统一成 kCardGap。为什么不能只删掉那个 Dummy：两个 item 之间
    // ImGui 会各自补一个 ItemSpacing.y，参数卡与运行信息卡之间因为多了 Dummy(4)
    // 曾经是 18px，而运行信息卡与会话卡之间只有 7px——一宽一窄（用户 2026-11-06：
    // "运行信息和上面的输入框的间隔有点大"）。这里用一次反向位移把两张卡之间的
    // 距离**精确**定到 kCardGap，与 ItemSpacing.y 的实际取值无关（密度切换后依然成立）。
    constexpr float kCardGap = 7.0f;
    const float nudge = kCardGap - ImGui::GetStyle().ItemSpacing.y;

    draw_config_card(s);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + nudge);
    draw_runtime_card(s);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + nudge);
    draw_sessions(s);

    ImGui::EndChild();
}

void draw_log_page(ServerUiState& s)
{
    draw_log_panel(s.log);
}

void draw_page_tabs(ServerUiState& s)
{
    const int request = s.page_request;
    s.page_request = -1;

    if (ImGui::BeginTabBar("##srv_pages")) {
        const ImGuiTabItemFlags service_flags = (request == kPageService)
            ? ImGuiTabItemFlags_SetSelected
            : 0;
        const ImGuiTabItemFlags log_flags = (request == kPageLog)
            ? ImGuiTabItemFlags_SetSelected
            : 0;
        if (ImGui::BeginTabItem("服务", nullptr, service_flags)) {
            draw_service_page(s);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("运行日志", nullptr, log_flags)) {
            draw_log_page(s);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
}

void draw_status_bar(const ServerUiState& s)
{
    const ServerSnapshot& snap = s.snapshot;
    const bool live = (snap.phase == ServerPhase::Running);

    // 右段两件，从右到左：运行时长（贴右缘）、客户端数（在它左边）。
    // 客户端数为什么值得放状态栏：它只出现在「服务」页的会话卡里，切到「运行日志」
    // 页就完全看不见了——而"现在到底有没有人在听"是服务端最常瞄一眼的信息。
    // 服务端没有"唯一的会话号"（多客户端时每个会话一个），所以这里用数量。
    const ImGuiStyle& st = ImGui::GetStyle();
    const float gap = st.ItemSpacing.x * 2.0f;
    std::string right;
    std::string clients;
    if (live && snap.diagnostics_live) {
        right = format_duration(snap.uptime_s);
        clients = fmt_text("%zu 个客户端", snap.sessions.size());
    }
    const float dur_w = right.empty() ? 0.0f : ImGui::CalcTextSize(right.c_str()).x;
    const float clients_w = clients.empty()
        ? 0.0f
        : ImGui::CalcTextSize(clients.c_str()).x + gap; // 含与时长之间的间隔
    const float right_total = dur_w + clients_w;

    // 左段按信息量从多到少排好候选，放不下就降级（与 client 的状态栏同一策略）：
    // 窄窗口时先丢数据面绑定，再丢控制端点——"服务在不在跑"永远看得见，
    // 完整绑定信息仍然悬停可得（tooltip 一直带 status_detail + 服务族）。
    std::string full = server_phase_label(snap.phase);
    if (!snap.control_endpoint.empty()) {
        full += " / 控制 " + snap.control_endpoint;
    }
    std::string full_data = full;
    if (live && !snap.udp_bind.empty()) {
        full_data += " / 数据 " + snap.udp_bind;
    }

    const float dot_w = ImGui::CalcTextSize("● ").x;
    const float avail = ImGui::GetContentRegionMax().x - ImGui::GetCursorPosX()
        - right_total - gap;

    std::string left;
    if (ImGui::CalcTextSize(full_data.c_str()).x <= avail - dot_w) {
        left = full_data;
    } else if (ImGui::CalcTextSize(full.c_str()).x <= avail - dot_w) {
        left = full;
    } else {
        left = server_phase_label(snap.phase);
    }

    ImGui::TextColored(phase_color(snap.phase), "● %s", left.c_str());
    std::string tip = snap.status_detail;
    if (live && !snap.served_families.empty()) {
        if (!tip.empty()) {
            tip += "\n";
        }
        tip += "数据面服务族：" + snap.served_families;
    }
    if (live && !snap.diagnostics_live && !snap.diagnostics_error.empty()) {
        if (!tip.empty()) {
            tip += "\n";
        }
        tip += snap.diagnostics_error;
    }
    if (!tip.empty() && ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", tip.c_str());
    }
    if (!clients.empty()) {
        same_line_right(right_total);
        ImGui::TextDisabled("%s", clients.c_str());
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("本次运行中存活的客户端数（= 「服务」页会话卡里的行数）：\n"
                              "Created 等首包 + 已 Connected。");
        }
    }
    if (!right.empty()) {
        same_line_right(dur_w);
        ImGui::TextDisabled("%s", right.c_str());
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("本次运行时长（从服务启动成功算起）");
        }
    }
}

void draw_menu_bar(ServerUiState& s)
{
    if (!ImGui::BeginMainMenuBar()) {
        return;
    }
    if (ImGui::BeginMenu("文件")) {
        const ServerPhase phase = s.snapshot.phase;
        const bool running = (phase == ServerPhase::Running || phase == ServerPhase::Starting);
        const bool busy = (phase == ServerPhase::Starting || phase == ServerPhase::Stopping);
        if (ImGui::MenuItem(running ? "停止服务" : "启动服务", nullptr, false, !busy)) {
            toggle_server(s);
        }
        ImGui::Separator();
        if (ImGui::MenuItem("退出")) {
            s.quit_requested = true;
        }
        ImGui::EndMenu();
    }
    // 三个入口都打开同一个设置框，只是落在不同 tab（与 client 完全一致的路径）。
    if (ImGui::BeginMenu("设置")) {
        if (ImGui::MenuItem("外观设置…")) {
            s.settings_tab = kSettingsAppearance;
            s.show_settings = true;
        }
        if (ImGui::MenuItem("统计…")) {
            s.settings_tab = kSettingsStats;
            s.show_settings = true;
        }
        if (ImGui::MenuItem("高级设置…")) {
            s.settings_tab = kSettingsAdvanced;
            s.show_settings = true;
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("帮助")) {
        if (ImGui::MenuItem("关于 Aqua Server")) {
            s.show_about = true;
        }
        ImGui::EndMenu();
    }
    ImGui::EndMainMenuBar();
}

void draw_about_window(ServerUiState& s)
{
    if (!s.show_about) {
        return;
    }
    ImGui::OpenPopup("关于 Aqua Server");
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing,
        ImVec2(0.5f, 0.5f));
    // 与 client 的关于窗同一个坑：AlwaysAutoResize + TextWrapped 的首帧宽度很窄，
    // 高度会炸到接近视口高。给一个合理首帧宽度即可。
    ImGui::SetNextWindowSize(ImVec2(460.0f, 0.0f), ImGuiCond_Appearing);
    if (ImGui::BeginPopupModal("关于 Aqua Server", &s.show_about,
            ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse
                | ImGuiWindowFlags_AlwaysAutoResize)) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            s.show_about = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::Text("Aqua Server");
        ImGui::TextDisabled("v%s（%s）", AQUA_SERVER_CLI_VERSION, AQUA_GIT_HASH);
        ImGui::TextDisabled("音频流共享服务端");
        ImGui::Dummy(ImVec2(0.0f, 6.0f));

        // 与 client 的关于窗同一份清单、同一种排法（两列等宽、只列组件名）：
        // 两端是同一个仓库的产物，用的库本来就该一样。
        ImGui::SeparatorText("开源组件");
        struct Credit {
            const char* name;
            const char* url;
        };
        const Credit credits[] = {
            { "Dear ImGui", "https://github.com/ocornut/imgui" },
            { "SDL3", "https://github.com/libsdl-org/SDL" },
            { "spdlog", "https://github.com/gabime/spdlog" },
            { "Asio", "https://github.com/chriskohlhoff/asio" },
            { "vcpkg", "https://github.com/microsoft/vcpkg" },
        };
        constexpr int kCreditCount = static_cast<int>(sizeof(credits) / sizeof(credits[0]));
        if (ImGui::BeginTable("##credits", 2, ImGuiTableFlags_SizingStretchSame)) {
            for (int i = 0; i < kCreditCount; i += 2) {
                ImGui::TableNextRow();
                for (int c = 0; c < 2; ++c) {
                    ImGui::TableNextColumn();
                    const int idx = i + c;
                    if (idx < kCreditCount) {
                        ImGui::TextLinkOpenURL(credits[idx].name, credits[idx].url);
                    }
                }
            }
            ImGui::EndTable();
        }

        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        ImGui::SeparatorText("项目");
        ImGui::TextLinkOpenURL("GitHub", "https://github.com/aquawius/aqua");
        ImGui::SameLine();
        ImGui::TextLinkOpenURL("问题反馈", "https://github.com/aquawius/aqua/issues");
        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        ImGui::TextWrapped("安全提示：Aqua 的 UDP 心跳没有认证，音频也未加密；"
                           "请勿将服务端直接暴露到公网。");
        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        if (ImGui::Button("关闭", ImVec2(-FLT_MIN, 0.0f))) {
            s.show_about = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

} // namespace

const char* server_phase_label(ServerPhase phase)
{
    switch (phase) {
    case ServerPhase::Starting: return "启动中…";
    case ServerPhase::Running:  return "运行中";
    case ServerPhase::Stopping: return "正在停止…";
    case ServerPhase::Failed:   return "异常停止";
    case ServerPhase::Idle:
    default:                    return "已停止";
    }
}

void toggle_server(ServerUiState& s)
{
    const ServerPhase phase = s.snapshot.phase;
    if (phase == ServerPhase::Stopping) {
        return; // 收尾中：连点没有意义
    }
    if (phase == ServerPhase::Running || phase == ServerPhase::Starting) {
        s.form_error.clear();
        ServerSession::instance().stop();
        aqua::log_info("event=gui.stop_requested");
        return;
    }

    // 启动后表单锁定、不再枚举设备，但「当前捕获」还要显示名字：趁现在
    // （Idle）刷一次列表，否则运行中只能显示 WASAPI endpoint id。
    poll_capture_devices(s);

    aqua::runtime::ServerRuntimeConfig config;
    if (!build_config_from_form(s, config)) {
        return; // form_error 已由 build 写好
    }
    s.form_error.clear();
    s.config = config; // 记住本次实际使用的配置（重启沿用；会话超时读数也用它）
    if (!ServerSession::instance().start(config)) {
        s.form_error = "上一轮服务仍在收尾，请稍后再试";
        return;
    }
    aqua::log_info("event=gui.start_requested");
}

void draw_server_window(ServerUiState& s)
{
    poll_capture_devices(s);

    draw_menu_bar(s);
    setup_main_window_rect();

    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize
        | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar
        | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus;
    // 菜单栏与主窗口之间不留空行（WindowPadding.y 压 0；内容区自己补一个标准间距）。
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
        ImVec2(ImGui::GetStyle().WindowPadding.x, 0.0f));
    ImGui::Begin("##aqua_server_main", nullptr, flags);
    ImGui::PopStyleVar();

    // 状态栏预留：分隔线 + 一行文字 + **底部呼吸位**。按 client 同一公式预留
    // （一个 FrameHeight + 一行行高）：实际文字用不掉这么多，剩下的就是文字与
    // 窗口底缘之间的空隙——曾经按"精确 32px"预留，结果状态栏文字贴死底边
    // （用户 2026-11-06 反馈"太靠下了，没有间隔"），宁多勿少。
    const float status_h = ImGui::GetFrameHeight() + ImGui::GetTextLineHeightWithSpacing();
    ImGui::BeginChild("##content", ImVec2(0.0f, -status_h), ImGuiChildFlags_None);
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + ImGui::GetStyle().WindowPadding.y);
    draw_page_tabs(s);
    ImGui::EndChild();

    ImGui::Separator();
    draw_status_bar(s);
    ImGui::End();

    draw_settings_window(s);
    draw_about_window(s);
}

} // namespace aqua::gui
