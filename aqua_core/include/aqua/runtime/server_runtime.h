#ifndef AQUA_RUNTIME_SERVER_RUNTIME_H
#define AQUA_RUNTIME_SERVER_RUNTIME_H

#include "aqua/audio/audio_error.h"
#include "aqua/audio/audio_format.h"
#include "aqua/audio/capture/audio_capture.h"
#include "aqua/audio/capture/audio_capture_config.h"
#include "aqua/audio/capture/capture_manager.h"
#include "aqua/audio/capture/capture_timeline.h"
#include "aqua/audio/devices/audio_device_manager.h"
#include "aqua/audio/format/pcm_format_converter.h"
#include "aqua/audio/capture/sample_rate_converter.h"
#include "aqua/audio/buffer/audio_block_ring.h"
#include "aqua/runtime/server_diagnostics_snapshot.h"
#include "aqua/config/control_config.h"
#include "aqua/net/control/control_server.h"
#include "aqua/net/control/stream_table.h"
#include "aqua/config/network_config.h"
#include "aqua/net/udp/packet_duration.h"
#include "aqua/net/udp/udp_server.h"
#include "aqua/runtime/audio_network_dispatcher.h"
#include "aqua/runtime/runtime_state.h"
#include "aqua/runtime/server_runtime_config.h"
#include "aqua/session/session_manager.h"

#include <utility>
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
#include <string>
#include <thread>
#include <vector>

namespace aqua::runtime {

// 音频格式在构造时一次性解析（config.format 优先，否则用后端默认格式），
// 会话内不可变（Format immutable）。采集设备运行期可切换：设备故障/默认
// 设备变化由 CaptureManager 按候选链重建采集端点（doc/devices_and_switching.md §5.3），
// 会话格式、packetizer 与时间线不受影响。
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

    // 最近一次 start() 失败的人类可读原因（成功启动时清空）。与 ClientRuntime
    // 同形：GUI/C API 用它把"启动失败（详见运行日志）"换成可行动的一句话。
    [[nodiscard]] std::string last_start_error() const noexcept
    {
        try {
            std::lock_guard lock(lifecycle_mutex_);
            return start_error_;
        } catch (...) {
            return { };
        }
    }

    [[nodiscard]] std::size_t session_count() const noexcept { return sessions_ ? sessions_->session_count() : 0; }
    [[nodiscard]] RuntimeState state() const noexcept
    {
        return state_.load(std::memory_order_acquire);
    }
    // 当前音频错误（错误通道，不属于诊断快照）：None = 当前无未恢复错误。
    // 值语义与 ClientRuntime 完全一致：成功的恢复事务清零，RetryPending 不清零。
    [[nodiscard]] audio::AudioError last_audio_error() const noexcept
    {
        return static_cast<audio::AudioError>(
            audio_error_state_.load(std::memory_order_acquire) & kAudioErrorMask);
    }
    // 错误事件纪元：值每次变化（置新值 / 清零）递增；同值重复不递增。
    // 轮询方以 epoch 变化检测事件，配合 last_audio_error() 读当前值——
    // 同时能看到"新错误"和"已恢复"（epoch 变 + None）。
    [[nodiscard]] std::uint64_t audio_error_epoch() const noexcept
    {
        return audio_error_state_.load(std::memory_order_acquire) >> kAudioErrorEpochShift;
    }

