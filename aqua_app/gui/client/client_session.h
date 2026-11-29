#ifndef AQUA_APP_GUI_CLIENT_SESSION_H
#define AQUA_APP_GUI_CLIENT_SESSION_H

// 会话层：GUI 与 aqua_client_core 的唯一接缝。
//
// 线程模型（GUI 线程永不阻塞）：
//   UI 线程     —— connect() / disconnect() / poll() / 设备切换请求，全部立即返回；
//   worker 线程 —— 持有 io_context + ClientRuntime，跑 start()（会阻塞在 TCP 握手
//                  握手上）与网络事件循环；
//   control 线程 —— poll_control、诊断快照和播放设备切换事务；
//   各线程只通过本类里互斥保护的 SessionSnapshot 交换数据（值拷贝，无共享）。
//
// 自动重连（UiState::auto_reconnect）也在这里：会话非用户主动终止后按
// SessionConfig::reconnect_delay_s 的**基础间隔**重试（默认 3 秒，指数退避）；
// 重建 ClientRuntime（与 Android 策略一致）；连接根本没建立起来（start 失败）
// 不重试——那是配置/服务器不可达，重试只会让用户莫名等待。
//
// 日志：core 的 spdlog 输出由 log_sink 转发进运行日志面板，本类只补充少量
// 用户视角的状态行（"正在连接 1.2.3.4:50051" 等）。

#include "playout_presets.h"
#include "ui_state.h"

#include <aqua/audio/devices/audio_device.h>
#include <aqua/diagnostics/client_diagnostics_snapshot.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace asio {
class io_context;
}

namespace aqua::runtime {
class ClientRuntime;
}

namespace aqua::gui {

// 一次连接的配置（UI 线程从 UiState 组装，值语义，交给 worker）。
struct SessionConfig {
    std::string server_ip;
    std::uint16_t server_port = 0;
    std::optional<std::uint16_t> udp_force_port; // 空 = 采用 Server 通告
    // 客户端显示名（CLI --client-name；服务端 Connect 的协议约束：非空、≤128 字节）。
    std::string client_name = "aqua-client";
    bool pin_device = false;
    aqua::audio::AudioDeviceId device_id; // 空 = 跟随系统默认
    bool auto_reconnect = false;
    int reconnect_delay_s = 3; // 断线后等待多少秒再重建（设置 → 连接，1–10 秒）
    PlayoutParams playout; // 9 个显式毫秒参数（容量/起步/stall/fixed/floor/事件评估）
    // 流请求（CLI --request-codec / --request-packet-ms / --request-opus-kbps）。
    // 0 表示 跟随服务端/不指定；1 = PCM；2 = Opus。请求是偏好，实际值以握手结果为准。
    int request_codec_index = 0;
    double request_packet_ms = 0.0;
    std::uint32_t request_opus_kbps = 0;
    // ---- 其余连接属性（设置 → 高级；与 CLI 同名开关一一对应）----
    bool playout_rate_control = true;      // 连续速率执行器（--disable-rate-control 的反向）
    bool playout_concealment = true;       // 掩盖总开关（关 = 缺帧直接静音）
    bool playout_splice = true;            // 关 = 整包硬拼接
    int playback_buffer_frames = 0;        // 回放设备 I/O 粒度（0 表示设备最小周期）
    double endpoint_padding_periods = 1.5; // WASAPI 端点水位（引擎周期倍数；<=0 表示灌满）
};

// UI 线程读到的会话快照（每次 poll 拿一份值拷贝）。
struct SessionSnapshot {
    UiPhase phase = UiPhase::Idle;
    std::string status_detail; // 最近一次状态变化 / 错误（人话，展示 + 入日志）
    bool has_diagnostics = false;
    aqua::diagnostics::ClientDiagnosticsSnapshot diagnostics {};

    // ---- 会话建立时确定的固定信息（连接成功那一次写，**离开 Connected 时清空**）----
    // 遥测面板直接渲染这几个字段；status_detail 里也有一份，但那是给人和日志看的
    // 一句话，不该被 UI 反解析。清空是硬要求：断开后没有"本次会话"，UI 必须显示
    // 占位而不是上一场会话的格式串（用户 2026-10-18 反馈）。
    std::uint64_t session_id = 0;
    // 协商得到的流。0 表示 服务端未协商。同一台服务端上两个同配置客户端
    // 会拿到同一个 stream_id/ssrc——"共享一条流"在 UI 上可直接看到。
    std::uint32_t stream_id = 0;
    std::uint32_t ssrc = 0;
    std::string data_plane;  // "ip:port"；空 = 服务端未通告 / 未知
    // 一行摘要，对齐 Android 的「音频格式」卡：编码 / 采样率 / 声道 / 码率 / 打包时长
    // （毫秒；F 只在 core 内部，不进入 GUI）。
    std::string audio_format;
    std::string codec;       // "PCM" / "Opus"
    int sample_rate = 0;     // 0 表示 未通告
    int channels = 0;
    std::string encoding;    // "PCM F32LE"
    int bitrate_kbps = 0;    // PCM 字节码率 / Opus 协商码率
    double packet_ms = 0.0;  // 打包时长（毫秒）
    bool rate_control_active = false; // core 实际生效值；unsupported encoding 可为 false
    // 每发布一次自增。UI 侧的趋势缓冲靠它去重——每帧 poll 拿到的是同一份快照，
    // 不能按帧采样（否则 60fps 下 60 秒历史两秒就填满）。
    std::uint64_t snapshot_seq = 0;
    // UDP 音频包到达速率（包/秒）：core 只给累计收包数，速率在这里按两次快照的
    // 差值 / 实际间隔算好（EMA 平滑），UI 不再自己跨帧推算。
    double rx_rate = 0.0;
};

enum class SessionStartResult {
    Started,
    AlreadyActive,
    ThreadStartFailed,
};

class ClientSession {
public:
    ClientSession();
    ~ClientSession();

