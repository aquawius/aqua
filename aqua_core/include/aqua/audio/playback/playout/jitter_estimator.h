#ifndef AQUA_AUDIO_PLAYBACK_PLAYOUT_JITTER_ESTIMATOR_H
#define AQUA_AUDIO_PLAYBACK_PLAYOUT_JITTER_ESTIMATOR_H

// 纯网络观测量（只观察，不驱动播放）。
//
// 职责边界（见 doc/client_playback.md §4）：
//   JitterEstimator = 只负责观察网络（arrival statistics、尾部、stall 峰值）
//   PlayoutPolicy   = 用这些观测量计算 target（5s 慢评估）
//   PacketStore / PlayoutController = 负责存储、掩盖、速率与重锚
// Estimator 不直接操作播放窗口，不触发任何 recovery action。
//
// 约束：无 IO、无锁（gauge/counter 用 lock-free 原子对外，x64 上无等待）、
// 无动态分配、O(1) 每包。实例只在 UDP/network push strand 上 update，
// pull/RT playback 侧只读 estimates() 快照。
//
// 输入是观测三元组（u64 媒体帧序号 + RTP timestamp + 到达时钟），不依赖播放窗口
// 内部状态：timestamp 跳变/非单调、丢包、乱序在这里只记统计，不产生播放动作。
// 序号是 FrameAssembler 的 u64 frame_index（媒体帧身份），不再截 u16
// 重扩展——wrap/大 gap 下不再选错方向。

#include "aqua/audio/playback/playout/playout_config.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace aqua::audio {

// 滑动观测窗：[max_ext - (W-1), max_ext] 内见过的 seq 标记位。
// duplicate = 窗内已见；reordered = 窗内未见但落后 max（乱但可能有用）；
// late = 落后窗口之外（当前只计数，是否利用由实测数据决定）。
// 窗宽 W 见 config::ESTIMATOR_REORDER_WINDOW_PACKETS（playout_config.h）。