    // 运行期非用户停止的原因。只用于 UI 短文案；不改变生命周期。
    // 与 ClientRuntime::TerminalReason 同形（值域按服务端成因填）。
    enum class TerminalReason : std::uint8_t {
        None = 0,
        CaptureEventError, // 后端内部错误 -> Degraded
        CaptureFatal, // 候选链耗尽 / 重试预算超限 -> Fatal
    };
    [[nodiscard]] TerminalReason last_terminal_reason() const noexcept
    {
        return terminal_reason_.load(std::memory_order_acquire);
    }
    // UI 短文案；None 返回空串。
    [[nodiscard]] const char* last_terminal_error() const noexcept;
    [[nodiscard]] std::uint64_t frames_encoded() const noexcept { return dispatcher_.frames_encoded(); }
    [[nodiscard]] std::uint64_t frames_broadcast() const noexcept { return dispatcher_.frames_broadcast(); }
    // 数据面**绑定成功**的族（语义与 `UdpServer::served_families()` 一致：`bind()` 是唯一
    // 写入者、`stop()` 不清除）。运行期读它等价于"正在服务的族"；但**停机后不要**拿它当
    // "当前还在服务"用。未服务的族在这里为 false，对应的通告槽也会是空的（客户端据此硬失败，
    // 服务端在 Connect 期直接拒绝）。
    [[nodiscard]] net::FamilySet udp_served_families() const noexcept { return udp_.served_families(); }
    [[nodiscard]] std::uint16_t udp_port() const noexcept
    {
        return udp_.local_endpoint().port();
    }
    [[nodiscard]] session::SessionManager::Stats session_stats() const noexcept { return sessions_->stats(); }
    // 存活 session 的一致性快照（GUI 的连接列表 / 排障用；冷路径，别在 RT 线程调）。
    [[nodiscard]] std::vector<session::SessionManager::SessionInfo> sessions_snapshot() const;
    // 按 stream_id 读取控制面实际协商出的流条目（GUI 冷路径）。0、尚未启动或
    // 已释放的流返回 nullopt；调用方据此显示“-”，不得用会话默认格式补猜。
    [[nodiscard]] std::optional<net::StreamEntry> stream_snapshot(std::uint32_t stream_id) const;
    [[nodiscard]] audio::AudioCaptureStats capture_stats() const noexcept
    {
        return capture_manager_ ? capture_manager_->stats() : audio::AudioCaptureStats { };
    }
    [[nodiscard]] const audio::AudioFormat& audio_format() const noexcept { return effective_format_; }
    [[nodiscard]] std::uint32_t packet_frames() const noexcept { return effective_packet_frames_; }

    [[nodiscard]] bool capture_running() const noexcept
    {
        return capture_manager_ != nullptr && capture_manager_->is_running();
    }

    // capture 切换决策的执行结果（doc/devices_and_switching.md §5.3 决策表）。
    enum class CaptureServiceAction : std::uint8_t {
        None, // 无事发生（无待处理错误、默认设备未变化）
        Restarted, // 执行了 restart 事务且成功（Running）
        Fatal, // capture 链耗尽 / 重试预算超限：调用方应 stop() 终止会话
    };

    // capture 切换服务（由 CLI 专用 control 线程每 500ms 驱动，不在网络 ioc 上
    // ——同步 WASAPI 枚举/设备事务不得卡停发送泵与心跳 ACK；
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

    // 一拍控制事务 + 终态裁决（对称 ClientRuntime::poll_control）：
    // 先跑 service_capture_switching()，再判 Degraded / capture Fatal。
    // 裁决只给结论，不执行 stop——各前端停自己的 io_context 并退出。
    enum class ControlPoll : std::uint8_t {
        Continue = 0,
        StopDegraded,
        StopFatal,
    };
    ControlPoll poll_control() noexcept;

    // 一次性聚合诊断快照（字段契约见 aqua/runtime/server_diagnostics_snapshot.h）。
    // CLI 日志与 C API / GUI 前端共用；各字段为原子近似读值，任意线程可调用。
    [[nodiscard]] aqua::diagnostics::ServerDiagnosticsSnapshot take_diagnostics_snapshot() const noexcept;

private:
    friend class ServerRuntimeTestAccess;

    struct ReapState;

