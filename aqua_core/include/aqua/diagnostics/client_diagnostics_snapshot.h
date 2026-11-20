#ifndef AQUA_DIAGNOSTICS_CLIENT_DIAGNOSTICS_SNAPSHOT_H
#define AQUA_DIAGNOSTICS_CLIENT_DIAGNOSTICS_SNAPSHOT_H

// Client 诊断聚合快照：一次调用采集 ClientRuntime / UdpClient / 播放窗口 /
// playback 消费侧的全部诊断量。CLI 调试日志与 C API（Android/GUI 前端）共用
// 这一份字段契约，避免两个前端各自维护一套字段集合。
//
// 值语义 POD；各字段为原子近似读值（relaxed），多线程并发下字段之间不保证
// 一致，仅供监控/显示使用，不用于控制决策。由
// ClientRuntime::take_diagnostics_snapshot() 采集，可在任意线程调用。

#include "aqua/audio/audio_error.h"
#include "aqua/audio/devices/route_policy.h"
#include "aqua/audio/playback/audio_playback.h"
#include "aqua/audio/playback/playback_manager.h"
#include "aqua/audio/playback/playback_state.h"
#include "aqua/diagnostics/latency_ledger.h"
#include "aqua/diagnostics/lead_trend.h"
#include "aqua/net/udp/udp_transport.h"
#include "aqua/runtime/runtime_state.h"

// WP-1.5a（#27）早戳测量门控（默认 0 = 快照布局与生产逐位一致）。
#ifndef AQUA_ARRIVAL_EARLY_MEASURE
#define AQUA_ARRIVAL_EARLY_MEASURE 0
#endif

#if AQUA_ARRIVAL_EARLY_MEASURE
#include "aqua/diagnostics/arrival_measure.h"
#endif

#include <cstdint>

namespace aqua::diagnostics {

struct ClientDiagnosticsSnapshot {
    // 诊断字段格式版本：字段改名/语义调整时递增（改名表见 doc/diagnostics.md）。
    static constexpr int kDiagFormat = 3;
    // ---- 生命周期 ----
    // 注：音频错误不是诊断快照字段（快照 = 组件状态，不承担错误传递）。
    // 错误经 ClientRuntime::last_audio_error()/audio_error_epoch() 独立
    // 通道上报（epoch 变化检测 + 恢复清零语义）。
    runtime::RuntimeState state = runtime::RuntimeState::Created;
    bool playback_running = false;
    // 本地播放生命的平行状态维度（playback_switching_design.md §3）。
    audio::PlaybackState playback_state = audio::PlaybackState::Inactive;

    // ---- 播放路由与切换事务（playback_switching_design.md §9）----
    // 意图归属（RoutePolicy 的诊断投影；取值即 aqua_route_mode 编码）。
    audio::RouteIntentOwner route_mode = audio::RouteIntentOwner::None;
    // 最近一次切换事务的结果（None = 尚未发生切换）。
    audio::SwitchResult switch_result { };
    // 请求设备（User 归属时有值；空 = 无显式请求）。
    audio::AudioDeviceId requested_device_id;

    // ---- net：UDP 数据面 + heartbeat 建连/续命 ----
    struct Net {
        // heartbeat 建连握手 / 稳态路径探活（字段名为历史契约，含义见 udp_client.h）
        std::uint64_t heartbeat_ack_count = 0; // 收到的 ACK 总数（建连确认 + 稳态回执）
        // 测试注入丢弃的音频包累计数（--drop-audio-percent；0 = 未注入）。
        std::uint64_t injected_audio_drops = 0;
        std::uint32_t heartbeat_ack_misses = 0; // 当前连续未收到 ACK 的 heartbeat 数
        std::int64_t heartbeat_ack_age_ms = 0; // 距最近一次 ACK 的毫秒数
        bool heartbeat_failed = false; // liveness 失败锁存（握手期/稳态任一超限即置位，只置一次）
        std::uint64_t heartbeat_handshake_send_attempts = 0; // 握手期 heartbeat 发送总数（建连后冻结）
        std::uint64_t heartbeat_ack_miss_events = 0; // miss tick 累计数（阈值穿越不单独计数）
        // ---- Phase 0 网络观测（JitterEstimator 纯观察：只进诊断，不驱动 JB）----
        double estimator_jitter_ms = 0.0; // RFC 3550 interarrival jitter（观测量 ≠ target）
        double estimator_base_delay_ms = 0.0; // 路径底噪（transit 累积最小）
        double estimator_transit_ms = 0.0; // 当前相对 transit
        double estimator_transit_level_ms = 0.0; // transit 慢跟随电平（EWMA，纯诊断）
        std::uint64_t estimator_transit_step_events = 0; // 单包 |Δtransit| 超阈值的次数
        double estimator_last_transit_step_ms = 0.0; // 最近一次台阶的带符号幅度
        std::uint64_t estimator_reordered_packets = 0; // 乱序到达（窗内落后）
        std::uint64_t estimator_duplicate_packets = 0; // 重复到达
        std::uint64_t estimator_late_packets = 0; // 落后观测窗之外
        // transport 计数与队列
        net::UdpTransportStats transport { };
        // datagram 分类计数
        std::uint64_t audio_frames_accepted = 0;
        // 音频接收序列缺口统计（见 UdpClient）：“收到流出现缺口”，非直接叫丢包。
        std::uint64_t rx_audio_sequence_gap_events = 0;
        std::uint64_t rx_audio_sequence_missing_frames = 0;
        std::uint64_t malformed_datagrams = 0;
        std::uint64_t unexpected_sender_datagrams = 0;
        std::uint64_t wrong_session_acks = 0;
        std::uint64_t audio_payload_mismatches = 0;
        std::uint64_t non_audio_datagrams = 0;
    } net;

