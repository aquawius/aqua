#ifndef AQUA_APP_GUI_UI_STATE_H
#define AQUA_APP_GUI_UI_STATE_H

// 主窗口全部可变状态（纯数据：无 ImGui 调用、无业务逻辑）。
// 各面板的派生缓存（设备列表 / 日志快照 / 布局实测值）刻意不放进来——
// 它们在各自 .cpp 的 *PanelState 结构里，丢重置即可，见 ui_panels.h 说明。

#include "app_style.h"
#include "playout_presets.h"
#include "ui_prefs.h"

#include <aqua/config/control_config.h>
#include <aqua/diagnostics/client_diagnostics_snapshot.h>

#include <imgui.h>

#include <cstdio>

#include <cstdint>
#include <string>

// log_min_level 的默认值用 LogLevel 枚举。
#include "log_buffer.h"

namespace aqua::gui {

// 会话阶段（ClientSession 的状态机经 apply_session_snapshot 每帧写入；
// 演示模式 AQUA_GUI_DEMO 下由 UI 自维护，不消费会话快照）。
enum class UiPhase {
    Idle,
    Connecting,
    Connected,
    Disconnecting,
    Failed, // 连接失败 / 会话异常终止（status_detail 里是原因；可再次点连接）
    // 自动重连的"等待窗口"（退避中，还没发起下一次 start）。与 Connecting 分开是
    // **必须**的：2026-10-19 之前重连期间 phase 一直是 Connecting，而 UI 的
    // "连接中"意味着按钮禁用 + 菜单禁用 + 参数锁定 ⇒ 用户既停不下来也改不了地址，
    // 只能杀进程。现在这个阶段按钮是「取消重连」。
    Reconnecting,
};

// 会话实时数据视图（ClientSession::poll → apply_session_snapshot 每帧写入；
// UI 只读）。没有实时会话时 live=false，指标一律显示 "-"，绝不残留上一次的数字。
struct SessionData {
    bool live = false;
    double water_level = 0.0;    // 0..1（缓冲水位）
    double lead_ms = 0.0;        // 缓冲领先播放的时间
    double target_ms = 0.0;      // 自适应目标
    double jitter_ms = 0.0;      // 到达抖动估计（EWMA）
    double gap_ratio = 0.0;      // 接收序列缺口率（乱序与丢包都计入）
    double underrun_ratio = 0.0; // 欠载帧占比
    std::string status_detail;   // 最近一次状态变化 / 错误（人话）

    // ---- 会话固定信息（连接成功时由会话层写入，**断开时由会话层清空**）----
    // 空 / 0 表示 当前没有会话：UI 一律显示占位（"—" / "-"），不显示上一场会话的残留。
    std::uint64_t session_id = 0;
    std::string data_plane;     // "ip:port"；空 = 未通告
    std::uint32_t stream_id = 0;
    std::uint32_t ssrc = 0;
    // 实际生效的流：codec + 本地播放格式 + 打包时长（ms）。
    std::string codec;          // "PCM" / "Opus"
    std::string audio_format;   // 一行摘要："Opus / 48 kHz / 立体声 / 160 kbps / 5.00 ms"
    int sample_rate = 0;
    int channels = 0;
    double rx_rate = 0.0; // UDP 收包速率（含音频与 ACK 等；会话层算好，UI 只显示）
    std::string encoding;    // "PCM F32LE"
    int bitrate_kbps = 0;    // PCM 字节码率 / Opus 协商码率
    double packet_ms = 0.0;  // 打包时长（毫秒；F 只在 core 内部）
    bool rate_control_active = false; // core 实际生效值，不是表单请求值
    // 快照发布序号：遥测面板的趋势缓冲只在它变化时采一个点。
    std::uint64_t snapshot_seq = 0;

