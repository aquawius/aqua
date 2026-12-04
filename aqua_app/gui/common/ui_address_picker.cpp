#include "ui_address_picker.h"

#include "ui_strings.h"

#include <aqua/net/address/local_addresses.h>

#include <imgui.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace aqua::gui {

namespace {

    void fill_from(char* buf, std::size_t buf_size, const std::string& text)
    {
        std::snprintf(buf, buf_size, "%s", text.c_str());
    }

} // namespace

void address_picker(const char* id, char* buf, std::size_t buf_size, bool v6,
    const char* input_tooltip)
{
    ImGui::PushID(id);

    const char* wildcard = v6 ? "::" : "0.0.0.0";
    const ImGuiStyle& style = ImGui::GetStyle();
    // 三个控件同高（InputText / ArrowButton / Button 都是 frame height），
    // 行内垂直对齐。箭头按钮是 frame-height 方块，宽度即高度。
    const float arrow_w = ImGui::GetFrameHeight();
    const std::string copy_label(ui_text(UiStringId::AddressPickerCopy));
    const float copy_w = ImGui::CalcTextSize(copy_label.c_str()).x + style.FramePadding.x * 2.0f;
    const float spacing = style.ItemSpacing.x;

    // ---- 地址输入框（顺序 1/3）----
    // 宽度 = 可用宽 - 两个按钮 - 两段间距；下限保护防止窄列下宽度为负。
    const float input_w = std::max(50.0f,
        ImGui::GetContentRegionAvail().x - arrow_w - copy_w - spacing * 2.0f);
    ImGui::SetNextItemWidth(input_w);
    ImGui::InputTextWithHint("##input", wildcard, buf, buf_size);
    if (input_tooltip && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", input_tooltip);
    }

    // ---- 下拉按钮（顺序 2/3）：固定通配地址 + 本机单播地址 ----
    ImGui::SameLine();
    if (ImGui::ArrowButton("##drop", ImGuiDir_Down)) {
        ImGui::OpenPopup("##addr_pop");
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", ui_text(UiStringId::AddressPickerDropdownTooltip).data());
    }
    if (ImGui::BeginPopup("##addr_pop")) {
        if (ImGui::Selectable(wildcard, std::strcmp(buf, wildcard) == 0)) {
            fill_from(buf, buf_size, wildcard);
            ImGui::CloseCurrentPopup();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", ui_text(UiStringId::AddressPickerWildcardHint).data());
        }
        ImGui::Separator();

        // 弹层打开的首帧刷新一次缓存。两个 picker（v4/v6）共享此缓存，
        // 但同一时刻至多打开一个弹层、且打开即刷新，不会串族。
        static std::vector<asio::ip::address> cached;
        if (ImGui::IsWindowAppearing()) {
            cached = aqua::net::list_local_unicast_addresses();
        }
        std::size_t shown = 0;
        for (const auto& addr : cached) {
            if (addr.is_v4() == v6) {
                continue; // 族不匹配：v6 字段不列 v4，反之亦然
            }
            const std::string text = addr.to_string();
            if (ImGui::Selectable(text.c_str())) {
                fill_from(buf, buf_size, text);
                ImGui::CloseCurrentPopup();
            }
            ++shown;
        }
        if (shown == 0) {
            ImGui::TextUnformatted(ui_text(UiStringId::AddressPickerEmpty).data());
        }
        ImGui::EndPopup();
    }

    // ---- 复制按钮（顺序 3/3）----
    ImGui::SameLine();
    ImGui::BeginDisabled(buf[0] == '\0');
    if (ImGui::Button(copy_label.c_str())) {
        ImGui::SetClipboardText(buf);
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", ui_text(UiStringId::AddressPickerCopyTooltip).data());
    }

    ImGui::PopID();
}

} // namespace aqua::gui
