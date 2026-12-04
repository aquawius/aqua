#ifndef AQUA_APP_GUI_UI_ADDRESS_PICKER_H
#define AQUA_APP_GUI_UI_ADDRESS_PICKER_H

// 绑定地址输入行：地址输入框 | 下拉按钮 | 复制按钮（顺序固定）。
//
//   - 下拉：固定通配地址（v4 "0.0.0.0" / v6 "::"）+ 本机已配置单播地址
//     （list_local_unicast_addresses，按族过滤），点击填入 buf；
//   - 复制：把 buf 当前内容写入剪贴板（空内容时按钮禁用，避免覆盖剪贴板）。
//
// 为什么做成 common 组件：绑定地址是"输入 + 本机地址选择 + 复制"三件套，
// 服务端 v4/v6 两处同构；输入框宽度的分配与按钮高度对齐是易错点
// （见 ui_layout.h 的教训），逻辑只写一份。
//
// buf 所有权归调用方（ServerUiState::ipv4/ipv6 等），本组件只读写缓冲。

#include <cstddef>

namespace aqua::gui {

// v6=false → IPv4；v6=true → IPv6。id 为 ImGui 稳定 ID（如 "##udp_v4"）。
// input_tooltip 挂在输入框上（可空；字符串由调用方持有）。
void address_picker(const char* id, char* buf, std::size_t buf_size, bool v6,
    const char* input_tooltip = nullptr);

} // namespace aqua::gui

#endif // AQUA_APP_GUI_UI_ADDRESS_PICKER_H
