# P2 前第一档设计稿：stall 三分类 / now_ns dt / TargetInput observe-only

状态：**待评审（round-4 修订版）**——四轮双 Agent 会商，peer 审稿 P0-1/2、P1-1/2/3 接受并改稿，P0-3 以源码证据反驳（u16 直喂测试绕过 estimator）。事实分歧全部对源码核实。
范围：P2 闭环之前的三项小修，**不改 T 控制律、不动播放头/窗/掩盖、不碰 u16 冻结控制律**。
权威依据：`design/adaptive_latency_baseline.md`、`design/p1_c1c6_s3_design.md`、`AGENT.md`。
（旧 doc 目录不作为依据。）

---

## §0 背景与三项定位

P1 收口后，干净 LAN 已 T12 / arr2spk≈29.9ms。复盘 Target 决策链发现三处可在 P2 前低风险收口的点：

1. **残留 loss→T 通路（正确性，最高价值）**：P1 C7 删了 `gap_events` 快攻，但**纯丢包 burst 仍经 `stall_peak` 抬 T**。estimator 把"无 marker 的 seq 缺口"一律 `is_stall=true`，`stall_peak=max(peak, 原始到达间隔)`，丢包恢复包的大间隔被当成"网络断流最坏值"喂进 T 公式。丢包≠延迟，这条通路让丢包链路 T 虚高、且归因困难。
2. **dt 时钟域不一致（可测性）**：`StorePlaybackStage::pull` 用 `steady_clock::now()` 算 PI 的 dt，而 controller 全程用传入 `now_ns`。虚拟钟仿真里 stage 的 dt 仍走墙钟，PI 闭环无法在确定性仿真里复现——这是 P2 闭环仿真台的前置障碍。
3. **慢爬 bufferbloat 观测盲区（可观测性）**：`TargetInput` 只有网络侧四项（tail/stall/loss/arrival），没有播放侧 lead/late/saturated/conceal。慢爬（lead 长期高于 T 但 tail 干净）当前不可见。本档**只加 observe-only 字段**（记录+诊断，**不驱动 T**），把数据通道与线程边界先打通，控制律改动留 P2。

**非目标**：不改 `target_ms_for` 公式、不改漂移地板/涨跌投票、不改 prefill/DropToTarget/F2、不改七条 u16 冻结控制律、不动设备切换 §7 不变量、不做 FEC/探底/输出侧（P2–P5）。

---

## §1 ① JitterEstimator stall 三分类

### 1.1 现状因果链（证据）

分类（`aqua_core/src/audio/buffer/jitter_estimator.cpp`）：

```
:236  arrival_gap   = stall_threshold_ms_>0 && arrival_interval_ms > stall_threshold_ms_   // 原始间隔
:253  source_skip   = marker_preceded
:254  is_timeline_gap = source_skip || (arrival_gap && seq_contiguous && within_tolerance)
:256  is_stall      = arrival_gap && !is_timeline_gap
```

四处统计门控：

| 统计 | 行 | 现条件 | 纯丢包 burst 现状 |
|---|---|---|---|
| stall_peak | :305/:313 | `if (is_stall)` → `max(peak, arrival_interval_ms)`（**原始**）| **计入**（is_stall=true）→ T 虚高 |
| J | :322 | `else if (!is_timeline_gap)`（即 !is_stall && !timeline）| 排除 |
| tail_p99 | :388 | `if (!is_timeline_gap)` | **计入**（\|diff\|≈0 恢复样本稀释尾部）|
| arrival_gap_p99 | :430 | `if (!is_timeline_gap && !is_stall)` | 排除 |

`gap_events/missing` 计数在 `seq_gap>1 && !source_skip` 分支（:259/:276），**独立于 is_stall 标签**。

**纯丢包 burst 的样本特征**：seq_gap>1、无 marker、恢复包 `delta_ts≈seq_gap×F`（发送端时间轴正常前进）、`arrival_interval≈seq_gap×packet_ms`，故 `diff=arrival_interval−sender_ms≈0`。它是"丢包"不是"延迟"，但 `arrival_interval` 大 → `arrival_gap=true` → `is_stall=true` → stall_peak 吃进原始大间隔。

