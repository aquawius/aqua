#include "ui_appearance_settings.h"

#include "ui_layout.h"
#include "ui_prefs.h"

#include <imgui.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <format>
#include <string>

namespace aqua::gui {

void normalize_appearance(AppearancePrefs& prefs) noexcept
{
    if (prefs.theme != Theme::Dark && prefs.theme != Theme::Light
        && prefs.theme != Theme::Classic) {
        prefs.theme = Theme::Dark;
    }
    if (prefs.density != Density::Compact && prefs.density != Density::Normal
        && prefs.density != Density::Roomy) {
        prefs.density = Density::Normal;
    }
    prefs.rounding = std::isfinite(prefs.rounding)
        ? std::clamp(prefs.rounding, 0.0f, 10.0f)
        : 5.0f;
    prefs.font_size = std::clamp(prefs.font_size, 12, 24);
    prefs.frame_rate_mode = std::clamp(prefs.frame_rate_mode, 0, kFrameRateModeCount - 1);
}

void load_appearance(const std::vector<SettingEntry>& entries, AppearancePrefs& prefs)
{
    const auto find = [&entries](const char* key) -> const std::string* {
        return find_setting(entries, key);
    };
    const auto as_int = [&find](const char* key, long& out) {
        const std::string* value = find(key);
        return value != nullptr && parse_setting_int(*value, out);
    };
    const auto as_double = [&find](const char* key, double& out) {
        const std::string* value = find(key);
        return value != nullptr && parse_setting_double(*value, out);
    };

    if (long value = 0; as_int("theme", value)) {
        prefs.theme = static_cast<Theme>(std::clamp<long>(value, 0, 2));
    }
    if (long value = 0; as_int("density", value)) {
        prefs.density = static_cast<Density>(std::clamp<long>(value, 0, 2));
    }
    if (double value = 0.0; as_double("rounding", value)) {
        prefs.rounding = static_cast<float>(std::clamp(value, 0.0, 10.0));
    }
    if (long value = 0; as_int("font_size", value)) {
        prefs.font_size = static_cast<int>(std::clamp<long>(value, 12, 24));
    }
    if (long value = 0; as_int("frame_rate", value)) {
        prefs.frame_rate_mode = static_cast<int>(
            std::clamp<long>(value, 0, kFrameRateModeCount - 1));
    }
}

void append_appearance(std::string& out, const AppearancePrefs& prefs)
{
    appendf(out, "theme=%d\n", static_cast<int>(prefs.theme));
    appendf(out, "density=%d\n", static_cast<int>(prefs.density));
    appendf(out, "rounding=%.1f\n", static_cast<double>(prefs.rounding));
    appendf(out, "font_size=%d\n", prefs.font_size);
    appendf(out, "frame_rate=%d\n", prefs.frame_rate_mode);
}

void draw_appearance_controls(AppearancePrefs& prefs, float dpi_scale, float render_fps,
    UiStringId rounding_tooltip, UiStringId refresh_rate_tooltip)
{
    normalize_appearance(prefs);
    const auto text = [](UiStringId id) { return ui_text(id).data(); };
    ImGui::SeparatorText(text(UiStringId::ThemeSection));
    const Theme themes[] = { Theme::Dark, Theme::Light, Theme::Classic };
    for (int i = 0; i < 3; ++i) {
        if (i > 0) {
            ImGui::SameLine(0.0f, 24.0f);
        }
        if (ImGui::RadioButton(theme_name(themes[i]), prefs.theme == themes[i])) {
            prefs.theme = themes[i];
            apply_theme(prefs.theme, dpi_scale, prefs.density, prefs.rounding);
        }
    }

    ImGui::SeparatorText(text(UiStringId::InterfaceSection));
    const Density densities[] = { Density::Compact, Density::Normal, Density::Roomy };
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text(UiStringId::Density));
    ImGui::SameLine(0.0f, 20.0f);
    for (int i = 0; i < 3; ++i) {
        if (i > 0) {
            ImGui::SameLine(0.0f, 18.0f);
        }
        if (ImGui::RadioButton(density_name(densities[i]), prefs.density == densities[i])) {
            prefs.density = densities[i];
            apply_theme(prefs.theme, dpi_scale, prefs.density, prefs.rounding);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", text(UiStringId::DensityTooltip));
        }
    }

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text(UiStringId::Rounding));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    int rounding = static_cast<int>(std::lround(prefs.rounding));
    if (ImGui::SliderInt("##rounding", &rounding, 0, 10,
            rounding == 0 ? text(UiStringId::SquareCorner) : "%d px")) {
        prefs.rounding = static_cast<float>(rounding);
        apply_theme(prefs.theme, dpi_scale, prefs.density, prefs.rounding);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", text(rounding_tooltip));
    }

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text(UiStringId::RefreshRate));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(220.0f);
    if (ImGui::BeginCombo("##frame_rate", kFrameRateModeNames[prefs.frame_rate_mode])) {
        for (int i = 0; i < kFrameRateModeCount; ++i) {
            const bool selected = i == prefs.frame_rate_mode;
            if (ImGui::Selectable(kFrameRateModeNames[i], selected)) {
                prefs.frame_rate_mode = i;
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", text(refresh_rate_tooltip));
    }
    {
        const int fps_int = static_cast<int>(render_fps + 0.5f);
        const std::string fps_text = std::vformat(ui_text(UiStringId::AppearanceCurrentFps),
            std::make_format_args(fps_int));
        same_line_right(ImGui::CalcTextSize(fps_text.c_str()).x);
        ImGui::TextDisabled("%s", fps_text.c_str());
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", ui_text(UiStringId::AppearanceFpsTooltip).data());
        }
    }

    ImGui::SeparatorText(text(UiStringId::FontSection));
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(text(UiStringId::FontSize));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::SliderInt("##font_size", &prefs.font_size, 12, 24, "%d px");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", text(UiStringId::FontSizeTooltip));
    }
    ImGui::TextDisabled("%s", text(UiStringId::FontSizeRange));
}

} // namespace aqua::gui
