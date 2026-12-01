#ifndef AQUA_APP_GUI_SERVER_SESSION_H
#define AQUA_APP_GUI_SERVER_SESSION_H

// 服务端会话层：GUI 与 aqua_server_core 的唯一接缝。
//
// 线程模型（与 client_session 同一套约定：GUI 线程永不阻塞）：
//   UI 线程     —— start() / stop() / poll()，全部立即返回；
//   worker 线程 —— 持有 io_context + ServerRuntime，跑 start()（会阻塞在采集
//                  启动与端口绑定上）、控制面 tick（capture 切换 / 降级停机）、
//                  收尾时 runtime->stop()；
//   diag 线程   —— 每 500ms 采一份 ServerDiagnosticsSnapshot 并派生速率。
//   两侧只通过互斥保护的 ServerSnapshot 交换数据（值拷贝，无共享）。
//
// 为什么快照不直接在 UI 线程取：take_diagnostics_snapshot() 会读 SessionManager
// 的统计（带锁）并拼字符串；60fps 的 UI 线程不该按帧去碰这些。反过来 500ms 足以
// 让仪表盘看起来是实时的（人的读数节奏远慢于 2Hz），也与 client 的节奏一致。
//
// 生命周期：ServerRuntime 的 start/stop 是一次性的，但本类允许"停掉再启动"——
// 每次 start() 新建一个 ServerRuntime（配置沿用启动参数）。

#include <aqua/runtime/server_diagnostics_snapshot.h>
#include <aqua/net/address/ip_family.h>
#include <aqua/net/control/stream_table.h>
#include <aqua/runtime/server_runtime_config.h>
#include <aqua/session/session_manager.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <stop_token>

namespace asio {
class io_context;
}

namespace aqua::runtime {
class ServerRuntime;
}

namespace aqua::gui {

enum class ServerPhase {
    Idle,     // 未启动 / 已停止
    Starting, // 采集与网络正在启动
    Running,
    Stopping,
    Failed, // 启动失败 / 运行时降级终止（status_detail 里是原因）
};

// 两次快照之间的派生速率（UI 只显示，不自己算）。
struct ServerRates {
    double capture_fps = 0.0;   // 采集帧率（帧/秒，应≈采样率）
    double encoded_fps = 0.0;   // 编码帧率
    double broadcast_fps = 0.0; // 广播帧率
    double no_client_fps = 0.0; // 无客户端时被跳过的帧率
    double rx_pps_v4 = 0.0;     // 数据面收包（包/秒）
    double tx_pps_v4 = 0.0;
    double rx_pps_v6 = 0.0;
    double tx_pps_v6 = 0.0;
    double heartbeat_ps = 0.0;  // 心跳到达速率
    // 发出字节速率（两族合计，字节/秒）。包速率回答"发得勤不勤"，字节速率回答
    // "占多少带宽"——运行信息卡的「分发」行两个都要。
    double tx_bytes_per_s = 0.0;

    [[nodiscard]] double tx_pps_total() const noexcept { return tx_pps_v4 + tx_pps_v6; }
};

// 一个已连接（或正在等首包）的客户端。由 SessionManager::snapshot_sessions() 在
// 诊断线程上转换而来：时间点在这里换算成"距今多少秒"，UI 只负责显示。
struct SessionRow {
    std::uint32_t id = 0;      // 会话号（与 core 日志里的 session=0x… 对齐）
    std::string name;          // 客户端在 Connect 里自报的显示名（空 = 未上报）
    std::string endpoint;      // "1.2.3.4:5678"；未收到首包时为空
    int family = 0;            // 0=未知（还没收到 UDP 首包） 4 / 6
    bool connected = false;    // false = Created（等首包）
    double age_s = 0.0;        // 存活时长（距 Connect）

    // 以下字段只来自 StreamTable 的实际协商条目；Created 与会话状态无关，同样可显示。
    bool stream_known = false; // false = 未协商 / 流已释放 / 查询时恰好消失，UI 显示“-”
    aqua::audio::MediaCodecKind codec = aqua::audio::MediaCodecKind::Pcm;
    std::uint32_t sample_rate = 0;
    std::uint32_t channels = 0;
    aqua::audio::AudioEncoding encoding = aqua::audio::AudioEncoding::INVALID;
    double packet_ms = 0.0;      // 由实际 F 与采样率回算，而非客户端请求的标称时长
    std::uint32_t packet_frames = 0;
    std::uint32_t opus_bitrate_kbps = 0;
    std::uint32_t stream_id = 0;
    std::uint32_t ssrc = 0;
};

// SessionInfo + StreamEntry → UI 值行的纯转换；定义在头文件供 host 测试直接调用，
// 不启动设备 / 网络，也不复制控制面的协商规则。now 仅用于派生存活时长。
[[nodiscard]] inline SessionRow make_session_row(
    const aqua::session::SessionManager::SessionInfo& info,
    const std::optional<aqua::net::StreamEntry>& stream,
    std::chrono::steady_clock::time_point now)
{
    SessionRow row;
    row.id = info.session_id;
    row.name = info.name;
    row.connected = (info.state == aqua::session::SessionManager::SessionState::Connected);
    if (info.family == aqua::net::IpFamily::V4) {
        row.family = 4;
    } else if (info.family == aqua::net::IpFamily::V6) {
        row.family = 6;
    }
    if (info.endpoint.port() != 0) {
        const std::string address = info.endpoint.address().to_string();
        row.endpoint = (row.family == 6)
            ? "[" + address + "]:" + std::to_string(info.endpoint.port())
            : address + ":" + std::to_string(info.endpoint.port());
    }
    row.age_s = std::chrono::duration<double>(now - info.created_at).count();

    row.stream_id = info.stream_id;
    // session 与流表是两次独立快照：流可能在两次读取之间释放，或仍绑定旧 id。
    // 只接受与 session 完全匹配的条目，绝不拿默认 codec / 会话格式冒充未知流。
    if (!stream || stream->stream_id == 0 || stream->stream_id != info.stream_id) {
        return row;
    }
    row.stream_known = true;
    row.codec = stream->key.codec;
    row.sample_rate = stream->key.sample_rate;
    row.channels = stream->key.channels;
    row.encoding = stream->key.encoding;
    row.packet_frames = stream->packet_frames;
    row.packet_ms = (row.sample_rate != 0)
        ? static_cast<double>(row.packet_frames) * 1000.0 / static_cast<double>(row.sample_rate)
        : 0.0;
    row.opus_bitrate_kbps = stream->key.opus_bitrate_kbps;
    row.ssrc = stream->ssrc;
    return row;
}

// UI 线程读到的服务端快照（每次 poll 拿一份值拷贝）。
struct ServerSnapshot {
    ServerPhase phase = ServerPhase::Idle;
    std::string status_detail; // 人话（"运行中" / "启动失败：…"）
    bool live = false;         // 有正在跑的运行时（phase == Running）
    // 诊断线程独立存活标记：线程异常后 live 仍可为 true，但旧快照不得继续
    // 冒充实时值。UI 只渲染 diagnostics_live 的读数与会话列表。
    bool diagnostics_live = false;
    std::string diagnostics_error;

