#include "aqua/audio/playback/playout/jitter_estimator.h"
#include "aqua/audio/playback/playout/playout_config.h"

#include "aqua/logger/logger.h"

#include <algorithm>
#include <cmath>

// 控制面（决策层）日志开关：默认关闭。开启后本编译单元的决策日志会同步调用
// spdlog（内部有锁），组件因此不再满足"无 IO"约束——仅开发期使用。
// 边界：运行在 push strand / 控制线程上的决策与判定；RT 音频回调日志归
// AQUA_CLIENT_RT_DEBUG_LOG。点位全表见 doc/diagnostics.md §8。
#ifndef AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
#define AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG 0
#endif

namespace aqua::audio {

namespace {

    constexpr double kNsPerMs = 1000000.0;
    // RFC 3550 A.8 EWMA 增益（J 只当诊断，不进控制律——k×J 公式已随 legacy 删除）。
    constexpr double kRfc3550Gain = 1.0 / 16.0;

} // namespace

JitterEstimator::JitterEstimator(std::uint32_t timestamp_rate_hz, std::uint32_t frames_per_packet,
    double stall_threshold_ms, double stall_peak_decay_ms_per_sec,
    aqua::audio::EstimatorStallGateSource stall_threshold_source) noexcept
    : timestamp_rate_hz_(
          timestamp_rate_hz > 0 && frames_per_packet > 0 ? static_cast<double>(timestamp_rate_hz) : 1.0)
    , frames_per_packet_(frames_per_packet)
    , packet_ms_(timestamp_rate_hz > 0 && frames_per_packet > 0
              ? static_cast<double>(frames_per_packet) * 1000.0 / timestamp_rate_hz_
              : 0.0)
    // Reorder-backfill window = max(50ms, 3*packet_ms) (time quantity,
    // ptime-decoupled floor). packet_ms_==0 (invalid params) -> 50ms.
    , reorder_backfill_ns_(static_cast<std::int64_t>(
          std::max(config::ESTIMATOR_REORDER_BACKFILL_MS, 3.0 * packet_ms_) * kNsPerMs))
    // 最终毫秒门由 Core 解析（auto / 旧包周期 / 显式毫秒），组件不再乘法或套
    // 15ms 地板：0 = 关检测；非有限值按关检测处理（上游校验本应已拒绝）。
    , stall_threshold_ms_(std::isfinite(stall_threshold_ms) && stall_threshold_ms > 0.0
              ? stall_threshold_ms
              : 0.0)
    , stall_threshold_source_(stall_threshold_source)
    , transit_step_threshold_ms_(packet_ms_ > 0.0
              ? std::max(config::ESTIMATOR_TRANSIT_STEP_PACKETS * packet_ms_,
                    config::ESTIMATOR_TRANSIT_STEP_MIN_MS)
              : 0.0)
    // 0 = 峰值永久保持（合法极值，用于"历史最坏间隙"实验）；负值 = 默认值。
    , stall_peak_decay_ms_per_sec_(stall_peak_decay_ms_per_sec >= 0.0
              ? stall_peak_decay_ms_per_sec
              : config::ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC)
{
}

void JitterEstimator::reset() noexcept
{
    have_packets_ = false;
    current_ssrc_ = 0;
    max_ext_ = 0;
    window_bits_ = 0;
    last_timestamp_ = 0;
    last_arrival_ns_ = 0;
    anchor_timestamp_ = 0;
    anchor_arrival_ns_ = 0;
    jitter_ms_ = 0.0;
    prev_transit_ms_ = 0.0;
    transit_level_ms_ = 0.0;
    transit_level_ms_out_.store(0.0, std::memory_order_relaxed);
    transit_step_events_.store(0, std::memory_order_relaxed);
    last_transit_step_ms_.store(0.0, std::memory_order_relaxed);
    base_delay_ms_ = 0.0;
    base_set_.store(false, std::memory_order_relaxed);
    stall_peak_ms_ = 0.0;
    stall_peak_last_ns_ = 0;
    // 尾部直方图清零：ring 内容由 head/count 界定，无需清 16KB；
    // hist 计数必须清，否则旧流尾部污染新流 P99。
    tail_head_ = 0;
    tail_count_ = 0;
    for (auto& c : tail_hist_) {
        c = 0;
    }
    tail_p99_ms_out_.store(-1.0, std::memory_order_relaxed);
    tail_samples_out_.store(0, std::memory_order_relaxed);
    arrival_head_ = 0;
    arrival_count_ = 0;
    for (auto& c : arrival_hist_) {
        c = 0;
    }
    arrival_gap_p99_ms_out_.store(-1.0, std::memory_order_relaxed);
    jitter_sample_count_ = 0;
    step_log_last_ns_ = 0;
    step_log_events_ = 0;
    step_log_done_ = false;
    transit_ms_.store(0.0, std::memory_order_relaxed);
    jitter_ms_out_.store(0.0, std::memory_order_relaxed);
    base_delay_ms_out_.store(0.0, std::memory_order_relaxed);
    arrival_interval_ms_.store(0.0, std::memory_order_relaxed);
    packets_.store(0, std::memory_order_relaxed);
    duplicates_.store(0, std::memory_order_relaxed);
    reordered_.store(0, std::memory_order_relaxed);
    late_.store(0, std::memory_order_relaxed);
    gap_events_.store(0, std::memory_order_relaxed);
    missing_packets_.store(0, std::memory_order_relaxed);
    loss_gap_events_.store(0, std::memory_order_relaxed);
    loss_gap_packets_.store(0, std::memory_order_relaxed);
    timeline_gap_events_.store(0, std::memory_order_relaxed);
    timeline_gap_packets_.store(0, std::memory_order_relaxed);
    marker_pending_ = false;
    // Discard all pending gaps (uncommitted loss is discarded with the stream;
    // ring contents are bounded by pending_count_, no need to clear the array).
    pending_count_ = 0;
    markers_noted_.store(0, std::memory_order_relaxed);
    marker_confirmed_skips_.store(0, std::memory_order_relaxed);
    marker_heuristic_only_skips_.store(0, std::memory_order_relaxed);
    marker_only_skips_.store(0, std::memory_order_relaxed);
    stall_events_.store(0, std::memory_order_relaxed);
    last_stall_gap_ms_.store(0.0, std::memory_order_relaxed);
    last_stall_excess_ms_.store(0.0, std::memory_order_relaxed);
    stall_peak_ms_out_.store(0.0, std::memory_order_relaxed);
    loss_pure_events_.store(0, std::memory_order_relaxed);
    loss_pure_packets_.store(0, std::memory_order_relaxed);
    loss_early_events_.store(0, std::memory_order_relaxed);
    loss_early_packets_.store(0, std::memory_order_relaxed);
    loss_delay_events_.store(0, std::memory_order_relaxed);
    loss_delay_packets_.store(0, std::memory_order_relaxed);
}

// ---- deferred loss commitment helpers (strand-confined) ----

void JitterEstimator::commit_pending_gap(const PendingGap& gap) noexcept
{
    if (gap.unfilled == 0) {
        return; // fully backfilled within the window -> reorder, not loss
    }
    // One event per gap, packets = unfilled count only. The class was fixed at
    // the observation beat; sub-accounts stay mutually exclusive and sum to the
    // total. Class 3 (stall detection off) increments the total only, mirroring
    // the total-only case where pure/early/delay do not cover it when threshold<=0.
    loss_gap_events_.fetch_add(1, std::memory_order_relaxed);
    loss_gap_packets_.fetch_add(gap.unfilled, std::memory_order_relaxed);
    switch (gap.loss_class) {
    case 0:
        loss_pure_events_.fetch_add(1, std::memory_order_relaxed);
        loss_pure_packets_.fetch_add(gap.unfilled, std::memory_order_relaxed);
        break;
    case 1:
        loss_early_events_.fetch_add(1, std::memory_order_relaxed);
        loss_early_packets_.fetch_add(gap.unfilled, std::memory_order_relaxed);
        break;
    case 2:
        loss_delay_events_.fetch_add(1, std::memory_order_relaxed);
        loss_delay_packets_.fetch_add(gap.unfilled, std::memory_order_relaxed);
        break;
    default:
        break; // unclassified: total only
    }
}

void JitterEstimator::flush_pending_gaps(std::int64_t now_ns) noexcept
{
    // Compact in place: expired entries commit (or vanish if backfilled), live
    // entries shift forward. Bounded by kMaxPendingGaps -> O(1) per packet, zero
    // allocation. Deadlines are monotonic with arrivals in production; scanning
    // all entries also stays correct if a caller feeds non-monotonic arrival_ns.
    std::size_t kept = 0;
    for (std::size_t i = 0; i < pending_count_; ++i) {
        if (pending_gaps_[i].deadline_ns <= now_ns) {
            commit_pending_gap(pending_gaps_[i]);
        } else {
            pending_gaps_[kept] = pending_gaps_[i];
            ++kept;
        }
    }
    pending_count_ = kept;
}

void JitterEstimator::enqueue_pending_gap(std::uint64_t first_missing_seq,
    std::uint64_t total_missing, std::int64_t deadline_ns, std::uint8_t loss_class) noexcept
{
    if (pending_count_ == kMaxPendingGaps) {
        // Storage guard (pathological batch arrival): force-commit the oldest so
        // accounting is never dropped — conservative (loss counted early). This
        // is a capacity bound, NOT the semantic time window.
        // Ordering assumption: deadline = arrival_ns + const keeps deadlines
        // monotonic with arrivals, so pending_gaps_[0] (head) is always the oldest.
        commit_pending_gap(pending_gaps_[0]);
        for (std::size_t i = 1; i < pending_count_; ++i) {
            pending_gaps_[i - 1] = pending_gaps_[i];
        }
        --pending_count_;
    }
    pending_gaps_[pending_count_] = PendingGap {
        first_missing_seq, total_missing, total_missing, deadline_ns, loss_class
    };
    ++pending_count_;
}

void JitterEstimator::note_marker(std::uint32_t timestamp, std::uint32_t ssrc,
    std::int64_t arrival_ns) noexcept
{
    // 与 observe 同 strand。SSRC 不符的 marker 不属于本流，忽略（不置位）。
    if (have_packets_ && ssrc != current_ssrc_) {
        return;
    }
    marker_pending_ = true;
    markers_noted_.fetch_add(1, std::memory_order_relaxed);
    // timestamp/arrival_ns 目前仅供未来时钟跟踪使用；只用"跳变前是否有 marker"。
    (void)timestamp;
    (void)arrival_ns;
}

void JitterEstimator::observe(std::uint64_t seq, std::uint32_t timestamp, std::uint32_t ssrc,
    std::int64_t arrival_ns) noexcept
{
    // SSRC 变化 = 新流：旧时间轴作废，全重置后按首包处理（播放窗口侧 SSRC 钉住同模型）。
    if (have_packets_ && ssrc != current_ssrc_) {
        // 控制面日志（见本文件顶部说明）：SSRC 变化 = 新流，旧时间轴作废。
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
        log_debug_fmt(
            "event=playout.estimator_reset ssrc_from=0x{:08X} ssrc_to=0x{:08X} packets={} stall_events={} jitter_ms={:.2f} stall_peak_ms={:.1f}",
            current_ssrc_, ssrc, packets_.load(std::memory_order_relaxed),
            stall_events_.load(std::memory_order_relaxed), jitter_ms_, stall_peak_ms_);
#endif
        reset();
    }
    // Flush deferred loss accounts before processing the current packet: commit every pending gap
    // whose deadline has passed (deadline <= arrival_ns). Runs for every packet
    // (forward/behind/first) so the window advances with arrivals even when the
    // current packet itself creates no gap. A backfill arriving exactly at the
    // deadline is too late (committed here first) — the window is a hard bound.
    flush_pending_gaps(arrival_ns);
    packets_.fetch_add(1, std::memory_order_relaxed);

    if (!have_packets_) {
        have_packets_ = true;
        current_ssrc_ = ssrc;
        max_ext_ = seq;
        window_bits_ = 1; // bit0 = max 本身已见
        last_timestamp_ = timestamp;
        last_arrival_ns_ = arrival_ns;
        anchor_timestamp_ = timestamp;
        anchor_arrival_ns_ = arrival_ns;
        // 启动静默期的 marker 由首个内容包消费；否则下一包会继承旧 marker，
        // 把真实网络缺口误判成源时间线跳变。
        marker_pending_ = false;
        // 控制面日志：开局窗口期的第一块拼图——锚点建立时刻。
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
        log_debug_fmt(
            "event=playout.estimator_anchor seq={} timestamp={} ssrc=0x{:08X} arrival_ns={}",
            seq, timestamp, ssrc, arrival_ns);
#endif
        return; // 首包只建基线：无 transit/jitter（相对量无参照）。
    }

    // u64 媒体帧序号直通（不再 extend_rtp_sequence）：wrap/大 gap 下
    // 半窗启发式会选错方向（110000→44464 误判 late），u64 下消失。
    const std::uint64_t ext = seq;
    // 连续丢包也会让"到达间隔 ≈ timestamp 跳变"（丢掉的包本来就不占到达时间），
    // 唯一可靠的区分是序列号：源暂停时 seq 连续，丢包必有缺口。
    const bool seq_contiguous = (ext == max_ext_ + 1);

    // ---- seq 分类（与播放窗口接受与否无关，观测的是网络）----
    if (ext <= max_ext_) {
        const std::uint64_t behind = max_ext_ - ext;
        if (behind < config::ESTIMATOR_REORDER_WINDOW_PACKETS && (window_bits_ & (std::uint64_t { 1 } << behind)) != 0) {
            duplicates_.fetch_add(1, std::memory_order_relaxed);
        } else if (behind < config::ESTIMATOR_REORDER_WINDOW_PACKETS) {
            reordered_.fetch_add(1, std::memory_order_relaxed);
            window_bits_ |= (std::uint64_t { 1 } << behind);
            // Reorder backfill: this newly-seen late seq cancels one unfilled slot of
            // the pending gap whose range covers it (ranges are disjoint, so at
            // most one matches). Only the reordered branch decrements: duplicates
            // (bit already set) must not double-cancel, and late (outside the
            // 64-packet storage window) cannot be tracked here. pending carries
            // its own unfilled count, independent of window_bits_ shifting.
            for (std::size_t i = 0; i < pending_count_; ++i) {
                auto& g = pending_gaps_[i];
                if (g.unfilled > 0 && ext >= g.first_missing_seq
                    && ext < g.first_missing_seq + g.total_missing) {
                    --g.unfilled;
                    break;
                }
            }
        } else {
            late_.fetch_add(1, std::memory_order_relaxed);
        }
        // 落后包不更新 transit/jitter/到达基线（RFC 口径：只对按序到达做 J；
        // 且落后包的到达间隔为负，会污染统计）。
        return;
    }

    const std::uint64_t seq_gap = ext - max_ext_;
    // 取走"自上一 max 前进包以来见过 marker"标志：跳变恢复音频恰好消费它，
    // 正常包把它清掉。仅供下方 seq 缺口分类并列佐证（不改分类本身）。
    const bool marker_preceded = marker_pending_;
    marker_pending_ = false;
    {
        const std::uint64_t shift = seq_gap;
        max_ext_ = ext;
        // 窗口前移：老位丢弃（shift >= 64 则窗口全空）。
        window_bits_ = (shift >= config::ESTIMATOR_REORDER_WINDOW_PACKETS) ? 0 : (window_bits_ << shift);
        window_bits_ |= 1;
    }

    // ---- 时间统计（只对 max 前进的包）----
    const double arrival_interval_ms
        = static_cast<double>(arrival_ns - last_arrival_ns_) / kNsPerMs;
    arrival_interval_ms_.store(arrival_interval_ms, std::memory_order_relaxed);
    last_arrival_ns_ = arrival_ns;

    // timestamp 差用 u32 模运算（回绕安全）；非单调（dts <= 0）= 发送端时间轴
    // 重置：重建 transit 锚点并跳过本次 J 更新，不触发任何播放窗口动作。
    const std::int32_t delta_ts = static_cast<std::int32_t>(timestamp - last_timestamp_);
    last_timestamp_ = timestamp;
    if (delta_ts <= 0) {
        anchor_timestamp_ = timestamp;
        anchor_arrival_ns_ = arrival_ns;
        // 时间轴重置 → transit 基准清零，差分基准与电平跟随同步归零，否则下一包的
        // transit（新锚点下接近 0）相对旧值会被误判成一次反向台阶。
        prev_transit_ms_ = 0.0;
        transit_level_ms_ = 0.0;
        transit_level_ms_out_.store(0.0, std::memory_order_relaxed);
        // 控制面日志：发送端时间轴重置 → transit 锚点重建，本包不进 J。
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
        log_debug_fmt(
            "event=playout.estimator_anchor_rebuilt reason=sender_timeline_reset timestamp_delta={} seq={} arrival_ms={:.2f} jitter_ms={:.2f}",
            delta_ts, seq, arrival_interval_ms, jitter_ms_);
#endif
        return;
    }
    const double sender_ms = static_cast<double>(delta_ts) * 1000.0 / timestamp_rate_hz_;
    const double diff_ms = arrival_interval_ms - sender_ms;

    // 到达间隔变大有三种成因，必须分开（早先的三分类 → 到达丢包六分类，见下方分账）：
    //   网络断流（stall）：seq 连续（或伴随丢包），ts 只前进一个包周期，只有到达
    //             变晚——超出发送时间轴的量 excess = arrival_interval − sender_ms 超阈；
    //   纯丢包（loss_gap）：seq 缺口、无 marker、发送端时间轴正常前进（diff≈0）——
    //             到达间隔大是因为丢掉的包不占到达时间，不是延迟，不得喂 stall_peak；
    //   源虚拟跳变：CaptureTimeline 在断档处把 seq+ts 一起跳过 N 槽（不发包），
    //             恢复前 dispatcher flush 一个 clock marker 注解源媒体时钟；
    //   源暂停（seq 连续、ts 按墙钟前跳）：diff ≈ 0。
    // 起源跳变由 **marker 权威**判定（不再靠成比例启发式猜）：有 marker 佐证的
    // 缺口是源跳变，不进 stall/峰值/J（否则每次切歌都把 target 顶高）;无 marker 的
    // 缺口按网络丢包处理。成比例启发式降级为影子对照（mk_heur 监测 marker 丢失回归）。
    const bool arrival_gap
        = stall_threshold_ms_ > 0.0 && arrival_interval_ms > stall_threshold_ms_;
    const double timeline_tolerance_ms
        = packet_ms_ * config::ESTIMATOR_TIMELINE_GAP_TOLERANCE_PACKETS;
    const bool within_tolerance = timeline_tolerance_ms > 0.0
        && std::abs(diff_ms) <= timeline_tolerance_ms;
    // 成比例跳变：seq 跳 N 槽且 ts 跳约 N×F。各流按自己帧长整除量化媒体时钟，
    // 余数严格 < 1 槽，故 delta_ts 与 seq_gap×F 之差 < F（取等号是丢包/乱序，非跳变）。
    const auto expected_ts = static_cast<std::int32_t>(
        static_cast<std::uint32_t>(seq_gap * frames_per_packet_));
    // 影子启发式（当前**不再驱动分类**，仅留作 A/B 对照计数）：成比例 seq+ts 跳。
    const bool proportional_jump = seq_gap > 1 && frames_per_packet_ > 0
        && std::abs(delta_ts - expected_ts) < static_cast<std::int32_t>(frames_per_packet_);
    // marker 权威：源跳变由 marker 佐证决定。marker 携带源媒体时钟（权威信号），
    // 不再靠成比例启发式猜跳变还是丢包。**无 marker 的缺口一律按网络丢包处理**。
    // marker 对任意 seq_gap 生效（含 seq_gap==1 的亚包跳变，此前的盲区）：恢复音频前
    // 有 marker 即源跳变。代价：marker 本身丢包时源跳变会被误判丢包（mk_heur 计数监测）。
    const bool source_skip = marker_preceded;
    // 第二子句必须保持 RAW 间隔判据——源暂停（seq 连续、diff≈0、arrival 大）
    // 靠它归类；改 excess 会漏判源暂停。
    const bool is_timeline_gap
        = source_skip || (arrival_gap && seq_contiguous && within_tolerance);
    // 超出发送时间轴的量（网络延迟的净超出）。严格 >：恰等阈值不触发。
    const double excess_ms = diff_ms;
    const bool excess_gap = stall_threshold_ms_ > 0.0 && excess_ms > stall_threshold_ms_;
    // 到达丢包六分类：timeline / stall /
    // pure_loss / loss_early / loss_delay / normal。计算顺序：先 excess_gap/
    // is_stall，再 loss_delay（其谓词含 !is_stall，避免循环引用）。
    // seq_gap==1 的包 loss 三类恒 false，按 excess 落 stall 或 normal。
    const bool is_stall = excess_gap && !is_timeline_gap;
    // loss_gap 保留为**总数**（口径与早先的三分类逐位等价：!excess_gap ⇔ diff≤阈值，
    // stall 检测开启时）。arrival 门与 loss_gap_* 计数仍用它，不改口径。
    const bool is_loss_gap = seq_gap > 1 && !source_skip && !excess_gap;
    // loss 三分账共同前提：seq 缺口 + 无 marker。容差 ESTIMATOR_LOSS_TOL_MS 是 ptime
    // 独立常数（≠ timeline_tolerance，后者 ptime 相关，两者不可混用）。
    const bool loss_precondition = seq_gap > 1 && !source_skip;
    const bool is_pure_loss = loss_precondition && std::abs(diff_ms) <= config::ESTIMATOR_LOSS_TOL_MS;
    const bool is_loss_early = loss_precondition && diff_ms < -config::ESTIMATOR_LOSS_TOL_MS;
    // 亚阈延迟（丢包伴随的真实延迟）：tol < diff ≤ 阈值 且非 stall。stall 检测
    // 关闭（阈值≤0）时本类为空（规格谓词 diff≤stall_threshold_ms_ 使然）。
    const bool is_loss_delay = loss_precondition && diff_ms > config::ESTIMATOR_LOSS_TOL_MS
        && diff_ms <= stall_threshold_ms_ && !is_stall;
    // normal = 其余 && !timeline（显式排除第六类）。门映射：
    //   J（else of is_stall）收 normal+loss_delay；tail（独立 if）收
    //   normal+stall+loss_delay；arrival 只 normal；stall_peak 只 stall。

    // seq 缺口分流：marker 佐证的源跳变记 timeline_gap（不是网络丢包）;无 marker 记 gap/missing。
    if (seq_gap > 1) {
        if (source_skip) {
            timeline_gap_events_.fetch_add(1, std::memory_order_relaxed);
            timeline_gap_packets_.fetch_add(seq_gap - 1, std::memory_order_relaxed);
            // A/B 对照：marker 判源跳变，影子启发式是否同意。
            if (proportional_jump) {
                marker_confirmed_skips_.fetch_add(1, std::memory_order_relaxed);
            } else {
                marker_only_skips_.fetch_add(1, std::memory_order_relaxed);
            }
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
            log_debug_fmt(
                "event=playout.source_skip t_ns={} seq={} gap_pkts={} timestamp_delta={} arrival_ms={:.2f} sender_ms={:.2f} diff_ms={:.2f} heuristic_agree={}",
                arrival_ns, seq, seq_gap, delta_ts, arrival_interval_ms, sender_ms, diff_ms,
                proportional_jump ? "true" : "false");
#endif
        } else {
            gap_events_.fetch_add(1, std::memory_order_relaxed);
            missing_packets_.fetch_add(seq_gap - 1, std::memory_order_relaxed);
            // gap/missing 计所有非 marker seq 缺口，独立于 loss/stall 标签——
            // loss+delay（excess_gap）这里照计且下方同时触发 stall。loss_gap_* 只计
            // 非 stall 丢包（总数），再按 pure/early/delay 分账（三账互斥，
            // 和 = loss_gap_*；分账不改变总账口径）。
            // 乱序回填窗：loss_gap_*（含三分账）不再立即自增——缺口先入 pending 窗
            // 等待回填，窗内全回填则不计 loss（瞬态乱序），超窗未回填才按 unfilled
            // 承诺（flush_pending_gaps）。分类仍在本拍按同一谓词决定并随承诺沿用，
            // 谓词/顺序/门映射零改动。gap_events_/missing_packets_ 保持立即全量。
            if (is_loss_gap) {
                // 0=pure,1=early,2=delay,3=unclassified（stall 检测关闭时三类皆
                // false 但 is_loss_gap 仍真——与总账口径一致，只计总账不分账）。
                const std::uint8_t loss_class = is_pure_loss ? 0
                    : is_loss_early                                  ? 1
                    : is_loss_delay                                  ? 2
                                                                     : 3;
                enqueue_pending_gap(ext - seq_gap + 1, seq_gap - 1,
                    arrival_ns + reorder_backfill_ns_, loss_class);
            }
            // 无 marker 但影子启发式会判源跳变 = 可能的 marker 丢失回归信号（A/B 重点）。
            if (proportional_jump) {
                marker_heuristic_only_skips_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
    if (is_timeline_gap) {
        log_debug_fmt(
            "event=playout.timeline_gap t_ns={} seq={} arrival_ms={:.2f} sender_ms={:.2f} diff_ms={:.2f}",
            arrival_ns, seq, arrival_interval_ms, sender_ms, diff_ms);
    }
#endif
    // stall 峰值跟踪（NetEq DelayManager 的 peak detection 思路）：被 stall 门
    // 剔除出 J 的到达间隙是"buffer 必须独自挺过的最长时间"，近期最坏值直接
    // 指示 target 需要的水位。每包先按经过时间线性衰减（无新 stall 时缓慢
    // 忘记，拥塞结束后 target 才能回落），stall 时刷新为 max。衰减与刷新都
    // 只在 strand 内，对外经 stall_peak_ms_out_ 原子发布。
    if (stall_peak_last_ns_ == 0) {
        stall_peak_last_ns_ = arrival_ns; // 首个时间样本：只建衰减基线
    } else if (arrival_ns > stall_peak_last_ns_) {
        const double elapsed_ms
            = static_cast<double>(arrival_ns - stall_peak_last_ns_) / kNsPerMs;
        stall_peak_ms_ = std::max(0.0,
            stall_peak_ms_ - elapsed_ms * stall_peak_decay_ms_per_sec_ / 1000.0);
        stall_peak_last_ns_ = arrival_ns;
    }
    if (is_stall) {
        // 控制面日志：峰值刷新前→后必须可见，否则"峰值为什么挂这么久"
        // 只能靠倒推。threshold_ms 是权威口径；threshold_packets 纯展示
        // （按本流 packet_ms 现算，便于对照旧文档里的包周期经验值）；
        // threshold_source = auto|exact|disabled。
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
        const double peak_before_ms = stall_peak_ms_;
#endif
        stall_events_.fetch_add(1, std::memory_order_relaxed);
        last_stall_gap_ms_.store(arrival_interval_ms, std::memory_order_relaxed); // RAW legacy 口径
        last_stall_excess_ms_.store(excess_ms, std::memory_order_relaxed);
        // 峰值取 excess（超出发送时间轴的净延迟），不是 RAW 间隔——
        // 纯丢包的大间隔已归 loss_gap（is_stall=false），不再进这里抬 T。
        stall_peak_ms_ = std::max(stall_peak_ms_, excess_ms);
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
        log_debug_fmt(
            "event=playout.stall t_ns={} seq={} gap_ms={:.2f} excess_ms={:.2f} threshold_ms={:.2f} threshold_packets={:.2f} threshold_source={} peak_from_ms={:.2f} peak_to_ms={:.2f} decay_ms_per_s={:.1f} events={} jitter_ms={:.2f}",
            arrival_ns, seq, arrival_interval_ms, excess_ms, stall_threshold_ms_,
            packet_ms_ > 0.0 ? stall_threshold_ms_ / packet_ms_ : 0.0,
            aqua::audio::estimator_stall_gate_source_name(stall_threshold_source_),
            peak_before_ms, stall_peak_ms_, stall_peak_decay_ms_per_sec_,
            stall_events_.load(std::memory_order_relaxed), jitter_ms_);
#endif
    } else if (!is_timeline_gap && !is_pure_loss && !is_loss_early) {
        // RFC 3550 A.8：J += (|D| - J) / 16。**必须留在 else of is_stall 结构里**
        // （回归红线）：排除表达式与 tail 相同，但 else 结构额外排除 stall——
        // J 收 normal+loss_delay，不含 stall；重构成独立 if 会误吸 stall。
        // pure_loss（|diff|≈0 稀释均值）/loss_early（负 diff 非真实抖动）不入统计。
        const double abs_d = diff_ms >= 0.0 ? diff_ms : -diff_ms;
        jitter_ms_ += (abs_d - jitter_ms_) * kRfc3550Gain;
        jitter_ms_out_.store(jitter_ms_, std::memory_order_relaxed);
    }
    stall_peak_ms_out_.store(stall_peak_ms_, std::memory_order_relaxed);

    // 相对 transit：锚点差分，timestamp 随机 offset 消去。
    const double transit_ms = static_cast<double>(arrival_ns - anchor_arrival_ns_) / kNsPerMs
        - static_cast<double>(static_cast<std::int32_t>(timestamp - anchor_timestamp_)) * 1000.0
            / timestamp_rate_hz_;
    transit_ms_.store(transit_ms, std::memory_order_relaxed);
    // transit 台阶检测（纯诊断，不进控制）：相邻样本差分超阈值即记一次
    // （含 stall 包——stall 同时有 stall_events 行，两行对照即区分"抖动"与
    // "路径切换"）。注意必须对上一包差分：对慢电平比会在收敛期每包都超阈。
    // 电平用 EWMA 慢跟随：抖动只让它轻晃，路径电平变化让它整段搬家。
    {
        const double step = transit_ms - prev_transit_ms_;
        prev_transit_ms_ = transit_ms;
        if (step >= transit_step_threshold_ms_ || step <= -transit_step_threshold_ms_) {
            transit_step_events_.fetch_add(1, std::memory_order_relaxed);
            last_transit_step_ms_.store(step, std::memory_order_relaxed);
            // 控制面日志（见 doc/diagnostics.md §8 点位表）：transit 台阶的
            // 方向 + 幅度 + 电平前后值。stall 行回答"到达断了多久"，这行回答
            // "路径电平跳了多少"——同一事件的两面（大 stall 两行都有）。
            // 节流（首次即时，之后 1s 一行，行内给与上次打印之间的增量）：台阶在
            // 抖动链路上可达每秒几十次，逐行打会淹掉 debug（WiFi 批量到达即一例）。
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
            {
                const auto step_events = transit_step_events_.load(std::memory_order_relaxed);
                constexpr std::int64_t kStepLogIntervalNs = 1'000'000'000;
                if (!step_log_done_ || arrival_ns - step_log_last_ns_ >= kStepLogIntervalNs) {
                    log_debug_fmt(
                        "event=playout.estimator_transit delta_ms={:+.2f} level_from_ms={:.2f} level_to_ms={:.2f} transit_ms={:.2f} new_events={} total_events={} seq={}",
                        step, transit_level_ms_,
                        transit_level_ms_ + (transit_ms - transit_level_ms_) * config::ESTIMATOR_TRANSIT_LEVEL_GAIN,
                        transit_ms, step_events - step_log_events_, step_events, seq);
                    step_log_events_ = step_events;
                    step_log_last_ns_ = arrival_ns;
                    step_log_done_ = true;
                }
            }
#endif
        }
        transit_level_ms_
            += (transit_ms - transit_level_ms_) * config::ESTIMATOR_TRANSIT_LEVEL_GAIN;
        transit_level_ms_out_.store(transit_level_ms_, std::memory_order_relaxed);
    }
    if (!base_set_.load(std::memory_order_relaxed) || transit_ms < base_delay_ms_) {
        // 累积最小值 = 路径底噪。注意：这是当前的简化口径（长期单调漂移
        // 下底噪只会偏低不会偏高；后续视数据换窗口最小值）。
        // 首个有效 transit 直接采用（base_set_ 标记，不拿 0.0 当哨兵——
        // 干净链路 transit 恒为 0，0.0 哨兵会让首个 spike 反噬 base）。
        base_delay_ms_ = transit_ms;
        base_set_.store(true, std::memory_order_relaxed);
        base_delay_ms_out_.store(base_delay_ms_, std::memory_order_relaxed);
    }

    // 尾部直方图（默认策略的抖动项输入）：|到达间隔 - 发送间隔|（单包绝对偏差）。
    // 刻意不用 transit - base：累积最小 base 在持续漂移/阶跃下永不更新，
    // 相对值会永远钉在高位；差分天然漂移不变（漂移被 episodes + penalty 负责，
    // margin 只需覆盖网络抖动）。只进走到这里的包（按序 + 时间轴有效；
    // 乱序/迟到/重置包提前 return）。stall 包也进——它的 |D| 是合法尾部样本，
    // 只是密度不到 1% 时 P99 看不见（由 stall_peak 项负责它），分工明确。
    // 源暂停与 pure_loss/loss_early 不进：那不是网络延迟样本，|D|≈0/负 diff 会
    // 毫无意义地稀释尾部窗口。loss_delay（丢包伴随的真实亚阈延迟）进入 tail
    // ——这是控制相关净增量（tail_p99 → desired）。
    if (!is_timeline_gap && !is_pure_loss && !is_loss_early) {
        double dev_ms = diff_ms >= 0.0 ? diff_ms : -diff_ms;
        if (!(dev_ms >= 0.0)) {
            dev_ms = 0.0; // NaN 防御，不应发生
        }
        // 先比较再转换：dev_ms 可能远大于 uint32 上限（病态 timestamp 差 /
        // 极低 timestamp_rate_hz），直接 static_cast 是 UB。
        std::uint32_t bucket = dev_ms >= static_cast<double>(config::ESTIMATOR_TAIL_HISTOGRAM_BUCKETS)
            ? config::ESTIMATOR_TAIL_HISTOGRAM_BUCKETS // ≥64ms 进溢出桶
            : static_cast<std::uint32_t>(dev_ms);
        if (tail_count_ < config::ESTIMATOR_TAIL_WINDOW_PACKETS) {
            ++tail_count_;
        } else {
            // 满窗：先退役最老样本，窗口滑出即遗忘（跌慢的来源）。
            const auto old = tail_ring_[tail_head_];
            if (old <= config::ESTIMATOR_TAIL_HISTOGRAM_BUCKETS) {
                --tail_hist_[old];
            }
        }
        tail_ring_[tail_head_] = bucket;
        ++tail_hist_[bucket];
        tail_head_ = (tail_head_ + 1) % config::ESTIMATOR_TAIL_WINDOW_PACKETS;
        // 分位点现算：64 桶线性扫找 ceil(q×n) 累积点（每包 O(64)，可忽略）。
        // q = config::ESTIMATOR_TAIL_QUANTILE（默认 0.99）。注意改 q 会让诊断列名 p99 不再贴切，
        // 所以要连字段名/文档一起改，别只动常量。
        const std::uint64_t threshold = static_cast<std::uint64_t>(
            std::ceil(static_cast<double>(tail_count_) * config::ESTIMATOR_TAIL_QUANTILE));
        std::uint64_t cum = 0;
        std::uint32_t p99 = 0;
        for (std::uint32_t b = 0; b <= config::ESTIMATOR_TAIL_HISTOGRAM_BUCKETS; ++b) {
            cum += tail_hist_[b];
            if (cum >= threshold) {
                p99 = b;
                break;
            }
        }
        tail_p99_ms_out_.store(static_cast<double>(p99), std::memory_order_relaxed);
        tail_samples_out_.store(tail_count_, std::memory_order_relaxed);
    }
    // 到达间隔直方图：只收非源断档、非 stall、非纯丢包的按序到达间隔，
    // P99 作为发送/采集节奏的实测上界（target 的 block 项，替代写死的 10ms）。
    // 源断档的大间隔、stall 与丢包恢复的大间隔都不属于正常节奏，排除。
    // 冷启动门与尾部一致（样本不足发布 -1）。
    if (!is_timeline_gap && !is_stall && !is_loss_gap) {
        const double gap_ms = arrival_interval_ms >= 0.0 ? arrival_interval_ms : 0.0;
        const std::uint32_t bucket = gap_ms >= static_cast<double>(config::ESTIMATOR_TAIL_HISTOGRAM_BUCKETS)
            ? config::ESTIMATOR_TAIL_HISTOGRAM_BUCKETS
            : static_cast<std::uint32_t>(gap_ms);
        if (arrival_count_ < config::ESTIMATOR_TAIL_WINDOW_PACKETS) {
            ++arrival_count_;
        } else {
            const auto old = arrival_ring_[arrival_head_];
            if (old <= config::ESTIMATOR_TAIL_HISTOGRAM_BUCKETS) {
                --arrival_hist_[old];
            }
        }
        arrival_ring_[arrival_head_] = bucket;
        ++arrival_hist_[bucket];
        arrival_head_ = (arrival_head_ + 1) % config::ESTIMATOR_TAIL_WINDOW_PACKETS;
        const std::uint64_t threshold = static_cast<std::uint64_t>(
            std::ceil(static_cast<double>(arrival_count_) * config::ESTIMATOR_TAIL_QUANTILE));
        std::uint64_t cum = 0;
        std::uint32_t p99 = 0;
        for (std::uint32_t b = 0; b <= config::ESTIMATOR_TAIL_HISTOGRAM_BUCKETS; ++b) {
            cum += arrival_hist_[b];
            if (cum >= threshold) {
                p99 = b;
                break;
            }
        }
        arrival_gap_p99_ms_out_.store(
            arrival_count_ < config::ESTIMATOR_TAIL_MIN_SAMPLES ? -1.0 : static_cast<double>(p99),
            std::memory_order_relaxed);
    }
    // 冷启动门：样本不足时 P99≈最大值（tail_count_ < ESTIMATOR_TAIL_MIN_SAMPLES(128) 时单个 spike 就是 P99），直接驱动
    // 会把启动期一次断流当成常态顶到顶。未满 ESTIMATOR_TAIL_MIN_SAMPLES 前发布 -1，
    // controller 按 tail<0 取抖动项 0 落地板（floor start）。诊断 p99 列 -1.0
    // 即此状态，tail_samples 列看填充进度。
    if (tail_count_ < config::ESTIMATOR_TAIL_MIN_SAMPLES) {
        tail_p99_ms_out_.store(-1.0, std::memory_order_relaxed);
    }

    // 控制面日志（见本文件顶部说明）：开局 J 从 0 到收敛的里程碑。
    // 只在 1/16/64/256 个有效样本上各打一行——开局 ~60ms 窗口期的 target
    // 行为此前完全黑盒，这四行把"J 收敛到稳态"的过程钉在时间轴上。
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
    const auto sample_index = ++jitter_sample_count_;
    if (sample_index == 1 || sample_index == 16 || sample_index == 64
        || sample_index == 256) {
        log_debug_fmt(
            "event=playout.estimator_milestone samples={} jitter_ms={:.2f} transit_ms={:.1f} base_delay_ms={:.1f} arrival_ms={:.2f} stall_peak_ms={:.1f}",
            sample_index, jitter_ms_, transit_ms, base_delay_ms_,
            arrival_interval_ms, stall_peak_ms_);
    }
#endif
}

JitterEstimates JitterEstimator::estimates() const noexcept
{
    JitterEstimates out;
    out.transit_ms = transit_ms_.load(std::memory_order_relaxed);
    out.transit_level_ms = transit_level_ms_out_.load(std::memory_order_relaxed);
    out.transit_step_events = transit_step_events_.load(std::memory_order_relaxed);
    out.last_transit_step_ms = last_transit_step_ms_.load(std::memory_order_relaxed);
    out.jitter_ms = jitter_ms_out_.load(std::memory_order_relaxed);
    out.base_delay_ms = base_delay_ms_out_.load(std::memory_order_relaxed);
    // 诊断快照线程（控制面）也读它，故用原子读；写侧仍是 push strand 独占。
    out.base_set = base_set_.load(std::memory_order_relaxed);
    out.arrival_interval_ms = arrival_interval_ms_.load(std::memory_order_relaxed);
    out.packets = packets_.load(std::memory_order_relaxed);
    out.duplicates = duplicates_.load(std::memory_order_relaxed);
    out.reordered = reordered_.load(std::memory_order_relaxed);
    out.late = late_.load(std::memory_order_relaxed);
    out.gap_events = gap_events_.load(std::memory_order_relaxed);
    out.missing_packets = missing_packets_.load(std::memory_order_relaxed);
    out.loss_gap_events = loss_gap_events_.load(std::memory_order_relaxed);
    out.loss_gap_packets = loss_gap_packets_.load(std::memory_order_relaxed);
    out.timeline_gap_events = timeline_gap_events_.load(std::memory_order_relaxed);
    out.timeline_gap_packets = timeline_gap_packets_.load(std::memory_order_relaxed);
    out.markers_noted = markers_noted_.load(std::memory_order_relaxed);
    out.marker_confirmed_skips = marker_confirmed_skips_.load(std::memory_order_relaxed);
    out.marker_heuristic_only_skips = marker_heuristic_only_skips_.load(std::memory_order_relaxed);
    out.marker_only_skips = marker_only_skips_.load(std::memory_order_relaxed);
    out.stall_events = stall_events_.load(std::memory_order_relaxed);
    out.last_stall_gap_ms = last_stall_gap_ms_.load(std::memory_order_relaxed);
    out.last_stall_excess_ms = last_stall_excess_ms_.load(std::memory_order_relaxed);
    out.stall_threshold_ms = stall_threshold_ms_;
    out.stall_threshold_source = stall_threshold_source_;
    out.stall_peak_ms = stall_peak_ms_out_.load(std::memory_order_relaxed);
    out.tail_p99_ms = tail_p99_ms_out_.load(std::memory_order_relaxed);
    out.tail_samples = tail_samples_out_.load(std::memory_order_relaxed);
    out.arrival_gap_p99_ms = arrival_gap_p99_ms_out_.load(std::memory_order_relaxed);
    out.loss_pure_events = loss_pure_events_.load(std::memory_order_relaxed);
    out.loss_pure_packets = loss_pure_packets_.load(std::memory_order_relaxed);
    out.loss_early_events = loss_early_events_.load(std::memory_order_relaxed);
    out.loss_early_packets = loss_early_packets_.load(std::memory_order_relaxed);
    out.loss_delay_events = loss_delay_events_.load(std::memory_order_relaxed);
    out.loss_delay_packets = loss_delay_packets_.load(std::memory_order_relaxed);
    return out;
}

} // namespace aqua::audio