    // ---- 播放窗口：PacketStore + PlayoutController（唯一持时窗口）----
    // 旧 JitterBuffer 的水位/回合/episode 概念已随组件删除；这里只描述
    // "现在持着多少、播放头在哪、补偿做了什么"。
    struct PlayoutWindow {
        bool enabled = false; // false = 尚未建立（未连上 / 未启动）
        std::uint32_t capacity_slots = 0;
        double packet_ms = 0.0; // 一槽的毫秒数（快照边界由 F / rate 算出）
        bool anchored = false; // 播放头已锚定
        std::uint64_t play_sequence = 0;
        // P1.0a：到达前沿（已见最大扩展序号，含越窗拒绝）与 exact media 前沿
        //（已接受 u64 包的最大 media_frame）。稳态下 media_frontier/F == frontier。
        std::uint64_t frontier = 0;
        std::uint64_t media_frontier = 0;
        std::uint64_t epoch = 0; // 每次重锚 +1
        // lead 与目标（槽 / 毫秒同快照）
        std::uint32_t lead_slots = 0;
        double lead_ms = 0.0;
        double lead_p50_ms = 0.0;
        double lead_p99_ms = 0.0;
        std::uint64_t lead_over_double_target = 0;
        std::uint32_t target_slots = 0;
        double target_ms = 0.0;
        double init_target_ms = 0.0;
        std::uint64_t target_changes = 0;
        // 开播那一次：起始深度与被跳过的槽（整段会话内恒定，诊断用）。
        double start_lead_ms = 0.0;
        double start_skip_ms = 0.0;
        // 稳态前推次数（正常应恒为 0：播放头只按消耗前进）。
        std::uint64_t forward_jumps = 0;
        std::uint64_t reanchor_count = 0;
        std::int32_t last_reanchor_reason = 0; // audio::PlayoutReanchorReason
        // P0.6c：后退重锚触发源（deficit/consecutive/fraction 投递成功数）与
        // 压制原因（cooldown/gate；pending 另计 dropped）区分，e2e 对账用。
        std::uint64_t reanchor_deficit_posts = 0;
        std::uint64_t reanchor_consecutive_posts = 0;
        std::uint64_t reanchor_fraction_posts = 0;
        std::uint64_t reanchor_suppressed_cooldown = 0;
        std::uint64_t reanchor_suppressed_gate = 0;
        double rate_ratio = 1.0; // 速率执行器当前倍率（1.0 = 不修正）
        // 端到端（客户端侧）：到达 → 开播；e2e = age + 端点自报延迟。
        double playout_age_ms = 0.0;
        double playout_age_p99_ms = 0.0;
        double playout_age_max_ms = 0.0;
        double e2e_ms = 0.0;
        // 解码耗时（µs）：P0 判据——p99 决定解码能否留在 callback。
        double decode_mean_us = 0.0;
        double decode_p99_us = 0.0;
        double decode_max_us = 0.0;
        // 累计计数（自本次播放建立起，读后不清零）。
        std::uint64_t pull_calls = 0;
        std::uint64_t pull_frames = 0;
        std::uint64_t pull_silence_frames = 0;
        std::uint64_t missing_slots = 0;
        std::uint64_t marker_slots = 0;
        std::uint64_t late = 0;
        std::uint64_t out_of_window = 0;
        std::uint64_t plc_slots = 0;
        std::uint64_t fill_slots = 0;
        std::uint64_t plc_fail_slots = 0;
        std::uint64_t decode_fail_slots = 0;
        // 派生比值（与上面的计数同快照）。
        double underrun_ratio = 0.0; // missing_frames / pull_frames
        double fill_duty = 0.0; // fill_slots × F / pull_frames
        // 流重启（设备切换 / 停顿恢复）触发的重锚累计，与 reanchor_count（网络缺口 /
        // 时间戳跳变）分开计;两者都推进 epoch。epoch > reanchor_count 即由此而来。
        std::uint64_t stream_restart_reanchors = 0;
        // 掩盖分类（P0.6）：源断档静音槽（marker 佐证，不碰解码器状态）/ 网络丢包
        // PLC/fill 槽。源断档永不抬 target，网络丢包才快攻抬 T。
        std::uint64_t conceal_source_slots = 0;
        std::uint64_t conceal_loss_slots = 0;
        // 渲染断流（设备回调空档 > 端点几何阈值）触发的恢复次数（P0.3）。
        std::uint64_t render_gap_events = 0;
        // P1.1b：状态机恢复计数（与 reanchor_count 分开）。u64 恢复走 DropToTarget/Resync，
        // reanchor_count/reanc_src 在 u64 下趋零（push 不再投递）；drop/resync 才是 u64 恢复信号。
        std::uint64_t drop_events = 0;      // DropToTarget 次数（高水位/OOW/卡死/hold 超时）
        std::uint64_t drop_frames = 0;      // DropToTarget 累计跳过帧
        std::uint64_t resync_events = 0;    // Resync（generation/SSRC 变化）次数
        // P0.5a：target 决策可解释性——实测到达节奏 P99（ms，<0=未建立）与运行期
        // target 地板（ms）。两者驱动 T，进日志才能解释 tgt 为何是该值。
        double arrival_gap_p99_ms = -1.0;
        double target_floor_ms = 0.0;
        // P1.2e：速率环 PI/FF + 漂移地板观测（u64；u16 纯 P，rate_integral/drift_floor 恒 0）。
        double drift_ppm = 0.0;      // 源时钟漂移前馈估计（ppm；源快于设备为正，源慢为负）
        bool drift_valid = false;    // 连续无源 gap ≥60s EWMA 且样本足够（false → FF=0）
        double bl_ewma_ms = 0.0;     // 速率环滤波后水位（ms，PI 实际输入）
        double rate_integral = 0.0;  // PI 积分项（相对量；稳态 → drift_true − drift_ff）
        double drift_floor_ms = 0.0; // T 地板漂移项（ms；与几何地板取 max 后驱动 T）
        // P1 C7 改动 5：锁死归因观测（C API 33–40 / 索引 32–39，末尾追加）。
        std::uint32_t playout_state = 0;        // audio::PlayoutState 0–6
        std::uint64_t play_floor_slot = 0;      // store 落地 play floor（have=false → 0，N3）
        std::int64_t arrival_ahead_slots = 0;   // §V5：ah=A−H_slot=frontier−floor(media_frontier/F)−1（槽单位、向下取整，<1 槽量化误差；仅 u64 有效，u16=0 哨兵；稳态 −1，>0=到达领先内容前沿，锁死最早期指标）
        std::uint32_t consecutive_oow = 0;      // 连续越窗瞬时值
        std::uint32_t max_target_slots = 0;     // T_max（u64 cap−headroom / u16 cap−2，N1；2ms 下 45/53）
        std::uint32_t target_headroom_slots = 0; // headroom（u64 由 target_headroom_ms=20ms 折槽 ceil(20/packet_ms)，2ms→10 / u16 恒 2，N1 同守卫派生）
        std::uint64_t forward_reanchors = 0;    // F2 前向重锚计数（文本键 freanc，区别于 fwd）
        std::uint32_t last_drop_reason = 0;     // audio::DropReason（§5 C1）
        // P2pre-3 observe-only：播放侧反馈快照（update_target 记录，不进 T）。
        // lead/conceal 复用上面的 lead_ms/conceal_loss_slots，不重复。
        std::uint64_t obs_rate_saturated = 0;   // 速率环饱和累计（stage 递增时发布）
        std::int64_t obs_late_deficit = 0;      // late deficit 快照（push strand 喂入）
    } playout;