    // 错误通道维护：置位新错误 / 恢复清零，值变化时递增纪元（见 audio_error_state_）。
    void latch_audio_error(audio::AudioError error) noexcept;
    void clear_audio_error() noexcept;
    void on_capture_block(const audio::AudioBlock& block) noexcept;
    void record_resample_progress(std::span<const std::byte> input,
        std::size_t input_frame_bytes, audio::SampleRateConverter::Progress progress) noexcept;
    void on_capture_event(const audio::AudioStreamEvent& event) noexcept;
    // 时间线状态（Quiescent / Resumed）从 backend 实时线程到达：只允许原子写，
    // 不得记录日志/加锁/分配（RT 契约）。
    void on_capture_state(const audio::AudioCaptureStateEvent& event) noexcept;
    static void schedule_reap(const std::shared_ptr<ReapState>& reap,
        const std::weak_ptr<ServerRuntime>& weak_self,
        std::chrono::milliseconds interval, std::chrono::milliseconds timeout);
    void check_udp_receive_health(ReapState& reap, std::chrono::milliseconds interval) const;
    // start() 的本体（持 lifecycle_mutex_）。public 的 start() 只负责把异常
    // 收口成"返回 false + 回 Stopped"——启动路径上有多处可能抛的分配，异常
    // 穿透会让对象停在 Starting（见 server_runtime.cpp 的 start 包装）。
    bool start_impl();
    void stop_locked() noexcept;
    bool enter_starting() noexcept;
    bool enter_stopping() noexcept;
    void enter_stopped() noexcept;

