#ifndef AQUA_APP_GUI_SERVER_UI_STATE_H
#define AQUA_APP_GUI_SERVER_UI_STATE_H

// 服务端 GUI 的全部可变状态。
//
// 与 client 的 UiState 刻意分开：服务端没有"连接参数 / 播放设备 / JB 预设"，
// 共享一个结构只会让两边都背上一堆用不到的字段。共享的是**表现层**（主题、
// 字体、日志面板、格式化），不是状态。
//
// 设备快照提交 helper 只处理状态，不调用 ImGui；host 测试无需创建 GUI 上下文。
//
// 单位契约：GUI 暴露的打包/会话参数一律是**毫秒**；帧数 F 是 core 用毫秒
// 派生出来的内部几何，不进入本结构、不写入 settings.ini、不出现在界面上。

#include "app_style.h"
#include "server_session.h"
#include "ui_log_panel.h"
#include "ui_prefs.h"

#include <aqua/audio/devices/audio_device.h>
#include <aqua/config/control_config.h>
#include <aqua/config/network_config.h>
#include <aqua/config/audio_config.h>
#include <aqua/config/runtime_config.h>
#include <aqua/logger/logger.h>
#include <aqua/runtime/server_runtime_config.h>

#include <imgui.h>

#include <cstdio>
#include <cstdint>
#include <exception>
#include <optional>
#include <utility>

#include <string>
#include <vector>

namespace aqua::gui {

// 页面 tab 的下标（page_request 用；main.cpp 的环境变量解析也按它映射）。
enum ServerPage : int {
    kPageService = 0, // 服务：参数卡片 + 两行摘要 + 连接会话
    kPageLog = 1,     // 运行日志
};

// 设置窗口的 tab（settings_tab 请求位，与 client 的三个 tab 同名同序）。
enum ServerSettingsTab : int {
    kSettingsAppearance = 0, // 外观：主题 / 密度 / 圆角 / 字号 / 刷新率 / 日志
    kSettingsStats = 1,      // 统计：core 全量诊断
    kSettingsAdvanced = 2,   // 高级：默认编码 / 打包时长 / 音频格式 / 会话
};

struct ServerUiState {
    ServerUiState()
    {
        std::snprintf(tcp_port, sizeof(tcp_port), "%u",
            static_cast<unsigned>(aqua::config::DEFAULT_TCP_PORT));
        std::snprintf(udp_port, sizeof(udp_port), "%u",
            static_cast<unsigned>(aqua::config::DEFAULT_UDP_PORT));
        std::snprintf(ipv4, sizeof(ipv4), "%s", aqua::config::DEFAULT_UDP_IPV4);
        std::snprintf(ipv6, sizeof(ipv6), "%s", aqua::config::DEFAULT_UDP_IPV6);
    }

    // ---- 环境 ----
    ImFont* font_mono = nullptr; // 等宽字体（日志 / 数值）

    // ---- 外观（视图菜单实时切换）----
    Theme theme = Theme::Dark;
    Density density = Density::Normal;
    float rounding = 5.0f; // 圆角像素（0–10）
    int font_size = 16;    // UI 基准字号（px，12–24）
    float dpi_scale = 1.0f;
    int frame_rate_mode = 0;  // 见 ui_prefs.h
    float render_fps = 0.0f;  // 实测渲染帧率（设置 → 外观显示"当前 N fps"）
    // true = 当前日志级别来自一次性的命令行 --log-level；退出时不写回存档，
    // 避免"用 --log-level error 跑一次"永久改掉 GUI 的默认级别。用户在界面里
    // 改过级别后置 false。
    bool log_level_from_cli = false;

    // ---- 日志面板视图 ----
    LogView log;
    int log_capacity = kLogCapacityDefault; // 环形缓冲行数（200–10000；持久化）

    // ---- 服务参数表单（停止时编辑；启动时固化进 config）----
    // 初始值来自命令行（parse_server_cli），所以"用参数启动"和"在界面里改"是同一套
    // 配置，不存在两套默认值。运行中整块禁用。