    // ---- P1.0b 源时钟观测（SourceClockTracker 快照，纯观测，不驱动播放）----
    struct SourceClock {
        bool valid = false;
        std::uint64_t generation = 0;
        std::uint64_t frontier_media = 0; // 已见最大媒体序号（槽量化）
        std::uint64_t exact_source_media = 0; // ext_ts−base（采样帧精确）
        std::uint64_t playhead_media = 0; // play_sequence×F（P1.0b 槽量化）
        std::int32_t gap_cause = 0; // 0 Unknown 1 Source 2 Network
        bool source_silence = false;
        std::uint64_t marker_media = 0;
        std::uint64_t loss_events = 0;
        std::int64_t late_deficit = 0;
    } source_clock;

    // ---- 目标水位的决策输入（回答"target 为什么是这个值"）----
    struct PlayoutDecision {
        bool adaptive = false; // --jb-fixed-target 时为 false
        std::uint32_t geometric_floor_slots = 0; // 一次 callback + 一个采集块
        double tail_p99_ms = -1.0; // 尾部达分位；<0 = 窗口未满
        std::uint64_t tail_samples = 0;
        std::uint64_t stall_events = 0;
        double stall_peak_ms = 0.0;
        double last_stall_gap_ms = 0.0;
        double arrival_interval_ms = 0.0;
    } playout_decision;

