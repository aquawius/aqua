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
#include "aqua/audio/buffer/jitter_estimator.h"
#include "aqua/audio/playback/source_clock_tracker.h"
#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/devices/audio_device_manager.h"
#include "aqua/audio/playback/audio_playback_config.h"
#include "aqua/audio/playback/playback_format_stage.h"
#include "aqua/audio/playback/playback_manager.h"
#include "aqua/audio/playback/playout_store_stage.h"
#include "aqua/diagnostics/client_diagnostics_snapshot.h"
#include "aqua/logger/logger.h"
#include "aqua/net/control/control_client.h"
#include "aqua/audio/buffer/rate_actuator.h"
#include "aqua/audio/buffer/stream_resampler.h"
#include "aqua/net/control/control_config.h"
#include "aqua/net/udp/udp_client.h"
#include "aqua/net/udp/udp_config.h"
#include "aqua/audio/playback/playout_controller.h"
#include "aqua/runtime/runtime_config.h"
#include "aqua/runtime/runtime_state.h"

#include <asio.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace aqua::runtime {

// 回放设备在 start() 时按 playback.device 起步解析；运行期切换经
// set_playback_device() 走 PlaybackManager 事务链（playback_switching_design.md）。
struct ClientRuntimeConfig {
    // 容量/硬下限的**权威单位是毫秒**（S4-b）：槽不是无量纲的，同一个 3 槽在
    // PCM F=175 是 10.9ms、在 Opus F=480 是 30ms。
    // 下面的 *_slots 字段保留给 C API / 显式覆盖：非 0 时优先，0 = 由 ms 推导。
    double jb_capacity_ms = config::JB_DEFAULT_CAPACITY_MS;
    std::uint32_t jb_capacity_slots = 0;
    std::chrono::milliseconds heartbeat_handshake_interval { aqua::config::HEARTBEAT_HANDSHAKE_INTERVAL };
    audio::AudioPlaybackConfig playback;
    // 自适应 target（默认开）：开 = 起步取 max(min_target, 几何地板 + 1)，
    // 之后按尾部/stall 观测慢调（5s 一次评估）；关 = 固定 4 槽起步且不跟随抖动。
    // 连接属性（播放窗口构造时确定），运行期不可切换。
    bool jb_adaptive_target = true;
    // ---- 现场调优旋钮（仅 jb_adaptive_target 开时生效）----
    // 未暴露的：评估节奏与涨跌票数、几何地板算法、掩盖/重锚/速率常量——
    // 它们只有很窄的合理区间，要改直接改 playout_policy.h / buffer_config.h
    // （候选清单见 configuration_reference.md §5）。
    // target 硬下限（毫秒）。有效下限 = max(本值, 几何地板 × 包时长)：
    // 几何地板无条件托底，本旋钮只用于**抬高**最低延迟。
    double jb_min_target_ms = config::JB_ADAPTIVE_DEFAULT_MIN_TARGET_MS;
    // ±1% 连续速率执行器（默认开；--jb-no-rate-control 关闭）。只修播放时钟
    // 与媒体时钟的缓慢漂移，不修缺口/丢包。
    bool jb_rate_control = true;
    audio::RateActuatorConfig jb_rate_actuator { };
    std::uint32_t jb_min_target_slots = 0;
    // stall 峰值项的上限 = `--jb-stall-peak-cap`。stall 是"已经发生的恢复风险
    // 信号"，不是新的稳态延迟要求；本值决定一次孤立大 stall 最多把 target 推多高。
    // 单位是**槽**（C API/GUI 的口径）；>0 = 槽覆盖（× 包时长换算成 ms），
    // **0 = 关闭 stall 峰值项**，<0 = 用策略默认 44ms（= 旧 12 槽 @3.65ms 的物理值）。
    double jb_stall_peak_cap_slots = -1.0;
    // stall 峰值的衰减速度（ms/s）= `--jb-stall-decay`。"峰值记多久"：
    // **0 = 峰值永久保持**（把"近期最坏间隙"变成"历史最坏间隙"，极值实验）。
    // 取值理由见 config::JB_ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC。
    double jb_stall_peak_decay_ms_per_sec = config::JB_ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC;
    // stall 门阈值（包周期倍数）= `--jb-stall-threshold`。**≤ 0 = 关检测**
    // （每个到达间隔都进 J，回到裸 RFC 3550）——这是验证"stall 剔除到底有没有用"
    // 的唯一 A/B 手段。取值理由见 config::JB_ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS。
    double jb_stall_threshold_packets = config::JB_ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS;
    // 每个 --jb-* 数值旋钮的来源（true = 命令行显式指定，false = 取默认值）。
    // 只用于启动时那一行 effective config 诊断，不参与任何运行时决策。
    struct JbOptionProvenance {
        bool capacity = false;
        bool min_target = false;
        bool stall_peak_cap = false;
        bool stall_decay = false;
        bool stall_threshold = false;
        bool splice = false;
    };
    JbOptionProvenance jb_option_provenance;
    // PCM 掩盖（产品默认开）：开 = 缺帧时重复上一槽 + 淡出，超过连续上限转静音；
    // 关 = 缺帧直接静音（`--jb-no-conceal`）。Opus 走解码器 PLC，不受本开关影响。
    // 连接属性，运行期不可切换。
    bool jb_pcm_concealment = true;
    // 接缝 crossfade（产品默认开）：开 = 填补重播 / 掩盖进出 / 静音进出全部
    // 1.33ms 淡入淡出，只改输出样本、不动时间轴与控制；关 = 整包硬拼接
    // （`--jb-no-splice`）。连接属性，运行期不可切换。
    bool jb_splice_enabled = true;
    // 逐包 trace（`--jb-trace`，默认关）：push strand 上每收一个包打一行
    // `JBT seq= ts= arr_ns= jit_ms= p99_ms= stall_peak_ms= target= lead=`，
    // 用于离线复现现场（配合 --log-file 采集语料）。
    // **只有显式打开才有逐包日志**——这是 logger.h 顶部"热路径上不存在无门控逐包
    // 日志"这条不变量的前提，不要改成跟随 --log-level。
    // 音量：274 包/s（48k/175 帧）≈ 1.5MB/min ≈ 90MB/h，建议配合 --log-file。
    bool jb_packet_trace = false;