    // 完整诊断快照的透传（设置→统计的详表用）。live=false 时内容是上次会话
    // 的残留或全零，**不得显示**——统计页以 live 为门。UiState 不解释字段，
    // 只负责搬运；字段口径见 client_diagnostics_snapshot.h。
    aqua::diagnostics::ClientDiagnosticsSnapshot diag {};
};

// 设置窗口的 tab。当作"请求位"用：菜单项 / 卡片「高级参数…」按钮置位后打开
// 设置框，对应 tab 一旦被真正选中就清回 -1（避免每帧 SetSelected 把用户手动
// 切走的 tab 又拽回来——这个坑第 9 轮踩过）。
enum SettingsTab {
    kSettingsAppearance = 0, // 外观（主题 / 密度 / 圆角 / 字号 / 日志视图）
    kSettingsConnection,     // 连接（自动重连及其间隔）
    kSettingsStats,          // 统计（实时指标 + 全量诊断明细）
    kSettingsAdvanced,       // 高级（抖动缓冲参数）
};

// 主窗口全部可变状态（其中可持久化的用户偏好由 app_settings.* 读写；
// 会话 / 指标 / 日志等运行期状态不落盘，每次启动从零开始）。
//
// 接线约定（会话层接入时看这里，分三类）：
//   ·「连接设置」段：用户输入，会话层**读取**（映射到 ClientRuntimeConfig）；
//   ·「会话状态」段：会话层**写入**，UI 只读 + 展示，UI 不推演；
//   · 其余段（环境 / 外观 / 窗口开关 / 生命周期 / 日志视图）：UI 自有，
//     会话层不碰。
struct UiState {
    UiState()
    {
        std::snprintf(server_ip, sizeof(server_ip), "%s", aqua::config::DEFAULT_SERVER_IP);
        std::snprintf(server_port, sizeof(server_port), "%u",
            static_cast<unsigned>(aqua::config::DEFAULT_TCP_PORT));
    }

    // ---- 环境开关 ----
    bool demo = false;           // AQUA_GUI_DEMO=1：拟真演示数据（不发起连接）
    ImFont* font_mono = nullptr; // 等宽字体（日志 / 指标区）；空 = 回退默认字体

    // ---- 外观（设置窗口实时切换；main.cpp 每帧应用，ImGui 1.92 惰性烘焙即时生效）----
    Theme theme = Theme::Dark;     // 主题（深色 / 浅色 / 经典）
    Density density = Density::Normal; // 界面密度（紧凑 / 标准 / 宽松）
    float rounding = 5.0f;          // 圆角像素（默认 5 = ImGui 原生观感；0 表示 方角，0–10）
    int font_size = 16;            // UI 基准字号（px，12–24；指标条等宽 = ×0.875）
    float dpi_scale = 1.0f;        // 显示内容缩放，main.cpp 启动时写入
    int frame_rate_mode = 0;       // 刷新率模式（见 kFrameRateModeNames；持久化）
    float render_fps = 0.0f;       // 实测帧率（设置→外观的读数；运行期值，不持久化）

