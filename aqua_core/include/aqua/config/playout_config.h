#ifndef AQUA_CONFIG_PLAYOUT_CONFIG_H
#define AQUA_CONFIG_PLAYOUT_CONFIG_H

// playout 模块的统一配置：产品默认值、结构边界、estimator 调优常量
// 与毫秒↔槽 helper 都在这里。运行期使用方直接 include 本文件；旧的
// audio/playback/playout/playout_config.h 已移除。

#include <cmath>
#include <cstdint>

namespace aqua::config {

// ==================== 产品默认值 ====================

// 历史固定 target 模式下的起步槽数；自适应模式由几何地板 + startup-target 注入。
inline constexpr std::uint32_t PLAYOUT_DEFAULT_INITIAL_TARGET_SLOTS = 4;

// PlayoutPolicyConfig 的默认值（controller 单独使用/测试未显式给值时）。
inline constexpr double PLAYOUT_DEFAULT_INITIAL_TARGET_MS = 30.0;
inline constexpr std::uint32_t PLAYOUT_DEFAULT_REANCHOR_AFTER_REJECTS = 3;
inline constexpr double PLAYOUT_DEFAULT_REANCHOR_COOLDOWN_MS = 56.0;
inline constexpr double PLAYOUT_DEFAULT_MAX_PLC_MS = 50.0;
inline constexpr double PLAYOUT_DEFAULT_PCM_FILL_MS = 50.0;
inline constexpr double PLAYOUT_DEFAULT_PCM_FADE_MS = 1.33;
inline constexpr double PLAYOUT_DEFAULT_CAPTURE_BLOCK_MS = 10.0;
inline constexpr double PLAYOUT_DEFAULT_STALL_CAP_MS = 44.0;
inline constexpr std::uint32_t PLAYOUT_DEFAULT_RESTART_GAP_MS = 100;
inline constexpr double PLAYOUT_DEFAULT_RESTART_LEAD_MS = 15.0;
inline constexpr double PLAYOUT_DEFAULT_LATE_REANCHOR_MS = 100.0;
inline constexpr double PLAYOUT_DEFAULT_TARGET_HEADROOM_MS = 20.0;
inline constexpr double PLAYOUT_DEFAULT_DRIFT_FLOOR_TC_MS = 10000.0;
inline constexpr double PLAYOUT_DEFAULT_DRIFT_FF_ERROR_BOUND = 0.0004;
inline constexpr double PLAYOUT_DEFAULT_DRIFT_COLD_BOUND = 0.0004;
inline constexpr double PLAYOUT_DEFAULT_DRIFT_FLOOR_MARGIN_MS = 2.0;
inline constexpr double PLAYOUT_DEFAULT_MAX_RISE_RATE_MS_PER_S = 5.0;
inline constexpr double PLAYOUT_DEFAULT_MAX_FALL_STEP_MS = 20.0;
inline constexpr double PLAYOUT_DEFAULT_TARGET_RESERVE_DECAY_MS = 30000.0;

// JitterEstimator 的默认 stall 阈值与组件默认毫秒值。
inline constexpr double ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS = 5.0;
inline constexpr double ESTIMATOR_COMPONENT_DEFAULT_STALL_THRESHOLD_MS = 50.0;
inline constexpr double ESTIMATOR_STALL_THRESHOLD_AUTO_MS = -1.0;

// target 评估周期与事件评估默认值。
inline constexpr std::uint64_t PLAYOUT_TARGET_EVAL_PERIOD_NS = 5'000'000'000;
inline constexpr double PLAYOUT_EVENT_EVAL_STALL_PEAK_MS = 30.0;
inline constexpr double PLAYOUT_EVENT_EVAL_MIN_INTERVAL_MS = 1000.0;

// 容量/起步 target 的默认毫秒值。
inline constexpr double PLAYOUT_DEFAULT_CAPACITY_MS = 110.0;
inline constexpr double PLAYOUT_DEFAULT_STARTUP_TARGET_MS = 11.0;

// PCM 掩盖合成参数（历史环/重播模板/指数包络/能量 tau/静音阈值）。
inline constexpr double PLAYOUT_PCM_HISTORY_MS = 40.0;
inline constexpr double PLAYOUT_PCM_TEMPLATE_MS = 10.0;
inline constexpr double PLAYOUT_PCM_EXPONENTIAL_MS = 10.0;
inline constexpr double PLAYOUT_PCM_ENERGY_TAU_MS = 200.0;
inline constexpr double PLAYOUT_PCM_SILENCE_MSQ = 1e-8;

// ==================== 播放窗口：容量 ====================

// 环形槽数下限。低于 4 时 target 与窗口上下界无法保持严格序（几何地板 + 1
// 会顶到窗口边缘，重锚兜底失去余量），PlayoutController::create 直接拒绝。
// 这是**结构性**下限，不是经验值。
inline constexpr std::uint32_t PLAYOUT_MIN_CAPACITY_SLOTS = 4;

// 环形槽数上限。纯护栏，防误配置：一槽最多 8 KiB 帧（分片前），512 槽 ≈ 4 MiB
// 上限；时间上 512 槽 @2ms（PCM 默认）= 1.02s、@10ms（Opus 默认）= 2.56s，
// 已远超任何真实抖动需求。同时是 RT 护栏：重锚/窗口扫描是 O(capacity) 的
// 低频异常路径，512 把单次扫描压在亚毫秒级。
inline constexpr std::uint32_t PLAYOUT_MAX_CAPACITY_SLOTS = 512;

// ==================== JitterEstimator（纯网络观测）====================

// 滑动观测窗大小（包）：[max_ext-63, max_ext] 内见过的 seq 标记位。
// 窗内已见 = duplicate；窗内未见但落后 max = reordered；窗外 = late。
// 64 = u64 位图一位一包，零成本；再大要换结构。
inline constexpr std::uint64_t ESTIMATOR_REORDER_WINDOW_PACKETS = 64;

// stall 判定阈值（**包周期**的倍数）。只保留两个用途：auto 公式的乘数，以及
// C ABI / GUI 旧字段 `estimator_stall_threshold_packets` 的默认值；CLI 自
// ms-unit 清理 P3 起改用毫秒口径 `--stall-threshold-ms`，不再暴露本项。
// 到达间隔超过阈值即判为 stall（时间断流），该间隔**不计入** RFC 3550 的 J，
// 只记 stall_events。
// 为什么必须剔除：一次 100ms 的瞬断会把均值型 J 顶高好几毫秒，之后十几秒
// 的 target 都被这次历史事故绑架。
// 5.0：burst 发包的正常串间间隔约 2.7 个包周期，留近一倍余量；35ms 级及以上
// 的真 stall（双机实测 35~170ms）稳稳落在线外。0 = 关检测（每个间隔都进 J，
// 回到裸 RFC 3550）。
// auto 解析 = max(本值 × packet_ms, ESTIMATOR_STALL_FLOOR_MS)，见
// runtime::resolve_estimator_stall_threshold_ms；默认值在 本文件。

// stall 门的**物理下限**（ms）。auto 阈值按"包周期倍数"推导，但包周期本身是
// 派生的：2ms 槽下 5 个包周期只有 10ms，而一次采集块（约 7~11ms）内多个包是
// 成串到达的——正常发包的块间空档会被误判成断流，stall 峰值把 target 白白抬高
// 10ms。auto 与旧包周期口径都取 max(倍数 × packet_ms, 本值)；**显式毫秒门 >0
// 时不再套这个下限**（显式就是显式，10ms 就是 10ms），只在启动期打一次
// event=client.stall_gate_below_floor 警告（本值以下会与采集块成串间隔重叠）。
inline constexpr double ESTIMATOR_STALL_FLOOR_MS = 15.0;

// `ClientRuntimeConfig::estimator_stall_threshold_ms` 的 auto 哨兵在
// 本文件；任意负值都表示 auto。

// JitterEstimator 组件单独使用时的默认值在 本文件。
// 生产路径不用它：Core 先按会话 packet_ms 解析出最终毫秒门。

// stall 门的来源（纯诊断：event=playout.stall 的 threshold_source 列）。
enum class EstimatorStallGateSource : std::uint8_t {
    Auto = 0, // auto = max(5 × packet_ms, 15ms)
    Exact = 1, // 显式毫秒 >0（不套 15ms 下限）
    Disabled = 2, // 显式 0 或旧包周期 0
    LegacyPackets = 3, // C ABI/GUI 旧包周期字段（>0 且非默认 5.0）
};

inline constexpr const char* estimator_stall_gate_source_name(
    EstimatorStallGateSource source) noexcept
{
    switch (source) {
    case EstimatorStallGateSource::Auto: return "auto";
    case EstimatorStallGateSource::Exact: return "exact";
    case EstimatorStallGateSource::Disabled: return "disabled";
    case EstimatorStallGateSource::LegacyPackets: return "legacy_packets";
    }
    return "auto";
}

// 源暂停（timeline gap）与网络 stall 的区分容差（**包周期**的倍数）。
// 采集静默时服务端不发包，恢复后 timestamp 按 QPC 缺口前跳（seq 连续），
// 于是到达间隔与发送间隔一起变大，|到达 − 发送| ≈ 0；网络 stall 则相反，
// 发送间隔不变、只有到达变晚，差 ≈ 整个间隙。|差| ≤ 本容差才判为源暂停：
// 容差覆盖两台机器 QPC 的晶振漂移与恢复包的调度延迟，又要远小于 stall 门，
// 免得把"晚了半个门"的真丢包误判成源暂停。2 个包周期 = 7.3ms @F=175/48k。
inline constexpr double ESTIMATOR_TIMELINE_GAP_TOLERANCE_PACKETS = 2.0;

// 丢包三分账（到达丢包六分类）的 diff 容差（**ms，ptime 独立常数**）。
// loss 三类共同前提 seq_gap>1 && !source_skip，再按 diff = arrival_interval −
// sender_ms 分账：|diff| ≤ 本值 = pure_loss（纯丢包，diff≈0）；diff < −本值 =
// loss_early（到得比发送时间轴早，非真实抖动）；本值 < diff ≤ stall_threshold
// = loss_delay（丢包伴随的真实亚阈延迟，tail/J 应见、arrival 不应见）。
// **不用 packet_ms**：这是"丢包恢复包的到达时刻偏离发送时间轴多少还算纯丢包"
// 的物理容差（覆盖调度/时钟噪声），与包周期无关；timeline 容差（上面，ptime
// 相关）是另一回事，两者不可混用。
inline constexpr double ESTIMATOR_LOSS_TOL_MS = 2.0;

// Reorder-backfill window. Unit is
// **milliseconds (ptime-decoupled)**, NOT a packet count: a transient seq gap is
// held pending for this long waiting for a late backfill before it is committed
// as real loss. window_bits_' 64 packets is a STORAGE bound, not this semantic
// window. The effective window is max(ESTIMATOR_REORDER_BACKFILL_MS, 3 * packet_ms):
// at coarse ptime a 3-packet reorder block can take longer than 50ms to fully
// backfill (20ms ptime -> 3 packets = 60ms > 50ms), so the floor scales with the
// packet period. Confirmed by the 20ms 3-packet reorder boundary test: a fixed
// 50ms window misclassifies the tail backfill as loss, max(50, 3*20)=60ms does
// not. This window is estimator ACCOUNTING only — it never delays playback
// (PacketStore delivery is untouched); loss/gap commitment is deferred at most
// one window, and loss no longer drives T (removed the fast attack).
inline constexpr double ESTIMATOR_REORDER_BACKFILL_MS = 50.0;

// stall 峰值的衰减速度（ms/s）。estimator 跟踪"近期最坏到达间隙"的衰减最大
// 值（NetEq DelayManager 的 peak detection 思路：每次 stall 刷新为
// max(峰值, 本次间隙)，无 stall 时按本速率线性回落），播放策略
// 用它把 target 抬到"能挺过近期最坏间隙"的水位——J 是均值型观测量，
// 被 stall 门剔除的尾部全靠这个峰值项补回来（策略把它换算成 target 的
// stall 项，上限 44ms）。衰减速度的取舍：周期性中小 stall 之间只衰减一点点，
// 峰值紧贴近期最坏值，target 对拥塞保持反应；单次大 stall 则要限制"钉高位"时长。
//
// 默认 5.0（2026-10 由 10.0 下调）：面向**间歇性**链路（典型如 WiFi 时好时坏）。
// 衰减太快会在两次风暴之间把教训忘光，于是每次风暴都要"重新交学费"——先欠载、
// 再靠掩盖与重锚兜底。5ms/s 下，一次 40ms 的峰值要 8s 才衰减到 0、
// 170ms 的事故要 34s，足以跨过典型的间歇间隔，让峰值在风暴未至时仍端着水位。
// 调小 = 峰值更持久（稀疏 stall 也记得住，但大事故挂更久）；调大 = 更快忘记
// （延迟回落快，稀疏 stall 之间可能掉得太低再次欠载）。
// 5 → 20 ms/s：一次 40ms 的到达间隙 2 秒内就衰减掉，而不是挂 8 秒。
// 本机实测主机调度抖动会产生 20–55ms 的间隙，慢衰减会让 target 长时间停在
// 高水位（"延迟棘轮"）。检测阈值不动，只加快回落。
inline constexpr double ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC = 20.0;

// ==================== JitterEstimator transit 台阶（纯诊断，不进控制）======================
//
// 单包 transit 跳变超过本值记一次台阶事件（方向 + 幅度一并记录）。单位是**包周期**
// （与 stall 门同哲学：不同 F/采样率下毫秒数自动缩放）。2.5 包：常规 |D|（成串
// 到达 ≈1 包、单包丢失 ≈1~2 包）碰不到它；实测路径跳变（+11~+38ms ≈ 3~10 包）
// 稳稳在线外（2026-09，6715 包 5/5 检出、0 误报）。大 stall 也会同时记一笔——
// 后者另有 stall_events 行，两行对照即区分"抖动"与"路径切换"。只观测、不驱动
// 控制。固定毫秒阈值在这里是错的：F=480（10ms/包）时 10ms = 1 包，
// 单包滑动就误报——这也是全仓检索后唯一的格式相关硬伤，其余控制量天然无量纲
// （槽/包周期）或逐包换算，不受 F/采样率/声道影响。
inline constexpr double ESTIMATOR_TRANSIT_STEP_PACKETS = 2.5;

// transit 台阶的物理下限（ms）。与 stall 门同一类问题：2.5 个 2ms 包 = 5ms，
// 低于采集块/QPC 时间线带来的正常 transit 波动（实测 6~7ms、约 1s 一次），
// 会把采集时钟噪声报成"路径切换"。10ms 仍能覆盖实测的 +11~+38ms 路径跳变。
inline constexpr double ESTIMATOR_TRANSIT_STEP_MIN_MS = 10.0;

// transit 电平的慢跟随系数（每包 EWMA）。1/64 @274 包/s ≈ 0.23s 时间常数：
// 秒级跟住台阶，又不被单包抖动牵着走。诊断列 `trlvl` 即此值。
inline constexpr double ESTIMATOR_TRANSIT_LEVEL_GAIN = 1.0 / 64.0;

// ==================== JitterEstimator 尾部直方图（默认抖动项输入）======================

// 单包绝对偏差 |到达间隔 - 发送间隔| 的滑动窗口长度（包）。2048 包 @274 包/s
// ≈ 7.5s：覆盖 Wi-Fi 省电周期与下载拥塞波动，又不至于记住上古事故。
// 刻意用差分而不用 transit - base：累积最小 base 在漂移/阶跃下永不更新，
// 相对值钉高位；差分天然漂移不变。窗口滑出即遗忘——涨快（新极端立刻进 P99）
// 跌慢（旧极端滑出才跌）天然不对称，不需要 dwell/限速第二套机制。
// （大版本重构注：转正完成，尾部分位数就是抖动项本身；v1 的 ScaledJitter 已删除。）
inline constexpr std::uint32_t ESTIMATOR_TAIL_WINDOW_PACKETS = 2048;

// 直方图桶数：1ms/桶，[0,64)ms + ≥64ms 溢出桶。64 桶线性扫求 P99，每包 O(64)
// 可忽略；桶量化 1ms ≈ 0.27 槽，ceil 吸收。
inline constexpr std::uint32_t ESTIMATOR_TAIL_HISTOGRAM_BUCKETS = 64;

// 尾部分位数：P99。均值噪声碰不到它，只有尾部运动才搬得动 desired。
inline constexpr double ESTIMATOR_TAIL_QUANTILE = 0.99;

// 尾部生效的最少样本数。窗口未满时 P99 ≈ 最大值（n<100 时单个 spike 直接
// 就是 P99），冷启动一次断流能把 target 一步顶到顶——启动期水位本来就薄，
// 未满时抖动项直接为 0（floor start）。128 包 ≈ 0.47s。
// 未满时 estimator 发布 -1（诊断 p99 列显示 -1.0 = 暂无尾部数据，tsamples 列
// 显示窗口填充进度），controller 按 tail<0 取抖动项 0 落到地板。
inline constexpr std::uint32_t ESTIMATOR_TAIL_MIN_SAMPLES = 128;

// ==================== 源时钟漂移观测（SourceClockTracker）====================
//
// 源率 = 连续窗 Δexact_media / Δarrival。播放侧用它做漂移前馈与 target 地板项；
// 下面四个值只决定估计何时播种、何时可信、平滑多快，不移动播放时间线。

// EWMA 时间常数（ms）：60s 平滑源率，滤掉采样级量化与到达抖动。
inline constexpr double SOURCE_CLOCK_DRIFT_TAU_MS = 60000.0;

// 播种窗（ns）：连续窗 ≥1s 才播种，整数量化（≤0.5 帧）的相对误差已可忽略。
inline constexpr std::int64_t SOURCE_CLOCK_DRIFT_SEED_WINDOW_NS = 1'000'000'000;

// valid 窗（ns）：连续无 source gap ≥60s 才发布 drift_valid。
inline constexpr std::int64_t SOURCE_CLOCK_DRIFT_VALID_WINDOW_NS = 60'000'000'000;

// valid 所需的最少样本数。
inline constexpr std::uint64_t SOURCE_CLOCK_DRIFT_MIN_SAMPLES = 256;

// ==================== 目标水位 ====================

// 起步 target 的结构上限 = capacity × 本比例（默认 2/3）。
//
// **只约束起步/prefill/reset**，不是运行期上限：自适应 target 的运行期结构上限是
// T_max = capacity − ceil(20ms / packet_ms)（见 PlayoutController::max_target_slots()），
// 与本比例无关。2/3 只是开播时多留一段抖动吸收余量；把 T_max 误写成 2/3 会在
// 2 ms 之外的 ptime 上给出错误结论（例如 5 ms 包、219 ms 容量：T_max 约 200 ms，
// 而不是 2/3 的 146 ms）。
//
// **硬性的结构约束，不是调优值**：target 顶到 capacity 时 lead 贴着窗口边缘，
// 迟到包会直接变成 OutOfWindow 重锚；起步阶段上 1/3 必须留给抖动吸收。历史实测顶穿
// 的代价是 busy≈25% rx、underrun≈30%，而 UDP 零丢包。
inline constexpr double PLAYOUT_TARGET_CAPACITY_RATIO = 2.0 / 3.0;

// 同一周期的毫秒口径（double，供 reserve 票数这类"ms / 评估周期"的除法使用）。
// 单一来源：由 本文件 的 NS 常量派生，避免两处字面量各自漂移。
inline constexpr double PLAYOUT_TARGET_EVAL_PERIOD_MS
    = static_cast<double>(PLAYOUT_TARGET_EVAL_PERIOD_NS) / 1'000'000.0;

// ---- stall 事件触发评估（仅 u64 生产路径）----
//
// 5s 网格是稳态节拍；一次真实 stall 已经发生"恢复风险"时，再等最多 5s 才评估
// 会把恢复包的合流全部留给高水位修剪/掩盖。事件触发 = 该 push 的
// `stall_peak_ms` 超过本阈值时立刻走**同一条**评估体（同一公式、同一 25ms/eval
// 涨帽、同一 clean 门控、同一 reserve），不新增控制律分支。
//
// 阈值和最小间隔的默认值在 本文件：30ms / 1000ms。

// （历史注记：v1 的 k×J 抖动项已删除，抖动项只剩尾部分位数；k=5 的推导与
// 删除理由见 git 历史。）

// ---- 毫秒口径 ----
//
// 槽不是无量纲的：PCM 默认一槽 2ms，Opus 默认一槽 10ms。同一个"3 槽"在两种
// codec 下差 5 倍，所以**容量/下限的权威单位是毫秒**，槽只在构造期由采样率
// 和 F 换算出来（存储仍按槽，因为那是环的物理单位）。
//
// 110ms / 11ms 的默认值在本文件；按毫秒表达后与 ptime
// 解耦：2ms 槽得到 55/6 槽，10ms 槽得到 11/2 槽。

// 毫秒 → 槽（四舍五入，至少 1）。采样率未知时返回 0，调用方退回到槽口径。
//
// 取整方向：四舍五入让 110ms 在常见 ptime 上回到整数槽（110/2=55、110/5=22），
// 向上取整会平白多一槽。用于**容量**这类"值本身是目标"的换算。
//
// 非有限值（NaN/±Inf）一律返回 0：NaN 在 `ms <= 0` 比较下为假，若不显式拦截会
// 落到 `static_cast<uint32_t>(NaN + 0.5)`（未定义、实测为 0 → 再被钳成 1 槽）；
// +Inf 则会被钳成 0xFFFFFFFF 槽。两者都是"静默的槽值"，必须在换算入口拒绝。
[[nodiscard]] constexpr std::uint32_t slots_for_ms(
    double ms, std::uint32_t frame_count, std::uint32_t sample_rate) noexcept
{
    if (!std::isfinite(ms) || ms <= 0.0 || frame_count == 0 || sample_rate == 0) {
        return 0;
    }
    const double slot_ms = 1000.0 * static_cast<double>(frame_count) / static_cast<double>(sample_rate);
    if (slot_ms <= 0.0) {
        return 0;
    }
    const double slots = ms / slot_ms;
    if (slots >= 0xFFFFFFFFu) {
        return 0xFFFFFFFFu;
    }
    // 四舍五入：默认毫秒值是按"30 槽 / 3 槽"反推的，向上取整会变成 31/4。
    const auto rounded = static_cast<std::uint32_t>(slots + 0.5);
    return rounded != 0 ? rounded : 1u;
}

// 毫秒 → 槽（向上取整，至少 1）。用于**下界**语义（如起步 target "不低于 N ms"）：
// 四舍五入可能落到请求值以下（11ms @5ms 槽 → 2 槽 = 10ms），向上取整才守得住
// "至少 N ms"。采样率未知时与 slots_for_ms 一样返回 0；非有限值的处理同
// slots_for_ms（NaN/±Inf → 0，绝不落成静默槽值）。
[[nodiscard]] constexpr std::uint32_t slots_for_ms_ceil(
    double ms, std::uint32_t frame_count, std::uint32_t sample_rate) noexcept
{
    if (!std::isfinite(ms) || ms <= 0.0 || frame_count == 0 || sample_rate == 0) {
        return 0;
    }
    const double slot_ms = 1000.0 * static_cast<double>(frame_count) / static_cast<double>(sample_rate);
    if (slot_ms <= 0.0) {
        return 0;
    }
    const double slots = ms / slot_ms;
    if (slots >= 0xFFFFFFFFu) {
        return 0xFFFFFFFFu;
    }
    auto whole = static_cast<std::uint32_t>(slots);
    if (static_cast<double>(whole) < slots) {
        ++whole; // 有小数就进一；不做 +0.5 的四舍五入
    }
    return whole != 0 ? whole : 1u;
}
} // namespace aqua::config

#endif // AQUA_CONFIG_PLAYOUT_CONFIG_H