    // 握手时表达的流偏好（V4 P3）。0 = 不指定：跟随服务端当前配置（旧行为）。
    // 只想换 codec 时只填 request_codec，几何由服务端补齐。
    // optional：PCM 的枚举值是 0，用 0 表示"不指定"会和"我要 PCM"混为一谈。
    std::optional<audio::MediaCodecKind> request_codec;
    std::uint32_t request_packet_us = 0;
    std::uint32_t request_opus_bitrate_kbps = 0;
    // TEST ONLY：按序号确定性哈希丢弃收到的音频包（0 = 关闭，零开销）。
    // 注入点在 push_received_frame 开头——**在 arrival_observer_ 之后**，
    // 所以 estimator 仍然看见这些包，自适应 target 不会因此抬高。
    double drop_audio_percent = 0.0;
    // TEST ONLY（P1 C7 §8，`--jb-test-force-target-slots`，默认 0=off）：强制 T 设定值
    // （钳到旧几何 cap−2=53），绕过 5s 评估与涨跌投票。删快攻后控制律自身顶不到 cap，
    // e2e 复现 C7 锁死几何需要它。只改 T 设定值；播放头/窗/掩盖不变。
    std::uint32_t jb_test_force_target_slots = 0;
    // PacketStore 影子对账（`--packet-store-audit`，默认关）：把每个收到的包另存一份
    // 到 net::PacketStore 并逐字节比对，用于 P1 迁移前证明新存储的序号落点、
    // payload 归属与分类和现路径一致。**不参与播放决定**，关闭时零开销。
    // 播放路由起步（playback_switching_design.md §4）：true = PreferCurrent
    // （首流成功后钉住实际设备），false = FollowSystem
    // （跟随系统默认）。路由是连接属性，不持久化，每次连接按设置起步。
    bool playback_prefer_current = false;
    // 控制面目标：具体 IP 字面量（不解析 DNS）。数据面地址由控制连接的
    // remote_endpoint 推导（D9），因此 udp_force_port 只保留给调试用。
    // （字段名 rpc_ip/rpc_port 是历史名，语义已经是"控制面 TCP 端点"；改名会
    //  连带 C API / JNI / GUI 设置文件，单独一步做。）
    std::string rpc_ip = "127.0.0.1";
    std::uint16_t rpc_port = config::DEFAULT_TCP_PORT;
    std::optional<std::uint16_t> udp_force_port;
    std::string client_name = config::DEFAULT_CLIENT_NAME;
};

