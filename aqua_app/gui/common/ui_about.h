#ifndef AQUA_APP_GUI_UI_ABOUT_H
#define AQUA_APP_GUI_UI_ABOUT_H

// "关于"弹窗的正文（标题行 / 版本 / 开源组件 / 项目链接 / 安全提示 / 关闭按钮）。
//
// client 与 server 是同一个仓库的两个产物：清单、排法、安全提示都必须逐字一致，
// 此前两端各抄了一份（约 65 行），只有产品名/版本号/一句定位语不同。这里把
// 不同的部分抽成参数，相同的部分只留一份。弹窗的 BeginPopupModal / EndPopup
// 由调用方负责（两端的窗口标志与 Esc 处理略有差异）。

namespace aqua::gui {

struct AboutInfo {
    const char* product_name; // "Aqua Client" / "Aqua Server"
    const char* version; // AQUA_*_CLI_VERSION
    const char* git_hash; // AQUA_GIT_HASH // "v0.5.0（<git hash>）"
    const char* tagline; // 一句话定位
};

// 画正文。返回 true = 用户点了"关闭"（调用方置自己的 show_about 并 CloseCurrentPopup）。
bool draw_about_body(const AboutInfo& info);

} // namespace aqua::gui

#endif // AQUA_APP_GUI_UI_ABOUT_H
