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
#include "aqua/audio/buffer/jitter_buffer.h"
#include "aqua/audio/buffer/jitter_estimator.h"
#include "aqua/audio/buffer/target_controller.h"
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
#include "aqua/net/control/tcp_media_client.h"
#include "aqua/net/control/control_config.h"
#include "aqua/net/udp/udp_client.h"
#include "aqua/net/udp/udp_config.h"
#include "aqua/net/packet_store_audit.h"
#include "aqua/audio/playback/playout_controller.h"
#include "aqua/runtime/runtime_config.h"
#include "aqua/runtime/runtime_state.h"

#include <asio.hpp>

#include <atomic>
#include <chrono>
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
// 媒体（音频）走哪条通道。控制面始终是 TCP；这里只选数据面。
enum class MediaTransportKind : std::uint8_t {
    Udp = 0, // 默认：低延迟、无头阻塞，丢包由 JB 掩盖
    Tcp = 1, // 可靠但有头阻塞：NAT/防火墙不放行 UDP 时用
};

[[nodiscard]] constexpr const char* media_transport_kind_name(MediaTransportKind kind) noexcept
{
    return kind == MediaTransportKind::Tcp ? "tcp" : "udp";
}

struct ClientRuntimeConfig {
    MediaTransportKind media_transport = MediaTransportKind::Udp;
    // 容量/硬下限的**权威单位是毫秒**（S4-b）：槽不是无量纲的，同一个 3 槽在
    // PCM F=175 是 10.9ms、在 Opus F=480 是 30ms。
    // 下面的 *_slots 字段保留给 C API / 显式覆盖：非 0 时优先，0 = 由 ms 推导。
    double jb_capacity_ms = config::JB_DEFAULT_CAPACITY_MS;
    std::uint32_t jb_capacity_slots = 0;
    std::chrono::milliseconds heartbeat_handshake_interval { aqua::config::HEARTBEAT_HANDSHAKE_INTERVAL };
    audio::AudioPlaybackConfig playback;
    // Phase 1 自适应 target（默认开）：开 = JB 起步用小水位 + TargetController
    // 按到达抖动动态调 target；关 = 既有固定 target/startup（0.60/0.50）。
    // 连接属性（JB 构造时确定），运行期不可切换。
    bool jb_adaptive_target = true;
    // ---- 自适应 target 的现场调优旋钮（仅 jb_adaptive_target 开时生效）----
    // 仍未暴露的：起步 target / 回落限速 / 涨后锁跌 / 惩罚累计上限与回落
    // 速率 / concealment 连续上限 / 尾部窗口、分位数与相位余量 / 风暴阈值与窗口 /
    // splice 混合长度 / transit 台阶阈值与电平系数——它们只有一个很窄的合理区间
    // （或已有实测结论背书），暴露出去只会制造误调，要改直接改 buffer_config.h
    // 常量重新编译（候选清单见 configuration_reference.md）。下面 6 个则是
    // "现场一定会想动"的：第一个是主力旋钮（延迟地板），中间三个是分离"尾部预测项 /
    // 峰值项 / 反馈项 penalty"各自贡献、以及做极值实验的对照点，最后两个是
    // 新机制的安全逃生舱。
    // target 硬下限（槽）。有效下限 = max(本值, 几何地板 + 1)：几何地板无条件
    // 托底，本旋钮只用于**抬高**最低延迟，压不到地板以下。语义见
    // audio::TargetControllerParams::min_target_slots。
    double jb_min_target_ms = config::JB_ADAPTIVE_DEFAULT_MIN_TARGET_MS;
    // 连续速率执行器（S5）：**暂默认关**。模块与单测已就绪，但接入 pull 路径后
    // 记账出现偏差（实测 TCP 12s：DROP 60–134 次 vs 基线 12），原因未定位；
    // 打开它只用于排查，不要在默认值上开启。
    bool jb_rate_control = true;
    audio::RateActuatorConfig jb_rate_actuator { };
    std::uint32_t jb_min_target_slots = 0;
    // stall 峰值项的上限（槽）= `--jb-stall-peak-cap`。stall 是"已经发生的恢复
    // 风险信号"，不是新的 steady-state 延迟要求；本值决定一次孤立大 stall 最多
    // 把 target 推多高。
    // 取值理由见 config::JB_ADAPTIVE_STALL_PEAK_CAP_SLOTS。**0 = 关闭 stall 峰值
    // 项**（margin 只剩尾部分位数）。
    double jb_stall_peak_cap_slots = config::JB_ADAPTIVE_STALL_PEAK_CAP_SLOTS;
    // stall 峰值的衰减速度（ms/s）= `--jb-stall-decay`。"峰值记多久"：
    // **0 = 峰值永久保持**（把"近期最坏间隙"变成"历史最坏间隙"，极值实验）。
    // 取值理由见 config::JB_ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC。
    double jb_stall_peak_decay_ms_per_sec = config::JB_ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC;
    // stall 门阈值（包周期倍数）= `--jb-stall-threshold`。**≤ 0 = 关检测**
    // （每个到达间隔都进 J，回到裸 RFC 3550）——这是验证"stall 剔除到底有没有用"
    // 的唯一 A/B 手段。取值理由见 config::JB_ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS。
    double jb_stall_threshold_packets = config::JB_ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS;
    // 每次欠载事件抬升 target 下限的槽数 = `--jb-underrun-penalty`。
    // **0 = 关闭整条欠载反馈闭环**——分离"预测项"与"反馈项"各自贡献的关键对照。
    // 取值理由见 config::JB_ADAPTIVE_UNDERRUN_PENALTY_SLOTS。
    double jb_underrun_penalty_slots = config::JB_ADAPTIVE_UNDERRUN_PENALTY_SLOTS;
    // 每个 --jb-* 数值旋钮的来源（true = 命令行显式指定，false = 取默认值）。
    // 只用于启动时那一行 effective config 诊断，不参与任何运行时决策。
    struct JbOptionProvenance {
        bool capacity = false;
        bool min_target = false;
        bool stall_peak_cap = false;
        bool stall_decay = false;
        bool stall_threshold = false;
        bool underrun_penalty = false;
        bool splice = false;
    };
    JbOptionProvenance jb_option_provenance;
    // Phase 2 PCM concealment（产品默认开；JitterBuffer 组件本身默认关）：
    // 开 = 缺帧时重复上一个有效包 + 短淡出，超过连续上限转静音；
    // 关 = 缺帧直接静音（v1 行为）。连接属性，运行期不可切换。
    bool jb_pcm_concealment = true;
    // 修正拼接 crossfade（产品默认开；JitterBuffer 组件本身默认关）：
    // 开 = DROP 着陆 / FILL 重播 / 掩盖进出 / 进出静音 / reanchor 后静音全部
    // 1.33ms 淡入淡出，只改输出样本、不动时间轴与控制；关 = v1 硬拼接。
    // `--jb-no-splice` 关闭。连接属性，运行期不可切换。
    bool jb_splice_enabled = true;
    // 逐包 trace（`--jb-trace`，默认关）：push strand 上每收一个包打一行
    // `JBT seq= ts= arr_ns= jit_ms= p99_ms= stall_peak_ms= target= lead=`，
    // 用于离线复现现场（喂进 tests/audio/jitter_control_replay_test.cpp 的 harness）。
    // **只有显式打开才有逐包日志**——这是 logger.h 顶部"热路径上不存在无门控逐包
    // 日志"这条不变量的前提，不要改成跟随 --log-level。
    // 音量：274 包/s（48k/175 帧）≈ 1.5MB/min ≈ 90MB/h，建议配合 --log-file。
    bool jb_packet_trace = false;
    // PacketStore 影子对账（--packet-store-audit，默认关）：把每个收到的包另存一份到
    // net::PacketStore 并逐字节比对，用于迁移前证明新存储的序号落点、payload 归属
    // 与分类跟现路径一致。不参与任何播放决定；关闭时零开销。
    bool packet_store_audit = false;
    // 播放侧逐槽对账（--playout-store-check，默认关）：以 JB 自己播出的序号为键，
    // 去 store 里取同一个包、逐字节比较。验证的是"store 能取代 JB 的存储"，
    // 但不改变任何播放决定（输出仍来自 JB）。只对 PCM identity 会话有意义。
    bool playout_store_check = false;
    // 播放由 PlayoutController 承担，PacketStore 是唯一持时窗口：JB 不接收数据也不参与播放
    // （不得存在第二个持时窗口）。P3.60 起这是**默认路径**，PCM 与 Opus 都走它（Opus 要求
    // 有可用解码器），速率环也照常工作——重采样在 store 之后，store 里的字节仍是唯一真相。
    // 回到旧路径只有 --legacy-jitter-buffer；GUI 没有 CLI，因此它永远跑这条路。
    // P3.60：默认由 PacketStore 持时并播放。JitterBuffer 保留为旧路径（离线对账与逃生用），
    // 由 --legacy-jitter-buffer 启用；GUI 没有 CLI，因此它直接跑 store 路径。
    bool playout_from_store = true;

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
//（grpc_server.cpp）。只在 CLI parser 校验意味着 C API / JNI 入口绕过它，调用方
// 拿到的只是一个无信息量的"控制面连接失败"。同 validate_client_endpoint 的理由
// （AGENT.md §8：CLI 只做消息转译）。
[[nodiscard]] std::optional<std::string> validate_client_identity(const ClientRuntimeConfig& config);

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
    // 成功的恢复事务（restart_on_error / set_playback_device 非 Fatal）会
    // 清零——值语义是"正在发生"，不是"曾经发生"的锁存残值。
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
    [[nodiscard]] double jb_water_level() const noexcept;
    [[nodiscard]] std::uint32_t jb_used_slots() const noexcept;
    [[nodiscard]] std::uint32_t jb_capacity_slots() const noexcept;
    [[nodiscard]] std::uint64_t jb_reanchor_count() const noexcept;
    [[nodiscard]] std::uint64_t jb_reanchor_sanity_rejections() const noexcept;
    [[nodiscard]] std::uint64_t jb_last_reanchor_sequence() const noexcept;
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
    [[nodiscard]] std::uint64_t jb_push_accepted() const noexcept;
    [[nodiscard]] std::uint64_t jb_push_rejected() const noexcept;
    [[nodiscard]] std::uint64_t jb_push_rejected_late() const noexcept;
    [[nodiscard]] std::uint64_t jb_push_rejected_slot_busy() const noexcept;
    [[nodiscard]] std::uint64_t jb_push_rejected_invalid() const noexcept;
    [[nodiscard]] std::uint64_t jb_push_rejected_sanity() const noexcept;
    [[nodiscard]] std::uint64_t jb_pull_calls() const noexcept;
    [[nodiscard]] std::uint64_t jb_pull_frames() const noexcept;
    [[nodiscard]] std::uint64_t jb_pull_silence_frames() const noexcept;
    [[nodiscard]] std::uint64_t jb_fill_episodes() const noexcept;
    [[nodiscard]] std::uint64_t jb_fill_corrected_slots() const noexcept;
    [[nodiscard]] std::uint64_t jb_drop_episodes() const noexcept;
    [[nodiscard]] std::uint64_t jb_drop_skipped_slots() const noexcept;
    [[nodiscard]] std::uint64_t jb_splice_events() const noexcept;
    [[nodiscard]] std::uint64_t jb_reanchor_requests() const noexcept;
    [[nodiscard]] std::uint64_t jb_reanchor_cancels() const noexcept;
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

