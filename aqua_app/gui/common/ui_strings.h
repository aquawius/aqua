#ifndef AQUA_APP_GUI_UI_STRINGS_H
#define AQUA_APP_GUI_UI_STRINGS_H

#include <string_view>

namespace aqua::gui {

enum class UiStringId {
    ThemeSection,
    ThemeDark,
    ThemeLight,
    ThemeClassic,
    InterfaceSection,
    Density,
    DensityCompact,
    DensityNormal,
    DensityRoomy,
    DensityTooltip,
    Rounding,
    SquareCorner,
    RoundingTooltipClient,
    RoundingTooltipServer,
    RefreshRate,
    RefreshRateTooltipClient,
    RefreshRateTooltipServer,
    FontSection,
    FontSize,
    FontSizeTooltip,
    FontSizeRange,
};

[[nodiscard]] std::string_view ui_text(UiStringId id) noexcept;

} // namespace aqua::gui

#endif // AQUA_APP_GUI_UI_STRINGS_H
