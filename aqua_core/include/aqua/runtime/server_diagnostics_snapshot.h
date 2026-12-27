#ifndef AQUA_RUNTIME_SERVER_DIAGNOSTICS_SNAPSHOT_H
#define AQUA_RUNTIME_SERVER_DIAGNOSTICS_SNAPSHOT_H

// Server 诊断聚合快照：一次调用采集 ServerRuntime / capture / timeline /
// AudioBlockRing / dispatcher / UdpServer / SessionManager 的全部诊断量。
// CLI 诊断日志渲染使用这一份字段契约。
//
// 值语义 POD；各字段为原子近似读值（relaxed），多线程并发下字段之间不保证
// 一致，仅供监控/显示使用，不用于控制决策。由
// ServerRuntime::take_diagnostics_snapshot() 采集，可在任意线程调用。

#include "aqua/audio/audio_error.h"
#include "aqua/audio/audio_format.h"
#include "aqua/audio/audio_switch_result.h"
#include "aqua/audio/capture/capture_state.h"
#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/devices/route_policy.h"
#include "aqua/runtime/latency_ledger.h"
#include "aqua/net/address/ip_family.h"
#include "aqua/net/udp/udp_transport.h"
#include "aqua/runtime/runtime_state.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>

namespace aqua::diagnostics {

struct ServerDiagnosticsSnapshot {
    // 诊断字段格式版本：字段改名/语义调整时递增。
    // 2：直通高水位 EWMA 接通（关环/u16 会话 bl_ewma 由恒 0 变活值）；
    //    服务端移除 last_audio_error（de8f19cf / 3226ce79 世代）。
    static constexpr int kDiagFormat = 2;

    // ---- 生命周期 ----
    // 注：音频错误不是诊断快照字段（快照 = 组件状态，不承担错误传递）。
    // 错误经 ServerRuntime::last_audio_error()/audio_error_epoch() 独立
    // 通道上报（与 ClientDiagnosticsSnapshot 同一契约：epoch 变化检测 +
    // 恢复清零语义）。
    runtime::RuntimeState state = runtime::RuntimeState::Created;
    bool capture_running = false;

    // ---- 音频契约（启动时解析的实际值）----
    // audio_format 是**会话格式**（编码器输入：PCM 时就是线上格式；Opus 时是
    // Opus 编码器的 PCM 输入）。capture_format 是采集后端实际打开的格式，两者
    // 在 Opus 会话 / 采集侧重采样时可能不同（设备 44.1kHz → 会话 48kHz）。
    // 采集块/端点/恢复欠账属于 capture_format；时间线跳帧属于会话格式
    // （effective_format_），重采样丢弃属于采集输入格式。
    audio::AudioFormat audio_format { };
    audio::AudioFormat capture_format { };
    // 会话默认/主 codec（服务端自己的流与未表态客户端的下发值）。
    audio::MediaCodecKind codec = audio::MediaCodecKind::Pcm;
    std::uint32_t frame_count = 0;
    // 实际广告的协商能力；次级 codec 因当前格式不可表达时会被 core 关闭。
    bool allow_pcm_connection = false;
    bool allow_opus_connection = false;
    std::string disabled_codec_detail;

    // ---- capture（AudioCaptureStats，WASAPI 等后端统计）----
    struct CaptureStats {
        std::uint64_t audio_events = 0;
        std::uint64_t packet_queries = 0;
        std::uint64_t packet_empty = 0;
        std::uint64_t packets_ready = 0;
        std::uint64_t get_buffer_success = 0;
        std::uint64_t callbacks = 0;
        std::uint64_t silent_callbacks = 0;
        // ---- 事件饥饿（只记录"没有真实数据"，不含任何合成输出）----
        std::uint64_t quiescent_events = 0;
        std::uint64_t quiescent_ms = 0;
        audio::AudioCaptureState state = audio::AudioCaptureState::Active;
        // 最近一次恢复时的时间线欠账（采样帧）：源停顿后媒体时间戳前进了多少。
        std::uint64_t last_resume_gap_frames = 0;
        // 时间线自己算出的一次空洞（毫秒）：与上面那个**不同源**——上面是采集后端
        // 报的"恢复欠账"，这里是 CaptureTimeline 按块间 qpc 差补进时间戳的量。
        // 采集重启（换设备）时后端计数可能仍是 0，而时间线确实跳了 100 ms，
        // 客户端因此会听到一次拼接。两个数分开报才看得出是哪一类。
        double last_timeline_gap_ms = 0.0;
        // 时间线累计跳过的源内容帧数（切歌缺口 + 停采 tick）：属于会话格式。
        std::uint64_t timeline_skipped_frames = 0;
        // 重采样器未整块消费的采集输入帧；正常为 0，非 0 表示输出 scratch 跟不上块大小。
        std::uint64_t resample_dropped_frames = 0;
        // 采集侧 SRC（capture_format → audio_format）群延迟（ms）：resample_active=false
        // 表示本会话未配置 SRC（未知，不是 0 延迟），渲染为 —；与账本 src 段同源。
        bool resample_active = false;
        double resample_group_delay_ms = 0.0;