// 校验客户端端点配置（rpc_ip / rpc_port）是否自洽：返回 nullopt = 合法，
// 否则返回可直接写日志的原因。
//
// 为什么这条校验必须由 Core 承担，而不能只放在 CLI parser / 调用方：
//   `rpc_ip` 同时是两个东西 —— 控制面连接目标，**以及服务端下发通配 sentinel 时
//   数据面的拨号目标**。通配值（0.0.0.0 / ::）在客户端没有自洽含义：它会让 UDP 包
//   发向一个未指定地址（成败取决于栈的实现，属静默错误）；v4-mapped 字面量则会开出
//   AF_INET6 socket（文本 v6、语义 v4）。C API / JNI 是公共入口，不能依赖"CLI 是否
//   拦过"（AGENT.md §8；doc/network_design.md INV-8）。
[[nodiscard]] std::optional<std::string> validate_client_endpoint(const ClientRuntimeConfig& config);

// 校验客户端身份字段（client_name）：返回 nullopt = 合法，否则返回原因。
//
// 为什么不变量必须由 Core 承担：client_name 不是自由文本，它是**协议约束** ——
// 服务端 Connect 会硬拒空值与 >CONTROL_MAX_CLIENT_NAME_BYTES 的名字
//（control_server.cpp）。只在 CLI parser 校验意味着 C API / JNI 入口绕过它，调用方
// 拿到的只是一个无信息量的"控制面连接失败"。同 validate_client_endpoint 的理由
// （AGENT.md §8：CLI 只做消息转译）。
[[nodiscard]] std::optional<std::string> validate_client_identity(const ClientRuntimeConfig& config);

// 设备事件合并窗口（C5：设备事务离开网络 ioc，替代旧 asio steady_timer 合并）。
// notify_devices_changed 在任意线程 record 快照：**首份通知钉死 1s deadline**，
// 窗口内后续通知只覆盖快照、不重置 deadline（蓝牙连接风暴常伴随多次 add/remove，
// 到期只决策一次，最新快照胜出）。控制线程在 poll_control 里 take_due 统一消费。
// 跨线程状态全部由 mutex_ 守护；临界区只有快照 move 与标量读写，不做设备事务。
// now 参数缺省取真实 steady_clock，测试可注入假时钟确定性覆盖合并时序。
class DeviceEventMergeWindow {
public:
    // 合并窗口时长（playback_switching_design.md §5：1s，最新快照胜出）。
    static constexpr auto kDeviceEventMergeWindow = std::chrono::seconds(1);

