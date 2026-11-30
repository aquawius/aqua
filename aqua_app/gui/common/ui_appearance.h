#ifndef AQUA_APP_GUI_UI_APPEARANCE_H
#define AQUA_APP_GUI_UI_APPEARANCE_H

#include "app_style.h"
#include "ui_strings.h"

namespace aqua::gui {

struct AppearancePrefs {
    Theme theme = Theme::Dark;
    Density density = Density::Normal;
    float rounding = 5.0f;
    int font_size = 16;
    int frame_rate_mode = 0;
};

void normalize_appearance(AppearancePrefs& prefs) noexcept;
void draw_appearance_controls(AppearancePrefs& prefs, float dpi_scale, float render_fps,
    UiStringId rounding_tooltip, UiStringId refresh_rate_tooltip);

} // namespace aqua::gui

#endif // AQUA_APP_GUI_UI_APPEARANCE_H
