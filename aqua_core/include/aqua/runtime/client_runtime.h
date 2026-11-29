#ifndef AQUA_RUNTIME_CLIENT_RUNTIME_H
#define AQUA_RUNTIME_CLIENT_RUNTIME_H

// ClientRuntime：client 侧的统领（唯一入口）。
//
// 生命周期是一次性的：Created -> Starting -> Running/Degraded -> Stopping -> Stopped。
// start() / stop() 内部串行化；stop() 可安全地从其它控制线程并发调用，
// 但会等待当前 start() 完成后再执行 teardown。

#include "aqua/audio/audio_error.h"
#include "aqua/audio/audio_format.h"
#include "aqua/diagnostics/lead_trend.h"
#include "aqua/audio/playback/playout/jitter_estimator.h"
#include "aqua/audio/playback/playout/source_clock_tracker.h"
#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/devices/audio_device_manager.h"
#include "aqua/audio/playback/playback_format_stage.h"
#include "aqua/audio/playback/playback_manager.h"
#include "aqua/audio/playback/playout/playout_store_stage.h"
#include "aqua/diagnostics/client_diagnostics_snapshot.h"
#include "aqua/logger/logger.h"
#include "aqua/net/control/control_client.h"
#include "aqua/net/udp/udp_client.h"
#include "aqua/audio/playback/playout/playout_controller.h"
#include "aqua/runtime/client_runtime_config.h"
#include "aqua/runtime/gating/device_event_window.h"
#include "aqua/runtime/gating/push_gate.h"
#include "aqua/runtime/gating/receive_lifetime_gate.h"
#include "aqua/runtime/gating/resync_quiescence.h"
#include "aqua/runtime/runtime_state.h"

#include <array>
#include <asio.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace aqua::runtime {

class ClientRuntime final {
public:
    ClientRuntime(asio::io_context& ioc, const ClientRuntimeConfig& config);
    ~ClientRuntime();

    ClientRuntime(const ClientRuntime&) = delete;
    ClientRuntime& operator=(const ClientRuntime&) = delete;

    bool start();
    void stop() noexcept;

    // 最近一次 start() 失败的人类可读原因（成功启动时清空）。GUI/C API 用它把
    // "连接失败（详见运行日志）"换成可行动的一句话；具体英文诊断仍在日志里。
    [[nodiscard]] std::string last_start_error() const noexcept
    {
        try {
            std::lock_guard lock(lifecycle_mutex_);
            return start_error_;
        } catch (...) {
            return { };
        }
    }

    // 运行期非用户断开的原因。只用于 UI 短文案；不改变生命周期。
    enum class TerminalReason : std::uint8_t {
        None = 0,
        ControlSessionGone,
        ControlTransportDead,
        HeartbeatFailed,
        PlaybackFatal,
    };

    [[nodiscard]] TerminalReason last_terminal_reason() const noexcept
    {
        return terminal_reason_.load(std::memory_order_acquire);
    }

    // UI 短文案（C API / ImGui 共用）；None 返回空串。
    [[nodiscard]] const char* last_terminal_error() const noexcept;