        // ---- 吞吐量（callbacks 只知道"几次"，不知道"多少帧"；仅真实 packet）----
        std::uint64_t captured_frames = 0;
        std::uint64_t captured_bytes = 0;
        // ---- GetNextPacketSize 可变性观测（packet_frames_min=0 = 尚无样本）----
        std::uint32_t packet_frames_last = 0;
        std::uint32_t packet_frames_min = 0;
        std::uint32_t packet_frames_max = 0;
        // ---- quiescence 形状（累计值分不出 100×50ms 与 1×5000ms）----
        std::uint64_t current_quiescent_ms = 0; // 当前这一轮已持续 ms（非 quiescent = 0）
        std::uint64_t max_quiescent_ms = 0; // 本次运行最长一轮 quiescent 时长
        // ---- 端点几何 ----
        // 端点缓冲帧数：采集侧延迟的**硬地板**（WASAPI 实测 1056 帧 @48k = 22ms）。
        std::uint32_t endpoint_buffer_frames = 0; // 0 = 未上报
        // 事件归属契约的可观测量（capture_manager 的同名计数器）：
        // 非零说明 provenance 过滤真的拦下了东西。
        std::uint64_t stale_events_dropped = 0;
        std::uint64_t stale_state_events_dropped = 0;
        // 引擎断流事件次数（AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY：引擎重建渲染
        // 流、切歌的典型场景，xrun 的潜在来源）。
        std::uint64_t data_discontinuity_events = 0;
        // WASAPI capture-clock pair for a single uninterrupted timestamp epoch. Compare
        // endpoints only when pos_valid=true and both snapshots share stream_generation
        // and position_epoch. Validity is explicit because device position may start at 0.
        std::uint64_t stream_generation = 0;
        std::uint64_t position_epoch = 0;
        bool pos_valid = false;
        std::uint64_t position_invalid_events = 0;
        std::uint64_t first_device_position = 0;
        std::uint64_t last_device_position = 0;
        std::uint64_t first_qpc_ns = 0;
        std::uint64_t last_qpc_ns = 0;
        std::uint64_t first_position_captured_frames = 0;
        std::uint64_t last_position_captured_frames = 0;
        std::uint64_t first_position_steady_ns = 0;
        std::uint64_t last_position_steady_ns = 0;
    } capture;

    // ---- capture_switch（CaptureManager 管理级状态，doc/diagnostics.md §3.2）----
    // 与流级 capture.state 正交：这里反映设备切换事务与路由，而非时间轴。
    struct CaptureSwitchStats {
        audio::CaptureSwitchState state = audio::CaptureSwitchState::Inactive;
        // 意图归属（RoutePolicy 的诊断投影；取值即 aqua_route_mode 编码）。
        audio::RouteIntentOwner route = audio::RouteIntentOwner::None;
        audio::AudioCaptureSource source = audio::AudioCaptureSource::OUTPUT_LOOPBACK;
        std::string active_device_id; // 实际 resolve 并成功打开的设备（空 = 未知/未运行）
        std::string requested_device_id; // sticky 用户意图（preferred；空 = 跟随系统）
        audio::SwitchOutcome last_outcome = audio::SwitchOutcome::None;
        audio::AudioError last_switch_error = audio::AudioError::None;
        std::uint32_t last_switch_duration_ms = 0; // 最近一次切换事务耗时（stop->候选链->start）
    } capture_switch;