**生产阈值澄清**（会商修正，核实成立）：
- `buffer_config.h:59` `JB_ESTIMATOR_STALL_FLOOR_MS = 15.0`。
- 构造 `jitter_estimator.cpp:36` `stall_threshold_ms_ = max(periods×packet_ms, floor>0?floor:0)`。
- `client_runtime.cpp:824` 传入 `JB_ESTIMATOR_STALL_FLOOR_MS`（15，**非 0**）。
- → 生产 2ms PCM 阈值 = max(5×2, 15) = **15ms**；连续丢 **≥7 包**（8×2=16>15）才触发 arrival_gap；丢 5 包（12ms）不触发。组件默认 floor=0 时阈值=10ms（≥6 包触发）——**两层语义不同，测试必须分层**。

### 1.2 三分类定义（改后）

引入**超出量**判据，把"到达间隔大"细分为"延迟大"与"丢包多"：

```cpp
// 保持 RAW（源暂停分类依赖原始间隔，不可改 excess）：
const bool arrival_gap = stall_threshold_ms_>0 && arrival_interval_ms > stall_threshold_ms_;
const bool source_skip = marker_preceded;
const bool is_timeline_gap = source_skip || (arrival_gap && seq_contiguous && within_tolerance); // 不变

// 新增：超出发送时间轴的量（= diff_ms，网络延迟的净超出）。
const double excess_ms = diff_ms;                       // arrival_interval_ms - sender_ms
const bool excess_gap  = stall_threshold_ms_>0 && excess_ms > stall_threshold_ms_;

// 三分类（max 前进包；互斥）：
const bool is_stall    = excess_gap && !is_timeline_gap;                 // 延迟（含 loss+delay）
const bool is_loss_gap = (seq_gap>1) && !source_skip && !excess_gap;     // 纯丢包（diff≈0）
// 其余 = normal；is_timeline_gap = 源跳变/源暂停。
```

**互斥性论证**：`seq_gap>1` 时 `seq_contiguous=false`，故 `is_timeline_gap` 第二子句恒 false；又 `!source_skip`，故 `is_timeline_gap=false`。于是 `seq_gap>1 && !source_skip` 的包必落 `is_stall`（excess_gap）或 `is_loss_gap`（!excess_gap）之一，互斥。`seq_gap==1` 的包 `is_loss_gap=false`，按 excess 落 stall 或 normal。

**关键不变量（会商收敛，必须守住）**：
- **I1**：`is_timeline_gap` 第二子句的 `arrival_gap` 保持 **RAW 间隔**判据。源暂停（seq 连续、ts 按墙钟前跳、diff≈0、arrival_interval 大）靠 RAW arrival_gap + within_tolerance 归类；若改 excess 则源暂停漏判。
- **I2**：`gap_events/missing_packets` 计数**留在 `seq_gap>1 && !source_skip` 分支**（:276），独立于 loss_gap/stall 标签。loss+delay 同时计 gap_events 与 stall_peak（正确：既丢包又延迟）。
- **I3**：`is_loss_gap` 不依赖 arrival_gap 阈值（纯 seq 缺口 + 无 excess），故丢 5 包在生产 floor=15 下虽不触发 arrival_gap，仍正确归 loss_gap、gap_events 照计、stall_peak=0。
- **I4**：stall_peak 改用 **excess_ms**（网络断流时 buffer 须独自挺过的是"超出一个包周期的净延迟"，比原始间隔少一个 packet_ms，语义更准）。`last_stall_gap_ms_` 诊断**保留 RAW**（legacy 口径不动），新增 excess 诊断列。

### 1.3 四处排除（改后门控）

| 统计 | 改后条件 | 纯丢包 | 源跳变/暂停 | 网络断流 | loss+delay |
|---|---|---|---|---|---|
| stall_peak :305 | `if (is_stall)` → `max(peak, excess_ms)` | 排除 | 排除 | 计入(excess) | 计入(excess) |
| J :322 | `else if (!is_timeline_gap && !is_loss_gap)` | **排除(新增)** | 排除 | 排除 | 排除 |
| tail :388 | `if (!is_timeline_gap && !is_loss_gap)` | **排除(新增)** | 排除 | 计入(\|D\|合法尾样本) | 计入 |
| arrival :430 | `if (!is_timeline_gap && !is_stall && !is_loss_gap)` | **排除(新增)** | 排除 | 排除 | 排除 |