    [[nodiscard]] RuntimeState state() const noexcept
    {
        return state_.load(std::memory_order_acquire);
    }
    // 当前音频错误（错误通道，不属于诊断快照）：None = 当前无未恢复错误。
    // 成功的恢复事务（restart_on_error / set_playback_device 落定成功）会
    // 清零——值语义是"正在发生"，不是"曾经发生"的锁存残值。RetryPending
    // （回滚重试挂起，tick 驱动）不算成功，不清零。
    [[nodiscard]] audio::AudioError last_audio_error() const noexcept
    {
        return static_cast<audio::AudioError>(
            audio_error_state_.load(std::memory_order_acquire) & kAudioErrorMask);
    }
    // 音频错误事件纪元：last_audio_error 每次变化（置位新值 / 恢复清零）
    // 递增。轮询方以 epoch 变化检测错误事件，配合 last_audio_error() 读
    // 当前值——既能看到新错误，也能看到"已恢复"（epoch 变 + None）。
    [[nodiscard]] std::uint64_t audio_error_epoch() const noexcept
    {
        return audio_error_state_.load(std::memory_order_acquire) >> kAudioErrorEpochShift;
    }
    // 锁内按值拷贝：start() 在 lifecycle_mutex_ 下写，C API/JNI 轮询线程可
    // 在 start() 阻塞于控制面握手时并发读；返回引用会造成 std::string 撕裂。
    // take_diagnostics_snapshot() 同样持锁，此处对称处理。
    [[nodiscard]] net::ConnectResult connect_result() const noexcept
    {
        try {
            std::lock_guard lock(lifecycle_mutex_);
            return connect_result_;
        } catch (...) {
            return net::ConnectResult { };
        }
    }
    // 实际生效的连续速率控制（格式不支持 s24/s32/u8 时可能为 false）。
    [[nodiscard]] bool rate_control_active() const noexcept
    {
        return rate_control_active_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t heartbeat_ack_count() const noexcept { return udp_.heartbeat_ack_count(); }
    [[nodiscard]] bool udp_heartbeat_failed() const noexcept { return udp_.heartbeat_failed(); }
    [[nodiscard]] std::uint64_t udp_audio_frames_accepted() const noexcept { return udp_.audio_frames_accepted(); }
    // 当前学到的 UDP peer endpoint（HeartbeatAck 实际来源，建连时确定）；尚未学到返回 nullopt。
    [[nodiscard]] std::optional<asio::ip::udp::endpoint> learned_peer_endpoint() const noexcept { return udp_.learned_peer_endpoint(); }
    [[nodiscard]] std::uint64_t playback_pull_calls() const noexcept;
    [[nodiscard]] std::uint64_t playback_pull_frames() const noexcept;
    [[nodiscard]] std::uint64_t playback_pull_silence_frames() const noexcept;

    [[nodiscard]] bool playback_running() const noexcept
    {
        return playback_ != nullptr && playback_->is_running();
    }

    // 本地播放生命的平行状态维度（doc/devices_and_switching.md §5.5）。
    [[nodiscard]] audio::PlaybackState playback_state() const noexcept
    {
        return playback_ != nullptr ? playback_->state() : audio::PlaybackState::Inactive;
    }

    // 错误驱动的播放恢复：由 on_playback_event 置设备错误标志 + wake_control()
    // 即时唤醒控制线程，在 poll_control 内执行（supervision tick 每 500ms 轮询
    // 兜底——两者都消费同一设备错误标志，双检查保证只执行一次）。观察标志并
    // 执行 PlaybackManager 的 restart_on_error 事务（路由模式推导目标 +
    // fallback 链 + 重试上限；doc/devices_and_switching.md §5.4/§6.3）。事务在
    // **控制线程**就地执行（不再 post 到网络 ioc；stop+start，JB 不清空
    // = 结转），收包/心跳不受设备事务阻塞。链耗尽 → PlaybackState=Fatal，
    // supervision 随后按 Fatal 终止整个 runtime。链耗尽但可回滚重试 →
    // RetryPending（tick pacing）：本方法不 sleep、不清错误，重试由
    // PlaybackManager::tick（service_default_device_follow，同一把
    // lifecycle_mutex_ 串行）分次驱动到 RolledBack/Fatal。
    // 线程安全（内部 lifecycle_mutex_）；非 Running 状态为 no-op。
    void service_playback_recovery() noexcept;

    // Resync 编排（generation/SSRC 变化），在
    // **控制线程**就地执行（poll_control 每 tick 驱动 ResyncQuiescence 状态机，
    // 不再 post 到 ioc——目标态：流/设备事务全部离开网络 ioc）。协议：
    // 检测到 resync_pending → gate=Quiescing → 向 recv strand
    // 投递 drain 确认（strand FIFO 排空在途 push handler 后置 Quiesced +
    // wake_control 即时推进）→ 下一 tick 见 Quiesced 执行 playback_->stop()
    // （join RT pull）→ service_resync()（reset+Prebuffer）→ estimator per-stream
    // reset → restart() → gate=Running。push 静止由 PushGate 保证（三个 tap
    // 见非 Running 即跳过），替代旧"单 ioc.run() 串行"假设。超时（2s 未
    // Quiesced）→ gate 还原 Running + 保留 pending 下 tick 重试（不半活）。
    // stop 另由 ReceiveLifetimeGate 永久拦截，不受 gate 还原 Running 影响。
    // 控制线程与网络 ioc 分离；drain 确认仍投递到 recv strand，由 wake_control 即时推进。
    void service_playback_resync() noexcept;

    // 系统默认设备变化跟随（FollowSystem 模式）：由 supervision tick 每
    // 500ms 调用（与 service_playback_recovery 同控制线程串行）。设备轮询与
    // 切换决策在 PlaybackManager::tick()（它持 AudioDeviceManager 引用）；
    // 本方法只做生命周期门禁 + lifecycle_mutex_ 串行化后转发。
    // Android 的 default_device 返回空 id（合成条目），PlaybackManager::tick
    // 在 Android 上为 no-op——Android 的设备跟随由推送模型驱动
    // （notify_devices_changed，doc/devices_and_switching.md §6.1）。
    void service_default_device_follow() noexcept;

    // 监督轮询单实现（CLI / C API 的专用控制 jthread 与 GUI tick 共用，
    // 逐行同构的重复逻辑收敛于此）：依次执行错误驱动恢复 + resync 检查 +
    // 默认设备跟随 + 到期设备快照决策，然后给出终态裁决。Continue = 无事；
    // StopDegraded = 网络/控制面死亡；StopFatal = 播放链耗尽。
    // 本函数只裁决不 stop（各前端停自己的 io_context）。
    enum class ControlPoll : std::uint8_t { Continue = 0,
        StopDegraded,
        StopFatal };
    ControlPoll poll_control() noexcept;

    // ---- 控制线程唤醒（设备事务离开网络 ioc 的即时性保障）----
    // 设备错误回调 / 设备快照通知运行在 backend/平台线程，只置标志并经
    // wake_control() 唤醒；真正的设备事务由控制线程在 poll_control 内执行。
    // 控制循环用 wait_control_wake(分片≤50ms) 替代纯 sleep：周期 500ms tick
    // 节奏不变，设备事件立即到达（恢复延迟不回退到等 tick），stop 请求至多
    // 晚一个分片被观察到。唤醒派发经 callback_gate_（析构 detach），残留
    // 通知不触碰已销毁的 runtime；控制线程在 runtime 析构前 join（jthread
    // 声明顺序），不存在存活的等待者。
    void wake_control() noexcept;
    // true = 被事件唤醒（标志已消费）；false = 超时（周期 tick 到期）。
    [[nodiscard]] bool wait_control_wake(std::chrono::milliseconds timeout) noexcept;

    // 设备集合变化推送入口（平台推送模型；Android AudioManager 回调经
    // C API 转发）。present_ids = 当前可选输出设备 id 全集（后端词汇，
    // 如 "android:N"）。任意线程可调用：内部只记录快照 + 1s 合并窗口
    // deadline（DeviceEventMergeWindow，最新快照胜出）并唤醒控制线程，
    // 到期决策在 poll_control → PlaybackManager::on_devices_changed
    // （跟随 / eager 回退 / PreferredDevice 自动切回）；调用方不做任何
    // 路由决策。未连接 / 非 Running 时决策为 no-op（快照仍记录为基线）。
    void notify_devices_changed(std::vector<audio::AudioDeviceId> present_ids) noexcept;

    // 显式切换播放设备（用户选择；nullopt = 跟随系统）。
    // 代理 PlaybackManager::set_playback_device（完整候选链 + 回滚），
    // 经 lifecycle_mutex_ 串行化；仅 Running 状态接受。
    // 返回切换结果；NotRunning = 未连接或状态非法。
    std::expected<audio::SwitchResult, audio::AudioError>
    set_playback_device(std::optional<audio::AudioDeviceId> target) noexcept;

    // 一次性聚合诊断快照（字段契约见 aqua/diagnostics/client_diagnostics_snapshot.h）。
    // CLI 日志与 C API / GUI 前端共用；各字段为原子近似读值，任意线程可调用。
    [[nodiscard]] aqua::diagnostics::ClientDiagnosticsSnapshot take_diagnostics_snapshot() const noexcept;

    // teardown 专用：stop 后等待 receive strand 上先于 barrier 入队的 close 任务。
    // io_context 必须仍在运行；未启动/调度失败返回 false。
    bool drain_receive_strand(std::chrono::milliseconds timeout);

    // ---- TEST ONLY ----
    // ClientRuntime 级合成 resync e2e 回归的注入缝：start() 前注入携带
    // mock backend 的 PlaybackManager，则跳过真实 create_device_manager()
    // （device_mgr_ 保持 nullptr → 无 WASAPI 端点查询，测试不依赖声卡；
    // setup_playback / PlaybackManager::tick 均有 null 守护）。生产路径
    // 不设置此成员，行为逐行不变。仅在 start() 前调用。
    void set_test_playback(std::unique_ptr<audio::PlaybackManager> playback) noexcept;
    // 以下访问器仅供测试在**控制/测试线程**（驱动 start() 与 poll_control()
    // 的同一线程）读取：playout_controller_/source_clock_ 在 start() 成功后创建，
    // runtime 释放所有权后仍可能被残留收包 handler 共享持有；stop 的生命门
    // 屏障排空已过门 tap，返回后不再被更新；push_gate_ 恒存活。weak 访问器
    // 用于验证残留 handler 的共享依赖最终释放，调用方不得用 weak 解引用访问对象。
    [[nodiscard]] audio::PlayoutController* test_playout_controller() noexcept;
    [[nodiscard]] audio::SourceClockTracker* test_source_clock() noexcept;
    [[nodiscard]] std::shared_ptr<PushGate> test_push_gate() noexcept;
    [[nodiscard]] std::weak_ptr<audio::PlayoutController> test_playout_controller_weak() noexcept;
    [[nodiscard]] std::weak_ptr<audio::SourceClockTracker> test_source_clock_weak() noexcept;
    // TEST ONLY：在真实 recv strand 上投递哨兵/阻塞任务，确定性覆盖停止与
    // runtime 析构时已排队的成功收包 handler。任务禁止阻塞超过测试所需时间。
    bool test_post_on_receive_strand(std::function<void()> task);
    // TEST ONLY：arrival observer 已取得 lifetime lease、更新 estimator 前调用。
    // 仅 start() 前配置，用于确定性阻塞 observer 并验证 stop 的排空屏障。
    void set_test_arrival_observer_hook(std::function<void()> hook) noexcept
    {
        test_arrival_observer_hook_ = std::move(hook);
    }
    // TEST ONLY：观察 stop 是否已关闭 receive 生命门。
    [[nodiscard]] bool test_receive_lifetime_allows_receive() const noexcept
    {
        return receive_lifetime_gate_->allows_receive();
    }
    void test_accumulate_playout_age(std::uint64_t age_ns) noexcept
    {
        accumulate_playout_age(age_ns);
    }
    [[nodiscard]] double test_playout_age_p99_ms() const noexcept
    {
        return playout_age_p99_ms();
    }

private:
    struct CallbackGate {
        explicit CallbackGate(ClientRuntime* owner) noexcept
            : owner(owner)
        {
        }

        CallbackGate(const CallbackGate&) = delete;
        CallbackGate& operator=(const CallbackGate&) = delete;

        template <typename Fn>
        void invoke(Fn&& fn) noexcept
        {
            std::lock_guard lock(mutex);
            if (owner != nullptr) {
                try {
                    fn(*owner);
                } catch (const std::exception& e) {
                    log_error_fmt("event=client.callback_failed err=\"{}\"", format_exception_message(e));
                } catch (...) {
                    log_error("event=client.callback_failed");
                }
            }
        }

        void detach() noexcept
        {
            std::lock_guard lock(mutex);
            owner = nullptr;
        }

        std::mutex mutex;
        ClientRuntime* owner = nullptr;
    };

    std::expected<void, std::string> setup_playback(
        const audio::AudioFormat& format, std::uint32_t frame_count);
    void stop_locked() noexcept;
    std::uint32_t pull_playback(std::span<std::byte> output) noexcept;
    std::uint32_t pull_session_playback(std::span<std::byte> output) noexcept;
    // 几何地板校正：用 pull_playback 观测到的实际 callback 帧数（而非 start
    // 时的请求值——backend 实际周期可能更大，尤其 frames_per_buffer=0 让
    // backend 自选时）重算 floor 并更新 controller。幂等（值未变不更新），
    // 在控制线程调用（start 末尾 + 每次 poll_control），覆盖设备切换事务后
    // callback 几何变化的情况。
    void sync_geometric_floor() noexcept;
    bool enter_starting() noexcept;
    bool enter_stopping() noexcept;
    void enter_stopped() noexcept;
    void on_playback_event(const audio::AudioStreamEvent& event) noexcept;
    void on_network_liveness_failure(std::uint32_t consecutive_misses) noexcept;
    // 控制面死亡（Keepalive 首次非 Ok：传输中断或会话已不在）：
    // 直接 Degraded（supervision 观察到后 stop + 退出），不重试。
    void on_control_plane_dead(net::ControlClient::KeepaliveStatus status) noexcept;
    // 设备事件合并窗口到期后的决策转发（控制线程 poll_control；
    // lifecycle_mutex_ 串行化）。快照由 take_due 在 device_events_ 锁内
    // move 出来后按值传入，本方法不再读共享成员。
    void service_devices_changed(std::vector<audio::AudioDeviceId> present_ids) noexcept;
    // 错误通道维护：置位新错误 / 恢复清零，值变化时递增纪元（见 audio_error_state_）。
    void latch_audio_error(audio::AudioError error) noexcept;
    void clear_audio_error() noexcept;

    ClientRuntimeConfig config_;
    std::unique_ptr<audio::AudioDeviceManager> device_mgr_;
    // 播放管理边界：ClientRuntime -> PlaybackManager -> AudioPlayback
    // （doc/devices_and_switching.md §5.4；PlaybackState 由 manager 维护）。
    std::unique_ptr<audio::PlaybackManager> playback_;
    // TEST ONLY：set_test_playback 注入的 mock PlaybackManager，
    // start() 内 move 进 playback_（一次性）；生产路径恒为空。
    std::unique_ptr<audio::PlaybackManager> test_playback_;
    // Preconfigured session PCM -> endpoint PCM boundary. Identity is direct passthrough;
    // mono -> stereo uses this stage's preallocated per-callback scratch, never a queue.
    audio::PlaybackFormatStage playback_format_stage_;
    audio::AudioFormat playback_endpoint_format_ { };
    std::atomic<std::uint64_t> playback_format_overflow_ { 0 };
    net::ControlClient control_;
    // store 播放路径的取帧/速率/回退全部封装在可单测的组件里。
    audio::StorePlaybackStage store_stage_;
    double packet_ms_ = 0.0;
    // 端到端延迟的客户端侧统计：到达 → 开播的等待时长。
    // RT 线程只做无锁累加（1ms 桶直方图 + 原子计数），诊断线程读取后清零。
    static constexpr std::size_t kAgeBuckets = 128; // 0..126ms 逐毫秒，127 = ≥127ms
    mutable std::atomic<std::uint64_t> age_sum_ns_ { 0 };
    mutable std::atomic<std::uint64_t> age_count_ { 0 };
    mutable std::atomic<std::uint64_t> age_max_ns_ { 0 };
    mutable std::array<std::atomic<std::uint32_t>, kAgeBuckets> age_hist_ { };
    void accumulate_playout_age(std::uint64_t age_ns) noexcept;
    [[nodiscard]] double playout_age_p99_ms() const noexcept;
    // lead 趋势观测器（诊断线程在 take_diagnostics_snapshot 里采样）。
    mutable diagnostics::LeadTrend lead_trend_;
    // 锚定时刻：lead 趋势的预热基准（锚定后 10s 才采样）。
    mutable std::chrono::steady_clock::time_point anchor_at_ { };
    net::UdpClient udp_;
    // 解码边界：UDP receive strand 上把 payload 解成 F 帧 PCM。
    // 只被该 strand 使用，生命周期由 start/stop 串行化。
    std::unique_ptr<audio::MediaDecoder> decoder_;
    // 源时钟观测（push strand 写快照；pull 读 marker_media 做 ratchet）。
    // shared_ptr：三个 tap 按值捕获保活，已通过 lifetime gate 的 in-flight
    // handler 不依赖 runtime 生存。声明在 playout_controller_ 之前 → 析构更晚，
    // 保证 tracker 比 controller 长寿（pull 持裸指针）。
    std::shared_ptr<audio::SourceClockTracker> source_clock_;
    // 唯一持时窗口与播放器（PacketStore + PlayoutController）。
    // shared_ptr：frame/arrival/marker tap 保活已放行的 in-flight handler。
    std::shared_ptr<audio::PlayoutController> playout_controller_;
    // 窗口几何（start 时按会话格式解析一次；容量槽数的唯一成员，诊断与日志都读它）。
    std::uint32_t playout_capacity_slots_ = 0;
    double playout_initial_target_ms_ = 0.0;
    mutable std::atomic<std::uint64_t> psv_missing_ { 0 };
    mutable std::atomic<std::uint64_t> psv_marker_ { 0 };
    mutable std::atomic<std::uint64_t> psv_late_ { 0 };
    mutable std::atomic<std::uint64_t> psv_oow_ { 0 };
    mutable std::atomic<std::uint64_t> psv_plc_ { 0 };
    mutable std::atomic<std::uint64_t> psv_fill_ { 0 };
    mutable std::atomic<std::uint64_t> psv_plc_fail_ { 0 };
    mutable std::atomic<std::uint64_t> psv_decode_fail_ { 0 };
    // 开播跳槽的 info 日志只打一次（诊断线程）。
    mutable bool start_skip_logged_ = false;
    // 重锚抑制/丢弃计数的上次快照（诊断线程）：变化时打一行解释"为什么没重锚"。
    mutable std::uint64_t last_reanchor_suppressed_ = 0;
    mutable std::uint64_t last_reanchor_dropped_ = 0;
    // 网络观测（只观察不驱动 JB）：push strand 经 arrival observer 更新，
    // 诊断线程读 estimates()。shared_ptr 让 observer 回调持有， strand 残留
    // handler 析构后不野（UdpClient State 可能短暂存活）。
    std::shared_ptr<audio::JitterEstimator> estimator_;
    std::uint32_t frame_count_ = 0;
    std::uint32_t frame_bytes_ = 0;
    // 会话采样率（构造期一次）：结构下限要按"10ms 采集块"折算槽数。
    std::uint32_t sample_rate_ = 0;
    net::ConnectResult connect_result_;
    // start() 失败原因（lifecycle_mutex_ 守护；成功启动时清空）。
    std::string start_error_;
    mutable std::mutex lifecycle_mutex_;
    std::atomic<RuntimeState> state_ { RuntimeState::Created };
    std::atomic<TerminalReason> terminal_reason_ { TerminalReason::None };
    // 错误通道与事件纪元打包进同一个 64 位原子：低 8 位 = AudioError，
    // [8..63] = epoch。分开存时轮询方可能读到「新错误 + 旧 epoch」（两步读之间
    // 被另一次 latch/clear 插队），漏掉一次事件播报；打包后一次 CAS 同时发布
    // 两者，任何时刻读到的都是自洽快照。
    std::atomic<std::uint64_t> audio_error_state_ { 0 };
    std::atomic<bool> rate_control_active_ { false };
    static constexpr int kAudioErrorEpochShift = 8;
    static constexpr std::uint64_t kAudioErrorMask = 0xFFu;
    // epoch 打包前提：AudioError 必须塞得进低 8 位。加枚举值超出即编译失败，
    // 避免静默截断成另一个错误码（C API 的 aqua_audio_error_name 也会跟着错）。
    static_assert(static_cast<std::uint64_t>(std::to_underlying(audio::AudioError::BackendFailed))
            <= kAudioErrorMask,
        "AudioError 值必须 <= kAudioErrorMask（低 8 位），否则 epoch 打包会静默截断");
    // 设备事件合并窗口（替代旧 ioc steady_timer）：notify 线程 record，
    // 控制线程 poll_control take_due；跨线程快照/deadline 由其内部 mutex 守护。
    DeviceEventMergeWindow device_events_;
    // ---- 收包生命门（与 resync PushGate 正交）----
    // shared_ptr：frame/arrival/marker 三个回调入口按值捕获；stop_locked 单向关闭，
    // runtime 析构后残留 strand handler 不野，且不会恢复放行。
    std::shared_ptr<ReceiveLifetimeGate> receive_lifetime_gate_
        = std::make_shared<ReceiveLifetimeGate>();
    // TEST ONLY：只由 recv strand 调用；启动前配置，运行期不变。
    std::function<void()> test_arrival_observer_hook_;
    // ---- Resync push 静止门 ----
    // shared_ptr：recv strand 的三个 tap 与 drain 确认任务按值捕获保活，
    // runtime 析构后残留 strand 任务不野。声明先于 resync_quiescence_（构造引用）。
    std::shared_ptr<PushGate> push_gate_ = std::make_shared<PushGate>();
    // 静止协议状态机：仅控制线程（poll_control → service_playback_resync）
    // 与 stop_locked（lifecycle_mutex_ 内取消）访问；gate 原子跨线程共享。
    ResyncQuiescence resync_quiescence_ { push_gate_ };
    // ---- 控制线程唤醒原语----
    // flag 由 control_wake_mutex_ 守护（condvar 谓词要求）；wake 端是
    // backend/平台线程经 callback_gate_ 的短临界区，wait 端是控制线程
    // （分片≤50ms）。不触碰 lifecycle_mutex_，无锁序交叠。
    std::mutex control_wake_mutex_;
    std::condition_variable control_wake_cv_;
    bool control_wake_flag_ = false;
    // 设备类错误标志：backend event 线程置位，控制线程（supervision）
    // 在 service_playback_recovery() 中消费。回调线程不执行 restart
    // （stop/join/start 必须在控制线程，doc/architecture.md §7.3）。
    std::atomic<bool> playback_device_error_pending_ { false };
    // 控制线程私有：backend 已停消费但当前 generation 的错误事件尚未投递时，
    // silent-death 首拍只建立握手；下一拍仍无错误/后端 pending 标志才恢复。
    bool playback_silent_death_pending_ = false;
    // 控制面死亡 latch（ping 线程置位；stop 时跳过必超时的 Disconnect）。
    std::atomic<bool> control_plane_dead_ { false };
    std::atomic<std::uint64_t> playback_pull_calls_ { 0 };
    std::atomic<std::uint64_t> playback_pull_frames_ { 0 };
    std::atomic<std::uint64_t> playback_pull_silence_frames_ { 0 };
    // ---- 几何地板校正（sync_geometric_floor）----
    // RT 线程（pull_playback）写 relaxed，控制线程读：最近一次 playback
    // callback 实际请求的帧数。这是"一次 callback 消耗的包数"的权威口径——
    // AudioStreamInfo::frames_per_burst 在 WASAPI legacy 下恒为 0、AAudio 下
    // 是设备原生 burst，都不能当 callback 帧数用。
    std::atomic<std::uint32_t> last_callback_frames_ { 0 };
    // 已应用到 controller 的几何地板（槽）。start（创建线程）与
    // sync_geometric_floor（控制线程）都会写，诊断快照在 lifecycle_mutex_ 内读
    // ——非原子构成真实数据竞争，改 relaxed 原子（单标量，无顺序依赖）。
    std::atomic<std::uint32_t> applied_geometric_floor_slots_ { 0 };
    std::shared_ptr<CallbackGate> callback_gate_;
    // 测试注入：收到的音频包被丢弃的累计数（0 表示未开启）。
    // shared_ptr：frame handler 按值捕获，已放行的 in-flight handler 不碰 runtime 成员。
    std::shared_ptr<std::atomic<std::uint64_t>> injected_drops_
        = std::make_shared<std::atomic<std::uint64_t>>(0);
    // 万分比 / basis points（0..10000，1 = 0.01%），由 config_.drop_audio_percent 计算；0 = 关闭。
    // 命名沿用实际粒度（不是百万分率 ppm）；注入判据仍是 splitmix32 % 10000。
    std::uint32_t drop_basis_points_ = 0;
};

} // namespace aqua::runtime

#endif // AQUA_RUNTIME_CLIENT_RUNTIME_H
