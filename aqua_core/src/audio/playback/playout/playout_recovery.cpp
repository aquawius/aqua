#include "aqua/audio/playback/playout/playout_controller.h"
#include "aqua/logger/logger.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace aqua::audio {

// 播放实时线程日志：只在"掩盖 episode / 重锚 / target 变更"这类低频事件打，
// 默认关；Debug preset 打开。宏关闭时分支被预处理掉，RT 路径零成本。
#ifndef AQUA_CLIENT_RT_DEBUG_LOG
#define AQUA_CLIENT_RT_DEBUG_LOG 0
#endif

// 控制面（push strand / reset，非音频 RT）target 决策日志：event=playout.target_eval /
// event=playout.target_chg。
// 与 AQUA_CLIENT_RT_DEBUG_LOG 解耦——target 决策不在 RT 线程上，实验时不需要打开
// 任何 RT 同步日志即可拿到完整 target trace。默认关；Debug preset 打开。
#ifndef AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
#define AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG 0
#endif

void PlayoutController::request_reanchor(
    std::uint64_t target_sequence, PlayoutReanchorReason reason) noexcept
{
    if (reason == PlayoutReanchorReason::None) {
        return;
    }
    // 已有未处理请求：丢弃本次（与内部请求同一策略，计数可观测）。
    if (reanchor_request_.load(std::memory_order_acquire)
        != static_cast<std::uint8_t>(PlayoutReanchorReason::None)) {
        dropped_reanchor_requests_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    reanchor_target_.store(target_sequence, std::memory_order_relaxed);
    reanchor_request_.store(static_cast<std::uint8_t>(reason), std::memory_order_release);
}

void PlayoutController::note_source_gap(std::uint32_t marker_ts) noexcept
{
    // 只置源静默状态。marker_ts 是**绝对 RTP 坐标**（含随机 offset），不能
    // 直接当 store 的相对 frame_index=(ts−base)/F 用（差 base/F，随机偏前/偏后）。
    // gap_until 改由 push Accepted 用恢复包的真实 store 序号设定。marker_ts 的精确
    // 源时钟跟踪交给 SourceClockTracker。
    (void)marker_ts;
    source_silence_.store(true, std::memory_order_relaxed);
}

void PlayoutController::update_late_deficit(bool accepted, std::uint64_t arrival_ns) noexcept
{
    // late_reanchor_ms<=0 = 关闭后退重锚（A/B / 压力测试）；deficit/分数窗同属后退
    // 重锚，尊重同一开关。
    if (policy_.config().late_reanchor_ms <= 0.0) {
        return;
    }
    const auto lead = published_lead_frames_.load(std::memory_order_relaxed);
    const auto target_frames = static_cast<std::uint64_t>(
        current_target_slots_.load(std::memory_order_relaxed)) * frame_count_;
    const bool starving = lead < target_frames;

    // Accepted 渐衰（-3）只在 lead>=target（健康）时生效。卡死态（lead<target）
    // 不让穿插 Accepted 抵掉信号——3:1 锁相下旧算法 3-3×1=0 恒不触发（历史 e2e 30s 盲区）。
    if (accepted) {
        if (!starving) {
            late_deficit_ = late_deficit_ > 3 ? late_deficit_ - 3 : 0;
        }
    } else {
        ++late_deficit_;
    }

    // late 分数滑动窗（与 deficit 双信号，谁先满足谁触发）。arrival_ns==0（部分单测）
    // 不进窗，避免 u64 下溢。窗内累积 >=50 样本即可评估，不必等满 300ms。
    bool fraction_fire = false;
    if (arrival_ns != 0) {
        while (late_win_count_ > 0) {
            const std::size_t tail = (late_win_head_ + kLateWinCap - late_win_count_) % kLateWinCap;
            // 非单调到达（时钟回退/测试喂负序）：显式判序再做差，避免 arrival_ns
            // 小于窗内时刻时 u64 下溢为巨大值、一次性淘汰整窗；回退按窗口重置
            // 处理——清空该窗从当前到达重新收集。
            if (arrival_ns < late_win_ns_[tail]) {
                late_win_count_ = 0;
                late_win_lates_ = 0;
                break;
            }
            if (arrival_ns - late_win_ns_[tail] <= kLateFractionWindowNs) {
                break;
            }
            if (late_win_late_[tail]) {
                --late_win_lates_;
            }
            --late_win_count_;
        }
        if (late_win_count_ == kLateWinCap) {
            const std::size_t tail = (late_win_head_ + kLateWinCap - late_win_count_) % kLateWinCap;
            if (late_win_late_[tail]) {
                --late_win_lates_;
            }
            --late_win_count_;
        }
        const auto conceal_now = conceal_loss_slots_.load(std::memory_order_relaxed);
        late_win_ns_[late_win_head_] = arrival_ns;
        late_win_late_[late_win_head_] = !accepted;
        late_win_conceal_[late_win_head_] = conceal_now;
        if (!accepted) {
            ++late_win_lates_;
        }
        late_win_head_ = (late_win_head_ + 1) % kLateWinCap;
        ++late_win_count_;
        // fill_growing：窗内 loss 掩盖增量（当前 − 窗内最老样本），不是"自启动以来有过 fill"。
        // 用 conceal_loss_slots_（PCM=fill / Opus=PLC 都覆盖）；fill_slots_ 在 Opus 恒 0 会漏。
        const std::size_t oldest = (late_win_head_ + kLateWinCap - late_win_count_) % kLateWinCap;
        const bool fill_growing = conceal_now > late_win_conceal_[oldest];
        fraction_fire = late_win_count_ >= kLateWinMinSamples
            && late_win_lates_ * 2 > late_win_count_ // late 分数 > 0.5
            && starving && fill_growing;
        // 发布窗内 late 分数 / fill 增长给 pull 线程卡死判据（口径复用）。
        late_fraction_pct_.store(late_win_count_ >= kLateWinMinSamples
                ? static_cast<std::uint32_t>(late_win_lates_ * 100 / late_win_count_) : 0u,
            std::memory_order_relaxed);
        fill_growing_.store(fill_growing, std::memory_order_relaxed);
    }

    // u64 卡死由 pull 状态机判（late_fraction_pct_/fill_growing_ 已发布），
    // push 不再投递 backward（避免遮蔽 DropToTarget）；u16 legacy 保留 deficit/fraction
    // 投递（冻结边界，reanc_src 计数 u16 侧对账用）。
    if (store_->has_u64_media()) {
        return;
    }
    const bool deficit_fire = late_deficit_ >= 50;
    if (!deficit_fire && !fraction_fire) {
        return;
    }
    // buffer 低于 target 才是卡死（playhead 跑前、内容落在后面）;buffer 充足不触发。
    if (!starving) {
        return;
    }
    if (arrival_ns != 0 && late_rate_reanchor_ns_ != 0
        && arrival_ns - late_rate_reanchor_ns_ < 200'000'000ull) {
        return; // cooldown，避免连跳
    }
    if (reanchor_request_.load(std::memory_order_relaxed) != 0) {
        return; // 已有挂起请求
    }
    const auto target = last_seen_extended_.load(std::memory_order_relaxed);
    reanchor_target_.store(target, std::memory_order_relaxed);
    reanchor_request_.store(static_cast<std::uint8_t>(PlayoutReanchorReason::LateBurst),
        std::memory_order_release);
    // 触发源区分：deficit 优先归因（旧信号），否则 fraction。
    if (deficit_fire) {
        reanchor_deficit_posts_.fetch_add(1, std::memory_order_relaxed);
    } else {
        reanchor_fraction_posts_.fetch_add(1, std::memory_order_relaxed);
    }
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
    log_debug_fmt(
        "event=playout.reanchor_posted reason={} target_slots={} lead_frames={} deficit={} late_fraction={}/{}",
        deficit_fire ? "deficit" : "fraction", target, lead, late_deficit_,
        late_win_lates_, late_win_count_);
#endif
    late_deficit_ = 0;
    late_win_count_ = 0;
    late_win_lates_ = 0;
    late_win_head_ = 0;
    late_rate_reanchor_ns_ = arrival_ns;
}

bool PlayoutController::apply_pending_reanchor(std::uint64_t now_ns) noexcept
{
    const auto requested = static_cast<PlayoutReanchorReason>(
        reanchor_request_.load(std::memory_order_acquire));
    if (requested == PlayoutReanchorReason::None) {
        return false;
    }
    auto target = reanchor_target_.load(std::memory_order_relaxed);
    // 先清请求再动状态：生产者看到 None 之后才可能写新的目标序号。
    reanchor_request_.store(0, std::memory_order_release);

    // 去抖 1：冷却窗口内不受理。时钟回退（now_ns < last_reanchor_ns_）不做 u64
    // 差值（会下溢绕过冷却）：与 eval_interval_due 的回退处理对齐——按 reset
    // 语义视为到期（放行），显式判序后正常前进才参与冷却比较。
    if (last_reanchor_ns_ != 0 && now_ns != 0
        && now_ns >= last_reanchor_ns_
        && (now_ns - last_reanchor_ns_) < static_cast<std::uint64_t>(
               policy_.config().effective_cooldown_ms(
                   pull_interval_ewma_ms_.load(std::memory_order_relaxed)) * 1'000'000.0)) {
        reanchor_suppressed_.fetch_add(1, std::memory_order_relaxed);
        reanchor_suppressed_cooldown_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    const bool backward = requested == PlayoutReanchorReason::LateBurst;
    // u64 backward 不再承接（恢复由状态机 DropToTarget/Resync 接管）；
    // u64 的 LateBurst 请求（含手动 request_reanchor）压制。u16 legacy 保留
    // backward（冻结边界）。u64 落点数学已移除（DropToTarget 复用同一 H−T clamp）。
    if (backward && store_->has_u64_media()) {
        reanchor_suppressed_.fetch_add(1, std::memory_order_relaxed);
        reanchor_suppressed_gate_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const auto target_slots = startup_target_slots();
    std::uint64_t p_target = 0;
    std::uint64_t k_target = 0;
    if (backward) {
        // u16 legacy：保持原始槽基落点（last_seen − target，含拒绝包；gate/clamp 按槽），
        // 行为与旧的槽量化路径完全一致（RestartUnderrunRecovery 等依赖此口径）。
        // no_content（lead==0 / prefill）时 store 后方无存货，clamp 会把落点抬到
        // >=playhead 使每次后退被压制（历史 e2e 42 次/15s）。此时允许落在落点空洞。
        const bool no_content = published_lead_frames_.load(std::memory_order_relaxed) == 0
            || !started_;
        const auto seen = last_seen_extended_.load(std::memory_order_relaxed);
        k_target = seen >= target_slots ? seen - target_slots : 0ull;
        if (!no_content) {
            if (const auto first = store_->first_available(); first && k_target < *first) {
                k_target = *first;
            }
        }
        if (!clock_.seeded() || k_target >= clock_.sequence()) {
            reanchor_suppressed_.fetch_add(1, std::memory_order_relaxed);
            reanchor_suppressed_gate_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        p_target = k_target * frame_count_;
    } else if (clock_.seeded() && target <= clock_.sequence()) {
        // 去抖 2：前向重锚的目标必须在播放头之前方（或播放头尚未锚定）。
        reanchor_suppressed_.fetch_add(1, std::memory_order_relaxed);
        reanchor_suppressed_gate_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    // 只动消费者自己的 floor，不 reset、不碰生产者状态 → 无需双方静止。
#if AQUA_CLIENT_RT_DEBUG_LOG
    const auto play_before = clock_.sequence();
#endif
    if (backward) {
        store_->reanchor_play_floor_to(k_target);
        clock_.reanchor_to_media(p_target, k_target); // 保留 P_t 槽内偏移（不槽量化）
    } else {
        store_->advance_play_floor_to(target);
        clock_.reanchor_to(target);
    }
    current_slot_valid_ = false;
    current_slot_arrival_ns_ = 0;
    real_slot_history_pending_ = false; // 重锚丢弃当前时间线的未结算真实槽
    consecutive_out_of_window_.store(0, std::memory_order_relaxed);
    consecutive_late_.store(0, std::memory_order_relaxed);
    // 时间线跳变/重锚：旧时间线的 PCM 不得作为新落点的掩盖语料。
    reset_conceal_state(true);
    late_deficit_ = 0; // 任何重锚后清零，避免新 detector 与原 late_burst 重复触发
#if AQUA_CLIENT_RT_DEBUG_LOG
    log_debug_fmt("event=playout.reanchor reason={} play_from={} play_to={} epoch={}",
        playout_reanchor_reason_name(requested), play_before, clock_.sequence(), clock_.epoch());
#endif
    // 重锚→重新 prefill。不立即开播（started_=false），复用现有 !started_
    // 开播路径等够 T 再以目标深度开播，避免"重锚到前沿、深度 0、随后连续 underrun"。
    started_ = false;
    last_reanchor_ns_ = now_ns;
    pending_reanchor_ = true;
    reanchor_count_.fetch_add(1, std::memory_order_relaxed);
    last_reanchor_reason_.store(static_cast<std::uint8_t>(requested),
        std::memory_order_relaxed);
    published_play_sequence_.store(clock_.sequence(), std::memory_order_relaxed);
    published_epoch_.store(clock_.epoch(), std::memory_order_relaxed);
    published_seeded_.store(clock_.seeded(), std::memory_order_relaxed);
    return true;
}

std::uint64_t PlayoutController::restart_threshold_ns() const noexcept
{
    // 地板优先用 runtime 按端点几何设定的渲染断流阈值（endpoint_buffer +
    // callback + slack），比固定 100ms 更能抓住 70–85ms 设备切换空档；未设定退回
    // policy 的 restart_gap_ms。
    const auto configured_ns = render_gap_threshold_ns_.load(std::memory_order_relaxed);
    const auto floor_ns = configured_ns != 0
        ? configured_ns
        : static_cast<std::uint64_t>(policy_.config().restart_gap_ms) * 1'000'000ull;
    const auto ewma_ms = pull_interval_ewma_ms_.load(std::memory_order_relaxed);
    if (ewma_ms <= 0.0) {
        return floor_ns; // 典型间隔尚未建立（第一拍之前）
    }
    // 慢设备（100 ms callback）的正常间隔就是 100 ms：用 3 倍典型间隔把它顶开。
    const auto adaptive_ns = static_cast<std::uint64_t>(3.0 * ewma_ms * 1'000'000.0);
    // 两个操作数的类型在 Android 上不同：floor_ns 来自 `* 1'000'000ull`
    // （unsigned long long），adaptive_ns 来自 static_cast<std::uint64_t>
    // （unsigned long）。GCC 会拒绝推导冲突的 std::max，MSVC 不区分，
    // 所以这里显式指定模板实参——不要改回裸 std::max。
    return std::max<std::uint64_t>(floor_ns, adaptive_ns);
}

std::uint64_t PlayoutController::hold_cap_frames() const noexcept
{
    // hold_cap = min(capacity_ms − T_ms − F_ms, 200ms)，必须 < capacity−T，
    // 否则 hold 期 store floor 不动而新内容持续到达会越窗。换算成帧（按当前采样率）。
    const auto pm = packet_ms();
    const auto target_ms = static_cast<double>(
        current_target_slots_.load(std::memory_order_relaxed)) * pm;
    const auto cap_ms = std::min(std::max(0.0, capacity_ms() - target_ms - pm), 200.0);
    return static_cast<std::uint64_t>(cap_ms * static_cast<double>(sample_rate_) / 1000.0);
}

void PlayoutController::service_resync() noexcept
{
    // 控制线程在 push/pull 双方静止后调用（runtime 在控制线程编排，
    // PushGate Quiesced + recv strand drain 保证 push 静止，playback stop join
    // pull）。reset 清状态→Prebuffer；generation 跟踪重置（下次 pull 重新锚定
    // 新流）；resync_events_ 累计（reset 不清它）。
    reset();
    have_generation_ = false;
    resync_pending_.store(false, std::memory_order_release);
    resync_events_.fetch_add(1, std::memory_order_relaxed);
}

} // namespace aqua::audio
