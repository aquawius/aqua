#include "ui_strings.h"

namespace aqua::gui {

std::string_view ui_text(UiStringId id) noexcept
{
    switch (id) {
    case UiStringId::ThemeSection:
        return "主题";
    case UiStringId::ThemeDark:
        return "深色";
    case UiStringId::ThemeLight:
        return "浅色";
    case UiStringId::ThemeClassic:
        return "经典";
    case UiStringId::InterfaceSection:
        return "界面";
    case UiStringId::Density:
        return "密度";
    case UiStringId::DensityCompact:
        return "紧凑";
    case UiStringId::DensityNormal:
        return "标准";
    case UiStringId::DensityRoomy:
        return "宽松";
    case UiStringId::DensityTooltip:
        return "密度只影响留白（内边距 / 行距），不改变字号。";
    case UiStringId::Rounding:
        return "圆角";
    case UiStringId::SquareCorner:
        return "方角";
    case UiStringId::RoundingTooltipClient:
        return "默认 5 px；拖到 0 表示 方角。调大后输入框 / tab / 弹窗一起变圆。";
    case UiStringId::RoundingTooltipServer:
        return "默认 5 px；拖到 0 表示方角。调大后输入框 / tab / 弹窗一起变圆。";
    case UiStringId::RefreshRate:
        return "刷新率";
    case UiStringId::RefreshRateTooltipClient:
        return "界面重绘频率（CPU 占用的主要来源）。\n"
               "自适应表示有鼠标/键盘操作时 60 fps，静止 1.5 s 后降到 15 fps（默认）。\n"
               "指标数据是 500 ms 一拍，调高帧率只会让画面更顺滑，不会更快。";
    case UiStringId::RefreshRateTooltipServer:
        return "界面重绘频率（CPU 占用的主要来源）。\n"
               "自适应：有鼠标/键盘操作时 60 fps，静止 1.5 s 后降到 15 fps（默认）。\n"
               "诊断数据是 500 ms 一拍，调高帧率只会让画面更顺滑，不会更快。";
    case UiStringId::FontSection:
        return "字体";
    case UiStringId::FontSize:
        return "字体大小";
    case UiStringId::FontSizeTooltip:
        return "只改变界面文字大小，不改变窗口布局比例或运行日志字号。";
    case UiStringId::FontSizeRange:
        return "12 – 24 px，改动即时生效。";
    }
    return { };
}

} // namespace aqua::gui