    ClientSession(const ClientSession&) = delete;
    ClientSession& operator=(const ClientSession&) = delete;

    // 异步连接：立即返回。启动失败时已发布可见的 Failed 状态。
    [[nodiscard]] SessionStartResult connect(const SessionConfig& config);
    // 异步断开：立即返回；worker 收尾后阶段变 Idle（poll 可见）。
    void disconnect();
    // UI 每帧调用：最新快照（互斥拷贝，不阻塞）。
    [[nodiscard]] SessionSnapshot poll() const;
    // 异步提交运行期输出设备切换；true 表示请求已进入 control 线程队列。
    // 最终结果由诊断快照的 switch_result 与运行日志呈现。
    bool set_playback_device(std::optional<aqua::audio::AudioDeviceId> target);
    // UI 每帧取走一条异步切换失败；成功与中间态不产生界面错误。
    [[nodiscard]] std::optional<std::string> take_playback_switch_error();

    // 设备集合变化推送（热插拔）：present = 当前可选输出设备的 id 全集。
    // 与 C API / Android 的 aqua_client_notify_devices_changed 同一入口——core 内部
    // 做 1 s 合并去抖，再决定"跟随系统要不要换端点 / 钉住的设备回归了要不要切回 /
    // 目标没了要不要按候选链降级"。未连接时是 no-op（下次连接会重新枚举）。
    void notify_devices_changed(std::vector<aqua::audio::AudioDeviceId> present);
    // worker 是否还在跑（断开中为 true）。
    [[nodiscard]] bool active() const noexcept { return active_.load(std::memory_order_acquire); }

private:
    void worker_main(const SessionConfig& config);
    void publish(UiPhase phase, std::string detail);
    void publish_locked(UiPhase phase, std::string detail);
    [[nodiscard]] bool publish_nonterminal(UiPhase phase, std::string detail);
    void publish_terminal_locked(UiPhase phase, std::string detail);
    void publish_terminal(UiPhase phase, std::string detail);
    void publish_terminal_noexcept(UiPhase phase) noexcept;
    void publish_diagnostics(const aqua::diagnostics::ClientDiagnosticsSnapshot& snapshot);
    void clear_runtime_handles();

    mutable std::mutex mutex_;
    SessionSnapshot snapshot_;
    bool terminal_phase_published_ = false;
    // worker 发布、UI 线程 stop 用的句柄。shared_ptr 保证 disconnect() 与
    // worker 收尾并发时对象不会被就地析构（core 的 stop() 声明可跨线程调用）。
    std::shared_ptr<aqua::runtime::ClientRuntime> runtime_;
    std::shared_ptr<asio::io_context> io_context_;

    std::thread worker_;
    std::atomic<bool> active_ { false };
    std::atomic<bool> stop_requested_ { false };
    std::atomic<bool> control_failed_ { false };
    std::mutex switch_mutex_;
    std::optional<aqua::audio::AudioDeviceId> pending_switch_;
    bool switch_pending_ = false;
    std::optional<std::string> playback_switch_error_;
    // control 线程独占：识别 core 稍后收敛的回滚重试终态。
    std::uint32_t last_switch_seq_ = 0;
    aqua::audio::SwitchOutcome last_switch_outcome_ = aqua::audio::SwitchOutcome::None;
    // 到达速率的基线（只在 publish_diagnostics 里用，control 线程独占）。
    std::uint64_t rx_rate_last_packets_ = 0;
    std::chrono::steady_clock::time_point rx_rate_last_at_ {};
    bool rx_rate_has_base_ = false;
    double rx_rate_ema_ = 0.0;
};

// 进程级单例（与 log_buffer() 同构；main.cpp 与面板共用同一个会话）。
ClientSession& client_session();

// 把快照写进 UiState（主循环每帧调）：阶段 + 「会话数据」视图。
// 指标映射：水位/领先/目标/抖动/缺口率/欠载，口径与 ClientDiagnosticsSnapshot 一致。
void apply_session_snapshot(const SessionSnapshot& snapshot, UiState& state);

} // namespace aqua::gui

#endif // AQUA_APP_GUI_CLIENT_SESSION_H