    // ---- 连接设置（会话层读取 → ClientRuntimeConfig）----
    char server_ip[64] = {}; // 控制面（TCP）服务器地址，构造时取 config::DEFAULT_SERVER_IP
    char server_port[8] = {}; // 控制面（TCP）端口，构造时取 config::DEFAULT_TCP_PORT
    char udp_port[8] = "";         // 空 = 采用 Server 通告（CLI 的 --udp-port-override）
    // 客户端名称（CLI 的 --client-name）：服务端 Connect 会硬拒空名与 >128 字节的
    // 名字，所以缓冲区长 129（输入框天然截到 128），空值在 build_session_config 里
    // 被拦下并给出原因。
    char client_name[129] = "aqua-client";
    bool client_name_explicit = false; // 用户改过名字（含主动保留 "aqua-client"）
    int device_index = 0;          // 播放设备下拉下标；0 表示 系统默认（跟随）
    // 当前选中的设备 ID（权威值；device_index 只是本帧下拉缓存）。设备枚举顺序
    // 不稳定，按 ID 记住选择，刷新后重新解析下标，避免"同一个下标换成另一台设备"。
    // 不持久化：WASAPI/AAudio endpoint id 跨进程不稳定。
    std::string device_id;
    bool pin_device = false;       // true = 钉住 device_id；false = 跟随系统默认
    int preset_index = 2;          // 网络预设下标（见 playout_presets.cpp 预设表；2 = Wi-Fi）
    bool custom_config = false;    // 自定义配置：playout_custom 优先生效，预设滑条置灰
    PlayoutParams playout_custom;  // 自定义播放参数（显式毫秒值；0/-1 哨兵与 CLI 相同）
    // ---- 流请求（CLI --request-codec / --request-packet-ms / --request-opus-kbps）----
    // 0 表示 跟随服务端/不指定；1 = PCM；2 = Opus。请求是偏好，不保证被接受。
    int request_codec_index = 0;
    double request_packet_ms = 0.0;
    int request_opus_kbps = 0;
    // ---- 其余连接属性（设置 → 高级；CLI 同名开关）----
    // 全部在建连那一刻固化，运行期不可切。
    bool playout_rate_control = true;     // 连续速率执行器（--disable-rate-control 的反向）
    double endpoint_padding_periods = 1.5; // WASAPI 端点水位（引擎周期倍数；<=0 表示 灌满）
    bool playout_concealment = true;      // 掩盖总开关（PCM/Opus；关 = 缺帧直接静音）
    bool playout_splice = true;           // 拼接 crossfade（关 = 硬拼接）
    int playback_buffer_frames = 0;       // 回放设备 I/O 粒度（帧；0 表示设备最小周期）
    bool auto_reconnect = true;    // 断线自动重连（设置 → 连接；会话层读取）
    int reconnect_delay_s = 3;     // 自动重连间隔秒数（1–10；会话层读取）

    // ---- 会话状态（会话层写入；UI 只读 + 展示）----
    UiPhase phase = UiPhase::Idle;
    double connected_at = 0.0;     // 连接建立时刻（ImGui 时间轴；演示模式自维护）
    SessionData session;           // 实时指标 / 状态详情（每帧由会话层快照写入）
    // 上一次连接动作被本地挡下的原因（端口非法 / core 端点校验失败）。每次点
    // 连接或断开时清空；卡片里显示，不参与会话状态机。
    std::string action_error;

    // ---- 附加窗口开关（菜单栏 / 卡片按钮置位）----
    bool show_settings = false;       // 统一设置框（外观 / 连接 / 统计 / 高级 四个 tab）
    int settings_tab = -1;            // 请求位：SettingsTab 之一，tab 生效后清回 -1
    std::string settings_error;       // 设置保存失败原因；成功后清空
    bool show_about = false;

    // ---- 生命周期 ----
    // 菜单栏 文件→退出 置位，main 循环读取后结束。
    bool quit_requested = false;

    // 页面切换请求位（0 表示 连接 / 1 = 运行日志；-1 表示 无请求）。
    // 顶层 tab 是即时模式的"点出来的"状态，没有可以被外部写入的字段；需要定向
    // 打开某一页时（AQUA_GUI_PAGE 截图钩子，将来做"打开日志页"的深链接）置位，
    // 由 draw_page_tabs 消费一次后清回 -1——同 settings_tab 的请求位语义。
    int page_request = -1;

    // ---- 日志面板视图设置（工具栏与设置窗口共用）----
    int log_min_level = kLogInfo;
    bool log_autoscroll = true;
    int log_font_size = 14;       // 日志输出框字号（px，10–20；设置里调，独立于 UI 字号）
    int log_capacity = kLogCapacityDefault; // 日志缓冲行数上限（200–10000；设置里调，持久化）
    // 持续落盘路径（空 = 不写文件）。与 CLI --log-file 同义；启动时生效。
    char log_file[512] = {};
};

// 开 / 关「自定义配置」的唯一入口（连接卡片的勾选框与设置→高级都走它）。
// 开启那一刻把当前预设档位解析出的值抄进 playout_custom——起点 = 用户刚看过的
// 档位，而不是一组毫不相干的 core 默认；关闭不回写预设（档位没被动过）。
inline void set_custom_config(UiState& s, bool on)
{
    if (on && !s.custom_config) {
        s.playout_custom = playout_resolve(s.preset_index);
    }
    s.custom_config = on;
}

} // namespace aqua::gui

#endif // AQUA_APP_GUI_UI_STATE_H
