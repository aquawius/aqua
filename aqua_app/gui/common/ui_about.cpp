#include "ui_about.h"

#include "ui_strings.h"

#include <imgui.h>

#include <format>
#include <string>

namespace aqua::gui {

bool draw_about_body(const AboutInfo& info)
{
    ImGui::Text("%s", info.product_name);
    const std::string version = info.version;
    const std::string git_hash = info.git_hash;
    ImGui::TextDisabled("%s", std::vformat(ui_text(UiStringId::AboutVersion),
        std::make_format_args(version, git_hash)).c_str());
    ImGui::TextDisabled("%s", info.tagline);
    ImGui::Dummy(ImVec2(0.0f, 6.0f));

    ImGui::SeparatorText(ui_text(UiStringId::AboutCredits).data());
    // 只列组件名：许可证散在各项目的仓库里，写在关于窗里既占地方又容易过期。
    // 两列等宽排（用户要求）：5 项占 3 行，纵向高度与单列时的一半相当，窗口不用为此变高。
    // 清单只此一份——client 与 server 是同一个仓库的产物，用的库本来就该一样。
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
    ImGui::SeparatorText(ui_text(UiStringId::AboutProject).data());
    ImGui::TextLinkOpenURL("GitHub", "https://github.com/aquawius/aqua");
    ImGui::SameLine();
    ImGui::TextLinkOpenURL(ui_text(UiStringId::AboutIssues).data(), "https://github.com/aquawius/aqua/issues");

    ImGui::Dummy(ImVec2(0.0f, 6.0f));
    ImGui::TextWrapped("%s", ui_text(UiStringId::AboutSecurityNote).data());
    ImGui::Dummy(ImVec2(0.0f, 6.0f));
    const bool close = ImGui::Button(ui_text(UiStringId::AboutClose).data(), ImVec2(-FLT_MIN, 0.0f));
    return close;
}

} // namespace aqua::gui