> 注：tail 仍收 stall 包（:385 注释——stall 的 \|D\| 是合法尾部样本，密度<1% 时 P99 看不见，由 stall_peak 补）。本档只把 **loss_gap** 从 tail 剔除（现状 loss 已在稀释 tail，这是修正不是新行为）。J/arrival 新增 `!is_loss_gap` 是**防止 naive excess 改法把 loss 灌进 block→T 与 J**（会商修正的核心）。

### 1.4 新增诊断计数（observe-only，归因用）

`JitterEstimates` + 原子成员新增：
- `loss_gap_events`（纯丢包 burst 事件数）、`loss_gap_packets`（纯丢包累计缺失包数）。
- 在 `seq_gap>1 && !source_skip` 分支内，`if (is_loss_gap)` 递增（与 gap_events 并列；gap_events 仍计所有非 marker seq 缺口）。
- `last_stall_excess_ms`（最近一次 stall 的 excess，诊断；`last_stall_gap_ms_` 保留 RAW）。

用途：P2 归因"丢包 vs 延迟"分账；本档不进任何控制。

### 1.5 判别单测清单（两层，非自证）

> **会商 round-4 修正（P0-1）**：原"扣 10 包"注入 `marker+seq_gap=11+diff≈0` 其实是 **marker 权威源跳变（timeline gap）**，不是延迟 burst——两者 stall_peak=0 是定义使然，**判别不了 loss vs delay**（本修复的核心）。故：① 原"扣 10"更名"源跳变(marker)"；② 判别对改为 **loss vs held-burst(delay)**（两者 arrival_interval 都大，靠 seq_gap/excess 区分）；③ 显式补 seq 连续的 held-burst 延迟用例。
>
> **held-burst 物理口径**：扣住 N 包再放行，burst 内到达间隔小，**burst 前沿那一个恢复包**承载大 arrival_interval（seq 连续、ts +1F、diff≈净延迟）——这正是 stall 相关样本，单包即可表征（无需 N 个独立大间隔样本）。

**组件层**（`JitterEstimator` floor=0、threshold=3 packets、packet_ms=2 → 阈值 6ms；直接 observe 序列断言 estimates）：

| 用例 | 注入 | 断言 |
|---|---|---|
| C-源跳变(marker) | marker + seq_gap=11 + ts 跳 11F + diff≈0 | timeline_gap_events=1, gap_events=0, stall_peak=0, tail_samples 不增, arrival_gap_p99 不变, J 不变 |
| C-丢10包(纯loss) | 无 marker, seq_gap=11, ts 跳 11F, arrival≈22ms, diff≈0 | gap_events=1, missing=10, **loss_gap_events=1**, stall_peak=0, **stall_events=0**, tail 不稀释, arrival 不变, J 不变 |
| C-丢5包 | 无 marker, seq_gap=6, arrival≈12ms, diff≈0 | loss_gap_events=1, stall_peak=0, stall_events=0（组件阈值 6ms 下 arrival_gap=true 但 excess≈0 → 仍 loss_gap）|
| C-held-burst(延迟) | **seq_gap=1(连续)**, 无 marker, ts +1F, arrival≈22ms, sender≈2ms, **diff≈20ms** | **stall_events=1, stall_peak≈20(excess)**, gap_events=0, loss_gap_events=0, is_timeline_gap=false |
| C-loss+delay | seq_gap=5, arrival≈60ms, sender≈10ms, diff≈50ms | stall_events=1, stall_peak≈50, **gap_events=1**, loss_gap_events=0 |
| C-源暂停 | seq 连续, ts 按墙钟前跳, arrival≈40ms, diff≈0 | timeline_gap_events=1, stall_peak=0, gap_events=0 |
| C-边界(严格>) | seq 连续, diff **恰=6ms**(=阈值) | excess_gap=false（严格 `>`）→ stall_events=0；diff=6.01ms → stall_events=1 |

**生产层**（floor=15、packet_ms=2 → 阈值 15ms）：

| 用例 | 注入 | 断言 |
|---|---|---|
| P-丢5包不触发 | seq_gap=6, arrival≈12ms(<15), diff≈0 | **stall_peak=0, stall_events=0**, loss_gap_events=1, gap_events=1 |
| P-丢10 vs held-burst（**核心判别**）| 丢:seq_gap=11, arrival≈22ms, diff≈0 / 延:**seq_gap=1**, arrival≈22ms, diff≈20ms | 丢: loss_gap_events=1, **stall_peak=0**, gap_events=1 / 延: stall_events=1, **stall_peak≈20**, gap_events=0, loss_gap_events=0（**同 arrival_interval，不同归类**）|
| P-边界15ms | seq 连续, diff 恰=15ms | excess_gap=false → stall_peak 不刷新；diff=15.01 → 刷新（严格 `>`，文档+测试钉死）|

