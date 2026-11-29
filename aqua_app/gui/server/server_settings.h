#ifndef AQUA_APP_GUI_SERVER_SETTINGS_H
#define AQUA_APP_GUI_SERVER_SETTINGS_H

// 服务端 GUI 的偏好与表单持久化（主题 / 日志视图 / 服务参数表单）。
//
// 落盘位置：SDL_GetPrefPath("aquawius", "aqua-server")/settings.ini
// （Windows: %APPDATA%\aquawius\aqua-server\）。跟 client 的设置完全分开——
// 两个程序的主题选择互不影响。
//
// 表单（地址 / 端口 / 采集设备 / 默认编码 / 打包时长 / 会话）也记住上次的值，
// 但有一条硬规则：**命令行显式传过的字段赢**。是否显式由
// detect_server_cli_overrides 扫 argv 得出（不能拿"解析结果 != 默认值"反推：
// 显式传默认值时两者一样）。这样 `aqua_server_gui --udp-port 50051` 不会被
// 存档悄悄改掉，而"界面里调好的那套"也不用每次启动重敲一遍——ini 不是隐藏
// 配置源，它只是"上次的表单"。
//
// 单位：表单里所有打包/会话时间量都是毫秒。旧版本存过 packet_frames（F），
// 该键已废弃且不读取：F 是 core 内部派生量，不再从 GUI 传入。

#include <aqua/logger/logger.h>

#include <string>

namespace aqua::runtime {
struct ServerRuntimeConfig;
}

namespace aqua::gui {

struct ServerUiState;

// 命令行里**显式出现过**的服务参数名。不能拿"解析结果 != 默认值"来反推：
// `--udp-port 50051`（恰好等于默认值）与"没传"产生同一个结果，但前者必须赢过
// 存档。这里只探测选项名是否出现，不解析值——值仍由 cli_parser_server 单一负责。
struct ServerCliOverrides {
    bool tcp_port = false;
    bool ipv4 = false;
    bool ipv6 = false;
    bool udp_port = false;
    bool capture_source = false;
    bool capture_device = false;
    bool audio_format = false;
    bool codec = false;
    bool pcm_packet_ms = false;
    bool opus_packet_ms = false;
    bool opus_bitrate = false;
    bool allow_pcm = false;
    bool allow_opus = false;
    bool session_timeout = false;
    bool session_reap_interval = false;
    bool log_file = false;
    // `--audio-packet-frames` 是 CLI 的开发/AB 入口。GUI 没有 F 输入，检测它
    // 只为了在启动日志里明确告知"该参数不会进入 GUI 表单"。
    bool audio_packet_frames = false;
    bool log_level = false;
};

[[nodiscard]] ServerCliOverrides detect_server_cli_overrides(int argc, char** argv);

[[nodiscard]] std::string server_data_dir();
// 启动时只读取持久化的日志文件路径（不构造整份表单）：日志 sink 必须在
// init_logger 之前决定，而表单要到 SDL/ImGui 初始化之后才存在。
[[nodiscard]] std::string server_log_file_setting();

// cli = 命令行解析出的配置；overrides = 哪些字段是命令行显式给的（优先于存档）。
void load_server_settings(ServerUiState& s, const aqua::runtime::ServerRuntimeConfig& cli,
    const ServerCliOverrides& overrides, aqua::LogLevel cli_log_level);
// 序列化内容与现有文件相同时 no-op；否则原子替换。失败原因写入 settings_error 并记日志。
bool save_server_settings(ServerUiState& s);

} // namespace aqua::gui

#endif // AQUA_APP_GUI_SERVER_SETTINGS_H
