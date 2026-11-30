#ifndef AQUA_APP_GUI_UI_APPEARANCE_SETTINGS_H
#define AQUA_APP_GUI_UI_APPEARANCE_SETTINGS_H

#include "settings_io.h"
#include "ui_appearance.h"

#include <string>
#include <vector>

namespace aqua::gui {

void load_appearance(const std::vector<SettingEntry>& entries, AppearancePrefs& prefs);
void append_appearance(std::string& out, const AppearancePrefs& prefs);

} // namespace aqua::gui

#endif // AQUA_APP_GUI_UI_APPEARANCE_SETTINGS_H