    ServerRuntimeConfig config_;
    asio::io_context& ioc_;
    std::unique_ptr<audio::AudioDeviceManager> device_mgr_;
    // capture 生命周期管理边界（doc/devices_and_switching.md §5.3）：设备故障 /
    // 默认设备变化时按候选链重建采集端点，会话与时间线不受影响。
    // start() 内创建（晚于 device_mgr_）；stop_locked 停止。
    std::unique_ptr<audio::CaptureManager> capture_manager_;
    // 音频后端事件回调不能取 lifecycle_mutex_：回调线程可能正阻塞在
    // pw_thread_loop_lock()/event join 的 stop 路径上，锁序反转会死锁。
    // 事件回调只通过该原子指针读取 manager->state()；指针在 capture start 前
    // 发布、stop 完成后清空，manager 生命周期由 start/stop 串行化保证。
    std::atomic<audio::CaptureManager*> capture_manager_events_ { nullptr };
    // TEST ONLY：由 tests/support/runtime_test_access.h 在 start() 前注入，move 进 capture_manager_ 后为空。
    std::unique_ptr<audio::CaptureManager> test_capture_;
    // Capture device is resolved exactly once during construction, but ONLY for
    // format probing (packetizer/queue geometry must be fixed before start).
    // The runtime capture route derives from config.capture (FollowSystem /
    // PreferredDevice); restart re-resolves devices per candidate.
    // NOTE: must be declared before effective_format_ — resolve_effective_format reads
    // effective_capture_device_ during construction (members initialize in declaration order).
    std::optional<audio::AudioDeviceId> effective_capture_device_;
    // **设备格式**（采集后端实际给的）与会话格式是两个概念：
    //   capture_format_   = 设备/混音格式，采集块的数据就是这个几何；
    //   effective_format_ = 会话格式，编码器与 packetizer 认它；Opus 会话固定 48 kHz、
    //                       编码为 s16/f32。
    // 两者采样率/编码不同时由 resampler_/pcm_format_converter_ 在采集回调里转换。
    audio::AudioFormat capture_format_;
    audio::AudioFormat effective_format_;
    // Opus 会话需要 s16/f32 输入：原生采集编码不是 s16/f32 时先做位深归一化，
    // 再交给 resampler_（若采样率也不同）。两者都在采集 RT 上无分配运行。
    std::unique_ptr<audio::PcmFormatConverter> pcm_format_converter_;
    std::vector<std::byte> format_convert_scratch_;
    std::unique_ptr<audio::SampleRateConverter> resampler_;
    // 转换的输出暂存（只在采集线程用）：一帧最多多少字节由会话格式 × 块帧数决定，
    // 块是变长的，所以按"最大块 + 换算余量"预留。
    std::vector<std::byte> resample_scratch_;
    double resample_latency_ms_ = 0.0;
    // 转换器"只吃了一部分输入"的累计丢弃帧数；正常应为 0，不为 0 就说明
    // 输出 scratch 跟不上块大小。RT 只做原子计数，告警由控制线程节流。
    std::atomic<std::uint64_t> resample_short_consumed_ { 0 };
    std::uint64_t resample_warned_frames_ = 0;
    std::chrono::steady_clock::time_point last_resample_warn_at_ { };
    std::uint32_t effective_packet_frames_ = 0;
    std::string disabled_codec_detail_;
    // RTP 发送流身份（每 run 一组，构造期随机）：ssrc 供 client 钉住流身份
    // （流表种子也用它）；timestamp_offset 为首帧时间戳随机偏移（RFC 3550），
    // dispatcher 在 start() 前经 set_rtp_timestamp_offset 一次性接走。
    std::uint32_t rtp_ssrc_ = 0;
    std::uint32_t rtp_timestamp_offset_ = 0;
    std::shared_ptr<session::SessionManager> sessions_;
    net::UdpServer udp_;
    audio::CaptureTimeline timeline_;
    // 共享 PCM 块环：服务端唯一媒体分发路径（单流/多流都由它供数）。
    // optional：容量依赖 start 时才定稿的 effective_format_。
    std::optional<audio::AudioBlockRing> block_ring_;
    // 按客户端编码的流表。dispatcher_/control_ 持有指向它的裸指针，所以它必须比
    // 两者活得久：声明在 dispatcher_/control_ **之前**，逆序析构时它后析构（原声明在
    // 两者之后，析构顺序与"必须活得久"的注释相反，是潜在 UAF 陷阱）。block_ring_ 同理在前。
    std::optional<net::StreamTable> stream_table_;
    AudioNetworkDispatcher dispatcher_;
    std::unique_ptr<net::ControlServer> control_;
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
    // 错误通道：低 8 位 error、高位 epoch（与 ClientRuntime 同一口径，单次 CAS 发布，
    // 轮询方一次读取即可得到"新错误 + 新纪元"，不会读到新错误配旧 epoch）。
    std::atomic<std::uint64_t> audio_error_state_ { 0 };
    static constexpr int kAudioErrorEpochShift = 8;
    static constexpr std::uint64_t kAudioErrorMask = 0xFFu;
    // 避免静默截断成另一个错误码（C API 的 aqua_audio_error_name 也会跟着错）。
    static_assert(static_cast<std::uint64_t>(std::to_underlying(audio::AudioError::BackendFailed))
            <= kAudioErrorMask,
        "AudioError 值必须 <= kAudioErrorMask（低 8 位），否则 epoch 打包会静默截断");
    // 终态原因（poll_control 写，UI 轮询读）。
    std::atomic<TerminalReason> terminal_reason_ { TerminalReason::None };
    // start() 失败原因（lifecycle_mutex_ 守护；成功启动时清空）。
    std::string start_error_;
    // capture 设备错误待处理标志（doc/devices_and_switching.md §5.3 路径 1）：
    // on_capture_event（backend event 线程）只置位，restart 事务由
    // service_capture_switching（CLI 专用 control 线程）执行——stop/join/start
    // 不得在回调线程执行。
    std::atomic<bool> capture_device_error_pending_ { false };
    // 控制线程私有：死流首拍只建立握手，给当前 generation 的错误事件一个
    // supervision tick 投递窗口；第二拍仍无错误才走 silent-death restart。
    bool capture_silent_death_pending_ = false;
    // capture 时间线状态（backend 实时线程写，快照/控制面读）：Quiescent 是
    // "源没有数据"的事实，不是错误；last gap 是最近一次恢复时的时间线欠账。
    std::atomic<bool> capture_quiescent_ { false };
    std::atomic<std::uint64_t> capture_last_gap_frames_ { 0 };
    // 控制线程的边沿日志状态（service_capture_switching 使用；RT 线程不碰）。
    bool capture_quiescent_logged_ = false;
    // 块龄的连续性基准（只在采集 RT 线程读写）：静默/停采后的首个真实块
    // 经常带着很旧的 QPC（WASAPI 唤醒时先吐出停采前的 packet），它不是
    // "采集块 → 写环"的正常耗时，不能进入块龄均值。
    std::uint64_t last_real_block_enqueue_ns_ = 0;
};

} // namespace aqua::runtime

#endif // AQUA_RUNTIME_SERVER_RUNTIME_H
