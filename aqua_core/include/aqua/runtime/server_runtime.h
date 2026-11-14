#ifndef AQUA_RUNTIME_SERVER_RUNTIME_H
#define AQUA_RUNTIME_SERVER_RUNTIME_H

#include "aqua/audio/audio_error.h"
#include "aqua/audio/audio_format.h"
#include "aqua/audio/capture/audio_capture.h"
#include "aqua/audio/capture/audio_capture_config.h"
#include "aqua/audio/capture/capture_manager.h"
#include "aqua/audio/capture/capture_timeline.h"
#include "aqua/audio/devices/audio_device_manager.h"
#include "aqua/audio/format/sample_rate_converter.h"
#include "aqua/audio/queue/audio_block_ring.h"
#include "aqua/audio/queue/audio_frame_queue.h"
#include "aqua/diagnostics/server_diagnostics_snapshot.h"
#include "aqua/net/control/control_config.h"
#include "aqua/net/control/control_server.h"
#include "aqua/net/udp/udp_config.h"
#include "aqua/net/udp/udp_server.h"
#include "aqua/runtime/audio_network_dispatcher.h"
#include "aqua/runtime/runtime_config.h"
#include "aqua/runtime/runtime_state.h"
#include "aqua/session/session_manager.h"

#include <asio.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <thread>

namespace aqua::runtime {

// 音频格式在构造时一次性解析（config.format 优先，否则用后端默认格式），
// 会话内不可变（Format immutable）。采集设备运行期可切换：设备故障/默认
// 设备变化由 CaptureManager 按候选链重建采集端点（capture_switching_design.md），
// 会话格式、packetizer 与时间线不受影响。
struct ServerRuntimeConfig {
    // 发送侧数据源（V4 P3）：
    //   true（默认）= 共享 PCM 块环 + 每流切分：每条流可以有自己的打包时长
    //   false       = 帧队列（旧路径）：一条流一种帧长
    // 空闲机器上两者实测等价（lead 18–19 ms、缺帧 0–8/20 s，环侧 ring_skip 恒为 0，
    // 即少数丢包发生在环回 socket 而不是数据源）。默认选环，是因为它是**唯一**能
    // 满足"每条流不同打包时长"的路径，而那条要求用户已经确认。保留开关是为了排查。
    bool dispatch_from_block_ring = true;
    // nullopt = use capture backend shared-mode default format.
    std::optional<audio::AudioFormat> format;
    // 会话的**打包时长**（毫秒）。这是用户面的输入，F 由 server 用会话采样率派生：
    //   F = floor(packet_duration_ms × sample_rate / 1000)
    // 0 = 未指定（按 codec 产品默认：PCM 2 ms / Opus 5 ms）。
    // 打包时长是音频域概念；MTU 与分片属于网络层，不应参与"一包多长"的决定。
    double packet_duration_ms = 0.0;
    std::uint32_t frame_count = 0;
    // 逐族绑定地址：**控制面 TCP 与数据面 UDP 共用**（D8）。空字符串 = 关闭该族
    // （两条面一起关，CLI 的 `none`）。IPv6 可带 zone id。
    std::string ipv4 = config::DEFAULT_UDP_IPV4;
    std::string ipv6 = config::DEFAULT_UDP_IPV6;
    // 控制面端口（TCP；数据面恒走 UDP，同一数字端口互不冲突）。
    std::uint16_t tcp_port = config::DEFAULT_TCP_PORT;
    // 会话 codec（`--codec`）。一次运行一个值；广播模型下所有客户端共享它（D12）。
    audio::MediaCodecKind codec { audio::MediaCodecKind::Pcm };
    // 两族共用的数据面端口。必须 > 0：临时端口一旦被握手通告出去就是错的
    // （本层校验，不依赖 CLI 是否拦过）。
    std::uint16_t udp_port = config::DEFAULT_UDP_PORT;
    std::chrono::milliseconds session_timeout { aqua::config::SESSION_TIMEOUT };
    std::chrono::milliseconds session_reap_interval { aqua::config::SESSION_REAP_INTERVAL };
    std::uint32_t audio_queue_capacity_slots = config::DEFAULT_AUDIO_QUEUE_CAPACITY_SLOTS;
    audio::AudioCaptureConfig capture {
        .source = audio::AudioCaptureSource::OUTPUT_LOOPBACK,
        .route = audio::AudioRoute::follow_system(),
        .format = std::nullopt,
        .frames_per_buffer = 0,
    };
};

class ServerRuntime final : public std::enable_shared_from_this<ServerRuntime> {
public:
    ServerRuntime(asio::io_context& ioc, const ServerRuntimeConfig& config);
    ~ServerRuntime();