    char tcp_port[8] = {};
    // 控制面与 UDP 数据面逐族开关：勾选框 = 是否服务该族（等价 CLI 的
    // --bind-ipv4/--bind-ipv6 none）。
    // 地址框始终保留一个可编辑的默认值，取消勾选再勾回来不用重新输入。
    bool ipv4_enabled = true;
    bool ipv6_enabled = true;
    char ipv4[64] = {};
    char ipv6[64] = {};
    char udp_port[8] = {};
    // ---- 高级设置（默认编码 / 打包时长 / 音频格式 / 会话）----
    // 所有输入都是毫秒或普通数值；F 只由 core 在启动时从「默认编码 + 默认打包
    // 时长 + 会话采样率」派生，GUI 不显示、不接受帧数。
    bool follow_format = true;  // true = 用采集设备默认格式（config.format = nullopt）
    int sample_rate = static_cast<int>(aqua::config::DEFAULT_AUDIO_SAMPLE_RATE);
    int channels = static_cast<int>(aqua::config::DEFAULT_AUDIO_CHANNELS);
    int encoding_index = 2;     // kEncodings 下标（2 = PCM F32LE）
    int codec_index = 0;        // 0 = PCM（默认）/ 1 = Opus（--default-codec）
    // 是否允许客户端按流协商该编码（--allow-pcm/opus-connection）。默认编码
    // 必须始终被允许；界面会把默认编码那一项锁成勾选。
    bool allow_pcm = true;
    bool allow_opus = true;
    // 各 codec 的默认打包时长（ms）。会话与「只表态 codec、不表态时长」的客户端
    // 都用对应项；实际时长由 core 按采样率派生并在运行信息里回读。
    double default_pcm_packet_ms = aqua::config::DEFAULT_PCM_PACKET_MS;
    double default_opus_packet_ms = aqua::config::DEFAULT_OPUS_PACKET_MS;
    // 未指定 Opus 码率的客户端（以及服务端自己的 Opus 流）使用的默认码率。
    std::uint32_t default_opus_kbps = aqua::config::DEFAULT_OPUS_BITRATE_KBPS;
    std::uint32_t session_timeout_ms = static_cast<std::uint32_t>(aqua::config::SESSION_TIMEOUT.count());
    std::uint32_t session_reap_interval_ms = static_cast<std::uint32_t>(aqua::config::SESSION_REAP_INTERVAL.count());
    int capture_source = 0;     // 0 = 系统输出（loopback）/ 1 = 输入设备
    bool pin_device = false;    // false = 跟随系统默认
    std::string pinned_device_id;
    std::string form_error;     // 启动前的本地校验失败原因（红字）
    // 持续日志文件（空 = 不写文件）；启动时由 init_logger 建立 sink，改动下次生效。
    char log_file[512] = {};

    // 采集设备下拉的数据源（停止时每 3s 刷新一次；运行中不枚举）。
    struct DeviceItem {
        std::string id;
        std::string name;
        bool is_default = false;
    };
    std::vector<DeviceItem> devices;
    // 枚举失败时保留 devices 与 pinned_device_id；成功（包括成功枚举到 0 个）
    // 才整体替换快照并清错误。空串表示最近一次枚举成功。
    std::string enumeration_error;

    // ---- 启动参数（CLI 解析结果；表单会覆盖其中由界面控制的字段）----
    aqua::runtime::ServerRuntimeConfig config;

    // ---- 运行态（每帧由 ServerSession::poll 写入；UI 只读）----
    ServerSnapshot snapshot;

    // ---- 窗口开关 ----
    bool show_settings = false; // 「设置」模态（外观 / 统计 / 高级）
    int settings_tab = -1;      // ServerSettingsTab 请求位；-1 = 无请求
    std::string settings_error; // 设置保存失败原因；成功后清空
    bool show_about = false;
    bool quit_requested = false;
    int page_request = -1; // ServerPage 之一；-1 = 无请求
};

// enumerate_snapshot 必须返回一次完整枚举产生的 AudioDevice 列表；nullopt 表示
// 当前平台没有设备后端。把 manager 创建与 enumerate 都放进回调，调用方无需分别
// 兜异常。只有完整成功后才替换 devices，因此异常不会清掉旧快照或用户选择。
template <typename EnumerateSnapshot>
bool refresh_capture_device_snapshot(ServerUiState& s, EnumerateSnapshot&& enumerate_snapshot)
{
    try {
        auto snapshot = enumerate_snapshot();
        if (!snapshot.has_value()) {
            s.enumeration_error = "当前平台没有可用的音频设备后端";
            return false;
        }
        std::vector<ServerUiState::DeviceItem> devices;
        devices.reserve(snapshot->size());
        for (const auto& device : *snapshot) {
            devices.push_back(ServerUiState::DeviceItem { device.id.value(), device.name, device.is_default });
        }
        s.devices = std::move(devices);
        s.enumeration_error.clear();
        return true;
    } catch (const std::exception& e) {
        const std::string message = aqua::format_exception_message(e);
        s.enumeration_error = !message.empty() ? message : "未知音频设备枚举异常";
        return false;
    } catch (...) {
        s.enumeration_error = "未知音频设备枚举异常";
        return false;
    }
}

// 状态文案（菜单 / 概况页 / 状态栏共用一套，避免三处各写一份 switch）。
const char* server_phase_label(ServerPhase phase);

} // namespace aqua::gui

#endif // AQUA_APP_GUI_SERVER_UI_STATE_H