    // 错误驱动的播放恢复：由 on_playback_event 即时 post 到 ioc 执行
    // （supervision tick 每 500ms 轮询兜底——两者都消费同一设备错误标志，
    // 双检查保证只执行一次）。观察标志并执行 PlaybackManager 的
    // restart_on_error 事务（路由模式推导目标 + fallback 链 + 重试上限；
    // playback_switching_design.md §5/§6）。事务在 ioc 线程就地执行
    // （stop+start，JB 不清空 = 结转），阻塞窗口内 heartbeat 定时器延迟一拍
    // （1s 间隔 / 5s 超时，无害）。链耗尽 → PlaybackState=Fatal，
    // supervision 随后按 Fatal 终止整个 runtime。
    // 线程安全（内部 lifecycle_mutex_）；非 Running 状态为 no-op。
    void service_playback_recovery() noexcept;

    // 系统默认设备变化跟随（FollowSystem 模式）：由 supervision tick 每
    // 500ms 调用（与 service_playback_recovery 同控制线程串行）。设备轮询与
    // 切换决策在 PlaybackManager::tick()（它持 AudioDeviceManager 引用）；
    // 本方法只做生命周期门禁 + lifecycle_mutex_ 串行化后转发。
    // Android 的 default_device 返回空 id（合成条目），PlaybackManager::tick
    // 在 Android 上为 no-op——Android 的设备跟随由推送模型驱动
    // （notify_devices_changed，playback_switching_design.md §5）。
    void service_default_device_follow() noexcept;

