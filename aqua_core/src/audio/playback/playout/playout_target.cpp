#include "aqua/audio/playback/playout/playout_controller.h"

#include "aqua/audio/playback/playout/playout_config.h"
#include "aqua/audio/playback/playout/source_clock_tracker.h"
#include "aqua/logger/logger.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace aqua::audio {

// 控制面（push strand / reset，非音频 RT）target 决策日志：event=playout.target_eval /
// event=playout.target_chg。
// 与 AQUA_CLIENT_RT_DEBUG_LOG 解耦——target 决策不在 RT 线程上，实验时不需要打开
// 任何 RT 同步日志即可拿到完整 target trace。默认关；Debug preset 打开。
#ifndef AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
#define AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG 0
#endif

namespace {

// 评估门的时间判据（5s 周期门与事件触发限速共用同一语义）：
//   last == 0    → 首次评估，到期；
//   now  <  last → 时钟回退，按 reset 语义到期（相位随之下移）；
//   now  >  last → 只有间隔达到 interval_ns 才到期；
//   now == last  → **不**到期。同一到达时间戳的多个包共享一拍：相等即到期会
//                  让每个包各评估一次，从而绕过 1s 事件限速 / 5s 周期网格。
// 即每次评估都必须消费一个严格更新的时间戳，与推流路径的单调到达时钟一致。
bool eval_interval_due(
    std::uint64_t now_ns, std::uint64_t last_ns, double interval_ns) noexcept
{
    if (last_ns == 0 || now_ns < last_ns) {
        return true;
    }
    return now_ns > last_ns
        && static_cast<double>(now_ns - last_ns) >= interval_ns;
}

} // namespace

std::uint32_t PlayoutController::startup_target_slots(bool u64_session) const noexcept
{
    const auto configured = policy_.config().initial_target_slots(packet_ms());
    // 固定毫秒 target（--fixed-target-ms）：槽数由 runtime 在几何边界解析，
    // 这里只做**结构性**上限（target 必须留在窗口内：capacity−1）。不套 capacity×2/3
    // 的产品比例，也不借用 floor/几何地板——固定就是固定，低于几何地板由 runtime
    // warn。u16 legacy 会话同样按固定值起步（固定模式没有 u64/u16 分叉）。
    if (policy_.config().fixed_initial_target_slots != 0) {
        const auto ceiling = capacity_slots_ > 0 ? capacity_slots_ - 1 : 1u;
        return std::min(configured, std::max(1u, ceiling));
    }
    // u16 legacy 冻结路径：手工下限完全不参与播种，返回旧的 configured/startup 值。
    // 会话类型只能由 has_u64_media() 动态判定；构造/首包前调用方传 false。
    const auto floor_min_ms = policy_.config().target_floor_min_ms;
    const auto ptime = packet_ms();
    if (!u64_session || floor_min_ms <= 0.0 || ptime <= 0.0) {
        return configured;
    }
    const auto floor_slots
        = static_cast<std::uint32_t>(std::ceil(floor_min_ms / ptime));
    // 结构性护栏：target 必须留在窗口内（capacity−1）。生产装配在连接期已拒绝
    // floor >= T_max，因此这里不会触发；直接构造 controller 的调用方也不会把
    // 预填充深度推到容量之外。
    const auto ceiling = capacity_slots_ > 0 ? capacity_slots_ - 1 : 1u;
    return std::min(std::max(configured, floor_slots), ceiling);
}

std::uint32_t PlayoutController::startup_target_slots() const noexcept
{
    return startup_target_slots(has_u64_media());
}

void PlayoutController::note_target_change(std::uint32_t from_slots,
    std::uint32_t to_slots, std::uint64_t from_frames, std::uint64_t to_frames,
    const char* why, std::uint32_t desired, double reserve_ms,
    std::uint64_t now_ns) noexcept
{
    // 代次只随**实际**变更递增（调用方保证 to != from）。fetch_add 取回新值，
    // 本行与随后的 playout.target_eval 用同一个 target_generation 标签，快照里的
    // target_generation 亦然。
    const auto generation = target_generation_.fetch_add(1, std::memory_order_relaxed) + 1;
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
    log_debug_fmt(
        "event=playout.target_chg t_ns={} target_generation={} from_slots={} to_slots={} "
        "from_frames={} to_frames={} reason={} desired_slots={} reserve_ms={:.1f}",
        now_ns, generation, from_slots, to_slots, from_frames, to_frames, why, desired,
        reserve_ms);
#else
    (void)generation;
    (void)from_slots;
    (void)to_slots;
    (void)from_frames;
    (void)to_frames;
    (void)why;
    (void)desired;
    (void)reserve_ms;
    (void)now_ns;
#endif
}

