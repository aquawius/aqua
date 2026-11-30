#include "ui_panels.h"

#include "ui_main.h"
#include "ui_state.h"
#include "ui_strings.h"

#include <imgui.h>

namespace aqua::gui {

// ---- 菜单栏（viewport 级主菜单，功能与卡片控件同源）----
// viewport 级（BeginMainMenuBar）：imgui 会把它从主视口工作区里扣掉，主窗口
// 直接贴 WorkPos 即可（见 ui_main.cpp 的定位注释）。
// 2026-10-17 按用户要求瘦身：只留 文件 / 设置 / 帮助（视图菜单取消——连接与
// 运行日志都常驻，诊断/高级设置并入统一设置框的 tab）。
// 2026-10-18：菜单项**不标快捷键**（无键盘加速，见 main.cpp 的说明）。
void draw_menu_bar(UiState& s)
{
    if (!ImGui::BeginMainMenuBar()) {
        return;
    }
    if (ImGui::BeginMenu(ui_text(UiStringId::MenuFile).data())) {
        const bool can_connect = (s.phase == UiPhase::Idle || s.phase == UiPhase::Failed);
        if (ImGui::MenuItem(ui_text(UiStringId::MenuConnect).data(), nullptr, false, can_connect)) {
            toggle_connection(s);
        }
        // 断开对"已连接 / 连接中 / 重连中"都可用：后两者等于"取消"。
        // 曾经只允许 Connected —— 重连一个不可达的地址时，菜单里也没有出路。
        const bool can_disconnect = (s.phase == UiPhase::Connected
            || s.phase == UiPhase::Connecting || s.phase == UiPhase::Reconnecting);
        if (ImGui::MenuItem(ui_text(UiStringId::MenuDisconnect).data(), nullptr, false, can_disconnect)) {
            toggle_connection(s);
        }
        ImGui::Separator();
        if (ImGui::MenuItem(ui_text(UiStringId::MenuQuit).data())) {
            s.quit_requested = true;
        }
        ImGui::EndMenu();
    }
    // 四个入口都打开同一个设置框，只是落在不同 tab（settings_tab 请求位）。
    if (ImGui::BeginMenu(ui_text(UiStringId::MenuSettings).data())) {
        if (ImGui::MenuItem(ui_text(UiStringId::MenuAppearance).data())) {
            s.settings_tab = kSettingsAppearance;
            s.show_settings = true;
        }
        if (ImGui::MenuItem(ui_text(UiStringId::MenuConnectionSettings).data())) {
            s.settings_tab = kSettingsConnection;
            s.show_settings = true;
        }
        if (ImGui::MenuItem(ui_text(UiStringId::MenuStats).data())) {
            s.settings_tab = kSettingsStats;
            s.show_settings = true;
        }
        if (ImGui::MenuItem(ui_text(UiStringId::MenuAdvanced).data())) {
            s.settings_tab = kSettingsAdvanced;
            s.show_settings = true;
        }
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu(ui_text(UiStringId::MenuHelp).data())) {
        if (ImGui::MenuItem(ui_text(UiStringId::MenuAbout).data())) {
            s.show_about = true;
        }
        ImGui::EndMenu();
    }
    ImGui::EndMainMenuBar();
}

} // namespace aqua::gui