struct JitterEstimates {
    double transit_ms = 0.0; // 相对 transit（随机 offset 已消去，见 transit() 注释）
    // ---- transit 电平（纯诊断，不进控制）----
    // transit 的慢跟随（EWMA，系数见 ESTIMATOR_TRANSIT_LEVEL_GAIN）：抖动只让它轻晃，
    // 路径延迟电平变化（AP 切换/路由跃迁/队列均衡点移动）会让它整段搬家。
    // base 是"历史最好"，level 是"现在在哪"——level - base 持续拉大 = 路径变差。
    double transit_level_ms = 0.0; // transit 慢跟随电平
    std::uint64_t transit_step_events = 0; // 单包 |Δtransit| ≥ 阈值（包单位）的次数
    double last_transit_step_ms = 0.0; // 最近一次台阶的带符号幅度（+ = 路径变差）
    double jitter_ms = 0.0; // RFC 3550 A.8 interarrival jitter J（观测量 ≠ target）
    double base_delay_ms = 0.0; // 路径底噪：transit 累积最小值（非 clock drift 补偿）
    bool base_set = false; // base_delay 是否已确立。**不能拿 base==0 当"未建立"哨兵**：
        // 干净链路上 transit 恒 0，哨兵每包都成立（见 base_set_ 注释）。
    double arrival_interval_ms = 0.0; // 相邻包到达间隔（诊断用）
    // 到达间隔的滑动窗口 P99（ms，排除源断档/stall/纯丢包）：发送/采集节奏的实测上界，
    // 供 target 的 block 项用实测替代写死的 10ms。<0 = 样本不足。
    double arrival_gap_p99_ms = -1.0;
    std::uint64_t packets = 0; // 观测包总数（含 duplicate，不含 SSRC 切换前的旧流）
    std::uint64_t duplicates = 0; // 窗内已见 seq 重复到达
    std::uint64_t reordered = 0; // 落后 max 但在窗内（乱序到达）
    std::uint64_t late = 0; // 落后窗口之外（太晚，当前只计数不利用）
    std::uint64_t gap_events = 0; // ext 跳跃事件（seq 缺口，与播放窗口缺口统计口径独立）
    std::uint64_t missing_packets = 0; // 缺口累计缺失包数
    // 丢包 burst 总数（seq 缺口 + 无 marker + 超出发送时间轴 ≤ 阈值）。与
    // gap_events 并列（gap_events 仍计所有非 marker seq 缺口，含 loss+delay）。
    // 当前为 pure+early+delay 三账之**和**（口径与早先的三分类逐位等价），
    // 分账见末尾 loss_pure_*/loss_early_*/loss_delay_*。
    // 承诺延迟至回填窗（max(50ms,3×ptime)）——窗内回填的瞬态乱序
    // **不计** loss_gap（gap_events 仍立即全量计）；超窗未回填才按 unfilled 承诺。
    // 故本计数只反映**已承诺**的真丢包，estimates() 快照可能滞后真实缺口至多一窗。
    std::uint64_t loss_gap_events = 0; // 丢包 burst 事件总数（pure+early+delay）
    std::uint64_t loss_gap_packets = 0; // 丢包累计缺失包总数
    // 源虚拟跳变（CaptureTimeline 在断档处 seq+ts 同步跳过）：seq 跳了 N 槽、ts 恰好
    // 跳 N×F、到达间隔与发送间隔一致（diff≈0）。这不是网络丢包/断流，单独计数，
    // 不进 gap_events、不抬 stall 峰值。恢复音频前的 marker 提供权威证据；缺 marker
    // 时不再用成比例启发式判源跳变，相应缺口按 stall/loss 规则分类。
    std::uint64_t timeline_gap_events = 0; // 源跳变事件数
    std::uint64_t timeline_gap_packets = 0; // 源跳变累计跳过槽数
    // ---- 时钟 marker 佐证（权威参与分类）----
    // marker 在源跳变恢复前 flush 上线，是 source_skip 的权威证据：有 marker 的
    // seq 缺口归源跳变；无 marker 的缺口按 stall/loss 规则处理，不再靠成比例启发式猜。
    // marker 对任意 seq_gap 生效（含 seq_gap==1 的亚包跳变）。下列计数把权威分类
    // 与影子成比例启发式并列，供 A/B 对照；marker 丢失导致的误判由 mk_heur 监测。
    std::uint64_t markers_noted = 0; // estimator 收到的 marker 总数
    std::uint64_t marker_confirmed_skips = 0; // marker 判源跳变 且 影子启发式同意（成比例）
    std::uint64_t marker_heuristic_only_skips = 0; // 无 marker（不判源跳变）但影子启发式会判跳变（marker 丢失回归信号）
    std::uint64_t marker_only_skips = 0; // marker 判源跳变 但 影子启发式漏判（非成比例/亚包跳变）
    // stall（网络延迟断流，三分类之一）：超出发送时间轴的量
    // excess = 到达间隔 − 发送间隔 **严格**超过 stall 阈值。纯丢包 burst（diff≈0）
    // 归 loss_gap 不在此列；源跳变/源暂停归 timeline_gap。这类事件不进 RFC3550 J
    // （见 jitter_estimator.cpp），只在这里计数。
    std::uint64_t stall_events = 0;
    double last_stall_gap_ms = 0.0; // 最近一次 stall 的到达间隔（RAW legacy 口径，诊断）
    double last_stall_excess_ms = 0.0; // 最近一次 stall 超出发送时间轴的量（诊断）
    // 构造时传入的最终 stall 门（ms；0 = 关检测）与来源。**毫秒是唯一权威口径**：
    // 旧"包周期倍数"字段只存在于 ClientRuntimeConfig 的 C ABI/GUI 兼容路径，
    // auto 解析在 Core 完成（resolve_estimator_stall_threshold_ms），组件不重算。
    // 需要包周期对照时按 packet_ms 现算（纯显示，不是配置口径）。
    double stall_threshold_ms = 0.0;
    aqua::audio::EstimatorStallGateSource stall_threshold_source
        = aqua::audio::EstimatorStallGateSource::Auto;
    // 近期最坏网络断流的衰减最大值（NetEq 式 peak detection）：每次 stall
    // 刷新为 max(峰值, 本次 excess)——buffer 须独自挺过的是超出发送时间轴的
    // 净延迟（三分类，不再取 RAW 间隔；纯丢包的大间隔不进这里）。无 stall
    // 时线性衰减（速率见 config::ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC）。
    // 播放策略用它把 target 抬到能挺过近期最坏间隙的水位——被 stall 门剔除出 J
    // 的尾部由这项补回。
    double stall_peak_ms = 0.0;
    // ---- 尾部直方图（抖动项的输入，唯一的预测项）----
    // 单包绝对偏差 |到达间隔 - 发送间隔| 的滑动窗口 P99。
    // 刻意不用 transit - base：累积最小 base 在持续漂移/阶跃下永不更新，
    // 相对值会永远钉高位；差分天然漂移不变（漂移由 episodes + penalty 负责，
    // margin 只需覆盖网络抖动）。J 是均值，一包噪声就动；P99 只在尾部运动时
    // 搬家，所以拿它当抖动项（诊断 `tailm`/`p99`/`tsamp` 列）。
    // 窗内样本 < ESTIMATOR_TAIL_MIN_SAMPLES 时发布 -1（reset 后同）：controller 按
    // tail<0 取抖动项 0 落地板。**0.0 是合法测量值**（干净链路 P99 就是 0），不能当哨兵。
    double tail_p99_ms = -1.0; // 窗内单包偏差的 P99（ms）；<0 = 无尾部观测
    std::uint64_t tail_samples = 0; // 窗内有效样本数（满窗 = ESTIMATOR_TAIL_WINDOW_PACKETS）
    // ---- 到达丢包六分类分账（末尾追加，保 ABI）----
    // loss_gap_* 保留为**总数**（口径与早先的三分类逐位等价：seq_gap>1 && !source_skip
    // && !excess_gap）。下面三组把它按 diff = arrival_interval − sender_ms 分账
    // （容差 config::ESTIMATOR_LOSS_TOL_MS，ptime 独立）：pure（|diff|≤tol）/ early
    // （diff<−tol）/ delay（tol<diff≤stall_threshold 且非 stall）。三者互斥，
    // 事件/包数之和 = loss_gap_events / loss_gap_packets（stall 检测开启时）。
    // per-consumer：pure/early 不进 tail/J/arrival；delay 进 tail/J、不进 arrival。
    std::uint64_t loss_pure_events = 0; // 纯丢包（diff≈0）事件数
    std::uint64_t loss_pure_packets = 0; // 纯丢包累计缺失包数
    std::uint64_t loss_early_events = 0; // 丢包恢复包早到（diff<−tol）事件数
    std::uint64_t loss_early_packets = 0; // 早到丢包累计缺失包数
    std::uint64_t loss_delay_events = 0; // 丢包伴随亚阈延迟（tol<diff≤阈值）事件数
    std::uint64_t loss_delay_packets = 0; // 亚阈延迟丢包累计缺失包数
};