void PlayoutController::update_target(const TargetInput& input, std::uint64_t now_ns) noexcept
{
    // 发布实测到达节奏 P99 给 pull 线程高水位判据（push 写、pull 读）。
    arrival_gap_p99_ms_.store(input.arrival_gap_p99_ms, std::memory_order_relaxed);
    // observe-only：记录播放侧反馈快照，不进 target_ms_for/地板/投票/clean_window。
    // 在 forced-T/5s 门早退之前记录，早退拍也留痕。obs_lead_frames_ 不发布到 po
    // （po.lead_ms 已直读 lead_frames()），push strand 封闭可 plain；其余三个诊断线程
    // 跨读 → atomic（plain 跨线程读是 data race）。
    obs_lead_frames_ = input.lead_frames;
    obs_late_deficit_.store(input.late_deficit, std::memory_order_relaxed);
    obs_rate_saturated_.store(input.rate_saturated, std::memory_order_relaxed);
    obs_conceal_loss_slots_.store(input.conceal_loss_slots, std::memory_order_relaxed);
    // 删除“丢包立即抬 T”的快攻（历史事故链的初始推动力：乱序被记成 gap_events →
    // 乱序被 estimator 记成 gap_events → 快攻 T+1 → T 顶满旧上限 → H 冻结 → OOW 自激。
    // loss_events 只保留 clean_window 用途（target_eval_loss_events_），不再驱动 T。
    // 测试钩子（test-only，默认 0=off）：强制 T 设定值，钳到旧几何 cap−2
    // （复现锁死必需，不是 T_max），绕过 5s 评估门与涨跌投票。只改设定值，不动播放头。
    if (const auto forced = test_forced_target_slots_.load(std::memory_order_relaxed);
        forced != 0) {
        const auto cap = capacity_slots_ > 2 ? capacity_slots_ - 2 : 1u;
        const auto pinned = std::min(forced, cap);
        const auto previous = current_target_slots_.load(std::memory_order_relaxed);
        current_target_slots_.store(pinned, std::memory_order_relaxed);
        ++target_changes_;
        // 代次只在钉住值真的变化时递增（钩子每包调用一次，不能每包都算新代次）。
        // 强制路径不写 frames 控制态（放开时由 eval 自愈），from/to_frames 用
        // 槽视图派生，reason=forced 标明这不是控制律动作。
        if (pinned != previous) {
            note_target_change(previous, pinned,
                static_cast<std::uint64_t>(previous) * frame_count_,
                static_cast<std::uint64_t>(pinned) * frame_count_, "forced", pinned,
                target_reserve_ms(), now_ns);
        }
        return;
    }
    // 每 5 s 评估一次：target 是设定值，必须是秒级慢变，不能追着抖动摆。
    // 相等时间戳不评估（见 eval_interval_due）——同一到达时刻的多个包只共享一拍，
    // 不能各自把 5s 网格往前推。
    const bool periodic_due = eval_interval_due(now_ns, last_target_eval_ns_,
        static_cast<double>(config::PLAYOUT_TARGET_EVAL_PERIOD_NS));
    // stall 事件触发评估：真实 stall 峰值超过阈值 = 恢复风险已经发生，不能等最多 5s
    // 的下一次网格。它只复用下面同一条评估体（同公式、同 25ms/eval 涨帽、同 clean
    // 门控、同 reserve），不新增控制律分支；u16 冻结路径永不进入。一次触发一次评估，
    // 重复触发受 min_interval 限速（相等时间戳同样被合并，不消耗限速窗口）；与周期
    // 评估同拍时合并为一次，且**不**重排 5s 网格相位（周期相位只由 periodic_due 推进）。
    const auto& event_cfg = policy_.config();
    const bool event_due = event_cfg.event_eval_stall_threshold_ms > 0.0
        && input.stall_peak_ms > event_cfg.event_eval_stall_threshold_ms
        && has_u64_media() && event_cfg.event_eval_min_interval_ms > 0.0
        && eval_interval_due(now_ns, last_event_eval_ns_,
            event_cfg.event_eval_min_interval_ms * 1'000'000.0);
    if (!periodic_due && !event_due) {
        return;
    }
    if (periodic_due) {
        last_target_eval_ns_ = now_ns;
    }
    if (event_due) {
        last_event_eval_ns_ = now_ns;
        // 只进诊断/测试；与 target_changes_ 一样是累计值，reset 不清零。同拍合并
        // （周期 + 事件）也计一次：该次评估确实同时满足了事件触发条件。
        event_eval_count_.fetch_add(1, std::memory_order_relaxed);
    }
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
    // 稳定 token：本次评估由哪条门触发。同拍合并时周期门优先，因此只会是二者之一。
    const char* eval_trigger = periodic_due ? "periodic" : "event";
#endif
    // 真实评估序号（评估门之后）：只进 playout.target_eval，用于把同一次评估的多行日志
    // 与快照对齐。不随 reset 清零（跨会话日志仍可排序）。
    [[maybe_unused]] const auto eval_seq = ++target_eval_seq_;

    // 三项的物理含义（不再有魔法常数）：
    //   tail_p99_ms：网络尾部（实测，来自 estimator）；
    //   block_ms   ：一批到达的粒度——一个采集块在 PCM 上切出 2-3 个包、Opus 上 1 个包；
    //   packet_ms  ：相位余量——下一个包到达之前的那一包。
    const auto geometric_floor_ms = target_floor_ms_.load(std::memory_order_relaxed);
    // block 项用实测到达节奏 P99，与几何地板 sync_geometric_floor 同源
    // （capture_block_frames = gap_p99×rate）；未建立时退回 capture_block_ms。漂移地板与
    // target 公式共用此实测 block——不再让漂移地板单独读写死 10ms（那会把收敛地板抬到 18ms）。
    const auto measured_block_ms = input.arrival_gap_p99_ms >= 0.0
        ? input.arrival_gap_p99_ms
        : policy_.config().capture_block_ms;
    const auto block_ms = std::max(measured_block_ms,
        pull_interval_ewma_ms_.load(std::memory_order_relaxed));
    // T_max 按 has_u64_media() 同一守卫派生——u64 上限
    // cap−headroom（headroom 由 target_headroom_ms=20ms 折槽，2ms 下 55−10=45），
    // u16 冻结路径保持 cap−2。
    // 与 diag 的 tmax/hr 共用 max_target_slots()/target_headroom_slots()，不硬编码。
    // 提前到漂移地板分支之前——地板钳制要读 T_max（它只依赖几何，与地板无关）。
    const auto max_target_ms = has_u64_media()
        ? static_cast<double>(max_target_slots()) * packet_ms()
        : capacity_ms() - 2.0 * packet_ms();
    // 漂移地板项（仅 u64；u16 纯 P 冻结，地板退回几何）。T 地板 = max(几何, 漂移,
    // 手工下限)，只改设定值、永不移动 P。drift_used 只有两档、**不是点估计残差**——
    // 地板拿到的 drift 与 stage 喂的 drift_ff 同源（source_drift()），同值相减恒 0 会让
    // 地板项在 PI/FF 真正消误差前归零、T 过早压低、冷启动/切歌后抽空。
    // 第三项 floor_min_ms = `--floor-target-ms`（opt-in，0 = 关闭）：手工硬
    // 下限，只参与 u64 合成地板，不参与 drift 估计/FF、不新增评估节拍。连接期保证
    // floor_min_ms < T_max，因此 u64 分支把它并入后仍安全地钳到 T_max。
    // u16 legacy 是冻结路径：effective_floor 只取几何地板，不读本项（见下方 else 的
    // 一次性 ignored 诊断），保证 floor>0 时 u16 轨迹与 floor=0 逐位相同。
    const auto floor_min_ms = policy_.config().target_floor_min_ms;
    double effective_floor_ms = geometric_floor_ms;
    // 控制律：clean-window predicate shared by the drift-floor tier gate
    // AND the independent reserve decay (separate vote counters). Captured here BEFORE
    // target_eval_loss_events_ is rewritten below (loss_clean compares against the
    // PREVIOUS eval's loss baseline). u16 frozen path leaves it false (no reserve).
    bool clean_window = false;
    if (has_u64_media()) {
        const auto& cfg = policy_.config();
        const auto sc = source_clock_ != nullptr ? source_clock_->snapshot() : SourceClockSnapshot { };
        const bool drift_valid = sc.valid && sc.drift_valid;
        // clean_window：无新丢包 + 无 stall + 非 Starved（源 gap 已由 drift_valid=false 覆盖）。
        const bool loss_clean = input.loss_events == target_eval_loss_events_;
        const bool stall_clean = input.stall_peak_ms <= 0.0;
        const bool state_clean = state() != PlayoutState::Starved;
        clean_window = loss_clean && stall_clean && state_clean;
        // 降档门控：冷启/未收敛档→收敛档须连续 6 次干净评估（30s）且 drift_valid；任一不满足即
        // 清零弹回冷启档（快攻）。drift_valid 只表示"窗长/样本够了"，不等于"网络干净"：
        // udp_impair 的随机延迟/乱序会污染 arrival-based drift_ppm，valid 也可能是污染值。
        if (drift_valid && loss_clean && stall_clean && state_clean) {
            if (++drift_floor_clean_votes_ >= 6) {
                drift_floor_converged_ = true;
            }
        }
        else {
            drift_floor_clean_votes_ = 0;
            drift_floor_converged_ = false;
        }
        // 两档（raw drift 一律不进地板）：
        //   收敛档（drift_valid 且过 30s 干净窗）→ FF 误差界；
        //   其余（未收敛，含 valid 与 invalid）→ 冷启界。
        // 这是刻意保守：drift_valid 的窗长/样本条件不能证明网络干净；随机延迟/乱序会沿
        // arrival 估计出数千 ppm 的假漂移，曾把 target 地板顶到 T_max（5G/2.4G + udp_impair
        // 实测）。30s 干净收敛前地板恒用冷启界；真实漂移由 rate 环的 FF/PI 吸收，不由地板兜。
        double drift_used = cfg.drift_cold_bound;
        if (drift_floor_converged_) {
            drift_used = cfg.drift_ff_error_bound;
        }
        // block 项与几何地板同源（measured_block_ms），不再读写死 cfg.capture_block_ms。
        const double drift_floor = drift_used * cfg.drift_floor_tc_ms
            + packet_ms() + measured_block_ms + cfg.drift_floor_margin_ms;
        // 安全帽 T_max 不可被下界击穿——drift_floor > T_max 时 target_ms_for 的
        // hi_ms=max(lo,hi) 会让上界给下界让位（clamp 反转），T 突破 cap 使前向重锚失效
        // （否则会复活越窗自激）。raw drift 已不进地板，但 block 项用实测到达 P99
        // （延迟阶跃/积压可达数百 ms）没有上界，仍须防御性钳制；dfloor 诊断存钳制后的值。
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
        if (drift_floor > max_target_ms) {
            log_debug_fmt(
                "event=playout.drift_floor_capped t_ns={} drift_floor_from_ms={:.1f} "
                "drift_floor_to_ms={:.1f}",
                now_ns, drift_floor, max_target_ms);
        }
#endif
        drift_floor_ms_.store(std::min(drift_floor, max_target_ms), std::memory_order_relaxed);
        effective_floor_ms = std::min(
            std::max(std::max(geometric_floor_ms, drift_floor), floor_min_ms), max_target_ms);
    }
    else {
        drift_floor_ms_.store(0.0, std::memory_order_relaxed);
        drift_floor_clean_votes_ = 0;
        drift_floor_converged_ = false;
        // 只报告一次：手工下限已配置，但本会话是 u16 legacy 冻结路径，下限被忽略。
        // 必须等 has_first_accepted_ 后再判——u64 会话的首包 update_target 先于 push
        // 执行，此刻 has_u64_media() 还是 false，不能误报。
        if (floor_min_ms > 0.0
            && has_first_accepted_.load(std::memory_order_relaxed)
            && !floor_target_ignored_logged_.exchange(true, std::memory_order_relaxed)) {
            log_info_fmt("event=playout.floor_target_ignored reason=u16_legacy floor_target_ms={:g}",
                floor_min_ms);
        }
    }
    target_eval_loss_events_ = input.loss_events;
    // 两项取 max 而不是相加：tail 与 stall 量的是同一个物理事件的不同侧面，
    // 相加会重复计。stall 项有上限（见 stall_cap_ms 的理由）。
    const auto target_ms = policy_.config().target_ms_for(input.tail_p99_ms,
        input.stall_peak_ms, block_ms, packet_ms(), max_target_ms, effective_floor_ms);
    // 只做一次换算：clamp 已经在 target_ms_for 里完成，这里不再重算上下限。
    auto desired = std::max(1u,
        static_cast<std::uint32_t>(std::ceil(target_ms / packet_ms())));
    // 安全网（仅 u64）：地板已钳到 T_max，desired 理论上不会超；防 ceil 舍入与
    // 未来公式改动击穿安全帽。u16 冻结路径保持原样。
    if (has_u64_media()) {
        desired = std::min(desired, max_target_slots());
    }



    // 控制律：u64 control state single truth = FRAMES. Rise/fall
    // steps come from the ms gap -> frames exact accumulation (no per-beat whole-slot
    // quantization); the published slot view ceil(frames/F) feeds the unchanged audio
    // read path. Fast attack 5ms/s (25ms/eval cap), floor-driven fast fall 20ms/eval
    // cap (effective 4ms/s), independent reserve decays over a 30s clean window.
    // u16 frozen path keeps slot state + pure P (+1 slot, 2-vote rise / 6-vote
    // fall, cap-2, no floor channel) BIT-EXACT in the else branch.
    const auto current = current_target_slots_.load(std::memory_order_relaxed);
    const auto floor_slots = std::max(1u,
        static_cast<std::uint32_t>(std::ceil(effective_floor_ms / packet_ms())));
    const bool floor_driven_fall = has_u64_media() && desired <= floor_slots;
    const std::uint32_t fall_threshold = floor_driven_fall ? 2u : 6u;
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
    // 本次评估的动作名（稳定 token，不带数字 phase 码）：实际变更用
    // rise/fall_floor/fall_jitter 与 playout.target_chg 的 reason 同一套；未变更用
    // hold/wait_rise/wait_fall/rise_capped/reserve_hold 解释为什么没动。
    const char* eval_decision = "hold";
#endif
    if (has_u64_media()) {
        const auto& cfg = policy_.config();
        const std::uint64_t F = frame_count_;
        const double rate = static_cast<double>(sample_rate_);
        const auto ceil_div = [](std::uint64_t a, std::uint64_t b) -> std::uint64_t {
            return b != 0 ? (a + b - 1) / b : 0ull;
        };
        // Re-seed frames from the published slot view when unseeded or diverged
        // (first u64 eval / forced-T hook release / reset). The forced hook early-
        // returns above WITHOUT touching frames, so this self-heals on release and
        // keeps the hook semantics intact. Steady state: ceil(frames/F)==published.
        if (current_target_frames_ == 0
            || ceil_div(current_target_frames_, F) != static_cast<std::uint64_t>(current)) {
            current_target_frames_ = static_cast<std::uint64_t>(current) * F;
        }
        const std::uint64_t cur_frames = current_target_frames_;
        const std::uint64_t desired_frames = static_cast<std::uint64_t>(desired) * F;
        const std::uint64_t floor_frames = static_cast<std::uint64_t>(floor_slots) * F;
        const std::uint64_t max_frames = static_cast<std::uint64_t>(max_target_slots()) * F;
        // Independent reserve decay: linear to 0 over the clean
        // window. Shares the clean PREDICATE, NOT drift_floor_clean_votes_. Non-clean
        // resets the votes (reserve held at base) -> sustained 30s clean drives it to 0.
        const auto reserve_evals = std::max(1u, static_cast<std::uint32_t>(
            std::llround(cfg.target_reserve_decay_ms / config::PLAYOUT_TARGET_EVAL_PERIOD_MS)));
        if (clean_window) {
            if (target_reserve_clean_votes_ < reserve_evals) {
                ++target_reserve_clean_votes_;
            }
        }
        else {
            target_reserve_clean_votes_ = 0;
        }
        const std::uint64_t reserve_frames = target_reserve_base_frames_
            * (reserve_evals - target_reserve_clean_votes_) / reserve_evals;
        target_reserve_ms_.store(rate > 0.0
                ? static_cast<double>(reserve_frames) * 1000.0 / rate : 0.0,
            std::memory_order_relaxed);
        // Per-eval frame step caps from the ms policy constants (ptime-decoupled):
        // rise 5ms/s * 5s = 25ms; fall 20ms cap (effective 4ms/s headline).
        const std::uint64_t rise_step_cap = static_cast<std::uint64_t>(
            cfg.max_rise_rate_ms_per_s * (config::PLAYOUT_TARGET_EVAL_PERIOD_MS / 1000.0) * rate / 1000.0);
        const std::uint64_t fall_step_cap = static_cast<std::uint64_t>(
            cfg.max_fall_step_ms * rate / 1000.0);
        if (desired_frames > cur_frames) {
            // Fast attack: trigger = desired>current gap (incl floor/block alone).
            // loss_events NEVER drives rise (only gates clean_window above) — red line.
            target_fall_votes_ = 0;
            const std::uint64_t gap = desired_frames - cur_frames;
            const std::uint64_t step = std::min(gap, rise_step_cap);
            const std::uint64_t risen = std::min(cur_frames + step, max_frames); // 安全帽钳制
            current_target_frames_ = risen;
            // Record the cushion bought above the then-floor; restart its clean decay.
            target_reserve_base_frames_ = risen > floor_frames ? risen - floor_frames : 0;
            target_reserve_clean_votes_ = 0;
            const auto risen_slots = static_cast<std::uint32_t>(ceil_div(risen, F));
            current_target_slots_.store(risen_slots, std::memory_order_relaxed);
            ++target_changes_;
            if (risen != cur_frames) {
                note_target_change(current, risen_slots, cur_frames, risen, "rise", desired,
                    target_reserve_ms(), now_ns);
            }
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
            eval_decision = risen != cur_frames ? "rise" : "rise_capped";
#endif
        }
        else if (desired_frames < cur_frames) {
            target_rise_votes_ = 0;
            // Clean-gated fall: descent only on clean evidence (loss_clean &&
            // stall_clean && state_clean). No clean window -> hold T (no fall), even
            // when reserve base is 0 (e.g. a high initial seed during a loss burst).
            if (!clean_window) {
                target_fall_votes_ = 0;
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
                eval_decision = "wait_fall";
#endif
            }
            else {
                // Fall target = max(desired, floor+reserve): the reserve holds the bought
                // cushion during the clean window and decays to the floor over 30s.
                const std::uint64_t fall_target = std::max(desired_frames, floor_frames + reserve_frames);
                if (cur_frames > fall_target) {
                    if (floor_driven_fall) {
                        // Floor-driven fast fall: step=min(gap, 20ms cap), frames
                        // exact. Clean-gated: reserve only decays / fall proceeds on clean
                        // evidence (clean_window false -> reserve held at base above).
                        const std::uint64_t gap = cur_frames - fall_target;
                        const std::uint64_t step = std::min(gap, fall_step_cap);
                        const std::uint64_t fallen = cur_frames - step;
                        current_target_frames_ = fallen;
                        const auto fallen_slots = static_cast<std::uint32_t>(ceil_div(fallen, F));
                        current_target_slots_.store(fallen_slots, std::memory_order_relaxed);
                        ++target_changes_;
                        if (fallen != cur_frames) {
                            note_target_change(current, fallen_slots, cur_frames, fallen,
                                "fall_floor", desired, target_reserve_ms(), now_ns);
                        }
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
                        eval_decision = "fall_floor";
#endif
                    }
                    else {
                        // Jitter-driven fall keeps the anti-sawtooth slow release:
                        // 6 votes / 30s, -1 slot (F frames), never below fall_target.
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
                        eval_decision = "wait_fall";
#endif
                        if (++target_fall_votes_ >= 6) {
                            target_fall_votes_ = 0;
                            const std::uint64_t fallen = std::max(cur_frames - F, fall_target);
                            current_target_frames_ = fallen;
                            const auto fallen_slots = static_cast<std::uint32_t>(ceil_div(fallen, F));
                            current_target_slots_.store(fallen_slots, std::memory_order_relaxed);
                            ++target_changes_;
                            if (fallen != cur_frames) {
                                note_target_change(current, fallen_slots, cur_frames, fallen,
                                    "fall_jitter", desired, target_reserve_ms(), now_ns);
                            }
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
                            eval_decision = "fall_jitter";
#endif
                        }
                    }
                }
                else {
                    target_fall_votes_ = 0; // at/below fall target (reserve hold): no fall
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
                    eval_decision = "reserve_hold";
#endif
                }
            }
        }
        else {
            target_rise_votes_ = 0;
            target_fall_votes_ = 0;
        }
    }
    else {
        // ---- u16 FROZEN path (bit-exact): slot state + pure P, cap-2, ----
        // ---- 2-vote rise / 6-vote fall, no floor channel, no frames/reserve. ----
        if (desired > current) {
            target_fall_votes_ = 0;
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
            eval_decision = "wait_rise";
#endif
            if (++target_rise_votes_ >= 2) {
                target_rise_votes_ = 0;
                const auto risen = current + 1;
                current_target_slots_.store(risen, std::memory_order_relaxed);
                ++target_changes_;
                // u16 无 frames 控制态：from/to_frames 由槽视图派生（F 帧/槽）。
                note_target_change(current, risen,
                    static_cast<std::uint64_t>(current) * frame_count_,
                    static_cast<std::uint64_t>(risen) * frame_count_, "rise", desired,
                    target_reserve_ms(), now_ns);
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
                eval_decision = "rise";
#endif
            }
        }
        else if (desired < current) {
            target_rise_votes_ = 0;
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
            eval_decision = "wait_fall";
#endif
            if (++target_fall_votes_ >= fall_threshold) {
                target_fall_votes_ = 0;
                current_target_slots_.store(current - 1, std::memory_order_relaxed);
                ++target_changes_;
                note_target_change(current, current - 1,
                    static_cast<std::uint64_t>(current) * frame_count_,
                    static_cast<std::uint64_t>(current - 1) * frame_count_, "fall_jitter",
                    desired, target_reserve_ms(), now_ns);
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
                eval_decision = "fall_jitter";
#endif
            }
        }
        else {
            target_rise_votes_ = 0;
            target_fall_votes_ = 0;
        }
    }
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
    // One stable key=value line per real eval (after the eval gate):
    //   t_ns/eval/trigger/event_eval_count —— 时间、评估序号、触发门
    //   （periodic|event；同拍合并 = periodic）、累计事件评估次数
    //   target_generation —— T 代次（与 playout.target_chg / 快照关联键）
    //   tail_p99_ms/stall_peak_ms/loss_events/arrival_gap_p99_ms —— 决策输入（estimator 快照）
    //   block_ms/floor_ms/drift_floor_ms/max_target_ms/target_ms/desired_slots/
    //   current_slots/reserve_ms —— 公式中间量
    //   rise_votes/fall_votes        —— 评估结束时的涨跌票数
    //   floor_driven/decision —— 实际动作名（与 playout.target_chg 的 reason 同一套 token）
    log_debug_fmt(
        "event=playout.target_eval t_ns={} eval={} trigger={} event_eval_count={} target_generation={} tail_p99_ms={:.2f} "
        "stall_peak_ms={:.2f} loss_events={} arrival_gap_p99_ms={:.2f} "
        "block_ms={:.2f} floor_ms={:.1f} drift_floor_ms={:.1f} max_target_ms={:.1f} "
        "target_ms={:.2f} desired_slots={} "
        "current_slots={} reserve_ms={:.1f} rise_votes={} fall_votes={} floor_driven={} decision={}",
        now_ns, eval_seq, eval_trigger,
        event_eval_count_.load(std::memory_order_relaxed),
        target_generation_.load(std::memory_order_relaxed),
        input.tail_p99_ms, input.stall_peak_ms, input.loss_events,
        input.arrival_gap_p99_ms, block_ms, effective_floor_ms,
        drift_floor_ms_.load(std::memory_order_relaxed), max_target_ms, target_ms, desired,
        current, target_reserve_ms(), target_rise_votes_, target_fall_votes_,
        floor_driven_fall ? "true" : "false", eval_decision);
#endif
}

} // namespace aqua::audio