    // 监督轮询单实现（CLI control timer 与 C API supervision_main 共用，
    // 逐行同构的重复逻辑收敛于此）：依次执行错误驱动恢复 + 默认设备跟随，
    // 然后给出终态裁决。Continue = 无事；StopDegraded = 网络/控制面死亡；
    // StopFatal = 播放链耗尽。本函数只裁决不 stop（各前端停自己的 io_context）。
    enum class ControlPoll : std::uint8_t { Continue = 0,
        StopDegraded,
        StopFatal };
    ControlPoll poll_control() noexcept;

    // 设备集合变化推送入口（平台推送模型；Android AudioManager 回调经
    // C API 转发）。present_ids = 当前可选输出设备 id 全集（后端词汇，
    // 如 "android:N"）。任意线程可调用：内部 post 到 ioc 做 1s 合并去抖
    // （最新快照胜出），决策全部在 PlaybackManager::on_devices_changed
    // （跟随 / eager 回退 / PreferredDevice 自动切回）；调用方不做任何
    // 路由决策。未连接 / 非 Running 时为 no-op（快照仍记录为基线）。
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
    void on_reanchor_sanity_failure(std::uint64_t rejections) noexcept;
    // 控制面死亡（proto keepalive 首次非 Ok：传输中断或会话已不在）：
    // 直接 Degraded（supervision 观察到后 stop + 退出），不重试。
    void on_control_plane_dead(net::ControlClient::KeepaliveStatus status) noexcept;
    // 设备事件合并窗口触发后的决策转发（ioc 线程；lifecycle_mutex_ 串行化）。
    void service_devices_changed() noexcept;
    // 错误通道维护：置位新错误 / 恢复清零，值变化时递增纪元（见 audio_error_state_）。
    void latch_audio_error(audio::AudioError error) noexcept;
    void clear_audio_error() noexcept;