// Deferred loss commitment.
// A transient seq gap (forward packet, seq_gap>1, no marker, is_loss_gap) is
// NOT counted as loss immediately. It is held here until either every missing
// seq backfills (-> reorder, no loss) or the time window expires with unfilled
// slots (-> real loss, committed for the unfilled count only). The loss class
// is decided at the gap-observation beat using the same classification predicates
// and carried through to commitment, so the three sub-accounts stay mutually
// exclusive and sum to the loss_gap total. gap_events_/missing_packets_ are
// still counted immediately (full diagnostics); only loss_gap_* (and its
// pure/early/delay split) is deferred. Stall-accompanied gaps (excess_gap,
// is_loss_gap=false) never enter here — stall_events stays immediate and the
// controller's stall_clean conjunct protects the clean window.
struct PendingGap {
    std::uint64_t first_missing_seq = 0; // old max_ext_ + 1
    std::uint64_t total_missing = 0; // seq_gap - 1 at observation
    std::uint64_t unfilled = 0; // still-missing count (decremented on backfill)
    std::int64_t deadline_ns = 0; // arrival_ns + effective backfill window
    // 0=pure, 1=early, 2=delay, 3=unclassified (stall detection off: total only,
    // mirrors the total-only case where sub-accounts do not cover it when threshold<=0).
    std::uint8_t loss_class = 0;
};