    // ---- playback 消费侧（ClientRuntime 自有统计，跨 JB/playback 观测）----
    struct PlaybackStats {
        std::uint64_t pull_calls = 0;
        std::uint64_t pull_frames = 0;
        std::uint64_t pull_silence_frames = 0;
        std::uint64_t format_stage_overflows = 0; // RT pull 超出预分配 map scratch / 几何契约次数
    } playback;

    // ---- playback 输出流实际运行参数（后端 open 后回读；backend=None = 未运行）----
    audio::AudioStreamInfo stream;

    // ---- 播放设备切换事务序号（末尾追加）----
    // 每笔切换事务（成功 / 回滚 / 兜底 / 链耗尽）递增一次。outcome+error 只能
    // 表达"最近一次结果"，两笔不同事务可能完全相同（都是 Switched+None），
    // UI 需要序号才能判定"又切了一次"。设备 id 在部分平台回读为空，不能当
    // 唯一判据。来源：PlaybackManager::switch_seq()。
    std::uint32_t switch_seq = 0;

    // =====================================================================
    // 第二轮诊断扩充（2026-10-19；**全部末尾追加，排在 switch_seq 之后**——
    // C API 只能末尾追加才保 ABI，见 aqua_capi.h 的约定）
    //
    // 统一单位规则：**内部计量一律 frames / slots / ns**，任何 *_ms 只在
    // 快照边界按 F/sample_rate 派生（音频格式会变，ms↔帧的换算随之变化，
    // 拿 ms 做内部量会在换格式时静默失真）。
    // =====================================================================

    // ---- 输出流：引擎周期与格式协商（回答"这一拍到底多大、谁在重采样"）----
    struct StreamEx {
        std::uint32_t engine_period_frames = 0; // **选定**的引擎周期（WASAPI 传给
            // InitializeSharedAudioStream 的那个；frames_per_burst 历史上存的是
            // fundamental，两者在 requested==0 时可能差数倍——几何地板修正后
            // 以本字段为准）。AAudio = burst size。
        std::uint32_t engine_period_min_frames = 0; // 设备允许的最小周期（0 = 未上报）
        std::uint32_t engine_period_max_frames = 0; // 设备允许的最大周期（0 = 未上报）
        std::uint32_t engine_period_default_frames = 0; // 引擎默认周期（0 = 未上报）
        std::uint32_t engine_period_fundamental_frames = 0; // 引擎基本周期（选定周期的
            // "粒度单位"：选定周期必是它的整数倍，两个都报出来才解释得了
            // "周期为什么是 336 而最小周期是 48"）
        bool engine_resampling = false; // 端点混音格式的采样率/声道数与请求格式
            // 不同 ⇒ 引擎要做重采样/混音转换（OS SRC 在线路里——Windows 上音频
            // 发飘/发晚的头号原因）。纯位深/编码差异不置位（等精度转换，无害）。
        std::uint32_t mix_sample_rate = 0; // 端点混音格式采样率（0 = 未上报）
        std::uint32_t mix_channels = 0; // 端点混音格式声道数（0 = 未上报）
        // ---- 输出侧延迟（2026-10-19 补）----
        std::uint32_t buffer_size_frames = 0; // 后端实际缓冲帧数（AAudio = 真正
            // 决定输出延迟的 buffer size；WASAPI = 端点缓冲）。0 = 未上报
        std::uint32_t output_buffering_frames = 0; // **此刻**压在输出设备缓冲里的
            // 帧数（= 输出侧延迟地板；除以采样率即毫秒）。0 = 未上报
        // ---- IAudioClock（WASAPI，2026-10-20）：端点**自己报**的时钟 ----
        // 与上面的 output_buffering_frames 是两条独立证据：那个是我们的记账差，
        // 这三个是端点自报。AAudio 无 IAudioClock 接口 = 0（未上报）。
        std::uint64_t endpoint_latency_ns = 0; // 端点自报输出延迟（ns）
        std::uint64_t clock_position_ticks = 0; // 设备播放位置
        std::uint64_t clock_frequency_hz = 0; // 设备时钟频率（漂移的分母）
    } stream_ex;