    ServerRuntime(const ServerRuntime&) = delete;
    ServerRuntime& operator=(const ServerRuntime&) = delete;

    // 生命周期是一次性的：start() / stop() 内部串行化；stop() 可安全地从其它
    // 控制线程并发调用，但会等待当前 start() 完成后再执行 teardown。ServerRuntime
    // 必须由 std::shared_ptr 持有，因为 reap 定时器使用 weak_from_this()。
    bool start();
    void stop() noexcept;

    [[nodiscard]] std::size_t session_count() const noexcept { return sessions_ ? sessions_->session_count() : 0; }
    [[nodiscard]] RuntimeState state() const noexcept
    {
        return state_.load(std::memory_order_acquire);
    }
    [[nodiscard]] audio::AudioError last_audio_error() const noexcept
    {
        return last_audio_error_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t frames_encoded() const noexcept { return dispatcher_.frames_encoded(); }
    [[nodiscard]] std::uint64_t frames_broadcast() const noexcept { return dispatcher_.frames_broadcast(); }
    [[nodiscard]] std::uint64_t frames_without_clients() const noexcept
    {
        return dispatcher_.frames_without_clients();
    }
    [[nodiscard]] std::uint64_t encode_failures() const noexcept
    {
        return dispatcher_.encode_failures();
    }
    [[nodiscard]] std::uint64_t dispatch_failures() const noexcept
    {
        return dispatcher_.dispatch_failures();
    }
    [[nodiscard]] std::uint64_t udp_heartbeat_received() const noexcept { return udp_.heartbeat_received(); }
    [[nodiscard]] std::uint64_t udp_heartbeat_rejected() const noexcept { return udp_.heartbeat_rejected(); }
    [[nodiscard]] std::uint64_t udp_sessions_established() const noexcept { return udp_.sessions_established(); }
    [[nodiscard]] std::uint64_t udp_sessions_refreshed() const noexcept { return udp_.sessions_refreshed(); }
    [[nodiscard]] std::uint64_t udp_heartbeat_ack_attempts() const noexcept { return udp_.heartbeat_ack_attempts(); }
    [[nodiscard]] std::uint64_t udp_malformed_datagrams() const noexcept { return udp_.malformed_datagrams(); }
    [[nodiscard]] std::uint64_t udp_non_heartbeat_datagrams() const noexcept { return udp_.non_heartbeat_datagrams(); }
    [[nodiscard]] net::UdpTransportStats udp_stats() const noexcept
    {
        return udp_.stats();
    }
    // 数据面**绑定成功**的族（语义与 `UdpServer::served_families()` 一致：`bind()` 是唯一
    // 写入者、`stop()` 不清除）。运行期读它等价于"正在服务的族"；但**停机后不要**拿它当
    // "当前还在服务"用。未服务的族在这里为 false，对应的通告槽也会是空的（客户端据此硬失败，
    // 服务端在 Connect 期直接拒绝）。
    [[nodiscard]] net::FamilySet udp_served_families() const noexcept { return udp_.served_families(); }
    [[nodiscard]] std::uint16_t udp_port() const noexcept
    {
        return udp_.local_endpoint().port();
    }
    [[nodiscard]] std::uint64_t frames_dropped_before_network() const noexcept
    {
        return dispatcher_.dropped_frames();
    }
    [[nodiscard]] std::uint64_t packetizer_rejected_unaligned_blocks() const noexcept
    {
        return timeline_.rejected_unaligned_blocks();
    }
    [[nodiscard]] std::uint64_t queue_accepted_frames() const noexcept { return frame_queue_.accepted_frames(); }
    [[nodiscard]] std::uint64_t queue_consumed_frames() const noexcept { return frame_queue_.consumed_frames(); }
    [[nodiscard]] std::uint64_t queue_dropped_frames() const noexcept { return frame_queue_.dropped_frames(); }
    [[nodiscard]] std::uint32_t queue_depth() const noexcept { return frame_queue_.size_slots(); }
    [[nodiscard]] session::SessionManager::Stats session_stats() const noexcept { return sessions_->stats(); }
    // 存活 session 的一致性快照（GUI 的连接列表 / 排障用；冷路径，别在 RT 线程调）。
    [[nodiscard]] std::vector<session::SessionManager::SessionInfo> sessions_snapshot() const;
    [[nodiscard]] std::uint64_t packetizer_input_blocks() const noexcept { return timeline_.input_blocks(); }
    [[nodiscard]] audio::AudioCaptureStats capture_stats() const noexcept
    {
        return capture_manager_ ? capture_manager_->stats() : audio::AudioCaptureStats { };
    }
    [[nodiscard]] std::uint64_t packetizer_input_bytes() const noexcept { return timeline_.input_bytes(); }
    [[nodiscard]] std::uint64_t packetizer_frames_emitted() const noexcept { return timeline_.frames_emitted(); }
    [[nodiscard]] std::uint64_t dispatcher_published_frames() const noexcept { return dispatcher_.published_frames(); }
    [[nodiscard]] std::uint64_t dispatcher_worker_wakeups() const noexcept { return dispatcher_.worker_wakeups(); }

    [[nodiscard]] const audio::AudioFormat& audio_format() const noexcept { return effective_format_; }
    [[nodiscard]] std::uint32_t frame_count() const noexcept { return effective_frame_count_; }

    [[nodiscard]] bool capture_running() const noexcept
    {
        return capture_manager_ != nullptr && capture_manager_->is_running();
    }

    // capture 切换决策的执行结果（capture_switching_design.md §6 决策表）。
    enum class CaptureServiceAction : std::uint8_t {
        None, // 无事发生（无待处理错误、默认设备未变化）
        Restarted, // 执行了 restart 事务且成功（Running）
        Fatal, // capture 链耗尽 / 重试预算超限：调用方应 stop() 终止会话
    };

    // capture 切换服务（由 CLI control timer 每 500ms 在 ioc 线程驱动；
    // 经 lifecycle_mutex_ 与 stop()/start() 串行化）。决策表：
    //   - capture Fatal            -> 返回 Fatal（调用方 stop）；
    //   - 设备错误待处理           -> CaptureManager::restart_on_error
    //     （路由推导目标 + 候选链 + 共享重试预算），成功后清零锁存错误；
    //   - 否则                     -> CaptureManager::tick()（FollowSystem
    //     轮询系统默认设备变化并跟随，与错误驱动共享预算）；事务成功后
    //     吸收待处理错误标志并返回 Restarted（同一次设备变化只结算一次，
    //     防旧流临终错误引发二次 restart）。
    // 事务期间（Switching）到达的错误事件是旧流滞留错误，由
    // on_capture_event 的 Switching gate 直接丢弃，不进入本决策表。
    // restart 事务（stop/join/start）在本调用内同步完成；期间 packetizer
    // 无生产者，client 感知为一次普通网络抖动（JB 饥饿路径吸收）。
    CaptureServiceAction service_capture_switching() noexcept;

    // 一次性聚合诊断快照（字段契约见 aqua/diagnostics/server_diagnostics_snapshot.h）。
    // CLI 日志与 C API / GUI 前端共用；各字段为原子近似读值，任意线程可调用。
    [[nodiscard]] aqua::diagnostics::ServerDiagnosticsSnapshot take_diagnostics_snapshot() const noexcept;

private:
    struct ReapState;

    void on_capture_block(const audio::AudioBlock& block) noexcept;
    // CaptureTimeline 的 sink：把一帧（真实或静音填充）写进环或交接队列。
    // 供采集回调与"生产者空档"收尾共用（后者由 close_stream 合成半帧静音）。
    void deliver_timeline_frame(const audio::AudioFrame& frame,
        std::uint64_t block_qpc_ns) noexcept;
    void on_capture_event(const audio::AudioStreamEvent& event) noexcept;
    // 时间线状态（Quiescent / Resumed）从 backend 实时线程到达：只允许原子写，
    // 不得记录日志/加锁/分配（RT 契约）。
    void on_capture_state(const audio::AudioCaptureStateEvent& event) noexcept;
    static void schedule_reap(const std::shared_ptr<ReapState>& reap,
        const std::weak_ptr<ServerRuntime>& weak_self,
        std::chrono::milliseconds interval, std::chrono::milliseconds timeout);
    void check_udp_receive_health(ReapState& reap, std::chrono::milliseconds interval) const;
    void stop_locked() noexcept;
    bool enter_starting() noexcept;
    bool enter_stopping() noexcept;
    void enter_stopped() noexcept;

    ServerRuntimeConfig config_;
    asio::io_context& ioc_;
    std::unique_ptr<audio::AudioDeviceManager> device_mgr_;
    // capture 生命周期管理边界（capture_switching_design.md §3）：设备故障 /
    // 默认设备变化时按候选链重建采集端点，会话与时间线不受影响。
    // start() 内创建（晚于 device_mgr_）；stop_locked 停止。
    std::unique_ptr<audio::CaptureManager> capture_manager_;
    // Capture device is resolved exactly once during construction, but ONLY for
    // format probing (packetizer/queue geometry must be fixed before start).
    // The runtime capture route derives from config.capture (FollowSystem /
    // PreferredDevice); restart re-resolves devices per candidate.
    // NOTE: must be declared before effective_format_ — resolve_effective_format reads
    // effective_capture_device_ during construction (members initialize in declaration order).
    std::optional<audio::AudioDeviceId> effective_capture_device_;
    // **设备格式**（采集后端实际给的）与会话格式是两个概念（V4 §7）：
    //   capture_format_   = 设备/混音格式，采集块的数据就是这个几何；
    //   effective_format_ = 会话格式，编码器与 packetizer 认它；Opus 会话固定 48 kHz。
    // 两者采样率不同时由 resampler_ 在采集回调里转换（P4）。
    audio::AudioFormat capture_format_;
    audio::AudioFormat effective_format_;
    std::unique_ptr<audio::SampleRateConverter> resampler_;
    // 转换的输出暂存（只在采集线程用）：一帧最多多少字节由会话格式 × 块帧数决定，
    // 块是变长的，所以按"最大块 + 换算余量"预留。
    std::vector<std::byte> resample_scratch_;
    double resample_latency_ms_ = 0.0;
    // 转换器"只吃了一部分输入"的累计丢弃帧数 + 首次告警计数（其余保持静默，
    // 避免每块都刷日志）。正常应为 0；不为 0 就说明输出 scratch 跟不上块大小。
    std::atomic<std::uint64_t> resample_short_consumed_ { 0 };
    mutable std::atomic<std::uint64_t> resample_warn_count_ { 0 };
    std::uint32_t effective_frame_count_ = 0;
    std::uint32_t effective_audio_queue_capacity_slots_ = 0;
    // RTP 发送流身份（每 run 一组，构造期随机）：ssrc 供 client 钉住流身份；
    // timestamp_offset 为首帧时间戳随机偏移（RFC 3550）。dispatcher 在
    // start() 前经 set_rtp_params 一次性接走（线程创建即屏障）。
    std::uint32_t rtp_ssrc_ = 0;
    std::uint32_t rtp_timestamp_offset_ = 0;
    std::shared_ptr<session::SessionManager> sessions_;
    net::UdpServer udp_;
    audio::CaptureTimeline timeline_;
    audio::AudioFrameQueue frame_queue_;
    // 块环数据源（服务端唯一路径）。optional：容量依赖 start 时才定稿的
    // effective_format_。
    std::optional<audio::AudioBlockRing> block_ring_;
    AudioNetworkDispatcher dispatcher_;
    std::unique_ptr<net::ControlServer> control_;
    // 按客户端编码的流表（V4 P3）。control_ 持有指向它的裸指针，所以它必须比
    // control_ 活得久：两者都是本对象的成员，析构顺序由这里控制。
    std::optional<net::StreamTable> stream_table_;
    std::jthread control_thread_;
    struct ReapState {
        using Strand = asio::strand<asio::io_context::executor_type>;
        explicit ReapState(asio::io_context& ioc)
            : strand(asio::make_strand(ioc))
            , timer(std::make_shared<asio::steady_timer>(strand))
        {
        }
        Strand strand;
        std::shared_ptr<asio::steady_timer> timer;
        // UDP 收包健康观测（仅 reap strand 访问，无需原子）：**逐族**记录心跳计数与
        // 静默拍数。合计口径做不到"v4 在跳、v6 死了"这件事——而那正是双栈下最可能的
        // 故障形状（客户端族不被服务 / 该族被防火墙挡住），所以闸门必须是逐族的（INV-6）。
        // index: 0 = v4, 1 = v6, 2 = 族未定的 pending session 桶（Connect 期 peer 族
        // 解析失败的 fail-open 路径；只有这个桶能覆盖这种 session）。
        std::array<std::uint64_t, 3> last_heartbeat { };
        std::array<std::uint32_t, 3> silent_ticks { };
    };
    std::shared_ptr<ReapState> reap_state_;
    mutable std::mutex lifecycle_mutex_;
    std::atomic<RuntimeState> state_ { RuntimeState::Created };
    std::atomic<audio::AudioError> last_audio_error_ { audio::AudioError::None };
    // 采集→网络缓冲的深度峰值，两个口径（reap strand 写，快照线程读）：
    //   - lifetime：进程运行期见过的最大深度（单调，不重置）
    //   - window：最近一个 reap 周期（200ms）内见到的最大深度
    // 为什么两个都要：终身峰值在长跑的 server 上是"历史"（启动瞬间的突发会把它钉
    // 在那里，此后永远不变），而"最近 200ms 最深到几"才是当下的健康读数。
    // 重置发生在 reap strand（固定 200ms 周期，与谁读快照无关）——若放在快照里做，
    // 多个读取者会瓜分区间，读到的值取决于谁先读。
    std::atomic<std::uint32_t> queue_lifetime_peak_slots_ { 0 };
    std::atomic<std::uint32_t> queue_window_peak_slots_ { 0 };
    // capture 设备错误待处理标志（capture_switching_design.md §6 路径 1）：
    // on_capture_event（backend event 线程）只置位，restart 事务由
    // service_capture_switching（control tick，ioc 线程）执行——stop/join/start
    // 不得在回调线程执行。
    std::atomic<bool> capture_device_error_pending_ { false };
    // capture 时间线状态（backend 实时线程写，快照/控制面读）：Quiescent 是
    // "源没有数据"的事实，不是错误；last gap 是最近一次恢复时的时间线欠账。
    std::atomic<bool> capture_quiescent_ { false };
    std::atomic<std::uint64_t> capture_last_gap_frames_ { 0 };
    // 控制线程的边沿日志状态（service_capture_switching 使用；RT 线程不碰）。
    bool capture_quiescent_logged_ = false;
};

} // namespace aqua::runtime

#endif // AQUA_RUNTIME_SERVER_RUNTIME_H
