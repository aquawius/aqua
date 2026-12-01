#include "ui_appearance_settings.h"

#include <gtest/gtest.h>

#include <imgui.h>

#include <cmath>
#include <limits>
#include <string>
#include <vector>

namespace {

class ImGuiContextGuard {
public:
    ImGuiContextGuard()
    {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        auto& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(800.0f, 600.0f);
        io.DeltaTime = 1.0f / 60.0f;
        ImGui::GetIO().Fonts->AddFontDefault();
        unsigned char* pixels = nullptr;
        int width = 0;
        int height = 0;
        ImGui::GetIO().Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    }

    ~ImGuiContextGuard() { ImGui::DestroyContext(); }

    ImGuiContextGuard(const ImGuiContextGuard&) = delete;
    ImGuiContextGuard& operator=(const ImGuiContextGuard&) = delete;
};

TEST(UiAppearanceTest, DefaultsAndNormalization)
{
    using aqua::gui::AppearancePrefs;
    AppearancePrefs prefs;
    EXPECT_EQ(prefs.theme, aqua::gui::Theme::Dark);
    EXPECT_EQ(prefs.density, aqua::gui::Density::Normal);
    EXPECT_FLOAT_EQ(prefs.rounding, 5.0f);
    EXPECT_EQ(prefs.font_size, 16);
    EXPECT_EQ(prefs.frame_rate_mode, 0);

    prefs.theme = static_cast<aqua::gui::Theme>(99);
    prefs.density = static_cast<aqua::gui::Density>(-1);
    prefs.rounding = std::numeric_limits<float>::quiet_NaN();
    prefs.font_size = 99;
    prefs.frame_rate_mode = -1;
    aqua::gui::normalize_appearance(prefs);
    EXPECT_EQ(prefs.theme, aqua::gui::Theme::Dark);
    EXPECT_EQ(prefs.density, aqua::gui::Density::Normal);
    EXPECT_FLOAT_EQ(prefs.rounding, 5.0f);
    EXPECT_EQ(prefs.font_size, 24);
    EXPECT_EQ(prefs.frame_rate_mode, 0);
}

TEST(UiAppearanceTest, LoadClampsBoundariesAndPreservesMissingValues)
{
    using aqua::gui::AppearancePrefs;
    const std::vector<aqua::gui::SettingEntry> entries {
        { "theme", "99" },
        { "density", "-4" },
        { "rounding", "99" },
        { "font_size", "1" },
        { "frame_rate", "99" },
    };
    AppearancePrefs prefs;
    aqua::gui::load_appearance(entries, prefs);
    EXPECT_EQ(prefs.theme, aqua::gui::Theme::Classic);
    EXPECT_EQ(prefs.density, aqua::gui::Density::Compact);
    EXPECT_FLOAT_EQ(prefs.rounding, 10.0f);
    EXPECT_EQ(prefs.font_size, 12);
    EXPECT_EQ(prefs.frame_rate_mode, 4);

    AppearancePrefs missing;
    missing.theme = aqua::gui::Theme::Light;
    missing.density = aqua::gui::Density::Roomy;
    missing.rounding = 3.0f;
    missing.font_size = 20;
    missing.frame_rate_mode = 2;
    aqua::gui::load_appearance({ { "theme", "invalid" }, { "rounding", "nan" } }, missing);
    EXPECT_EQ(missing.theme, aqua::gui::Theme::Light);
    EXPECT_EQ(missing.density, aqua::gui::Density::Roomy);
    EXPECT_FLOAT_EQ(missing.rounding, 3.0f);
    EXPECT_EQ(missing.font_size, 20);
    EXPECT_EQ(missing.frame_rate_mode, 2);
}

TEST(UiAppearanceTest, AppendUsesStableSchemaKeys)
{
    using aqua::gui::AppearancePrefs;
    AppearancePrefs prefs;
    prefs.theme = aqua::gui::Theme::Light;
    prefs.density = aqua::gui::Density::Roomy;
    prefs.rounding = 7.5f;
    prefs.font_size = 21;
    prefs.frame_rate_mode = 3;
    std::string text;
    aqua::gui::append_appearance(text, prefs);
    EXPECT_EQ(text,
        "theme=1\n"
        "density=2\n"
        "rounding=7.5\n"
        "font_size=21\n"
        "frame_rate=3\n");
}

TEST(UiAppearanceTest, ThemeDensityAndRoundingDriveImGuiStyle)
{
    ImGuiContextGuard context;
    aqua::gui::apply_theme(aqua::gui::Theme::Dark, 1.0f,
        aqua::gui::Density::Compact, 0.0f);
    const float compact_padding = ImGui::GetStyle().WindowPadding.x;
    EXPECT_FLOAT_EQ(ImGui::GetStyle().FrameRounding, 0.0f);

    aqua::gui::apply_theme(aqua::gui::Theme::Dark, 1.0f,
        aqua::gui::Density::Roomy, 7.0f);
    EXPECT_GT(ImGui::GetStyle().WindowPadding.x, compact_padding);
    EXPECT_FLOAT_EQ(ImGui::GetStyle().FrameRounding, 7.0f);
    EXPECT_FLOAT_EQ(ImGui::GetStyle().WindowRounding, 7.0f);
}

TEST(UiAppearanceTest, HeadlessControlsNormalizeAndRender)
{
    ImGuiContextGuard context;
    aqua::gui::AppearancePrefs prefs;
    prefs.rounding = -1.0f;
    prefs.font_size = 99;
    prefs.frame_rate_mode = 99;

    ImGui::NewFrame();
    aqua::gui::draw_appearance_controls(prefs, 1.0f, 59.6f,
        aqua::gui::UiStringId::RoundingTooltipClient,
        aqua::gui::UiStringId::RefreshRateTooltipClient);
    ImGui::EndFrame();
    ImGui::Render();

    EXPECT_FLOAT_EQ(prefs.rounding, 0.0f);
    EXPECT_EQ(prefs.font_size, 24);
    EXPECT_EQ(prefs.frame_rate_mode, 4);
}

} // namespace