class JitterEstimator {
public:
    // timestamp_rate_hz = RTP timestamp 时钟（即 sample_rate）；
    // frames_per_packet = 每包媒体帧数（决定包周期，用于 stall/台阶/回填窗）。
    // stall_threshold_ms：**最终毫秒门**（超出发送时间轴的量严格超过它即判 stall，
    // 并从 J 中剔除；0 = 关闭检测，回到裸 RFC 3550）。auto 解析（max(5 ×
    // packet_ms, 15ms)）与 C ABI/GUI 旧包周期字段的换算都在 Core 完成
    // （runtime::resolve_estimator_stall_threshold_ms）：组件只收可直接比较的
    // 毫秒值，不再自己做乘法或套 15ms 地板。默认值只服务单独使用组件的
    // 测试/嵌入方（历史参考几何 10ms/包 → 50ms）。
    // stall_peak_decay_ms_per_sec：stall 峰值的衰减速度（ms/s）。**0 = 峰值永久
    // 保持**（极值实验：把"近期最坏间隙"变成"历史最坏间隙"）；负值 = 默认值。
    // 取值理由见 config::ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC。
    // stall_threshold_source：纯诊断标签（event=playout.stall 的 threshold_source），
    // 不参与判定。
    // 非法参数退化为 rate=1（不崩溃；ClientRuntime 传入前已校验）；非有限/<=0 的
    // 门按 0（关检测）处理。
    explicit JitterEstimator(std::uint32_t timestamp_rate_hz, std::uint32_t frames_per_packet,
        double stall_threshold_ms = config::ESTIMATOR_COMPONENT_DEFAULT_STALL_THRESHOLD_MS,
        double stall_peak_decay_ms_per_sec
        = config::ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC,
        aqua::audio::EstimatorStallGateSource stall_threshold_source
        = aqua::audio::EstimatorStallGateSource::Auto) noexcept;

    JitterEstimator(const JitterEstimator&) = delete;
    JitterEstimator& operator=(const JitterEstimator&) = delete;

    // 观测一个解码后的 Audio 包（push strand 调用；播放窗口是否接受它与此无关，
    // 观测的是网络本身）。arrival_ns = steady 时钟到达时刻。
    // media_sequence = u64 媒体帧序号（frame_index），直接作 extended，不走
    // extend_rtp_sequence。SSRC 变化 = 新流，内部全重置后按首包处理。
    void observe(std::uint64_t media_sequence, std::uint32_t timestamp, std::uint32_t ssrc,
        std::int64_t arrival_ns) noexcept;

    // 记录一个时钟 marker（与 observe 同 strand 调用）。marker 携带源媒体时钟位置，
    // 在源跳变恢复前 flush 上线。这里只置"自上一音频包以来见过 marker"标志，供
    // observe 在做 seq 缺口分类时并列佐证（仅观测，不改分类）。
    void note_marker(std::uint32_t timestamp, std::uint32_t ssrc, std::int64_t arrival_ns) noexcept;

    // 跨线程读快照（supervision/诊断线程）；原子 relaxed 读，不保证多字段一致。
    [[nodiscard]] JitterEstimates estimates() const noexcept;

    // 会话重建时显式重置（SSRC 切换由 observe 内部自动处理）。
    void reset() noexcept;

private:
    const double timestamp_rate_hz_;
    const std::uint32_t frames_per_packet_ = 0; // 每包媒体帧数 F（源跳变成比例判定用）
    const double packet_ms_ = 0.0; // 一个包的媒体时长（ms），stall/台阶阈值的时间基
    // Reorder-backfill window (ns) = max(ESTIMATOR_REORDER_BACKFILL_MS, 3*packet_ms).
    // Time quantity, ptime-decoupled floor; see playout_config.h. Accounting only.
    const std::int64_t reorder_backfill_ns_ = 0;
    const double stall_threshold_ms_ = 0.0; // 最终毫秒门（0 = 关检测；Core 已解析）
    const aqua::audio::EstimatorStallGateSource stall_threshold_source_
        = aqua::audio::EstimatorStallGateSource::Auto; // 纯诊断
    const double transit_step_threshold_ms_ = 0.0; // = packet_ms_ × ESTIMATOR_TRANSIT_STEP_PACKETS
    const double stall_peak_decay_ms_per_sec_ = 0.0; // stall 峰值衰减速率（0 = 不衰减）