    // 音频错误走独立通道（不进 diag 快照，与 core 契约一致）：
    // 诊断线程每拍从 runtime->last_audio_error() 抄一份过来。
    aqua::audio::AudioError audio_error = aqua::audio::AudioError::None;

    aqua::diagnostics::ServerDiagnosticsSnapshot diag { };
    ServerRates rates { };

    // 启动时确定的固定信息（停止后清空，UI 不显示上一轮的残留）
    std::string control_endpoint;    // "0.0.0.0:50051"
    std::string udp_bind;        // "0.0.0.0:50051 / [::]:50051"（实际绑定地址+端口）
    std::string served_families; // "v4+v6"
    std::uint16_t udp_port = 0;  // **实际**绑定端口（可能是 0 → 临时端口）

    double uptime_s = 0.0; // 本次运行时长

    // 存活 session 列表（诊断线程每 500ms 采一次；UI 直接按行渲染）。
    std::vector<SessionRow> sessions;
};

class ServerSession {
public:
    static ServerSession& instance();

    // 异步启动。已在运行（或正在启动）时返回 false。
    // 上一轮已结束时允许再次调用（会 join 旧线程后新建运行时）。
    bool start(const aqua::runtime::ServerRuntimeConfig& config);

    // 异步停止：向 worker 的 io_context post 一个 teardown 任务，立即返回。
    //
    // ⚠️ **不能**用 ioc->stop() 来代替：UdpTransport::stop() 是把 close(socket)
    // post 到 strand 上执行的，先停 io_context 会让这些任务永远不执行 ⇒ 端口直到
    // 进程退出都不释放 ⇒ 点"停止"再"启动"必然 bind 失败（WSAEADDRINUSE 10048）。
    // 所以停止请求必须让 io_context 继续跑，把关闭任务和收尾都排空后 run() 自然返回。
    void stop();

    // 等 worker 收尾（退出时用；毫秒上限）。
    void wait_for_stop(int max_ms);

    // 最近一份快照（值拷贝，互斥保护）。
    [[nodiscard]] ServerSnapshot poll() const;

    ServerSession(const ServerSession&) = delete;
    ServerSession& operator=(const ServerSession&) = delete;

private:
    ServerSession() = default;
    ~ServerSession();

    // 真正的工作体；worker_main() 是包在它外面的异常边界。
    void worker_main_impl();
    void worker_main();
    // worker 线程异常时的统一收尾：发布 Failed、清句柄、停 core、复位 active_。
    void fail_worker(std::string reason);
    // teardown 的唯一入口（**必须在 io_context 线程上执行**：cancel timer + 停 runtime，
    // 让 posted 的 socket 关闭任务排在它后面被 run() 执行）。
    void shutdown_on_io();
    // 清理上一轮运行的诊断/端点/时长，保留 phase 与 status_detail。
    // 调用方必须持有 mutex_；正常与异常收尾共用，避免两套清理清单漂移。
    void reset_run_snapshot_locked();
    void publish(ServerPhase phase, std::string detail);
    void publish_running(const aqua::runtime::ServerRuntimeConfig& config, std::uint16_t port,
        aqua::net::FamilySet served);

    mutable std::mutex mutex_;
    ServerSnapshot snapshot_ { };
    aqua::runtime::ServerRuntimeConfig config_ { };
    std::shared_ptr<asio::io_context> io_context_;
    std::shared_ptr<aqua::runtime::ServerRuntime> runtime_;
    // 控制 tick 专用线程（与 CLI server 对称）：service_capture_switching() 里的
    // 同步设备枚举与 stop/join/start 设备事务**不得**在 io_context 线程上跑，
    // 否则会卡住 recv/send 泵与心跳 ACK。tick 节奏与 ioc timer 保持一致（500ms）。
    std::jthread control_thread_;
    bool stop_requested_ = false;
    // teardown 只做一次（stop() 的 posted 任务与控制面 tick 可能同时命中）。
    std::atomic<bool> shutdown_started_ { false };

    std::thread worker_;
    std::atomic<bool> active_ { false };
};

} // namespace aqua::gui

#endif // AQUA_APP_GUI_SERVER_SESSION_H
