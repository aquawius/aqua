// 日志面板选择与复制格式契约：LogSelection 是纯状态机（稳定序号口径，
// 追加/挤出不失效），format_log_line 是面板显示与剪贴板共用的唯一格式。

#include "ui_log_panel.h"

#include <gtest/gtest.h>

using aqua::gui::LogLine;
using aqua::gui::LogSelection;

TEST(LogSelection, DragSelectsInclusiveRangeRegardlessOfDirection)
{
    LogSelection sel;
    EXPECT_TRUE(sel.empty());
    sel.mouse_down(10);
    sel.mouse_drag(14);
    sel.mouse_up();
    EXPECT_FALSE(sel.empty());
    EXPECT_EQ(sel.begin(), 10u);
    EXPECT_EQ(sel.end(), 14u);
    EXPECT_TRUE(sel.contains(10));
    EXPECT_TRUE(sel.contains(12));
    EXPECT_TRUE(sel.contains(14));
    EXPECT_FALSE(sel.contains(9));
    EXPECT_FALSE(sel.contains(15));

    LogSelection rev;
    rev.mouse_down(14);
    rev.mouse_drag(10);
    rev.mouse_up();
    EXPECT_EQ(rev.begin(), 10u);
    EXPECT_EQ(rev.end(), 14u);
}

TEST(LogSelection, DragOnlyExtendsWhileButtonHeld)
{
    LogSelection sel;
    sel.mouse_down(3);
    sel.mouse_drag(5);
    sel.mouse_up();
    sel.mouse_drag(9); // 松键后的悬停移动不得改选择
    EXPECT_EQ(sel.begin(), 3u);
    EXPECT_EQ(sel.end(), 5u);
}

TEST(LogSelection, SingleClickSelectsOneLine)
{
    LogSelection sel;
    sel.mouse_down(7);
    sel.mouse_up();
    EXPECT_EQ(sel.begin(), 7u);
    EXPECT_EQ(sel.end(), 7u);
    EXPECT_TRUE(sel.contains(7));
}

TEST(LogSelection, RightClickInsideKeepsRangeOutsideReplaces)
{
    LogSelection sel;
    sel.mouse_down(10);
    sel.mouse_drag(14);
    sel.mouse_up();
    sel.select_only(12); // 选择内右键：保持整段（方便直接复制）
    EXPECT_EQ(sel.begin(), 10u);
    EXPECT_EQ(sel.end(), 14u);
    sel.select_only(20); // 选择外右键：改成那一行
    EXPECT_EQ(sel.begin(), 20u);
    EXPECT_EQ(sel.end(), 20u);
}

TEST(LogSelection, ClearResets)
{
    LogSelection sel;
    sel.mouse_down(1);
    sel.mouse_drag(2);
    sel.clear();
    EXPECT_TRUE(sel.empty());
    EXPECT_FALSE(sel.contains(1));
}

TEST(FormatLogLine, MatchesPanelLayout)
{
    LogLine line;
    line.stamp = "2026-12-01 00:00:00.000";
    line.logger = "aqua_core";
    line.level = aqua::gui::kLogInfo;
    line.level_text = "info";
    line.text = "event=gui.started mode=server";
    EXPECT_EQ(aqua::gui::format_log_line(line),
        "[2026-12-01 00:00:00.000] [aqua_core] [info] event=gui.started mode=server");
}

TEST(LogLevelClamp, GuiFloorIsDebug)
{
    EXPECT_EQ(aqua::gui::clamp_gui_log_level(aqua::gui::kLogTrace), aqua::gui::kLogDebug);
    EXPECT_EQ(aqua::gui::clamp_gui_log_level(aqua::gui::kLogDebug), aqua::gui::kLogDebug);
    EXPECT_EQ(aqua::gui::clamp_gui_log_level(aqua::gui::kLogInfo), aqua::gui::kLogInfo);
    EXPECT_EQ(aqua::gui::clamp_gui_log_level(aqua::gui::kLogWarn), aqua::gui::kLogWarn);
    EXPECT_EQ(aqua::gui::clamp_gui_log_level(aqua::gui::kLogError), aqua::gui::kLogError);
}