**集成层（P0-2 口径修正，关键）**：

> **会商 round-4 修正（P0-2）**：原"P-丢10不升T → T 逐拍一致"**过强**。`update_target` 的 clean_window 用 `input.loss_events`（`playout_controller.cpp:558`）：loss burst → `loss_clean=false` → 重置 `drift_floor_converged_`（:569）→ `drift_used` 从收敛档 400ppm 退到 `max(raw_drift,400ppm)`（:573）。**raw_drift>400ppm 时（clean 日志实测 413–452）drift floor/T 会变**，与 stall/arrival/tail 无关。即 **loss→clean_window→drift floor 间接路径仍在**（P1 删的是 gap_events→T+1 快攻，不是这条）。这是 u64-only（u16 不走漂移地板分支）。

故集成测试**拆两条**，口径写清：

| 用例 | 构造 | 断言 |
|---|---|---|
| I-loss 不经 stall/block/tail 抬 T | **构造 `TargetInput`：tail/stall/arrival 取自 estimator 输出，`loss_events` 与 drift 输入显式覆盖固定**（隔离 clean_window；**不整包直用 estimator 输出**，否则 loss 字段会动 clean 窗口），仅变 stall/tail/arrival | 丢10包序列 vs 干净序列：`target_packets()` **逐拍一致**（证明 stall_peak=0 / arrival_gap_p99 不变 / tail 不稀释 → 不经这三项抬 T）|
| I-loss 重置 drift clean 窗口（独立）| 固定 tail/stall/arrival，**仅变 `loss_events`**，u64 + drift_valid + raw_drift>400ppm | loss 递增拍 `drift_floor_converged_` 重置、drift_used 退保守档（证明 loss 仍经 clean_window 影响地板，**intentional，本档不关**）|

> **结论口径（修正 §0/§6 的过强表述）**：本档关闭的是 **loss→stall_peak→T** 与（防 naive 改法）**loss→block/tail/J** 通路；**loss→clean_window→drift floor 间接路径保留**（保守重置，属漂移地板设计，P3 再评估）。不写"loss 不再经任何通路抬 T"。

---

## §2 ② StorePlaybackStage dt 改用传入 now_ns

### 2.1 现状（证据）

`aqua_core/src/audio/playback/playout_store_stage.cpp`：
```
:102  const auto now = std::chrono::steady_clock::now();      // 墙钟，与 controller 的 now_ns 不同域
:103  double dt_ms = packet_ms>0 ? packet_ms : 10.0;          // 首拍标称
:104  if (last_pull_ != time_point{}) { dt_ms = duration(now-last_pull_); clamp(0.1,100); }
:108  last_pull_ = now;
:123  no_content 转换时 last_pull_ = time_point{};            // 现有重置点
```
`pull(output, now_ns)` 签名已带 `now_ns`（:87），controller 全程用它；唯独 stage 的 dt 走墙钟。

### 2.2 改动

- 成员 `std::chrono::steady_clock::time_point last_pull_` → **`std::uint64_t last_pull_ns_ = 0`**（0 = 未播种哨兵）。
- dt 计算改用传入 `now_ns`；**`now_ns==0` 退 steady**（兼容旧调用/不传时钟的单测）。
  **会商 round-4 修正（P1-1）**：回退必须 `duration_cast<nanoseconds>`，**不能裸 `.count()`**——MSVC `steady_clock::duration` period  historically 100ns，裸 count 与 ns 混用 dt 差 100×。与 `ClientRuntime::steady_now_ns()`（`client_runtime.cpp:38`）同口径：
