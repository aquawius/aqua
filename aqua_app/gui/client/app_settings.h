#ifndef AQUA_APP_GUI_APP_SETTINGS_H
#define AQUA_APP_GUI_APP_SETTINGS_H

// 界面设置持久化。
//
// 只保存**用户偏好**（主题 / 字体 / 刷新率 / 连接参数 / 播放参数 / 日志视图），
// 不保存运行期状态（会话、指标、日志缓冲、窗口开关）——后者重启后应该从零开始。
//
// 落盘位置：SDL_GetPrefPath("aquawius", "aqua-client") 下的 settings.ini
// （Windows: %APPDATA%\aquawius\aqua-client\，Linux: ~/.local/share/...）。
// 取不到用户目录时回退到 exe 同目录的 aqua-settings.ini。
//
// 格式是最朴素的 key=value 文本（# 开头为注释），不用 JSON：这里只有二十来个
// 标量字段，多一层 JSON 解析只会多一处可能崩的地方。**任何一行坏了都只跳过**，
// 绝不让"配置文件写坏"变成"程序起不来"。

#include <string>

namespace aqua::gui {

struct UiState;

// 用户数据目录（带尾部分隔符）：settings.ini 与日志导出都放这里。
// 优先 SDL_GetPrefPath（Windows: %APPDATA%\aquawius\aqua-client\），
// 取不到时退回 exe 同目录（此时返回的是 exe 目录，可能没有尾部分隔符，调用方拼接前注意）。
[[nodiscard]] std::string data_dir();

// settings.ini 的完整路径（首次调用时向 SDL 查询并缓存）。
[[nodiscard]] std::string settings_path();

// 读取 → 写进 UiState。仅接受 settings_version=1；缺失或版本不匹配时忽略整份旧配置。
// 当前 schema 内缺项 / 非法值保留 UiState 里的当前值；日志容量缺项重置为两端共享默认值，
// 非法值夹到共享边界。文件不存在是正常情况（首次启动），不报错。
void load_settings(UiState& s);

// 把可持久化的字段写盘。序列化内容与现有文件相同时 no-op；否则先写 .tmp 再原子
// 替换，避免写到一半被强杀时留下半份文件。失败原因写入 UiState::settings_error，
// 同时记录到运行日志。
bool save_settings(UiState& s);

} // namespace aqua::gui

#endif // AQUA_APP_GUI_APP_SETTINGS_H