    // ---- packetizer（时间线层：块 -> 环，打包在各流切分器）----
    struct PacketizerStats {
        std::uint64_t input_blocks = 0;
        std::uint64_t input_bytes = 0;
        std::uint64_t frames_emitted = 0; // 写入环的帧数
        std::uint64_t rejected_unaligned_blocks = 0; // 非整帧倍数的块（无可信帧数，丢弃）
    } packetizer;

    // ---- AudioBlockRing（共享 PCM 环：capture RT -> 各流切分器）----
    struct RingStats {
        std::uint64_t written_frames = 0;
        // **真正的丢帧**：每流切分器因读者掉队而跳过的帧数。环自身的"回绕量"
        // 刻意不报：它只说明写位置转了几圈，与有没有丢音频无关，容易被当成丢帧率。
        std::uint64_t skipped_frames = 0;
        // 积压的**时间**维度：已写入但还没被最慢的流取走的音频时长（ms）。
        // 稳态应近 0（编码线程数据驱动）；持续增长说明编码侧跟不上采集。
        double backlog_ms = 0.0;
    } ring;

    // ---- dispatcher（编码线程 + 发送线程）----
    struct DispatcherStats {
        // 块龄：连续真实音频块的块首样本被采集 -> 写入环（引擎块大小对延迟的贡献）。
        // 静默块 / 时间线 tick / 停采后首个块 / 秒级离群值不计入：它们的 QPC
        // 可能被引擎成簇唤醒拖旧，会把“静默 → 播放”时的均值拉成几秒。
        double block_age_ms = 0.0;
        double block_age_p99_ms = 0.0; // 以最大值近似（无分位数埋点）
        // 编码耗时（µs）：基础判据——若 p99 接近 packet interval，编码就
        // 不能留在 RT 路径上（解耦架构里它只阻塞编码线程，不拖发送节拍）。
        double encode_mean_us = 0.0;
        double encode_p99_us = 0.0;
        double encode_max_us = 0.0;
        std::uint64_t frames_encoded = 0;
        std::uint64_t frames_broadcast = 0;
        std::uint64_t frames_without_clients = 0;
        std::uint64_t encode_failures = 0;
        std::uint64_t dispatch_failures = 0; // wire 编码失败 / broadcast 失败
        std::uint64_t dropped_frames = 0; // 编码->发送交接队列满丢（各流合计）。
            // 发送侧晚醒丢拍的证据是 phase_resets，两者口径不同。
        std::uint64_t published_frames = 0; // capture 写环后的唤醒通知次数
        std::uint64_t worker_wakeups = 0;   // 编码线程实际睡下又被唤醒的次数

        // ---- pacing / 有界追赶 ----
        std::uint64_t paced_sends = 0; // 发送线程实发的帧数（含追赶补发）
        // 追赶证据：发送线程晚醒时一次唤醒补发多帧（≤ DISPATCH_MAX_CATCHUP_BURST）。
        // catchup_drains 计补发的总帧数（每次实发-1 累加），不是 episode 数；
        // 单凭它不能证明 worker 饿死，结合 cu_burst/cu_reset 与客户端缺口判断。
        std::uint64_t catchup_drains = 0;
        std::uint64_t catchup_bursts = 0; // 发生追赶的唤醒次数（一次唤醒实发 ≥2 帧）
        std::uint32_t max_burst = 0;      // 单次唤醒最大实发帧数
        std::uint64_t phase_resets = 0;   // 晚醒超追赶上限且仍有帧未发（真丢拍）次数，正常应为 0
    } dispatcher;

    // ---- net：UDP 数据面 + session ----
    struct Net {
        // 逐族 transport 计数与队列（INV-6：绑定/通告/诊断/统计都逐族）。
        // served_* 用于区分"**没配**这一族"与"配了但零流量"——后者才是故障信号，
        // 只报合计会把这两件事混成同一行数字。
        struct PerFamilyTransport {
            net::UdpTransportStats v4 { };
            net::UdpTransportStats v6 { };
            bool served_v4 = false;
            bool served_v6 = false;

            [[nodiscard]] net::FamilySet served() const noexcept
            {
                return net::FamilySet { served_v4, served_v6 };
            }