```cpp
std::uint64_t now = now_ns;
if (now == 0) {
    now = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}
double dt_ms = config_.packet_ms > 0.0 ? config_.packet_ms : 10.0;
if (last_pull_ns_ != 0 && now > last_pull_ns_) {
    dt_ms = static_cast<double>(now - last_pull_ns_) / 1e6;
    dt_ms = std::clamp(dt_ms, 0.1, 100.0);   // 钳制保留
}
last_pull_ns_ = now;
```
- **重置点**（last_pull_ns_=0，下一拍回标称 dt）：
  1. `configure`（:50，现有 last_pull_ 重置改 ns）；
  2. `no_content` 转换（:123，现有）；
  3. **新增**：controller pull 返回 `reanchor==true` 时（渲染断流/重锚后避免一个跨断流的巨大 dt）。在 result 累计后 `if (pulled.reanchor) last_pull_ns_ = 0;`。
- 首拍/重置拍 dt=标称 packet_ms（不变）；`now>last_pull_ns_` 守卫防虚拟钟回拨产生负 dt。

### 2.3 虚拟钟 PI 单测

- 构造 stage（rate_control=true，u64 controller），以**合成 now_ns 序列**（如每拍 +10ms）驱动 pull，断言 ratio 收敛轨迹与墙钟驱动一致（误差带内）。
- 仿真时间跳变（now_ns 一次 +50ms）→ dt 反映仿真 50ms（钳到 100 内），**不读墙钟**；同序列重放结果逐拍确定（P2 仿真台前置）。
- `now_ns==0` 回退路径：不传时钟的旧单测仍绿（**回退用 duration_cast<nanoseconds>，与 steady_now_ns 同单位**）。
- reanchor 重置：注入 controller reanchor，断言下一拍 dt 回标称。
- **（P1-3）reanchor × RateLoopState::Reset 交互**：reanchor 拍 controller 走 Reset（I=0/ratio=1/ewma 重播种），stage 同时 last_pull_ns_=0 → 下一拍 dt=packet_ms。断言**正常 reanchor 后 ratio 不反向跳变**（dt 回标称不让 PI 误判一个巨大/微小 dt 而反向修正）。

---

## §3 ③ TargetInput observe-only 四字段

### 3.1 字段与来源（线程边界见表 §4）

`playout_controller.h:371` `TargetInput` 追加（**全部 observe-only**）：
```cpp
std::uint64_t lead_frames = 0;        // controller.lead_frames()（published_lead_frames_ atomic）
std::int64_t  late_deficit = 0;       // controller.late_deficit()（plain，push strand 同域）
std::uint64_t rate_saturated = 0;     // controller.rate_saturated()（新增 atomic，stage 发布）
std::uint64_t conceal_loss_slots = 0; // controller.conceal_loss_slots()（atomic）
```

### 3.2 rate_saturated 新增原子发布（唯一新原子）

stage `saturated_` 是 plain uint64、音频线程写（`playout_store_stage.cpp:150`），push strand 不能直接读。仿 `note_bl_ewma_ms`（:385）模式：
- controller 新增 `std::atomic<std::uint64_t> rate_saturated_{0}` + `void note_rate_saturated(std::uint64_t) noexcept`（relaxed store）+ `[[nodiscard]] std::uint64_t rate_saturated() const noexcept`（relaxed load）。
- stage 在饱和分支（:149–151）`++saturated_` 后调用 `controller_->note_rate_saturated(saturated_)`（**仅递增时发布**，避免每拍原子写）。
- 线程注释标明：stage/audio 写、push strand 读（同 bl_ewma_ms_ 的 C5 口径）。

### 3.3 update_target 只记录不控制

`playout_controller.cpp:504` `update_target`：在 `arrival_gap_p99_ms_.store`（:507）之后、forced-T 早退（:513）**之前**记录（保证 forced-T/5s 门早退拍也记录）：
```cpp
// observe-only：记录播放侧反馈快照，**不进 target_ms_for/地板/投票**。P2 才接控制。
// 会商 round-4 修正（P1-2）：凡诊断（control 线程）跨读的 obs 字段必须 atomic，
// 否则 plain 跨线程读是 data race。obs_lead_frames_ 不单独进 po（po.lead_ms 已直读
// lead_frames()），仅 push strand 内部留底，可 plain。
obs_lead_frames_ = input.lead_frames;                                       // push strand 封闭 plain（不进 po）
obs_late_deficit_.store(input.late_deficit, std::memory_order_relaxed);     // atomic：po 诊断跨读
obs_rate_saturated_.store(input.rate_saturated, std::memory_order_relaxed); // atomic：po 诊断跨读
obs_conceal_loss_slots_.store(input.conceal_loss_slots, std::memory_order_relaxed); // atomic
```
- `obs_lead_frames_` push strand 封闭 plain（仅 update_target 读写，**不单独发布到 po**）；`obs_late_deficit_/obs_rate_saturated_/obs_conceal_loss_slots_` **atomic**（诊断线程跨读）。
- **严禁**把四字段传入 `target_ms_for`、`effective_floor_ms`、涨跌投票、clean_window 判据。本档它们只到诊断为止。
- 诊断发布：`po` 增 `obs_rate_saturated`、`obs_late_deficit`（`po.lead_ms`/`po.conceal_loss_slots` 已有，复用）；runtime `client_runtime.cpp:1779` 附近填，**经 atomic 访问器读**。