    // ---- playback 消费侧补充（后端层计数 + RT 回调几何）----
    struct PlaybackEx {
        std::uint64_t stale_events_dropped = 0; // 播放事件因过期被丢弃的次数
            // （PlaybackManager 契约的"唯一可观测量"——文档钦定却从未暴露）
        std::uint64_t empty_event_skips = 0; // WASAPI：事件到了但端点缓冲**已满**、
            // 无事可写而跳过渲染的次数。⚠️ **不是 underrun**（缓冲满 = 设备还没
            // 消费完 = 我们跑在设备前面）；"我们迟到了"看 catchup_frames 偏大。
            // AAudio 侧的 xrun_count 才是真正的欠载计数，两边语义不可互换。
        std::uint32_t catchup_frames = 0; // 上一次事件时可写的帧数（≈ 迟到多少帧；
            // 正常 ≈ 引擎周期，**远大于周期即"我们迟到了"**）
        std::uint32_t catchup_frames_max = 0; // 本次运行最大可写帧数
        std::uint32_t callback_frames = 0; // 最近一次设备回调请求的帧数
            // （几何地板的权威输入；stream.frames_per_burst 是启动期回退值）
        bool sample_rate_adjusted = false; // AAudio：系统 SRC 改过采样率（WASAPI 恒 false）
        // ---- 回调开销（2026-10-20）：**ns** 口径，只量 frame_callback 本身 ----
        // "这一拍还能不能更短"唯一的判据是 cost 与引擎周期的比值（不是 ms：
        // 换采样率/换周期后 ms 的含义就变了）。overruns 才是"这一拍来不及"。
        std::uint64_t callback_cost_ns = 0; // 最近一次
        std::uint64_t callback_cost_max_ns = 0; // 本次运行峰值
        std::uint64_t callback_overruns = 0; // cost > 引擎周期 的次数
    } playback_ex;