    // strand 封闭状态（仅 update 侧读写）。
    bool have_packets_ = false;
    std::uint32_t current_ssrc_ = 0;
    std::uint64_t max_ext_ = 0; // 见过的最大 extended sequence
    std::uint64_t window_bits_ = 0; // [max-63, max] 见位（bit i 对应 max-i）
    std::uint32_t last_timestamp_ = 0;
    std::int64_t last_arrival_ns_ = 0;
    // 自上一个 max 前进音频包以来是否见过 marker（strand 封闭）。note_marker 置位，
    // observe 在处理 max 前进包时取走并清零——跳变恢复音频恰好消费它，正常包把它清掉。
    bool marker_pending_ = false;
    // ---- 待承诺缺口队列 (strand-confined, zero allocation, bounded) ----
    // Fixed ring instead of std::deque to honor the component's no-dynamic-
    // allocation / O(1)-per-packet contract. Capacity is a STORAGE bound (like
    // window_bits_' 64 packets), not the semantic window: the time window
    // (reorder_backfill_ns_) decides commitment. 32 covers the worst realistic
    // pending count (2ms ptime, alternating loss -> a gap every 4ms -> ~13 live
    // within 50ms) with margin. On overflow the OLDEST pending is force-committed
    // (conservative: counts loss early rather than dropping accounting) — a
    // pathological batch-arrival guard, never hit on sane links.
    static constexpr std::size_t kMaxPendingGaps = 32;
    PendingGap pending_gaps_[kMaxPendingGaps] = {};
    std::size_t pending_count_ = 0;
    // Flush every pending whose deadline <= now_ns: unfilled>0 commits loss_gap_*
    // (+ class sub-account) for the unfilled count; unfilled==0 (fully backfilled)
    // commits nothing. Runs at the TOP of observe() for EVERY packet (including
    // behind/first) so deadlines advance with arrivals. No later arrival -> no
    // commitment (stream-stall case; loss does not drive control, benign).
    void flush_pending_gaps(std::int64_t now_ns) noexcept;
    // Commit one pending gap's unfilled slots to the loss counters (class carried
    // from the observation beat). unfilled==0 -> no-op (reorder, not loss).
    void commit_pending_gap(const PendingGap& gap) noexcept;
    // Enqueue a newly observed loss gap; force-commits the oldest on overflow.
    void enqueue_pending_gap(std::uint64_t first_missing_seq, std::uint64_t total_missing,
        std::int64_t deadline_ns, std::uint8_t loss_class) noexcept;
    // transit 锚点（首包 / 时间轴重置时建立；timestamp 随机 offset 在此消去）。
    std::uint32_t anchor_timestamp_ = 0;
    std::int64_t anchor_arrival_ns_ = 0;
    double jitter_ms_ = 0.0;
    double transit_level_ms_ = 0.0; // strand 封闭：transit 慢跟随电平（EWMA）
    double prev_transit_ms_ = 0.0; // strand 封闭：上一样本 transit（台阶做相邻差分）
    double base_delay_ms_ = 0.0;
    // base 是否已确立。不能拿 base == 0.0 当"未初始化"哨兵：干净链路上
    // transit 恒为 0，哨兵每包都成立，首个 spike 会把 base 抬成 spike 值，
    // 相对时延（transit - base）归零——尾部直方图与 base 诊断同时变脏。
    // 必须是原子：诊断快照线程（控制面）经 estimates().base_set 读它，
    // 而它由 observe() 在 push strand 写——普通 bool 就是跨线程数据竞争。
    // （同组的 transit_level_ms_ / prev_transit_ms_ 仍是 strand 封闭的普通值：
    //   它们不进入诊断快照，故无需原子。）
    std::atomic<bool> base_set_ { false };
    // stall 峰值跟踪（strand 封闭）：decayed max of recent stall gaps。
    // stall_peak_last_ns_ = 上次衰减结算时刻；0 = 尚未有结算基线。
    double stall_peak_ms_ = 0.0;
    std::int64_t stall_peak_last_ns_ = 0;
    // 尾部直方图（strand 封闭，抖动项的输入）：单包偏差滑动窗口。
    // ring 存桶序号（止于 ESTIMATOR_TAIL_WINDOW_PACKETS），hist 做增量计数
    // （新样本 +1，滑出样本 -1），P99 每包现算 64 桶线性扫。
    // 约束与 J 本体一致：strand 内 O(1)/零分配/无锁，对外只经原子发布。
    std::uint32_t tail_ring_[config::ESTIMATOR_TAIL_WINDOW_PACKETS] = { }; // 环内样本的桶序号
    std::uint32_t tail_head_ = 0; // 下一个写入位置
    std::uint32_t tail_count_ = 0; // 窗内有效样本数（≤ WINDOW）
    std::uint32_t tail_hist_[config::ESTIMATOR_TAIL_HISTOGRAM_BUCKETS + 1] = { };
    // 到达间隔直方图（与尾部直方图同构）：只收非源断档/非 stall/非纯丢包的
    // 按序到达间隔，P99 作为发送节奏上界（block 项）。strand 封闭，对外经原子发布。
    std::uint32_t arrival_ring_[config::ESTIMATOR_TAIL_WINDOW_PACKETS] = { };
    std::uint32_t arrival_head_ = 0;
    std::uint32_t arrival_count_ = 0;
    std::uint32_t arrival_hist_[config::ESTIMATOR_TAIL_HISTOGRAM_BUCKETS + 1] = { };
    // 控制面日志的里程碑计数（J 从 0 到收敛的 1/16/64/256 样本）。
    // 仅 AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG 开启时递增，缺省构建下恒为 0。
    std::uint64_t jitter_sample_count_ = 0;
    // 台阶日志节流状态（strand 封闭）：首次即时，之后每秒最多一行，行内给增量。
    // 台阶在抖动链路上可能每秒几十次（如 WiFi 批量到达的系统性 +11ms），逐行打会淹掉 debug。
    std::int64_t step_log_last_ns_ = 0;
    std::uint64_t step_log_events_ = 0;
    bool step_log_done_ = false;

