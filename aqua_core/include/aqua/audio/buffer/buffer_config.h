#ifndef AQUA_AUDIO_BUFFER_BUFFER_CONFIG_H
#define AQUA_AUDIO_BUFFER_BUFFER_CONFIG_H

// Buffer 组件（JitterBuffer / JitterEstimator / TargetController）的常量与默认取值集中地。
//
// 所有常量位于 aqua::config 命名空间，与 udp_config.h / control_config.h /
// runtime_config.h 共用同一命名空间，避免多个 config 命名空间互相遮蔽。
//
// 分层约定（与 udp_config.h 一致）：
//   - 本文件 = Buffer 组件自己的默认取值，组件单独使用时也成立；
//   - runtime_config.h = runtime / CLI 层默认值与边界，引用本文件；
//   - 三个组件头文件只保留类型与结构，默认数值一律从这里取；
//   - CLI 的 --jb-* 默认值一律从这里取，避免同一旋钮两处定义。
//
// 调参提示：本文件的默认值是实测与仿真的结论，不是安全边界。多数常量可以
// 直接改动观察效果；真正"改了会坏"的只有少数几个（已逐个标注）——不要把
// 实验结论误当硬约束，想试极值就试，听感不对再调回来。

#include <cstdint>

namespace aqua::config {

// ==================== JitterBuffer：容量 ====================

// 环形槽数下限。低于 4 时五个水位带（warning_low < normal_low < target <
// normal_high < warning_high）无法保持严格序，JitterBuffer::create 会直接
// 拒绝。这是**结构性**下限，不是经验值。注意严格序是浮点口径：capacity=4
// 时整数化后是 1,1,2,3,4（warning_low == normal_low，阶梯填充带消失，
// decide 退化为更积极的 hold-fill，行为安全）；capacity≥5 才是整数严格序。
inline constexpr std::uint32_t JB_MIN_CAPACITY_SLOTS = 4;

// 环形槽数上限。纯护栏，防误配置（30 槽 @1400B ≈ 42KB；512 槽 ≈ 0.72MB /
// 1.87s @3.646ms（F=175/48kHz），已远超任何真实抖动需求）。同时是 RT 护栏：reanchor 在
// RT 线程上是 O(capacity) 扫描（低频异常路径，有界），512 把单次扫描压到
// 亚毫秒级——4096 槽（14.9s 缓冲）对 LAN 实时音频本就是病态配置。
inline constexpr std::uint32_t JB_MAX_CAPACITY_SLOTS = 512;

// 默认环形槽数（= 30 × 3.646ms ≈ 109ms @F=175/48kHz；F 随格式变化，
// 每槽毫秒数 = F / sample_rate，不要死记 3.646）。
// 这是"延迟 ↔ 抗抖动"的主刻度：越大越抗抖动、稳态播放延迟越高。
// 自适应模式下 target 另有 2/3 的结构上限（见 JB_ADAPTIVE_TARGET_CAPACITY_RATIO），
// 所以容量买的是"抖动吸收余量"，不全是延迟。
inline constexpr std::uint32_t JB_DEFAULT_CAPACITY_SLOTS = 30;

// ==================== JitterBuffer：水位带（固定模式的 capacity 分数）====================

// 稳态中心 / 恢复目标。lead 稳定在 target 附近即为健康。
inline constexpr double JB_TARGET_RATIO = 0.60;

// normal 带下界：低于它开始 FILL（慢放重复当前槽以追平）。
inline constexpr double JB_NORMAL_LOW_RATIO = 0.35;

// normal 带上界：高于它开始 DROP（跳槽以追上）。
inline constexpr double JB_NORMAL_HIGH_RATIO = 0.80;

// warning/deadline 下分界：低于它进入强制静音 Hold（时间轴修正）。
inline constexpr double JB_WARNING_LOW_RATIO = 0.20;

// warning/deadline 上分界：高于它进入 deadline-high DROP（跳步最大）。
inline constexpr double JB_WARNING_HIGH_RATIO = 0.90;
inline constexpr std::uint32_t JB_BAND_MIN_HIGH_MARGIN_SLOTS = 2;



// 水位带的**绝对最小余量**（槽）。比例带在低 target 下会缩到 1 槽以内：
// target=3 时 normal_high=4，而 10ms 一个 capture block 天然把 lead 推高 ~3 槽，
// 于是每一次突发都越过 band 触发一次 DROP —— 实测 25s 内 86 次 DROP 决策、
// 95 槽音频被跳过，紧接着 9 次欠载。给高侧一个与"块大小"同量级的绝对余量，
// 让控制器容忍突发而不是追着突发裁剪。高 target（>=10 槽）下比例带本来就更宽，
// max() 不改变行为。

// 启动 pre-roll 锚定水位（独立于上面的稳态阈值序，取值 (0,1]）。
// 0.50：早于 target 锚定，给涌入中的帧留 headroom（等 target 会在通知间隙
// 被网络推入打满低容量 JB → deadline-high Drop 抽搐），又高于 normal_low
// 提供抗抖动垫层。锚定后 lead 位于 normal 区，稳态自然向 target 漂移。
inline constexpr double JB_STARTUP_LEVEL_RATIO = 0.50;

// ==================== JitterBuffer：warning 区步长 ====================

// 起始步长（槽）：刚进 warning 区时每次评估跳几槽。
inline constexpr std::uint32_t JB_WARNING_STEP_MIN_SLOTS = 1;

// max_step=0 自动推导时的下限：max(本值, round(JB_WARNING_STEP_AUTO_FRACTION × N))。
// 保证小容量 JB 也有 ≥2 槽的修正能力，不至于一格一格磨。
inline constexpr std::uint32_t JB_WARNING_STEP_AUTO_MIN_SLOTS = 2;

// max_step 自动推导的容量比例。10% 意味着 30 槽 JB 单次最多跳 3 槽——
// 修正要够快（否则追不上持续高水位），又不能一次跳太多导致听感突兀。
inline constexpr double JB_WARNING_STEP_AUTO_FRACTION = 0.10;

// 步长增长倍率：持续处于 warning 时，步长按此倍率逐级放大。
inline constexpr double JB_WARNING_STEP_GROWTH = 2.0;

// 连续多少次 warning 评估才增长一级。4 次 ≈ 温和起步、久拖才变激进，
// 避免偶发抖动被当成持续偏移来猛修。
inline constexpr std::uint32_t JB_WARNING_GROWTH_INTERVAL = 4;

// ==================== JitterBuffer：reanchor（时间轴重锚定）====================

// reanchor 请求允许的最大序列跨度（帧）。超过即判定为荒谬请求并拒绝（sanity）。
// 100'000 帧 @48kHz ≈ 2.1 秒的时间线跳变——真断流也不会这么跳，基本只可能
// 来自解析错误或恶意流。放宽会让一次坏包把播放头弹飞。
inline constexpr std::uint64_t JB_MAX_REANCHOR_JUMP_FRAMES = 100'000;

// reanchor 后水位卡死的兜底：连续该次数 pull 内水位无进展则强制放弃 Hold。
// 防止"等 target 等不到"变成永久静音。
inline constexpr std::uint32_t JB_REANCHOR_HOLD_STUCK_PULLS = 5;

// 远超前 reanchor 的最小缺口（包）。s 与 highest 的间隔小于该值视为顺序溢出
// （ring 满后 producer 短暂无法落盘，highest 冻结），应由 deadline-high DROP
// 兜底而非 reanchor；只有缺口明显更大（时间线断裂）才 reanchor。
// 值太小会把正常满窗误判为断裂（reanchor 风暴），太大则漏掉真正的中断跳变。
inline constexpr std::uint32_t JB_REANCHOR_MIN_GAP_SLOTS = 4;

// ==================== JitterBuffer：PCM concealment ====================

// 连续掩盖上限（包）。第 i 个被掩盖的包增益查构造期预填的 Q15 淡出表
// （曲线见 JB_CONCEAL_FADE_CURVE），第 max+1 个起转静音。
// 0 = 关闭 concealment（退化成 v1 硬静音）。
// 5 包 ≈ 18.2ms @F=175/48kHz。
// 3 → 5 的前提是淡出速率同步放慢（2026-10：曲线 0 由每槽 -6dB 改为 -3dB，
// 见 JB_CONCEAL_FADE_CURVE）：旧曲线下第 4、5 包只剩 -18dB / -24dB，等于白给；
// 现在 5 包增益为 1.0 / 0.71 / 0.50 / 0.35 / 0.25，总衰减仍是 -12dB（= 旧版
// "3 包 × 每槽 -6dB"的结尾响度）⇒ 同样的结尾响度，但多出两包可闻的淡出。
// **两条必须一起改**：只抬上限不减速率，买到的是听不见的尾巴；只减速不抬上限，
// 第 4 包会被硬切回静音（那正是旧版听感"卡碟"的来源）。
// ⚠️ 本值同时是 penalty 的"可闻"口径（select_penalty_events 取
// concealed_saturated_slots = 封顶溢出数）：抬高它会让同样长度的缺口少计罚，
// target 抬升因此变慢。与 --jb-underrun-penalty 一起调时留意这个耦合。
inline constexpr std::uint32_t JB_CONCEALMENT_DEFAULT_MAX_SLOTS = 5;

// 掩盖淡出曲线（构造期填表公式，RT 侧只查表）：0 = 半功率指数 2^(-i/2)
// （每槽 -3dB；匹配人耳对数响度感知的"声音远去"感；5 槽总衰减 -12dB，正好等于
// 旧版"3 槽 × 每槽 -6dB"的总跨度 —— 同样的结尾响度，更长的淡出）；
// 1 = 等功率余弦 cos(π/2·i/max)（两路 crossfade 的经典曲线，单边淡出偏慢）。
// 默认 0。切换只改本值，不动任何代码。
//
// 为什么底数是 2^(-1/2) 而不是 2^(-1)（2026-10 调整）：上限抬到 5 包后若仍按
// 每槽 -6dB，第 4、5 包只剩 -18dB / -24dB，那两包等于白给（听不见）。
// 改成每槽 -3dB 后 5 包全程可闻：1.0 / 0.71 / 0.50 / 0.35 / 0.25。
// **这是听感参数，改它必须用耳朵验收**（`--jb-trace` 采现场回放 + 真实音乐）。
// 刻意不提供 CLI 开关：区间很窄，暴露出去只会制造误调（与起步 target /
// 回落限速同理，见 cli/doc/client.md 末尾那段说明）。
inline constexpr std::uint32_t JB_CONCEAL_FADE_CURVE = 0;

// 能量匹配的 context 估计：最近真实音频均方（mean-square）的 EMA 时间常数（槽）。
// 进入掩盖时 scale = min(1, √(ema/last_ms))——只许衰减不许放大，防"鬼畜鼓点"
// （缺帧前恰好是响的瞬态，原样重复等于把事故重播一遍）。8 槽 ≈ 29ms @F=175：
// 覆盖一个鼓点的典型时长，又短到能跟上下游响度变化。
inline constexpr std::uint32_t JB_CONCEAL_ENERGY_EMA_SLOTS = 8;

// 能量匹配死区（均方比）：ema/last_ms ≥ 本值时不衰减（系数 1.0）。稳态内容
// 必须保持逐字重复（首包增益精确 1.0 的快路径与既有精确断言都依赖它）；
// ±10% RMS 以内的响度差人耳无感（≈0.9dB），衰减反而引入不必要的增益抖动。
inline constexpr double JB_CONCEAL_ENERGY_MATCH_DEADBAND = 0.81;

// 近静音判定：last_ms < full_scale² × 本值（= -60dBFS）时认为重复内容本身
// 就是安静的，跳过能量匹配（系数 1.0）。防止对静音段做无意义的除法与缩放。
inline constexpr double JB_CONCEAL_SILENCE_MS_RATIO = 1e-6;

// ==================== JitterEstimator（纯网络观测）====================

// 滑动观测窗大小（包）：[max_ext-63, max_ext] 内见过的 seq 标记位。
// 窗内已见 = duplicate；窗内未见但落后 max = reordered；窗外 = late。
// 64 = u64 位图一位一包，零成本；再大要换结构。
inline constexpr std::uint64_t JB_ESTIMATOR_REORDER_WINDOW_PACKETS = 64;

// stall 判定阈值（**包周期**的倍数）：到达间隔超过它即判为 stall（时间断流），
// 该间隔**不计入** RFC 3550 的 J，只记 stall_events。
// 为什么必须剔除：一次 100ms 的瞬断会把均值型 J 顶高好几毫秒，之后十几秒
// 的 target 都被这次历史事故绑架。
// 5.0：burst 发包的正常串间间隔约 2.7 个包周期，留近一倍余量；35ms 级及以上
// 的真 stall（双机实测 35~170ms）稳稳落在线外。0 = 关检测（每个间隔都进 J，
// 回到裸 RFC 3550）。
// 阈值保持 5 包周期（18ms）：文档里的真实网络停顿是 35–170ms，抬到 10 包周期
// （36.5ms）就会漏掉下半段——那是真实的回归。延迟棘轮改用**更快的衰减**来治。
inline constexpr double JB_ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS = 5.0;

// 源暂停（timeline gap）与网络 stall 的区分容差（**包周期**的倍数）。
// 采集静默时服务端不发包，恢复后 timestamp 按 QPC 缺口前跳（seq 连续），
// 于是到达间隔与发送间隔一起变大，|到达 − 发送| ≈ 0；网络 stall 则相反，
// 发送间隔不变、只有到达变晚，差 ≈ 整个间隙。|差| ≤ 本容差才判为源暂停：
// 容差覆盖两台机器 QPC 的晶振漂移与恢复包的调度延迟，又要远小于 stall 门，
// 免得把"晚了半个门"的真丢包误判成源暂停。2 个包周期 = 7.3ms @F=175/48k。
inline constexpr double JB_TIMELINE_GAP_TOLERANCE_PACKETS = 2.0;

// stall 峰值的衰减速度（ms/s）。estimator 跟踪"近期最坏到达间隙"的衰减最大
// 值（NetEq DelayManager 的 peak detection 思路：每次 stall 刷新为
// max(峰值, 本次间隙)，无 stall 时按本速率线性回落），TargetController
// 用它把 target 抬到"能挺过近期最坏间隙"的水位——J 是均值型观测量，
// 被 stall 门剔除的尾部全靠这个峰值项补回来。
// 衰减速度的取舍：周期性中小 stall 之间只衰减一点点，峰值紧贴近期最坏值，
// target 对拥塞保持反应；单次大 stall 则要限制"钉高位"时长。
//
// 默认 5.0（2026-10 由 10.0 下调）：面向**间歇性**链路（典型如 WiFi 时好时坏）。
// 衰减太快会在两次风暴之间把教训忘光，于是每次风暴都要"重新交学费"——先欠载、
// penalty 才一点点抬地板。5ms/s 下，一次 40ms 的峰值要 8s 才衰减到 0、
// 170ms 的事故要 34s，足以跨过典型的间歇间隔，让峰值在风暴未至时仍端着水位。
// 代价是大事故后 target 挂得更久（这正是放缓衰减的定义）。5.0 也是
// jitter_buffer_control_design.md §9「公网/跨地域」档用的值，那里的理由是
// "stall 稀疏、间隔大"，与间歇性链路同因。
// 调小 = 峰值更持久（稀疏 stall 也记得住，但大事故挂更久）；调大 = 更快忘记
// （延迟回落快，稀疏 stall 之间可能掉得太低再次欠载）。
// 5 → 20 ms/s：一次 40ms 的到达间隙 2 秒内就衰减掉，而不是挂 8 秒。
// 本机实测主机调度抖动会产生 20–55ms 的间隙，慢衰减会让 target 长时间停在
// 高水位（"延迟棘轮"）。检测阈值不动，只加快回落。
inline constexpr double JB_ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC = 20.0;

// ==================== JitterBuffer：修正拼接 crossfade ====================

// 修正拼接点的线性 crossfade 长度（采样帧）。DROP 跳槽着陆、FILL 重播
// 开头、conceal 启动都是整包硬拼接（3.646ms @F=175/48kHz），音乐里即咔哒/断音；
// 在拼接后的前 N 帧从"最后一个已播采样"线性淡出即消除台阶。64 帧 ≈ 1.33ms：
// 覆盖一次跳变，涂抹可忽略。钳制到 [2, frame_count]（1 帧无意义，超一包无必要）。
// 只在 SpliceConfig.enabled 时分配/生效，组件默认关。注意：这只改输出样本值，
// 不动时间轴、不动 target、不动 episode——控制零风险。
inline constexpr std::uint32_t JB_SPLICE_DEFAULT_XFADE_FRAMES = 64;

// ==================== JitterEstimator transit 台阶（纯诊断，不进控制）======================
//
// 单包 transit 跳变超过本值记一次台阶事件（方向 + 幅度一并记录）。单位是**包周期**
// （与 stall 门同哲学：不同 F/采样率下毫秒数自动缩放）。2.5 包：常规 |D|（成串
// 到达 ≈1 包、单包丢失 ≈1~2 包）碰不到它；实测路径跳变（+11~+38ms ≈ 3~10 包）
// 稳稳在线外（2026-09，6715 包 5/5 检出、0 误报）。大 stall 也会同时记一笔——
// 后者另有 stall_events 行，两行对照即区分"抖动"与"路径切换"。只观测、不驱动
// 控制（ADR-1 同哲学）。固定毫秒阈值在这里是错的：F=480（10ms/包）时 10ms = 1 包，
// 单包滑动就误报——这也是全仓检索后唯一的格式相关硬伤，其余控制量天然无量纲
// （槽/包周期）或逐包换算，不受 F/采样率/声道影响。
inline constexpr double JB_TRANSIT_STEP_PACKETS = 2.5;

// transit 电平的慢跟随系数（每包 EWMA）。1/64 @274 包/s ≈ 0.23s 时间常数：
// 秒级跟住台阶，又不被单包抖动牵着走。诊断列 `trlvl` 即此值。
inline constexpr double JB_TRANSIT_LEVEL_GAIN = 1.0 / 64.0;

// ==================== JitterEstimator 尾部直方图（默认抖动项输入）======================

// 单包绝对偏差 |到达间隔 - 发送间隔| 的滑动窗口长度（包）。2048 包 @274 包/s
// ≈ 7.5s：覆盖 Wi-Fi 省电周期与下载拥塞波动，又不至于记住上古事故。
// 刻意用差分而不用 transit - base：累积最小 base 在漂移/阶跃下永不更新，
// 相对值钉高位；差分天然漂移不变。窗口滑出即遗忘——涨快（新极端立刻进 P99）
// 跌慢（旧极端滑出才跌）天然不对称，不需要 dwell/限速第二套机制。
// （大版本重构注：转正完成，尾部分位数就是抖动项本身；v1 的 ScaledJitter 已删除。）
inline constexpr std::uint32_t JB_TAIL_WINDOW_PACKETS = 2048;

// 直方图桶数：1ms/桶，[0,64)ms + ≥64ms 溢出桶。64 桶线性扫求 P99，每包 O(64)
// 可忽略；桶量化 1ms ≈ 0.27 槽，ceil 吸收。
inline constexpr std::uint32_t JB_TAIL_HISTOGRAM_BUCKETS = 64;

// 尾部分位数：P99。均值噪声碰不到它，只有尾部运动才搬得动 desired。
inline constexpr double JB_TAIL_QUANTILE = 0.99;

// 尾部生效的最少样本数。窗口未满时 P99 ≈ 最大值（n<100 时单个 spike 直接
// 就是 P99），冷启动一次断流能把 target 一步顶到顶——启动期水位本来就薄，
// 未满时抖动项直接为 0（floor start）。128 包 ≈ 0.47s。
// 未满时 estimator 发布 -1（诊断 p99 列显示 -1.0 = 暂无尾部数据，tsamples 列
// 显示窗口填充进度），controller 按 tail<0 取抖动项 0 落到地板。
inline constexpr std::uint32_t JB_TAIL_MIN_SAMPLES = 128;

// 尾部分位数项的相位余量（包）：margin = P99/包周期 + 本值。与 stall 项的 +1
// （JB_ADAPTIVE_STALL_PEAK_EXTRA_PACKETS）同哲学——挺过最坏到达后水位不归零，
// 留一包垫到达相位。调大 = 抖动项整体上浮一格（干净链路无感：本来就被地板夹掉；
// 抖动链路 target 整体 +1）；0 = P99 贴边（间隙结束水位归零，下一次稍长的间隙
// 就欠载）。改动只影响 margin，不碰窗口/分位数/门限。
inline constexpr double JB_TAIL_PHASE_MARGIN_PACKETS = 1.0;

// ==================== TargetController：风暴端稳 ====================

// 风暴进入阈值（stall 事件/秒）。stall 事件（到达间隔超阈值的次数）频繁 =
// "断流频发期"：逐个追 spike 只会让 target 上蹿下跳（WiFi 实测 116 次/300s
// 伴随 drop 168 次）。tumbling 窗口计数：窗口内频率 ≥ 本阈值进入风暴；
// 连续一个完整窗口零事件才退出（进快出慢）。风暴期冻结一切下跌（涨仍即时）。
// 阈值 1.0/s：成串 stall（2~5 次/2s）进，零散不进；窗口 2s：进入延迟 ≤2s，
// 退出 ≤4s。常年恶劣链路会一直端着——那正是它需要的 buffer，不是债务。
inline constexpr double JB_STORM_ENTER_EVENTS_PER_SEC = 1.0;
inline constexpr std::uint32_t JB_STORM_WINDOW_MS = 2000;

// ==================== TargetController（自适应 target）====================

// 自适应 target 的结构上限 = capacity × 本比例（默认 2/3）。
//
// 这是**硬性的结构约束，不是调优值**，改动前务必读懂原因：
// 水位带随 target 等比缩放（warning_high ≈ 1.5×target）。target 一旦顶到
// capacity，整条高水位带就落到 ring 之外，DROP 机制彻底失效；consumer 随后
// 把 lead 顶满 ring，新到的包全部撞上未消费槽位被 slot-busy 拒收——人为造洞，
// consumer 再在洞上欠载。极端 gain 实测：busy≈25% rx、underrun≈30%，而 UDP
// 零丢包、声音全破。
// 上 1/3 留给抖动吸收，与固定模式的 0.60 target / 0.90 ceiling 是同一结构。
inline constexpr double JB_ADAPTIVE_TARGET_CAPACITY_RATIO = 2.0 / 3.0;

// target 硬下限的默认取值（槽，= `--jb-min-target` 的默认值）。
//
// **有效下限 = max(本值, 几何地板 + 1)**：几何地板（= 一次 playback callback
// 消耗的包数 + 1，见 geometric_floor_slots）无条件托底，本旋钮只能把下限往上
// 抬，压不下去——target 低于几何地板意味着"每个 callback 必然把 JB 抽空"，
// 那是结构性的，与抖动无关，不是可选项。
//
// 为什么默认 3：实测 2 slots 在 F=175（3.646ms）链路上正好落在欠载悬崖之下
// （16.6% 欠载 + 25% 丢帧），3 slots 归零；再往上抬只是换延迟。
// 说明：WiFi 实测曾短暂把默认抬到 6（≈22ms 盖住 20~50ms 常态断流），后回退——
// 没有一组默认值能同时适用于 LAN/WiFi/2.4G，改由用户按需调 --jb-min-target
// （WiFi 建议 6~7，见 jitter_buffer_control_design.md 选档方法），出厂默认
// 保持实验室中性值。
inline constexpr std::uint32_t JB_ADAPTIVE_DEFAULT_MIN_TARGET_SLOTS = 3;

// 起步 target（槽）。仅用于建流后第一个包之前的窗口；J 在约 16 个包
// （≈60ms）内收敛，target 随即被自适应拉到稳态值。会被夹到 [floor, max]。
inline constexpr std::uint32_t JB_ADAPTIVE_DEFAULT_INITIAL_TARGET_SLOTS = 4;

// 起步 pre-roll 水位的绝对下限（槽）。自适应模式下 startup_level =
// max(本值, 起步 target)：起步水位若低于 target，锚定后立刻落进 normal 区
// 以下触发 FILL（静音等待），等于把启动延迟换成静音——不如直接按 target 起步。
inline constexpr std::uint32_t JB_ADAPTIVE_STARTUP_MIN_SLOTS = 3;

// 组件单独使用（调用方未提供）时的默认包时长（ms）。真实链路总由
// ClientRuntime 按 F/sample_rate 计算后传入，**不要**依赖这个值。
//
// 曾经是 10.0 —— 那是 WASAPI 共享引擎的默认周期（480帧@48k），是**设备 I/O** 量，
// 与网络包周期毫无关系。于是任何漏配 packet_ms 的调用方（组件单独使用 / 单测 /
// 新接入方）所有以"包周期"为分母的 margin 都被高估 2.74×（相对真实的 3.6458ms：
// 10.0/3.6458 = 2.74），也就是 12 槽的封顶被当成"12 × 10ms = 120ms"来算。
//
// 改成 5.0 对齐 UDP_AUDIO_MAX_PACKET_MS：这是全系统包时长的**上限**，所以用它做
// 兜底只会让 margin 偏小（偏保守、欠水位），不会偏大（过高水位）。这个文件其余所有
// 控制量都是无量纲的（槽 / 包周期倍数），毫秒只应出现在这个"兜底"位置。
inline constexpr double JB_ADAPTIVE_DEFAULT_PACKET_MS = 5.0;

// （历史注记：v1 的 k×J 抖动项在大版本重构中已删除，抖动项只剩尾部分位数。
// k=5 的推导——J 是均值而 target 必须覆盖峰值（成串发包下 J≈4.6ms 而峰峰值
// 8.75ms ≈ 2 倍均值，拍频最坏相位下 k=2 周期性排空，仿真 k≥5 归零）——留在 git
// 历史里。删除理由见 target_controller.h 顶部的历史注记。）

// 恢复限速（槽/秒）：网络变好后 target 每秒最多降这么多。
// 只锁**下跌**——上涨永远即时（恶化必须立刻跟进）。这是"涨快跌慢"的峰值保持，
// 防止抖动项在槽边界上下摆动时 target 来回抽动。0 或负 = 取默认值（构造器归一）——
// **没有"不限速"这个极值**，想要瞬时回落就直接填一个很大的值（如 1000）。
// 默认 0.2（2026-09 实测结论）：收发速率视为相同（晶振差百 ppm 级，37 秒才漂
// 1 包，相对 1.6 秒一次的修正可忽略），水位运动几乎全是抖动/突发——跌慢只换
// 延迟不换安全，episode 频率肉眼可见下降。干净网验证：跌速与欠载无关
// （欠载由 penalty 地板 + stall 项兜底），0.2/s 下 5 秒才跌 1 格，突发间隔
// 内 target 基本不动。
inline constexpr double JB_ADAPTIVE_FALL_RATE_SLOTS_PER_SEC = 0.2;

// 远距快速跌落的距离门限（槽）与倍率：current - desired ≥ 本门限时跌速 × 本倍率。
// 慢跌速的代价是风暴过后的 overhang（19 跌回 4 要 75 秒，期间水位偏高 FILL
// 不断）；近平衡区（<4 槽）的 chatter 仍按 0.2/s 磨。远距 4×0.2 = 0.8/s，
// 15 格 overhang 约 19 秒回家。风暴冻结/dwell 优先级不变（它们在别的分支）。
inline constexpr std::uint32_t JB_FALL_FAR_DISTANCE_SLOTS = 4;
inline constexpr double JB_FALL_FAR_RATE_MULTIPLE = 4.0;

// 上涨后的峰值保持窗口（ms）：窗口内禁止下跌。
//
// 为什么需要：J 随发包几何在 ceil 边界上下摆动（Wi-Fi 省电时发包变成
// ~20ms 一大串，J 在 4.7↔5.4ms 间跳，margin 6.3↔7.2 → ceil 7↔8），跌侧
// 1 槽/秒的限速又不断制造下跌腿，于是 target 反复横跨 7↔8。单看翻转无所谓
// （lead 在 normal 带内就不触发 Fill/Drop），但 target 一旦落到偏低的 7，
// lead 就会撞上 normal_high 触发 Drop（实测 drop_duty 1.4%）。
// 涨后 dwell 内锁跌 = 峰值保持。0 = 关（退回纯限速行为）。
// 默认 5000（2026-09 实测结论）：配合 0.2/s 跌速，一次涨上去多端一会儿；
// 收发速率相同假设下，端着不跌只换延迟（见 FALL_RATE 注释），episode 频率下降。
inline constexpr double JB_ADAPTIVE_RISE_DWELL_MS = 5000.0;

// 每次**可闻**欠载抬升 target **下限**的槽数。"可闻"口径见
// select_penalty_events（conceal 开时只有掩盖封顶溢出才计，孤立短缺口不计）。
// 欠载反馈是"安全网"，不是主力：预测项覆盖不了随机尾部与丢包，反馈项补这个洞。
// 抬的是下限而不是加到 margin 上——这样抖动项已经很高时不会重复叠加。
// 被盖住的缺口不触发，干净链路上恒为 0，不增延迟。0 = 关闭整条反馈闭环。
inline constexpr double JB_ADAPTIVE_UNDERRUN_PENALTY_SLOTS = 1.0;

// 欠载反馈累计上限（槽）：防止病态链路把 target 一路顶到结构上限。
inline constexpr std::uint32_t JB_ADAPTIVE_UNDERRUN_PENALTY_MAX_SLOTS = 6;

// 无新欠载时反馈项的回落速率（槽/秒）。0 = 不衰减（一旦抬起来就不下来，
// 等效于永久提高下限）。
//
// 口径更正：旧注释写"比 FALL_RATE 慢，坏过一次就多安全一会儿"，但
// JB_ADAPTIVE_FALL_RATE_SLOTS_PER_SEC = 0.2，而本值 0.5 ——0.5 > 0.2，是**快 2.5 倍**。
// 也就是说注释声称的那层"多安全一会儿"并不存在：惩罚项 2s/slot 就忘掉了，
// "坏过一次多安全一会儿"这个意图完全由 target 侧的回落限速（0.2/s，叠加远距快落
// 0.8/s）实现，惩罚项自身只贡献一个 2s 的瞬态。
//
// 保留 0.5：target 侧回落限速才是"记住多久"的实际决定者，把本值也调到 0.2 只会
// 双重限速、让欠载反馈更难恢复。注释改为如实描述现状，意图归到 FALL_RATE 上。
inline constexpr double JB_ADAPTIVE_UNDERRUN_PENALTY_DECAY_SLOTS_PER_SEC = 0.5;

// stall 峰值项的安全余量（包）。margin 的 stall 峰值项 =
// 近期最坏到达间隙 / 包周期 + 本值，与尾部项取 max（谁大听谁：两者都是
// "要多少水"的估计，相加会重复计）。
// +1 包 = 挺过最坏间隙后水位不归零（留一包垫到达相位），与几何地板 +1
// 的"一个 callback 口粮 + 一包余量"是同一思想。0 = 峰值刚好贴边（间隙
// 结束时水位归零，下一次 stall 稍有拖长就欠载）。
inline constexpr double JB_ADAPTIVE_STALL_PEAK_EXTRA_PACKETS = 1.0;

// stall 峰值项的上限（槽）。stall 是"已经发生的恢复风险信号"，不是新的
// steady-state 延迟要求——一次 60ms+ 的孤立 stall 不该买入十几槽的延迟债务
// （双机实测 59.6ms stall：target 7→17，随后 17 次 DROP / 49 skip_slots 的
// 还债风暴）。加上限后：stall_margin = min(峰值/包周期+余量, 本值)，线性增长
// 再饱和——这本身就是 soft/hard 两区制，不需要第二个显式阈值。
// 默认 12 槽 ≈ 44ms（@3.646ms 包；2026-10 由 8 槽上调）：实测异常分三档——
// 19~25ms（下载常态）、30~34ms（调度/切歌档）、50ms+（真事故）。旧的 8 槽
// （29ms）只覆盖到第二档，真事故档的尖峰被截在 29ms 以下**够不到**，那一段
// 只能靠事后补课（penalty / concealment / reanchor）。12 槽把第三档的起段也
// 纳入线性区，与 jitter_buffer_control_design.md §9 的 Wi-Fi 档
// （--jb-min-target 9 --jb-stall-peak-cap 12）取同一个值。
// 与衰减的关系：JB_ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC 决定"封顶后的高位
// 挂多久"，本值决定"最多推多高"。调大 = 孤立大 stall 的欠载更少但延迟债务
// 更重；调小 = 债务更轻但 30ms 档开始漏欠载。
// 封顶保持 12 槽：它约束的是"残余余量"，而绝对 target 还要叠加地板；
// 本机实测真正起作用的是阈值（10 包周期），不是这个封顶。
inline constexpr double JB_ADAPTIVE_STALL_PEAK_CAP_SLOTS = 12.0;

// stall 峰值要"足够大"才允许抬高 target（毫秒）。
// 本机环回实测：主机调度抖动会产生 20–55ms 的到达间隙，而这类间隙靠现有
// 缓冲 + 低侧即时 FILL 就能吸收（实测掩盖率 0.000）。让它们参与 target 计算
// 只会把水位在 4–19 槽之间来回推（15–20 秒周期的延迟漂移）。
// 100ms 以上才视为"真实断流"，那时才值得买延迟保险。
inline constexpr double JB_ADAPTIVE_STALL_SIGNIFICANT_MS = 100.0;

// 死区（deadband）已删除（ADR-4）：非零死区与"跌侧不限死区
// grind 到底"叠加会产生永久偏移（target 永远停在 desired−1，实测
// target 卡 2 而 desired = 3，对应 16.6% 欠载 + 25% 丢帧）。**不要在这里加回死区**——
// 阻尼由跌侧限速（JB_ADAPTIVE_FALL_RATE_SLOTS_PER_SEC）提供。完整推导见
// jitter_buffer_control_design.md §5.2 / ADR-4；TargetPath::Deadband 枚举值保留给跨语言契约（永不可达）。

// ==================== 控制面诊断日志 ====================

// 决策层稳态摘要的节流周期（ms）。TargetController 每次 update 都结算一份
// "本拍为什么涨 / 跌 / 不动"的完整状态，但只有在 target 变化（事件驱动）或
// 距上次摘要超过本周期时才打一行——否则 push strand 会按包频率刷屏。
// 这是**日志节奏，不是控制参数**：改它只影响日志密度，不影响 target。
inline constexpr double JB_CONTROL_LOG_SUMMARY_INTERVAL_MS = 5000.0;

// push 拒绝汇总日志的节流周期（ms）。首次拒绝立即打，之后最多每本周期一行；
// 行内给出与上次打印之间的增量（累计计数器的差分）。同样是**日志节奏**。
inline constexpr double JB_CONTROL_LOG_REJECT_INTERVAL_MS = 1000.0;

// reanchor 探测日志（"近端远超前"分支）的节流分母：第 1 次 + 每 N 次一行。
// 环形满溢（未达断裂缺口，交由 deadline-high DROP 兜底）会按包频率命中本分支，
// 不节流就会在一次长断流里刷出成百上千行。同样是**日志节奏**。
inline constexpr std::uint32_t JB_CONTROL_LOG_REANCHOR_PROBE_EVERY = 128;

// ---- 毫秒口径（S4-b）----
//
// 槽不是无量纲的：F=175 时一槽 3.65ms，Opus F=480 时一槽 10ms。同一个"3 槽"
// 在两种 codec 下差 2.7 倍。所以**水位参数的权威单位是毫秒**，槽只在构造期
// 由采样率和 F 换算出来（存储仍按槽，因为那是环的物理单位）。
//
// 默认值取"今天的 f32 PCM（F=175@48k，3.645ms/槽）"的等价毫秒：
//   30 槽 × 3.645ms = 109.4 → 110ms
//   3 槽 × 3.645ms  = 10.9  → 11ms
// 于是 PCM 侧换算回来仍是 30/3 槽（行为零变化），Opus 侧自动得到 110/11ms
// 对应的 11/2 槽（而不是旧口径的 30/3 槽 = 300/30ms）。
inline constexpr double JB_DEFAULT_CAPACITY_MS = 110.0;
inline constexpr double JB_ADAPTIVE_DEFAULT_MIN_TARGET_MS = 11.0;

// 水位带高侧的绝对最小余量：以前是"2 槽"，那是 F=175 时的经验值；换成 Opus
// 就变成 20ms，等于换了一套调参。改成毫秒后两种 codec 得到同样的物理余量。
inline constexpr double JB_BAND_MARGIN_MS = 15.0;

// 毫秒 → 槽（四舍五入，至少 1）。采样率未知时返回 0，调用方退回到槽口径。
//
// 取整方向是有讲究的：默认毫秒值是按"30 槽 / 3 槽"反推出来的，四舍五入才能
// 让 PCM 基线逐值不变（11ms / 3.645ms = 3.02 → 3）；向上取整会变成 4 槽，
// 悄悄把最低延迟抬高一整包。需要"至少 N ms"语义的地方由 floor_target 的 +1
// 与结构下限负责，不需要在这里再向上取整。
[[nodiscard]] constexpr std::uint32_t slots_for_ms(
    double ms, std::uint32_t frame_count, std::uint32_t sample_rate) noexcept
{
    if (ms <= 0.0 || frame_count == 0 || sample_rate == 0) {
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
} // namespace aqua::config

#endif // AQUA_AUDIO_BUFFER_BUFFER_CONFIG_H
