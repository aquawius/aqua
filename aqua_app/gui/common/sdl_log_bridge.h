#ifndef AQUA_APP_GUI_SDL_LOG_BRIDGE_H
#define AQUA_APP_GUI_SDL_LOG_BRIDGE_H

// SDL3 日志流 → aqua logger 的桥（契约见 sdl_log_bridge.cpp 头部注释）。

namespace aqua::gui {

// 安装 SDL_Log 输出回调：main 顶部、SDL_Init 之前调用。
// 安装后 SDL_Log 不再写 stderr：转调试器输出字符串 + （logger 就绪后）aqua logger。
void install_sdl_log_bridge();

// init_logger + install_gui_log_sink 之后调用：把就绪前攒下的 SDL 日志按原序补进
// logger（从而进日志文件与「运行日志」页），之后改为直接转发。
void drain_sdl_log_bridge();

} // namespace aqua::gui

#endif // AQUA_APP_GUI_SDL_LOG_BRIDGE_H