### 3.4 runtime 接线

`client_runtime.cpp:891` TargetInput 构造追加四字段：
```cpp
store->update_target(
    audio::PlayoutController::TargetInput{
        estimates.tail_p99_ms, estimates.stall_peak_ms,
        estimates.gap_events, estimates.arrival_gap_p99_ms,
        store->lead_frames(), store->late_deficit(),
        store->rate_saturated(), store->conceal_loss_slots()},
    arrival_ns);
```

### 3.5 "值不改 T" 单测（核心护栏）

- 固定 tail/stall/loss/arrival 与几何/漂移输入，跑两段 update_target 序列：A 段四 observe 字段恒 0；B 段四字段剧烈变化（lead 高/late 大/saturated 增/conceal 增）。断言 `target_packets()` **逐拍完全一致**。
- 断言诊断访问器（rate_saturated()/obs_*）如实反映 B 段值（**通道通**），但 T 不变（**不控制**）。
- 这同时证明"慢爬可观"与"本档零控制副作用"。

---

## §4 线程边界汇总（C5 口径，逐字段钉死）

| 量 | 写者线程 | 读者线程 | 机制 | 本档动作 |
|---|---|---|---|---|
| lead_frames | audio(pull) | push(update_target) | `published_lead_frames_` atomic | 复用 |
| late_deficit | push(update_late_deficit :301) | push(update_target) | plain int64，**同 strand** | 复用（无需原子）|
| conceal_loss_slots | audio(pull) | push(update_target) | `conceal_loss_slots_` atomic | 复用 |
| rate_saturated | audio(stage.pull :150) | push(update_target) | **新增** `rate_saturated_` atomic via note_rate_saturated | 新增发布 |
| bl_ewma（先例） | stage 线程 | audio(pull) | `bl_ewma_ms_` atomic via note_bl_ewma_ms | 不动 |
| obs_lead_frames_ | push(update_target) | push(update_target) | plain，strand 封闭（**不进 po**）| 新增 |
| obs_late_deficit_ | push(update_target) | **诊断线程** | **atomic relaxed**（P1-2：po 跨读）| 新增 |
| obs_rate_saturated_/obs_conceal_loss_slots_ | push(update_target) | 诊断线程 | atomic relaxed | 新增 |
| estimator 全部计数 | push strand | 诊断/push | atomic relaxed（现有）| ① 新增 loss_gap_* 同口径 |

> `late_deficit_` 写者 `update_late_deficit`（:301，push strand 喂入）与读者 `update_target` 同 strand，plain 安全；**若将来跨线程 diag 直读才需改原子**（本档 diag 经 obs 快照，不直读 plain）。

---

## §5 冻结边界核对

- **u16 冻结 = controller 控制律分支，不是 estimator 输入（P0-3 澄清，含反驳证据）**：
  - "u16 逐位冻结"在本仓库指 **controller 的 u16 分支控制律**（hi=cap−2=53、纯 P、无 FF、漂移地板=0），由 `playout_c7_stopgap_test.cpp:367 U16TargetHiUnchanged` 钉住：`EXPECT_EQ(target_packets(),53u)`。
  - **该测试经 `evaluate` helper（:72–78）直喂 `update_target({tail,0,0,-1})`，绕过 estimator**。① 改的是 estimator 观测量，**不触及直喂 TargetInput 的 controller 级测试** → `U16TargetHiUnchanged` 与 `ForcedTargetTestHookCapsToOldGeometry`（:381，同样直喂）不受 ① 影响。
  - estimator **从来不是冻结对象**：P0.4/P1.2f 已改共享 estimator 输入（arrival_gap_p99 block 项）且对 u16/u64 同时生效。① 延续此架构——共享观测量更干净，u16 **控制律公式 `target_ms_for` 逐位不变**。
  - 诚实承认：u16 **生产 T 的输入**确会随 estimator 改进而变（tail/stall/arrival 更干净），这是 intended（loss→T bug 对 u16 同样存在），**不是控制律改动**。"输入变→T 变"成立，但"u16 冻结"约束的是律不是输入，二者不矛盾。
  - **结论**：此为已确立架构（estimator 共享演进 / controller u16 分支冻结），**非需用户拍板的新范围决策**。若用户要求更严的"u16 生产 T 逐位冻结"，则 ① 须对 u16 流门控（estimator 加 stream 标志）——那是额外范围，本稿默认不做，**透明列出供用户否决**。七条 u16 冻结控制律（纯 P / neutral lead / FF 不接 u16 等）逐条不动。