            // 两族合计（既有诊断口径：渲染的紧凑行使用它）。
            // 由两个分项相加得到，不额外维护第二份总量 —— 不存在漂移的可能。
            // tx_queue_depth 是瞬时量，取较大者（相加无意义）。
            [[nodiscard]] net::UdpTransportStats total() const noexcept
            {
                auto t = v4;
                t.rx_packets += v6.rx_packets;
                t.rx_bytes += v6.rx_bytes;
                t.rx_errors += v6.rx_errors;
                t.rx_unreachable += v6.rx_unreachable;
                t.tx_packets += v6.tx_packets;
                t.tx_bytes += v6.tx_bytes;
                t.tx_errors += v6.tx_errors;
                t.tx_dropped += v6.tx_dropped;
                t.tx_enqueue_failures += v6.tx_enqueue_failures;
                t.tx_queue_depth = std::max(t.tx_queue_depth, v6.tx_queue_depth);
                // 连续错误数取较大者（"正在退避"是状态量，相加无意义），
                // 错误码取非零的那个（一族干净时它的 last_error_code 为 0）。
                t.rx_consecutive_errors = std::max(t.rx_consecutive_errors, v6.rx_consecutive_errors);
                if (t.rx_last_error_code == 0) {
                    t.rx_last_error_code = v6.rx_last_error_code;
                }
                return t;
            }
        } transport;
        // heartbeat（client→server 唯一包型：建立 + 续命）/ 协议分类。
        // 合计沿用既有诊断口径；逐族分项是 INV-6 的兑现：收包健康检查必须按族判定
        // "这一族的 heartbeat 停了没有"——合计口径下 v4 在跳时会掩盖 v6 收包路径死亡
        // （见 ServerRuntime::check_udp_receive_health）。两族恒满足 合计 == v4 + v6。
        std::uint64_t heartbeat_received = 0;
        std::uint64_t heartbeat_rejected = 0;
        std::uint64_t heartbeat_received_v4 = 0;
        std::uint64_t heartbeat_received_v6 = 0;
        std::uint64_t heartbeat_rejected_v4 = 0;
        std::uint64_t heartbeat_rejected_v6 = 0;
        std::uint64_t sessions_established = 0;
        std::uint64_t sessions_refreshed = 0;
        std::uint64_t heartbeat_ack_attempts = 0;
        std::uint64_t malformed_datagrams = 0;
        std::uint64_t non_heartbeat_datagrams = 0;
    } net;

    // ---- session（SessionManager::Stats + 当前存活数）----
    struct SessionStats {
        std::size_t active = 0; // 当前仍存在的 session 数
        std::uint64_t created = 0;
        std::uint64_t connected = 0;
        std::uint64_t refreshed = 0;
        std::uint64_t removed = 0;
        std::uint64_t expired = 0;
        std::uint64_t removed_by_clear = 0;
        // 活跃度年龄：active 只说"有几个"，不说"它们多久没动"。
        // "active=1 但 oldest_age=29s"意味着那个 session 下一轮就会被 reap
        // （session_timeout 默认 5s）——半死的连接在聚合计数里完全看不出来。
        // 多 session 时 oldest 比单一 age 更有意义（最老的那个才是要死的）。
        // SessionManager::activity_age() 早就写好了，此前**零调用点**。
        std::size_t activity_count = 0; // 有活跃度记录的 session 数
        std::uint64_t activity_oldest_age_ms = 0; // 最老的那个多久没动（ms，距上次
            // 控制面 keepalive；1Hz keepalive 下是锯齿状）
        std::uint64_t activity_newest_age_ms = 0; // 最新的那个多久没动（ms）
        std::uint64_t session_age_ms = 0; // **存活时长**：最老的那个 session 连了
            // 多久（ms，距 created_at）。与上面的活跃年龄是两个不同的量——后者是
            // 锯齿状的，单看它容易误判成"会话在反复重建"。
    } session;

    // ---- 延迟账本----
    // 采集端点缓冲（ep）→ 采集 SRC 群延迟（src）→ 采集块首样本 → 写环（blk）→
    // 环积压（lag）→ 编码（enc）。服务端没有独立的总延迟测量，所以 total = 各段
    // 之和（`total_measured=false`），账本可读但不能当校验；端到端的校验在客户端。
    LatencyLedger ledger;
};

} // namespace aqua::diagnostics

#endif // AQUA_RUNTIME_SERVER_DIAGNOSTICS_SNAPSHOT_H