    ClientRuntimeConfig config_;
    asio::io_context& ioc_;
    // 设备事件合并窗口定时器（notify_devices_changed；仅 ioc 线程访问）。
    asio::steady_timer device_event_timer_;
    std::unique_ptr<audio::AudioDeviceManager> device_mgr_;
    // 播放管理边界：ClientRuntime -> PlaybackManager -> AudioPlayback
    // （playback_switching_design.md；PlaybackState 由 manager 维护）。
    std::unique_ptr<audio::PlaybackManager> playback_;
    // Preconfigured session PCM -> endpoint PCM boundary. Identity is direct passthrough;
    // mono -> stereo uses this stage's preallocated per-callback scratch, never a queue.
    audio::PlaybackFormatStage playback_format_stage_;
    audio::AudioFormat playback_endpoint_format_ { };
    std::atomic<std::uint64_t> playback_format_overflow_ { 0 };
    net::ControlClient control_;
    // lead 趋势观测器（诊断线程在 take_diagnostics_snapshot 里采样）。
    // TCP 媒体通道（S8）：只有 media_transport == Tcp 时才订阅/启动。
    net::TcpMediaClient tcp_media_;
    // 连续速率执行器（S5）：把水位误差变成 ±0.5% 的播放速度修正，
    // 替代"跳一整个槽 / 重复一整个槽"的离散动作。
    // store 播放路径的取帧/速率/回退全部封装在可单测的组件里。
    audio::StorePlaybackStage store_stage_;
    audio::RateActuator rate_actuator_;
    audio::StreamResampler rate_resampler_;
    std::vector<std::byte> rate_scratch_;
    std::chrono::steady_clock::time_point last_rate_pull_ { };
    bool rate_control_enabled_ = false;
    double packet_ms_ = 0.0;
    // 源帧积分器：每拍累加 k/ratio，取整后作为这一拍从 JB 拉的帧数。
    // 不能直接用 StreamResampler::frames_needed()——它随缓冲余量在 k±3 之间跳，
    // 等于 0.9% 的消费抖动，比它要修正的时钟偏差还大。
    double rate_source_accum_ = 0.0;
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
    std::function<void(std::uint16_t, std::uint32_t, std::uint32_t, std::int64_t)> arrival_observer_;
    // 解析后的几何（毫秒口径 → 槽），随会话固定；诊断与日志都读它。
    std::uint32_t resolved_capacity_slots_ = 0;
    std::uint32_t resolved_min_target_slots_ = 0;
    mutable diagnostics::LeadTrend lead_trend_;
    // 锚定时刻：lead 趋势的预热基准（锚定后 10s 才采样）。
    mutable std::chrono::steady_clock::time_point anchor_at_ { };
    // 速率控制路径的 scratch 溢出次数：RT 线程不允许扩容，超界退回直通并计数。
    std::atomic<std::uint64_t> rate_scratch_overflow_ { 0 };
    // 源静默标记用的零填充槽（F × frame_bytes，setup_playback 时按格式填充）。
    std::vector<std::byte> silence_slot_;
    net::UdpClient udp_;
    // 解码边界：UDP receive strand 上把 payload 解成 F 帧 PCM，再交给 JitterBuffer。
    // 只被该 strand 使用，生命周期由 start/stop 串行化。
    std::unique_ptr<audio::MediaDecoder> decoder_;
    std::shared_ptr<audio::JitterBuffer> jb_;
    // P1.2 影子对账（配置开启时创建）。与 decoder_/jb_ 同属接收串行域，
    // 但只被 push_received_frame 只读访问，不改变任何播放结果。
    std::unique_ptr<net::PacketStoreAudit> packet_store_audit_;
    // 播放侧对账（配置开启且为 PCM identity 时创建）。
    std::unique_ptr<audio::PlayoutController> playout_check_;
    // --playout-store 时的真实播放器（与 playout_check_ 互斥使用）。
    std::unique_ptr<audio::PlayoutController> playout_store_;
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
    // 对账窗口计数（RT 线程写、诊断线程读）。
    mutable std::atomic<std::uint64_t> psc_slots_ { 0 };
    mutable std::atomic<std::uint64_t> psc_same_ { 0 };
    mutable std::atomic<std::uint64_t> psc_diff_ { 0 };
    mutable std::atomic<std::uint64_t> psc_absent_ { 0 };
    // Phase 0 网络观测（只观察不驱动 JB）：push strand 经 arrival observer 更新，
    // 诊断线程读 estimates()。shared_ptr 让 observer 回调持有， strand 残留
    // handler 析构后不野（UdpClient State 可能短暂存活）。
    std::shared_ptr<audio::JitterEstimator> estimator_;
    // Phase 1 自适应 target（jb_adaptive_target 开时创建）：同 strand 上
    // estimator → controller → jb.set_target_slots() 链路。
    std::shared_ptr<audio::TargetController> controller_;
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
    // 设备事件合并窗口（仅 ioc 线程访问）：pending=true 期间新快照只覆盖
    // pending_device_ids_，窗口到期统一决策一次（蓝牙风暴合并）。
    bool device_event_pending_ = false;
    std::vector<audio::AudioDeviceId> pending_device_ids_;
    // 设备事件合并窗口时长（playback_switching_design.md §5：1s，
    // 最新快照胜出）。
    static constexpr auto kDeviceEventMergeWindow = std::chrono::seconds(1);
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