- **播放头/窗/掩盖不动**：①②③ 均不触发 FILL/DROP/Resync、不改 prefill/DropToTarget/F2 判据。
- **设备切换 §7**：Format immutable / Timeline continuous / never reset——本档不碰设备路径。
- **RT §4.4**：① estimator 仍 push strand O(1)/零分配/无锁；② stage dt 改 ns 无分配；③ 新增原子均 relaxed lock-free（x64 无等待），stage 仅递增时发布。
- **旧口径保留**：`last_stall_gap_ms_` 保 RAW；`gap_events/missing` 口径不变；新增 loss_gap_* 为并列增量，不改既有字段语义。

---

## §6 验收

1. **ctest 全绿**：基线 885（当前 reflect 分支）+ 本档新增单测，Debug+Release 均绿。新增：§1.5 组件 7 + 生产 3 + **集成 2（I-不经stall/block/tail、I-loss重置clean窗口）**、§2.3 虚拟钟 PI 5（含 reanchor×Reset）、§3.5 值不改 T 2。
2. **既有测试零回归**：尤其 P1 C7 合成回归、F.3 硬回归、ah fix 口径、**u16 直喂冻结测试（U16TargetHiUnchanged / ForcedTargetTestHook，§5 证其绕过 estimator 不受 ① 影响）**——① 改分类须确认 C7 复现用例（forced-T freanc）仍按预期破 C7（loss_gap 排除不应改变 forced-T 行为）。
3. **口径精度（P0-2 修正）**：
   - stall_peak 从 RAW→excess 是**语义修正**，诊断列注明；`last_stall_gap_ms_` RAW 保留供对照。
   - tail 剔除 loss 后干净链路 tail_p99 应不变（干净链路无 loss_gap）。
   - **不写"loss 不再经任何通路抬 T"**：本档关 loss→stall/block/tail/J；**loss→clean_window→drift floor 间接路径保留**（u64-only，intentional 保守重置，P3 评估）。集成测试以"固定 loss_events 隔离"证 stall/block/tail 通路，另以独立用例证 clean_window 通路仍在。
   - excess_gap 严格 `>`：阈值恰等（生产 15ms / 组件 6ms）不触发，文档+边界测试钉死。
4. **实机 e2e（可选后置）**：干净 LAN 段确认 T12/arr2spk≈29.9 不退化。**丢包段须用 burst-loss（连续丢 ≥7 包，如连续丢 10 包），不用 1% 随机丢包**——随机丢包踩不到生产 15ms 门（需连续 ≥7 包），验证不到本修复（peer round-4 提醒）。对照 P1final 基线 §9 确认 T 不再被 stall_peak 虚抬。**有声测试前置告知、用户驱动刺激、每阶段明示动作、异常停+留日志**。本档以单测+ctest（含 P-丢10/集成）为收口主判据，实机为加分项。

---

## §7 实现拆分与提交计划

子 Agent 实现（我审核实际代码 + 独立 ctest + commit，**禁 push**）：

- **WP-1（①）**：estimator 三分类 + 四处排除 + loss_gap_* 诊断 + 两层单测。独立 commit。
- **WP-2（②）**：stage now_ns dt + 重置点 + 虚拟钟单测。独立 commit。
- **WP-3（③）**：TargetInput observe-only + rate_saturated 原子发布 + update_target 记录 + runtime 接线 + diag + 值不改T单测。独立 commit。