    // 对外 gauge/counter（原子，x64 lock-free；诊断线程读）。
    std::atomic<double> transit_ms_ { 0.0 };
    std::atomic<double> transit_level_ms_out_ { 0.0 };
    std::atomic<std::uint64_t> transit_step_events_ { 0 };
    std::atomic<double> last_transit_step_ms_ { 0.0 };
    std::atomic<double> jitter_ms_out_ { 0.0 };
    std::atomic<double> base_delay_ms_out_ { 0.0 };
    // 初值与 reset() / 冷启动门一致：-1 = 无尾部观测（含"构造后、首个包到达前"那一拍）。
    std::atomic<double> tail_p99_ms_out_ { -1.0 };
    std::atomic<std::uint64_t> tail_samples_out_ { 0 };
    std::atomic<double> arrival_gap_p99_ms_out_ { -1.0 };
    std::atomic<double> arrival_interval_ms_ { 0.0 };
    std::atomic<std::uint64_t> packets_ { 0 };
    std::atomic<std::uint64_t> duplicates_ { 0 };
    std::atomic<std::uint64_t> reordered_ { 0 };
    std::atomic<std::uint64_t> late_ { 0 };
    std::atomic<std::uint64_t> gap_events_ { 0 };
    std::atomic<std::uint64_t> missing_packets_ { 0 };
    std::atomic<std::uint64_t> loss_gap_events_ { 0 };
    std::atomic<std::uint64_t> loss_gap_packets_ { 0 };
    std::atomic<std::uint64_t> timeline_gap_events_ { 0 };
    std::atomic<std::uint64_t> timeline_gap_packets_ { 0 };
    std::atomic<std::uint64_t> markers_noted_ { 0 };
    std::atomic<std::uint64_t> marker_confirmed_skips_ { 0 };
    std::atomic<std::uint64_t> marker_heuristic_only_skips_ { 0 };
    std::atomic<std::uint64_t> marker_only_skips_ { 0 };
    std::atomic<std::uint64_t> stall_events_ { 0 };
    std::atomic<double> last_stall_gap_ms_ { 0.0 };
    std::atomic<double> last_stall_excess_ms_ { 0.0 };
    std::atomic<double> stall_peak_ms_out_ { 0.0 };
    // 到达丢包六分类分账（末尾追加，保 ABI；strand 内自增，relaxed 范式同上）。
    std::atomic<std::uint64_t> loss_pure_events_ { 0 };
    std::atomic<std::uint64_t> loss_pure_packets_ { 0 };
    std::atomic<std::uint64_t> loss_early_events_ { 0 };
    std::atomic<std::uint64_t> loss_early_packets_ { 0 };
    std::atomic<std::uint64_t> loss_delay_events_ { 0 };
    std::atomic<std::uint64_t> loss_delay_packets_ { 0 };
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_PLAYBACK_PLAYOUT_JITTER_ESTIMATOR_H