    void record(std::vector<audio::AudioDeviceId> present_ids,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
    {
        std::lock_guard lock(mutex_);
        pending_ids_ = std::move(present_ids);
        if (!pending_) {
            pending_ = true;
            deadline_ = now + kDeviceEventMergeWindow;
        }
    }

    // 到期消费：返回最新快照并清空 pending（一次性决策）；未到期/无事件返回
    // nullopt。空 vector 是合法快照（设备全空），与"无事件"（nullopt）可区分。
    [[nodiscard]] std::optional<std::vector<audio::AudioDeviceId>> take_due(
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
    {
        std::lock_guard lock(mutex_);
        if (!pending_ || now < deadline_) {
            return std::nullopt;
        }
        pending_ = false;
        return std::optional<std::vector<audio::AudioDeviceId>>(std::move(pending_ids_));
    }

    // stop 路径取消挂起窗口（对称旧 device_event_timer_.cancel()）：不决策。
    void cancel() noexcept
    {
        std::lock_guard lock(mutex_);
        pending_ = false;
        pending_ids_.clear();
    }

private:
    std::mutex mutex_;
    bool pending_ = false;
    std::vector<audio::AudioDeviceId> pending_ids_;
    std::chrono::steady_clock::time_point deadline_ { };
};

// PushGate（P1 WP-F F-2a，design §V6.5）：resync 编排的 push 静止门。
// recv strand 上的三个 tap（帧 push / arrival 观测 / marker 观测）每次入口
// 做一次 acquire load：Running 照常，Quiescing/Quiesced 整体跳过（瞬态包
// 丢弃，属 §F.2 瞬态；不缓冲——resync 后旧窗口作废，缓冲无意义）。
// 控制线程编排写状态；shared_ptr 持有让 strand 残留任务/drain 确认不野
// （与 estimator_ 的 shared_ptr 保活同模型）。门是纯原子，无锁——RT pull
// 路径不读它，push 热路径只多一次原子 load（AGENT.md §4.4）。
// **resync 专用**：设备切换 restart（§7 Timeline continuous）不触碰本门。
struct PushGate {
    enum class State : std::uint8_t { Running = 0,
        Quiescing,
        Quiesced };

    // push/观测 tap 的热路径判据：仅 Running 放行。
    [[nodiscard]] bool allows_push() const noexcept
    {
        return state.load(std::memory_order_acquire) == State::Running;
    }

    // recv strand drain 确认任务：Quiescing→Quiesced（CAS）。迟到任务
    // （超时/stop 已把 gate 还原 Running，或已是 Quiesced）CAS 失败 → no-op，
    // 不会误 gate 新一轮的 Running。成功 = 此刻无任何 push handler 在跑
    // （strand FIFO：先于 drain 入队的 handler 全部执行完；后入队的 handler
    // 读到非 Running 会跳过），控制线程可安全 reset store/estimator。
    bool try_mark_quiesced() noexcept
    {
        auto expected = State::Quiescing;
        return state.compare_exchange_strong(expected, State::Quiesced,
            std::memory_order_acq_rel, std::memory_order_acquire);
    }

    std::atomic<State> state { State::Running };
};

// Resync 静止协议的控制线程状态机（P1 WP-F F-2a，design §V6.5；tick pacing
// 范式同 PlaybackManager::drive_pending_rollback / DeviceEventMergeWindow）：
// poll_control 每 tick advance()，不 sleep、不阻塞 ioc、不等 condvar。
//   Idle ──begin()──> WaitDrain ──gate Quiesced──> Execute（调用方执行事务）
//                        │                            │ finish()
//                        └──deadline 到期──> Timeout ─┴──> Idle（gate 还原 Running）
// 超时/取消一律还原 gate=Running（不半活：WaitDrain 期间 playback 从未 stop，
// push 恢复流动；resync_pending 保留，下一 tick 重试）。now 缺省取真实
// steady_clock，测试注入假时钟确定性覆盖超时分支。
class ResyncQuiescence {
public:
    // 静止确认超时。取值理由：须 > 单 push handler 最坏执行时间（组装 +
    // Opus 解码 + store push，正常几十 µs，病态抢占下也 ≪100ms）+ strand
    // 积压排空（274 包/s 下 socket 缓冲积压也在百 ms 量级）；2s 覆盖两个
    // 数量级余量，且与 C5 既有事务尺度（C-2a 回滚 2s pacing）一致。
    // 必须 > GUI 的 500ms control tick（GUI control==ioc：drain 任务排在
    // 两次 tick 之间执行，超时窗口内必然有机会运行）。
    static constexpr auto kQuiesceTimeout = std::chrono::milliseconds(2000);

    // advance() 的返回：调用方（service_playback_resync）据此分派。
    enum class Step : std::uint8_t {
        Idle, // 无进行中事务（调用方检测 resync_pending 决定是否 begin）
        WaitDrain, // 已置 Quiescing，等 recv strand drain 确认（本 tick 无事）
        Execute, // gate 已 Quiesced：执行 stop→reset→estimator reset→restart→finish
        Timeout, // 超时：gate 已还原 Running，事务放弃（pending 保留下 tick 重试）
    };

    explicit ResyncQuiescence(std::shared_ptr<PushGate> gate) noexcept
        : gate_(std::move(gate))
    {
    }

    // 控制线程：开启一轮静止（仅在 Idle 且锁内确认 resync_pending 后调用）。
    // 置 Quiescing 后调用方须向 recv strand 投递 drain 确认（try_mark_quiesced）。
    void begin(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) noexcept
    {
        std::lock_guard lock(mutex_);
        phase_ = Phase::WaitDrain;
        deadline_ = now + kQuiesceTimeout;
        gate_->state.store(PushGate::State::Quiescing, std::memory_order_release);
    }

    // 控制线程每 tick：推进状态机。Execute 不改 phase——事务完成（或锁内
    // 双检失败）后由调用方 finish() 收尾；Timeout 内部已还原 gate 并回 Idle。
    [[nodiscard]] Step advance(
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) noexcept
    {
        std::lock_guard lock(mutex_);
        if (phase_ == Phase::Idle) {
            return Step::Idle;
        }
        if (gate_->state.load(std::memory_order_acquire) == PushGate::State::Quiesced) {
            return Step::Execute;
        }
        if (now >= deadline_) {
            gate_->state.store(PushGate::State::Running, std::memory_order_release);
            phase_ = Phase::Idle;
            return Step::Timeout;
        }
        return Step::WaitDrain;
    }

    // 控制线程：事务完成 / 双检失败 / stop 取消 → 还原 Running、回 Idle。
    // 幂等；迟到的 drain 确认因 CAS 失败而 no-op（见 PushGate::try_mark_quiesced）。
    // stop 线程可并发调用（stop_locked 内）：phase/deadline 由 mutex_ 守护
    // （范式同 DeviceEventMergeWindow；临界区只有标量读写，不做事务）。
    // 锁序：lifecycle_mutex_ → mutex_（begin/finish 都在 lifecycle 内或
    // advance 单独取）；反向不存在，drain 任务只碰 gate 原子不取本锁。
    void finish() noexcept
    {
        std::lock_guard lock(mutex_);
        gate_->state.store(PushGate::State::Running, std::memory_order_release);
        phase_ = Phase::Idle;
    }

private:
    enum class Phase : std::uint8_t { Idle,
        WaitDrain };

    std::shared_ptr<PushGate> gate_;
    std::mutex mutex_;
    Phase phase_ = Phase::Idle;
    std::chrono::steady_clock::time_point deadline_ { };
};

class ClientRuntime final {
public:
    ClientRuntime(asio::io_context& ioc, const ClientRuntimeConfig& config);
    ~ClientRuntime();

    ClientRuntime(const ClientRuntime&) = delete;
    ClientRuntime& operator=(const ClientRuntime&) = delete;

    bool start();
    void stop() noexcept;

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
    // 在 start() 阻塞于 gRPC 时并发读；返回引用会造成 std::string 撕裂。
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
    [[nodiscard]] std::uint64_t heartbeat_ack_count() const noexcept { return udp_.heartbeat_ack_count(); }
    [[nodiscard]] std::uint32_t heartbeat_ack_misses() const noexcept { return udp_.consecutive_heartbeat_ack_misses(); }
    [[nodiscard]] std::int64_t heartbeat_ack_age_ms() const noexcept { return udp_.heartbeat_ack_age_ms(); }
    [[nodiscard]] bool udp_heartbeat_failed() const noexcept { return udp_.heartbeat_failed(); }
    [[nodiscard]] net::UdpTransportStats udp_stats() const noexcept
    {
        return udp_.stats();
    }
    [[nodiscard]] std::uint64_t udp_audio_frames_accepted() const noexcept { return udp_.audio_frames_accepted(); }
    [[nodiscard]] std::uint64_t udp_malformed_datagrams() const noexcept { return udp_.malformed_datagrams(); }
    [[nodiscard]] std::uint64_t udp_unexpected_sender_datagrams() const noexcept { return udp_.unexpected_sender_datagrams(); }
    // 当前学到的 UDP peer endpoint（HeartbeatAck 实际来源，建连时确定）；尚未学到返回 nullopt。
    [[nodiscard]] std::optional<asio::ip::udp::endpoint> learned_peer_endpoint() const noexcept { return udp_.learned_peer_endpoint(); }
    [[nodiscard]] std::uint64_t udp_wrong_session_acks() const noexcept { return udp_.wrong_session_acks(); }
    [[nodiscard]] std::uint64_t udp_audio_payload_mismatches() const noexcept { return udp_.audio_payload_mismatches(); }
    [[nodiscard]] std::uint64_t udp_non_audio_datagrams() const noexcept { return udp_.non_audio_datagrams(); }
    [[nodiscard]] std::uint64_t udp_heartbeat_handshake_send_attempts() const noexcept { return udp_.heartbeat_handshake_send_attempts(); }
    [[nodiscard]] std::uint64_t udp_heartbeat_ack_miss_events() const noexcept { return udp_.heartbeat_ack_miss_events(); }
    [[nodiscard]] std::uint64_t playback_pull_calls() const noexcept;
    [[nodiscard]] std::uint64_t playback_pull_frames() const noexcept;
    [[nodiscard]] std::uint64_t playback_pull_silence_frames() const noexcept;

    [[nodiscard]] bool playback_running() const noexcept
    {
        return playback_ != nullptr && playback_->is_running();
    }

    // 本地播放生命的平行状态维度（playback_switching_design.md §3）。
    [[nodiscard]] audio::PlaybackState playback_state() const noexcept
    {
        return playback_ != nullptr ? playback_->state() : audio::PlaybackState::Inactive;
    }

    // 错误驱动的播放恢复：由 on_playback_event 置设备错误标志 + wake_control()
    // 即时唤醒控制线程，在 poll_control 内执行（supervision tick 每 500ms 轮询
    // 兜底——两者都消费同一设备错误标志，双检查保证只执行一次）。观察标志并
    // 执行 PlaybackManager 的 restart_on_error 事务（路由模式推导目标 +
    // fallback 链 + 重试上限；playback_switching_design.md §5/§6）。事务在
    // **控制线程**就地执行（C5：不再 post 到网络 ioc；stop+start，JB 不清空
    // = 结转），收包/心跳不受设备事务阻塞。链耗尽 → PlaybackState=Fatal，
    // supervision 随后按 Fatal 终止整个 runtime。链耗尽但可回滚重试 →
    // RetryPending（C5 / D2 tick pacing）：本方法不 sleep、不清错误，重试由
    // PlaybackManager::tick（service_default_device_follow，同一把
    // lifecycle_mutex_ 串行）分次驱动到 RolledBack/Fatal。
    // 线程安全（内部 lifecycle_mutex_）；非 Running 状态为 no-op。
    void service_playback_recovery() noexcept;

    // P1.1b Phase 4 / WP-F F-2a：Resync 编排（generation/SSRC 变化），在
    // **控制线程**就地执行（poll_control 每 tick 驱动 ResyncQuiescence 状态机，
    // 不再 post 到 ioc——D2 目标态：流/设备事务全部离开网络 ioc）。协议
    // （design §V6.5）：检测到 resync_pending → gate=Quiescing → 向 recv strand
    // 投递 drain 确认（strand FIFO 排空在途 push handler 后置 Quiesced +
    // wake_control 即时推进）→ 下一 tick 见 Quiesced 执行 playback_->stop()
    // （join RT pull）→ service_resync()（reset+Prebuffer）→ estimator per-stream
    // reset → restart() → gate=Running。push 静止由 PushGate 保证（三个 tap
    // 见非 Running 即跳过），替代旧"单 ioc.run() 串行"假设。超时（2s 未
    // Quiesced）→ gate 还原 Running + 保留 pending 下 tick 重试（不半活）。
    // GUI control==ioc 同样成立：drain 任务排在两次 tick 之间执行。
    void service_playback_resync() noexcept;

    // 系统默认设备变化跟随（FollowSystem 模式）：由 supervision tick 每
    // 500ms 调用（与 service_playback_recovery 同控制线程串行）。设备轮询与
    // 切换决策在 PlaybackManager::tick()（它持 AudioDeviceManager 引用）；
    // 本方法只做生命周期门禁 + lifecycle_mutex_ 串行化后转发。
    // Android 的 default_device 返回空 id（合成条目），PlaybackManager::tick
    // 在 Android 上为 no-op——Android 的设备跟随由推送模型驱动
    // （notify_devices_changed，playback_switching_design.md §5）。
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

    // ---- 控制线程唤醒（C5：设备事务离开网络 ioc 的即时性保障）----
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

    // ---- TEST ONLY（WP-F F-2b，design §V7.3 D8 item 3）----
    // ClientRuntime 级合成 resync e2e 回归的注入缝：start() 前注入携带
    // mock backend 的 PlaybackManager，则跳过真实 create_device_manager()
    // （device_mgr_ 保持 nullptr → 无 WASAPI 端点查询，测试不依赖声卡；
    // setup_playback / PlaybackManager::tick 均有 null 守护）。生产路径
    // 不设置此成员，行为逐行不变。仅在 start() 前调用。
    void set_test_playback(std::unique_ptr<audio::PlaybackManager> playback) noexcept;
    // 以下访问器仅供测试在**控制/测试线程**（驱动 start() 与 poll_control()
    // 的同一线程）读取：playout_store_/source_clock_ 在 start() 成功后创建、
    // 随 runtime 对象析构销毁（stop 后仍可读，但不再被任何线程推动）；
    // push_gate_ 恒存活。
    [[nodiscard]] audio::PlayoutController* test_playout_store() noexcept;
    [[nodiscard]] audio::SourceClockTracker* test_source_clock() noexcept;
    [[nodiscard]] std::shared_ptr<PushGate> test_push_gate() noexcept;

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
                    log_error_fmt("ClientRuntime asynchronous notification callback threw: {}", format_exception_message(e));
                } catch (...) {
                    log_error("ClientRuntime asynchronous notification callback threw unknown exception");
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

    bool setup_playback(const audio::AudioFormat& format, std::uint32_t frame_count);
    void stop_locked() noexcept;
    std::uint32_t pull_playback(std::span<std::byte> output) noexcept;
    std::uint32_t pull_session_playback(std::span<std::byte> output) noexcept;
    // 播放侧对账：first_seq 起、slots 个槽，逐个与 store 里的包比较。
    void check_playout_store(std::uint64_t first_seq, std::uint32_t slots,
        std::span<const std::byte> played) noexcept;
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
    // 控制面死亡（proto keepalive 首次非 Ok：传输中断或会话已不在）：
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
    asio::io_context& ioc_;
    std::unique_ptr<audio::AudioDeviceManager> device_mgr_;
    // 播放管理边界：ClientRuntime -> PlaybackManager -> AudioPlayback
    // （playback_switching_design.md；PlaybackState 由 manager 维护）。
    std::unique_ptr<audio::PlaybackManager> playback_;
    // TEST ONLY（F-2b）：set_test_playback 注入的 mock PlaybackManager，
    // start() 内 move 进 playback_（一次性）；生产路径恒为空。
    std::unique_ptr<audio::PlaybackManager> test_playback_;
    // Preconfigured session PCM -> endpoint PCM boundary. Identity is direct passthrough;
    // mono -> stereo uses this stage's preallocated per-callback scratch, never a queue.
    audio::PlaybackFormatStage playback_format_stage_;
    audio::AudioFormat playback_endpoint_format_ { };
    std::atomic<std::uint64_t> playback_format_overflow_ { 0 };
    net::ControlClient control_;
    // lead 趋势观测器（诊断线程在 take_diagnostics_snapshot 里采样）。
    // 连续速率执行器（S5）：把水位误差变成 ±0.5% 的播放速度修正，
    // 替代"跳一整个槽 / 重复一整个槽"的离散动作。
    // store 播放路径的取帧/速率/回退全部封装在可单测的组件里。
    audio::StorePlaybackStage store_stage_;
    bool rate_control_enabled_ = false;
    double packet_ms_ = 0.0;
    // 源帧积分器：每拍累加 k/ratio，取整后作为这一拍从 JB 拉的帧数。
    // 不能直接用 StreamResampler::frames_needed()——它随缓冲余量在 k±3 之间跳，
    // 等于 0.9% 的消费抖动，比它要修正的时钟偏差还大。
    // 端到端延迟的客户端侧统计（doc §7.11）：到达 → 开播的等待时长。
    // RT 线程只做无锁累加（1ms 桶直方图 + 原子计数），诊断线程读取后清零。
    static constexpr std::size_t kAgeBuckets = 128; // 0..126ms 逐毫秒，127 = ≥127ms
    mutable std::atomic<std::uint64_t> age_sum_ns_ { 0 };
    mutable std::atomic<std::uint64_t> age_count_ { 0 };
    mutable std::atomic<std::uint64_t> age_max_ns_ { 0 };
    mutable std::array<std::atomic<std::uint32_t>, kAgeBuckets> age_hist_ { };
    void accumulate_playout_age(std::uint64_t age_ns) noexcept;
    [[nodiscard]] double playout_age_p99_ms() const noexcept;
    // 两条传输共用的到达观测链（estimator → controller → target）。
    // UDP 路径由 UdpClient 的 observer 驱动，TCP 路径在收帧回调里直接调它。
    // P1.0a：序号是 u64 媒体帧序号（frame_index），与 ArrivalObserver 同型。
    std::function<void(std::uint64_t, std::uint32_t, std::uint32_t, std::int64_t)> arrival_observer_;
    // 解析后的几何（毫秒口径 → 槽），随会话固定；诊断与日志都读它。
    std::uint32_t resolved_capacity_slots_ = 0;
    std::uint32_t resolved_min_target_slots_ = 0;
    mutable diagnostics::LeadTrend lead_trend_;
    // 锚定时刻：lead 趋势的预热基准（锚定后 10s 才采样）。
    mutable std::chrono::steady_clock::time_point anchor_at_ { };
    // 源静默标记用的零填充槽（F × frame_bytes，setup_playback 时按格式填充）。
    std::vector<std::byte> silence_slot_;
    net::UdpClient udp_;
    // 解码边界：UDP receive strand 上把 payload 解成 F 帧 PCM。
    // 只被该 strand 使用，生命周期由 start/stop 串行化。
    std::unique_ptr<audio::MediaDecoder> decoder_;
    // P1.0b：源时钟观测（push strand 写快照；P1.1b pull 读 marker_media 做 ratchet）。
    // 声明在 playout_store_ 之前 → 析构更晚，保证 tracker 比 controller 长寿（pull 持裸指针）。
    std::unique_ptr<audio::SourceClockTracker> source_clock_;
    // 唯一持时窗口与播放器（PacketStore + PlayoutController）。
    std::unique_ptr<audio::PlayoutController> playout_store_;
    // 窗口几何（start 时按会话格式解析一次）。
    std::uint32_t playout_capacity_slots_ = 0;
    double playout_initial_target_ms_ = 0.0;
    mutable std::atomic<std::uint64_t> psv_silence_ { 0 };
    mutable std::atomic<std::uint64_t> psv_missing_ { 0 };
    mutable std::atomic<std::uint64_t> psv_marker_ { 0 };
    mutable std::atomic<std::uint64_t> psv_reanchor_ { 0 };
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
    // Phase 0 网络观测（只观察不驱动 JB）：push strand 经 arrival observer 更新，
    // 诊断线程读 estimates()。shared_ptr 让 observer 回调持有， strand 残留
    // handler 析构后不野（UdpClient State 可能短暂存活）。
    std::shared_ptr<audio::JitterEstimator> estimator_;
    std::uint32_t frame_count_ = 0;
    std::uint32_t frame_bytes_ = 0;
    // 会话采样率（构造期一次）：结构下限要按"10ms 采集块"折算槽数。
    std::uint32_t sample_rate_ = 0;
    net::ConnectResult connect_result_;
    mutable std::mutex lifecycle_mutex_;
    std::atomic<RuntimeState> state_ { RuntimeState::Created };
    // 错误通道与事件纪元打包进同一个 64 位原子：低 8 位 = AudioError，
    // [8..63] = epoch。分开存时轮询方可能读到「新错误 + 旧 epoch」（两步读之间
    // 被另一次 latch/clear 插队），漏掉一次事件播报；打包后一次 CAS 同时发布
    // 两者，任何时刻读到的都是自洽快照。
    std::atomic<std::uint64_t> audio_error_state_ { 0 };
    static constexpr int kAudioErrorEpochShift = 8;
    static constexpr std::uint64_t kAudioErrorMask = 0xFFu;
    // epoch 打包前提：AudioError 必须塞得进低 8 位。加枚举值超出即编译失败，
    // 避免静默截断成另一个错误码（C API 的 aqua_audio_error_name 也会跟着错）。
    static_assert(static_cast<std::uint64_t>(std::to_underlying(audio::AudioError::BackendFailed))
            <= kAudioErrorMask,
        "AudioError 值必须 <= kAudioErrorMask（低 8 位），否则 epoch 打包会静默截断");
    // 设备事件合并窗口（C5：替代旧 ioc steady_timer）：notify 线程 record，
    // 控制线程 poll_control take_due；跨线程快照/deadline 由其内部 mutex 守护。
    DeviceEventMergeWindow device_events_;
    // ---- Resync push 静止门（WP-F F-2a，design §V6.5）----
    // shared_ptr：recv strand 的三个 tap 与 drain 确认任务按值捕获保活，
    // runtime 析构后残留 strand 任务不野。声明先于 resync_quiescence_（构造引用）。
    std::shared_ptr<PushGate> push_gate_ = std::make_shared<PushGate>();
    // 静止协议状态机：仅控制线程（poll_control → service_playback_resync）
    // 与 stop_locked（lifecycle_mutex_ 内取消）访问；gate 原子跨线程共享。
    ResyncQuiescence resync_quiescence_ { push_gate_ };
    // ---- 控制线程唤醒原语（C5）----
    // flag 由 control_wake_mutex_ 守护（condvar 谓词要求）；wake 端是
    // backend/平台线程经 callback_gate_ 的短临界区，wait 端是控制线程
    // （分片≤50ms）。不触碰 lifecycle_mutex_，无锁序交叠。
    std::mutex control_wake_mutex_;
    std::condition_variable control_wake_cv_;
    bool control_wake_flag_ = false;
    // 设备类错误标志：backend event 线程置位，控制线程（supervision）
    // 在 service_playback_recovery() 中消费。回调线程不执行 restart
    // （stop/join/start 必须在控制线程，playback_switching_design.md §7）。
    std::atomic<bool> playback_device_error_pending_ { false };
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
    std::atomic<std::uint64_t> injected_drops_ { 0 };
    // 万分比（0..10000），由 config_.drop_audio_percent 计算；0 = 关闭。
    std::uint32_t drop_ppm_ = 0;
};

} // namespace aqua::runtime

#endif // AQUA_RUNTIME_CLIENT_RUNTIME_H
