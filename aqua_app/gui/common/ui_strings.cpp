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
        return "默认 5 px；拖到 0 表示方角。调大后输入框 / tab / 弹窗一起变圆。";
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
    case UiStringId::LogPanelLevelLabel:
        return "级别";
    case UiStringId::LogPanelLevelTooltip:
        return "低于此级别的日志不显示。\n"
               "它同时驱动 core 的日志级别；GUI 最低 Debug，\n"
               "逐包 trace 只在 CLI（--log-level trace）里提供。";
    case UiStringId::LogPanelAutoscroll:
        return "自动滚动";
    case UiStringId::LogPanelAutoscrollTooltip:
        return "跟随尾部：有新日志且你正停在底部时才自动滚到底。\n"
               "手动向上滚会暂停跟随（不再被拽回去），滚回底部即恢复。";
    case UiStringId::LogPanelExport:
        return "导出…";
    case UiStringId::LogPanelExportTooltip:
        return "把当前日志缓冲写入用户数据目录下的\n"
               "{}-YYYYMMDD-HHMMSS.log（CLI 的 --log-file）。";
    case UiStringId::LogPanelClear:
        return "清空";
    case UiStringId::LogPanelClearTooltip:
        return "清空面板里的缓冲（内存中最多 {} 行）。\n"
               "不影响已经「导出…」到磁盘的文件。";
    case UiStringId::LogPanelEmptyHint:
        return "（暂无日志）";
    case UiStringId::LogPanelCopySelected:
        return "复制选中行";
    case UiStringId::LogPanelCopyAll:
        return "复制全部过滤行（{}）";
    case UiStringId::LogPanelClearSelection:
        return "清除选择";
    case UiStringId::LogPanelCopiedCount:
        return "已复制 {} 行到剪贴板";
    case UiStringId::LogPanelExportOk:
        return "日志已导出：{}";
    case UiStringId::LogPanelExportNoDir:
        return "日志导出失败：用户数据目录不可用";
    case UiStringId::AboutCredits:
        return "开源组件";
    case UiStringId::AboutIssues:
        return "问题反馈";
    case UiStringId::AboutProject:
        return "项目";
    case UiStringId::AboutSecurityNote:
        return "安全提示：Aqua 的 UDP 心跳没有认证，音频也未加密；请勿将服务端直接暴露到公网。";
    case UiStringId::AboutClose:
        return "关闭";
    case UiStringId::AboutVersion:
        return "v{}（{}）";
    case UiStringId::LogPanelExportWriteFailed:
        return "日志导出失败（无法写入 {}）";
    case UiStringId::AppearanceCurrentFps:
        return "当前 {} fps";
    case UiStringId::AppearanceFpsTooltip:
        return "最近 0.5 秒的实际渲染帧率（含静止降频）。";
    case UiStringId::MenuFile:
        return "文件";
    case UiStringId::MenuConnect:
        return "连接";
    case UiStringId::MenuDisconnect:
        return "断开";
    case UiStringId::MenuQuit:
        return "退出";
    case UiStringId::MenuSettings:
        return "设置";
    case UiStringId::MenuAppearance:
        return "外观设置…";
    case UiStringId::MenuConnectionSettings:
        return "连接设置…";
    case UiStringId::MenuStats:
        return "统计…";
    case UiStringId::MenuAdvanced:
        return "高级设置…";
    case UiStringId::MenuHelp:
        return "帮助";
    case UiStringId::MenuAbout:
        return "关于 Aqua Client";
    case UiStringId::PhaseConnecting:
        return "连接中…";
    case UiStringId::PhaseConnected:
        return "已连接";
    case UiStringId::PhaseDisconnecting:
        return "断开中…";
    case UiStringId::PhaseReconnecting:
        return "重连中…";
    case UiStringId::PhaseFailed:
        return "连接失败";
    case UiStringId::PhaseIdle:
        return "未连接";
    case UiStringId::StatusDemo:
        return "演示模式";
    case UiStringId::StatusConnectedControl:
        return "已连接 / 控制 {}:{}";
    case UiStringId::StatusDataPlane:
        return " / 数据 {}";
    case UiStringId::StatusSession:
        return " / 会话 0x{:08X}";
    case UiStringId::StatusStream:
        return " / 流 #{} {} ms";
    case UiStringId::TabConnect:
        return "连接";
    case UiStringId::TabLogs:
        return "运行日志";
    case UiStringId::ClientLogEmptyHint:
        return "（暂无日志：连接服务端后这里会实时输出 core 的日志）";
    case UiStringId::TelemetryBufferTitle:
        return "延迟走势";
    case UiStringId::TelemetryBufferLegend:
        return "领先 · 目标";
    case UiStringId::TelemetryNow:
        return "现在";
    case UiStringId::TelemetryLinkTitle:
        return "状态";
    case UiStringId::TelemetryFormatTitle:
        return "音频格式";
    case UiStringId::TelemetryFormatTooltip:
        return "音频格式：编码 / 采样率 / 声道 / 编码输入 / 码率 / 每包时长\n{}\n"
               "由服务端在连接应答里通告，本次会话内不变。";
    case UiStringId::TelemetryStatsTooltip:
        return "打开设置 → 统计（全部指标口径与 core 诊断明细）";
    case UiStringId::TelemetryEmptyWait:
        return "等待第一帧诊断数据…";
    case UiStringId::TelemetryEmptyIdle:
        return "连接后开始绘制";
    case UiStringId::TelemetryEmptyConnecting:
        return "正在连接…";
    case UiStringId::TelemetryEmptyReconnecting:
        return "正在重连…";
    case UiStringId::TelemetryEmptyDisconnecting:
        return "正在断开…";
    case UiStringId::TelemetryEmptyFailed:
        return "连接失败，原因见底部状态栏";
    case UiStringId::TelemetryE2e:
        return "端到端";
    case UiStringId::TelemetryRange:
        return "区间";
    case UiStringId::FatalCreateWindow:
        return "无法创建窗口：{}";
    case UiStringId::FatalCreateRenderer:
        return "无法创建渲染器：{}";
    case UiStringId::FatalImGuiContext:
        return "ImGui 上下文创建失败（内存不足）";
    case UiStringId::FatalImGuiBackend:
        return "ImGui 后端初始化失败（SDL3 / SDLRenderer3）";
    case UiStringId::FatalSdlInit:
        return "SDL 初始化失败：{}";
    case UiStringId::ServerLogEmptyHint:
        return "（暂无日志：服务端启动后这里会实时输出 core 的日志）";
    case UiStringId::AddressPickerCopy:
        return "复制";
    case UiStringId::AddressPickerCopyTooltip:
        return "复制地址到剪贴板。";
    case UiStringId::AddressPickerDropdownTooltip:
        return "从本机已配置的地址中选择绑定地址。";
    case UiStringId::AddressPickerWildcardHint:
        return "通配地址：接受所有网卡上的连接。";
    case UiStringId::AddressPickerEmpty:
        return "（未发现其他本机地址）";
    case UiStringId::ConnectionIdentitySection:
        return "身份与端口";
    case UiStringId::ClientNameLabel:
        return "客户端名称";
    case UiStringId::ClientNameTooltip:
        return "服务端日志里显示本机的名字（CLI 的 --client-name）。\n"
               "默认取系统主机名，可改成任何便于分辨的名字；\n"
               "不能为空、最长 128 字节，改动于下次连接生效。";
    case UiStringId::UdpPortOverrideLabel:
        return "UDP 端口覆盖";
    case UiStringId::UdpPortOverridePlaceholder:
        return "跟随服务端";
    case UiStringId::UdpPortOverrideHint:
        return "留空表示使用服务器通告的端口";
    case UiStringId::UdpPortOverrideTooltip:
        return "留空表示采用服务端通告的 UDP 端口（CLI 的 --udp-port-override）。\n"
               "填写表示覆盖服务端通告的数据面端口（NAT / 端口映射时用）。";
    }
    return { };
}

} // namespace aqua::gui