依赖：WP-1/2/3 相互独立，可并行实现；WP-3 的 runtime 接线依赖 WP-1 的 estimates 字段若复用（本档不复用，独立）。建议顺序 WP-1 → WP-2 → WP-3（正确性优先）。每 WP 一 topic 一 commit，commit message 沿用 `audio/...: P2pre-<n> — <摘要>` 风格。**不 push（用户 push）**。**不提交 .workbuddy/ 或 keystore**。

---

## §8 风险与回滚

- **① 分类回归风险**：三分类改动触及 C7 相关路径。缓解：两层判别单测 + C7 合成回归全绿才收口；loss_gap 排除是"少计"不是"多计"，最坏退回现状（stall_peak 仍可能虚高），不会引入新的 T 上抬通路（arrival/J 已显式排除）。
- **② 时钟域风险**：now_ns==0 回退保证旧调用不崩；reanchor 重置防跨断流巨 dt。虚拟钟单测证明确定性。
- **③ 线程边界风险**：rate_saturated 新原子是唯一跨线程新通道，relaxed lock-free；值不改T单测证明零控制副作用。
- **回滚**：三 WP 独立 commit，可单独 revert；observe-only 与诊断计数无控制耦合，回滚不影响 T 行为。

---

## §9 会商收敛记录（三轮）

- 轮1：peer 10 点，核实 #1（loss→stall→T 残留）为最高价值真 bug；纠正 #5（decode 在 pull 音频线程非 rx strand，peer 收回）；精化 play_age 口径（arr2spk=play_age+ep）。
- 轮2：peer 三修正全部核实成立并接受——(a) 生产阈值 15ms（我此前 10ms 错）；(b) naive excess 会把 loss 灌进 arrival→block→T 与 J（我漏耦合），须三分类四处排除；(c) "drift>400bound" 论据不成立（收敛档是 FF 残差界，实测 drift 是 FF 输入；全段 −6054…+1224ppm 非稳定 413–452），删论据保 measure-first。
- 轮3（本稿）：补 reviewer 要点——timeline_gap 第二子句保 RAW（I1）、gap_events 留 seq_gap 分支（I2）、stall_peak 用 excess（I4）、rate_saturated 须新原子（§3.2/§4）、last_pull_ 重置点补 configure/reanchor（§2.2）。
- 轮4（peer 审本稿，逐条对源码核实）：
  - **P0-1 接受**：原"扣10包"注入是 marker 源跳变非延迟，判别不了 loss vs delay。更名"源跳变(marker)"，判别对改 loss vs held-burst(seq连续 diff≈20)，补 held-burst 用例（§1.5）。（我原 C-网络断流已覆盖单包 delay→stall，"完全没覆盖"略 overstated，但判别对修正成立。）
  - **P0-2 接受**：loss→clean_window→drift floor 间接路径仍在（:558–575，u64-only，raw_drift>400 时 T 可变）。"T 逐拍一致"过强 → 集成拆两条（固定 loss_events 隔离 stall/block/tail + 独立证 clean_window），删"任何通路"过强表述（§1.5/§6）。
  - **P0-3 反驳（含部分接受）**：u16 冻结=controller 控制律分支，`U16TargetHiUnchanged` 经 evaluate(:76) **直喂 TargetInput 绕过 estimator**，① 不破它；estimator 共享演进有 P0.4/P1.2f 先例。**非需用户拍板的范围决策**。接受：§5 措辞澄清消歧 + 透明列出"若要 u16 生产 T 逐位冻结则需 stream 门控"供用户否决。
  - **P1-1 接受**：回退 `.count()` → `duration_cast<nanoseconds>`（MSVC steady_clock 100ns period，与 steady_now_ns:38 同口径）（§2.2）。
  - **P1-2 接受**：obs_late_deficit_ plain + po 跨线程读 = data race → 改 atomic；obs_lead_frames_ 不进 po 保 plain；§4 表同步（§3.3/§4）。
  - **P1-3 接受（非阻塞）**：补 reanchor×Reset "ratio 不跳"测试（§2.3）；excess_gap 严格 `>` 边界文档+测试（§1.5/§6）。
- **剔除项**：仅"drift>bound"论据 + 我错误的 10ms 阈值；P0-3 的"需用户拍板"定性被反驳（证据：直喂测试绕过 estimator）。其余 peer 修正全留。drift bound 收紧、send-time 扩展、SRC 时钟域属 P3/P4，不在本档。

**待用户批准后派子 Agent 实现。本稿不含任何代码改动。**