    // ---- 网络：退避 / 错误分类 / 观测分母 / 对端身份 ----
    struct NetEx {
        std::uint32_t rx_consecutive_errors = 0; // 连续收包错误数（退避判定量；
            // >0 = 接收路径正在指数退避，直接是延迟贡献项）
        std::int32_t rx_last_error_code = 0; // 最近一次收包错误的原始错误码
            // （WSAEMSGSIZE / WSAENOBUFS / socket 死亡的处置完全不同）
        std::uint64_t estimator_packets = 0; // estimator 观测包总数（丢包率的分母）
        std::uint64_t estimator_gap_events = 0; // estimator 的 seq 缺口事件数
        std::uint64_t estimator_missing_packets = 0; // estimator 累计缺失包数
        std::uint64_t estimator_timeline_gap_events = 0; // 源虚拟跳变事件数（非网络丢包）
        std::uint64_t estimator_timeline_gap_packets = 0; // 源虚拟跳变累计跳过槽数
        // 时钟 marker 佐证（P3 并列观测）：marker 与成比例启发式的一致率。
        std::uint64_t markers_received = 0; // 收到的时钟 marker 总数（UdpClient）
        std::uint64_t estimator_markers_noted = 0; // estimator 收到的 marker 总数
        // P4b 纯 marker 权威（source_skip=有 marker）;下列为与影子启发式的 A/B 对照。
        std::uint64_t estimator_marker_confirmed_skips = 0; // marker 判跳变且影子启发式同意
        std::uint64_t estimator_marker_heuristic_only_skips = 0; // 无 marker 判丢包但启发式会判跳变（marker 丢失信号）
        std::uint64_t estimator_marker_only_skips = 0; // marker 判跳变但启发式漏判（非成比例）
        bool estimator_base_set = false; // base_delay 是否已确立（0 = 未建立，不是真为 0）
        bool udp_address_from_sentinel = false; // 服务端通告了 0.0.0.0，数据面因此
            // 复用控制面地址——一整类"地址看起来不对"的自证
        std::int32_t udp_family = 0; // 数据面实际使用的族（0=未知 4=IPv4 6=IPv6）
        // 实际对端（观测值）：服务端**真正**回话的地址。它可能与通告地址不同
        // （NAT / 多网卡 / 通告的是通配地址），而通告地址与实际地址此前只出现在
        // aqua_connect_result_t 里，不在诊断快照里——"我到底在跟谁说话"这个问题
        // 在诊断侧无从回答。空 = 尚未学到（还没收到过对端回包）。
        std::string learned_peer_endpoint; // "ip:port"
        // ---- P2 A1 六分类丢包分账（末尾追加；C API/JNI/Kotlin/GUI 同步后置 WP）----
        // estimator 的 loss_gap 总账按 diff 拆三账（和 = loss_gap_events）：
        // pure（|diff|≤2ms）/ early（diff<−2ms）/ delay（2ms<diff≤stall 阈值）。
        // delay 进 tail/J 不进 arrival（控制相关净增量）；pure/early 全排除。
        std::uint64_t estimator_loss_pure_events = 0; // 纯丢包（diff≈0）事件数
        std::uint64_t estimator_loss_early_events = 0; // 丢包恢复包早到事件数
        std::uint64_t estimator_loss_delay_events = 0; // 丢包伴随亚阈延迟事件数
    } net_ex;

    // ---- 抖动缓冲：第三项序列 + 开关可见性（0 = 没触发 还是 功能没开？）----
    struct RemoteFormat {
        std::uint32_t sample_rate = 0;
        std::uint32_t channels = 0;
        std::int32_t encoding = 0; // audio::PcmEncoding
        std::uint32_t bitrate_kbps = 0;
        std::uint32_t frame_count = 0; // 每包采样帧数 F（槽→ms 换算的另一个输入）
    } remote;

    // ---- lead 趋势（S3）：回答"水位为什么在慢慢变" ----
    // 瞬时 lead 每拍都在抖；斜率才区分得开"时钟漂移"（单向、分钟级）、
    // "网络丢包"（伴随 underrun）与"源暂停"（S6 之后不再产生 underrun）。
    LeadTrend::Stats lead_trend;

    // ---- 延迟账本（P4）----
    // 到达 → 解码 → 存店等待 → 端点缓冲 → 出声。各段互不重叠，总和应与 e2e 对上；
    // `unaccounted` 就是"有环节没记账"的量化值，应当接近 0。
    LatencyLedger ledger;

#if AQUA_ARRIVAL_EARLY_MEASURE
    // ---- WP-1.5a 早戳测量诊断（宏门控，末尾追加；只进诊断，不进控制）----
    // 三戳分离：early_ns（IOCP dequeue 早戳）/ strand_start_ns（strand 入口）/
    // current_arrival_ns（udp_client 原 now()，测量期控制输入仍用它，口径不漂移）。
    // queue_only = strand_start − early（纯 strand 排队，transport 侧）；
    // arrival_noise = current − 末片 early（含 transport 统计 + 帧组装，client 侧）。
    // 分布为窗口统计（take 语义：每次快照读出并清零）。C API/JNI/Kotlin/GUI
    // 同步后置（本 WP 不做）；宏 OFF 时本块不存在，快照布局与生产一致。
    struct ArrivalEarlyMeasure {
        ArrivalMeasureStats queue_only;
        ArrivalMeasureStats arrival_noise;
        std::uint64_t last_early_ns = 0; // transport 最近一次成功收包早戳
        std::uint64_t last_strand_start_ns = 0; // 对应 strand 入口戳
        std::uint64_t last_frame_early_ns = 0; // 最近完成帧的末片早戳
        std::uint64_t last_arrival_noise_ns = 0; // 最近帧的 arrival_noise 原始样本
    } arrival_early_measure;
#endif
};

} // namespace aqua::diagnostics

#endif // AQUA_DIAGNOSTICS_CLIENT_DIAGNOSTICS_SNAPSHOT_H
