# P1.2 — PI 速率环 + T 地板（一页设计，v3 评审收敛稿）

> 状态：**P1.2 正式 CLOSED（2026-11-17）**——P1.2a–f 全落地、ctest 792×3、正常+切歌两段 e2e
> 通过、听感确认（见 §10 收口验收记录）。v3 曾修 P1.2d §5 `drift_used` 恒 0 漏洞；P1.2f（§5.1）
> 修地板过保守（block 同源 + 400ppm cold bound + 10s 降档），arr2spk 48→29ms、T 12ms、dfloor 11ms。
> 上游契约：`playback_p1_brief.md` §P1.2、`playback_redesign_proposal.md` §8.1/§8.3/§15.1。
> 前置：P1.1b 已收口（`393ecc9`/`f2c9433`，u64 Recover + exact BL=H−P 已是速率环输入）。
> v1=`adee27d`，v2 修 Conceal/Starved 矛盾。原则：每阶段红→绿、单独提交、全量 ctest ×3；先仿真扫参再上实机。
> **下一步 P1.3（协议 v4 capture_block_frames）约束见 §10.5——采集块 vs 到达批粒度，取小不抽空。**

## 0. 目标与不改

**目标**：纯比例速率环 → **BL_ewma + PI + 源时钟漂移前馈**，消除漂移稳态误差，
使 **T 安全降到 12–13ms**（lead≈T，无长期斜率、无 30s 振荡），恢复指标不劣于 P1.1b。

**不改（冻结边界）**：u16 legacy 与 P0.6b/c 七条边界；P0.6a 源/丢包分类；P1.1b 状态机
语义（7 态转移、hold/ratchet/DropToTarget/Resync 落点）；协议（v4 留 P1.3）。PI 只动
**ratio 执行器** 与 **T 设定值地板**，不动 P 落点、不动掩盖选型（§15.1：T 变永不移动 P）。

## 1. LAN 对 LAN 现状与自适应边界（本设计的实测基线）

**链路**：laptop server/capture（192.168.111.111，USB-LAN 有线）↔ desktop client/playback，
同 LAN，53150 TCP+UDP，PCM 2ms。**不假设 WiFi/广域网，不引入协议改动。**

**p11b 实测（temp/p11b_client.log 末态核对，非估计）**：

| 量 | 实测 | 口径 |
|---|---|---|
| lead（缓冲水位） | 6–7 槽 = **12–14ms** 稳态（恢复瞬态尖峰至 48 槽） | `po.lead`（槽）×packet_ms |
| T（目标水位） | 6 槽 = **12ms** | `po.tgt` |
| arr2spk（到达→出声） | 稳态 **~29.7ms**（范围 7–36.5ms，快切段峰值） | e2e 延迟 |
| gap_p99（到达节奏 P99） | **3.0ms** | estimator |
| tail_p99（网络尾部抖动） | **1.00ms** | estimator（≠lead，勿混口径） |
| po.ratio（播放速率） | **≈1.00000** | 自然漂移极小（~8ppm，0.5ms/min 量级） |
| 恢复 | reanc=0 / po.drop_events=16 / drop_frames=26523 / resync=0 / conceal_loss=217 | P1.1b 基线 |

**自适应低延迟 = 三机制合力，P1.2 只补第三件**：

| 机制 | 管什么 | 现状 |
|---|---|---|
| **T 自适应** | 网络抖动/丢包/到达节奏 → 缓冲多深 | **已有**（P0.4/P0.5）：`target_ms_for` 用实测 tail/stall/arrival_gap_p99，抖动大抬 T、干净 30s 慢降 |
| **状态机恢复** | 卡死/源静默/设备切换/流身份变化 → 怎么恢复 | **已有**（P1.1b）：hold/ratchet/DropToTarget/Resync，e2e 已证 |
| **速率消漂移（P1.2）** | 源时钟 vs 设备时钟的**长期漂移** → 不靠抬 T 硬扛 | 现纯 P，静态误差 drift×tc，T 被迫 ≥21ms；PI+FF 消掉它，T 才安全回 12–13ms |

**边界**：clean LAN 上 tail_p99=1ms、gap_p99=3ms 极小，T 主要由 block（callback/采集批
粒度 ~7ms）+packet+几何地板决定，**抖动不是当前瓶颈，漂移才是 T 降不下去的原因**。
**WiFi 的更大抖动不在 P1.2 范围**——P1.4 用用户侧实测数据定 T 阈值，P1.2 不假设。

## 2. 根因（为什么纯 P 到不了 12ms）

`RateActuator::update`（rate_actuator.cpp:17）纯 P：`ratio=1+clamp((e∓deadband)/tc,±1%)`，
tc=5000ms、deadband=3ms、slew=1%/s。对象是积分器 `d(BL)/dt≈drift−(ratio−1)`。
稳态 `ratio−1=drift` → **静态水位误差=drift×tc**：源慢 0.2% 时 lead 稳态低于 T 约 10ms，
为不抽空 T 被迫 ≥21ms。注释（rate_actuator.h:18）"PI 30s 振荡"是旧尝试 `Ki≈Kp²`
（ζ≈0.5，周期 `2π/(Kp√(1−ζ²))≈31–36s`），**非积分本身**；过阻尼 `Ki=Kp²/4`（ζ=1）消除。

## 3. PI 控制律（§8.3 + 评审修正 3）

签名（评审补充）：`update(lead_ms, target_ms, dt_ms, drift_ff, state)`；`I` 与 `bl_ewma`
都在 actuator 内部；`reset()` 清两者，`freeze()` 只停更新不归零。每拍 pull 入口：

1. **BL_ewma**：`bl_ewma += (lead_ms−bl_ewma)×(1−e^(−dt/τ))`，τ=50–100ms，输入是
   **`lead_frames()`（exact BL=H−P）换算的 ms，不是槽 lead**。先压锯齿（每包跳 F）+
   到达批次噪声到 <1ms 再进 PI（§15.2 滤波先行）。
2. **误差** `e=bl_ewma−T`（T=`rate_target_ms()`）；deadband 内 e=0。
3. **前馈** `drift_ff`（§4，慢变 60s）。
4. **积分** `I+=Ki·e·dt`；**anti-windup**：ratio 顶到 ±max_ratio 时冻结 I（条件积分）；
   `|I|≤max_ratio` 独立限幅（防 FF+I 叠加越限）。
5. **输出** `ratio=1+clamp(drift_ff+Kp·e+I, ±max_ratio)`；slew 1%/s 沿用。FF 扛漂移主体，
   **PI 只修残差**（稳态 `I→drift_true−drift_ff`，e→0，无双重补偿）。
6. **增益** `Kp=1/5000 ms⁻¹`、`Ki=Kp²/4=1e-8 ms⁻²`（临界阻尼，闭环重根 −Kp/2，
   **环路时间常数 2/Kp=10s**，无振荡）。**RateActuatorTest 仿真骨架扫参确认**，不凭感觉。
7. **快攻慢放**：先对称跑通，再按"欠缓冲方向快攻、恢复慢放"微调 slew/deadband 不对称。

**状态门控（§15.1 硬规则，接 P1.1b `state()`；评审修正 3）**：
- Content：PI 正常。
- **Starved/Prebuffer/SourceSilence（hold/ratchet 拍）：冻结 `bl_ewma` 与 `I`（不更新）**，
  ratio 保持上一拍值。**不再喂 `target`**（现 StorePlaybackStage no_content→target 是 P0.7
  防拖拽补丁；有状态机后改冻结，否则静默结束首拍 ewma 是"假 T"，PI 先反向修正一次）。
- **DropToTarget/Resync/渲染断流：重置 `I=0`、`ratio=1`、`bl_ewma` 重播种为落点 BL(=T)**，
  从干净状态重新收敛。一拍内 {PI,Drop,hold} 最多一个生效（状态机已保证）。

**P1.2b 落地补充（deadband 取舍，仿真证实）**：PI 路径** retired deadband**——全误差
`e=bl_ewma−T` 同时进 P 与 I。原因：若只给 P 加 deadband 而 I 积全误差，带内 P=0 失去
阻尼，闭环退化为 `x''+Ki·x=0`（无阻尼振荡，周期 `2π/√Ki≈63s`）。ewma 已把纹波压到
<0.5ms，残差进 P 仅 `Kp×0.5≈0.01%` ratio 纹波（远低于可闻阈），无需 deadband。
`deadband_ms=3ms` 仅 3 参纯 P（u16）保留。仿真 `PICriticallyDampedNoOvershoot` 钉死：
ζ=1（Ki=Kp²/4）全程 `max_bl≤T`（单向 dip 无过冲），ζ=0.5（Ki=Kp²）过冲 ~0.9ms（对照）。
`PIEliminatesStaticErrorAt02/05PercentDrift` 证 lead≈T（稳态误差 <1ms，纯 P ~10–13ms）；
0.2% 瞬态 dip≈`drift×(2/Kp)×e⁻¹`≈7.4ms（T=12ms 不抽空），与 §5 精确瞬态一致。
state 门控用 actuator 本地枚举 `RateLoopState{Normal,Freeze,Reset}`（stage 从 PlayoutState
映射），避免 buffer 层反依赖 playback 层；u64 门控按 `controller.has_u64_media()` **每拍**
判定（动态标志，首 u64 push 置位，configure 时静态门控不可行）。

## 4. 漂移前馈估计（SourceClockTracker，RateAnchor 已预留）

`RateAnchor{media,arrival_ns,nominal_rate_hz}`（source_clock_tracker.h:28，注释明写
"P1.2 漂移前馈锚点"）现仅首包播种。P1.2 增 drift 估计：
- **连续无源跳变**窗口上 `source_rate=Δexact_source_media/Δarrival_ns×1e9`；
  `drift_ppm=(source_rate/nominal_rate−1)×1e6`，**60s EWMA** 慢估。
- **跳过源 gap**：`latest_gap.cause==Source` 或 marker 静默期**暂停累积**（虚拟跳变虚增
  Δmedia 污染率估计），gap 后重播种锚点；generation 变化重置。
- 快照 +`drift_ppm`+`drift_valid`；controller 暴露 `source_drift()`，stage 喂 actuator。
- **`drift_valid` 严格定义（评审修正 2）**：连续无 `GapCause::Source` 的 60s EWMA
  **且样本足够**，不能只看"有锚点"。false（冷启动/切歌后）→ FF=0，PI 独扛，T 地板用
  全 drift 保守档（§5），FF 收敛后慢放。FF 精度目标：残差 ≤0.04%（保 T≈12–13ms）。

## 5. T 地板（评审修正 1+2；只改 T 不动 P）

现 `target_ms_for`（playout_policy.h:172）地板=`geometric_floor_slots×packet_ms`
（callback+capture_block）。P1.2 加**漂移瞬态项**：

```
TC_floor = max(time_constant_ms, 2/Kp) = 10s        // 闭环瞬态窗，非 P 律 5s
T_floor  = max(geometric_floor,
               drift_used×TC_floor + packet_ms + capture_block_ms + margin_ms)
```

- **TC 取闭环 `2/Kp`=10s（修正 1）**：`Ki=Kp²/4` 重根 −Kp/2，环路时间常数 10s。
  `time_constant_ms`(5s) 只作"纯 P 静态误差"参考留注释，**不用于地板**。
- **精确瞬态（本稿补充，供扫参）**：临界阻尼对阶跃 drift 的响应 `x(t)=drift·t·e^(−Kp·t/2)`，
  峰值在 t=2/Kp，`x_peak=drift×(2/Kp)×e⁻¹≈0.368×drift×TC_floor`。故 `drift_used×TC_floor`
  是**保守上界（~2.7× 余量，安全）**，实际 dips 更小。地板用保守界即可，扫参时可收紧。
- **两档 + 30s 降档（修正 2；v3 修 `drift_used` 恒 0）**：
  - 冷启动/FF 失效（`!drift_valid`）：`drift_used=max(|drift_est|, cold_bound)` 全量。
    `cold_bound=0.2%`（无估计兜底）；0.2%×10s=**20ms** 保守界（实际峰值 ~7.4ms）→
    地板 ~20+packet+block+margin（安全，偏保守）。
  - FF 收敛（`drift_valid` 且过 30s 干净窗）：`drift_used=ff_error_bound`（**误差界，非残差**）。
    `ff_error_bound=0.04%`（设计假设的 FF 精度目标）；0.04%×10s=**4ms** 保守界（实际 ~1.5ms）。
  - **降档必须过 `update_target` 慢放投票（6×5s=30s 干净窗）且 `drift_valid`**；一次切歌/
    设备切换即降档会重新抽空。clean_window=无丢包/无 stall/无 Starved/无源 gap。

> **v3 修正（P1.2d 落地，load-bearing）**：v2 的 `drift_used=|drift−drift_ff|` **恒等于 0**——
> P1.2c 后 T 地板拿到的 `drift` 与 stage 喂的 `drift_ff` 是**同一个 `source_drift()` 估计**，
> 同值相减归零 → FF 一 valid 地板漂移项直接消失，T 在 PI/FF 真正消误差前掉到几何地板，
> 冷启动/切歌后抽空。改用 **FF 误差界**（valid 档常数 0.04%）/ **全量两档**（invalid 档
> `max(|drift_est|, cold_bound)`）。`drift_valid` 只表示"连续窗 ≥60s + 样本足够"，**不是
> "误差 ≤0.04%"的置信判据**。落地：controller 侧合成 `effective_floor=max(几何, drift_floor)`
> 喂 `target_ms_for`（纯函数不变）；`drift_floor=drift_used×TC_floor+packet+capture_block(10)+margin(2)`；
> 降档门控 `drift_floor_clean_votes_`（6 次干净评估）+ `drift_floor_converged_`，任一脏即弹回保守档。
> 仅 u64（`has_u64_media()` 每拍门控），u16 `drift_floor` 恒 0。单测钉：valid→18ms（漂移项 4ms≠0）、
> invalid→34ms（漂移项 20ms）、两档差 16ms、30s 降档、切歌弹回、T 不动 P、u16 不受影响。
> 更保守可选 `max(ff_error_bound, |drift_est−drift_ff_prev|)`（跨周期变化量）留扫参后收紧。
- **capture_block_ms**：P1.2 用**保守值**（采集批粒度 ~7ms，或默认 `capture_block_ms`=10ms；
  注意 `arrival_gap_p99`=3ms 是切片后到达节奏，偏乐观，地板取批粒度更稳）；**P1.3 协议 v4
  通告 `capture_block_frames` 后替换**（冷启动即用通告值）。
- **margin_ms** 初值 2ms（仿真/实机定）。
- **T 落点诚实区间**：converged 保守界 4+2+7+2=**15ms**；精确瞬态 1.5+2+7+2≈**12.5→13ms**；
  若 capture_block 用实测 3ms 则 4+2+3+2=11→max(geometric,11)=**12ms**。**故 T≈12–15ms，
  取决于 FF 残差/capture_block 保守与否/margin/界-vs-精确**，由 P1.2a/b 仿真 + P1.3 通告值
  定死，不手拍。目标 12ms 在 FF 准确 + 精确瞬态 + 实测 block 下可达。
- 落地：`update_target`（push strand，5s）算地板经 `set_target_floor_ms` 写原子；快攻
  （丢包/Starved 抬 T）慢放（30s 干净降 T）沿用 §8.1，地板项随 drift_valid 慢放。

### 5.1 P1.2f（落地修正：block 同源 + 400ppm cold bound + 地板驱动 10s 降档）

P1.2e 三段 e2e 实测：T 顶到 34ms（冷档）、稳态 32–34ms，arr2spk 均值 47.7/末 48.9ms
（vs p11b ~29.7ms，+18ms），lead ~30ms（vs 12–14ms）。恢复门全绿（reanc=0/resync=0、
dropΔ≤16、clossΔ≤217、无 latch、双机 0 warn/error），**延迟劣化全部来自 T 被地板抬高**，
非 PI/FF（drift≈−323ppm 被 I 吸收、ratio≈1、恢复绿）。根因两处过保守：

1. **drift_floor 的 block 项写死 `cfg.capture_block_ms=10.0`**，而几何地板
   （client_runtime.cpp `sync_geometric_floor`）用**实测 `gap_p99`**（3ms→144 帧→5 槽=10ms）。
   同一条地板链两个 block 口径不一致：几何 10ms、漂移 4+2+**10**+2=18ms，`max` 取 18。
   **修正**：drift_floor 的 block 复用 `measured_block_ms`（`arrival_gap_p99_ms>=0 ? gap_p99
   : cfg.capture_block_ms` 兜底 10ms），与几何地板同源 → 收敛档 4+2+**3**+2=**11ms**。
2. **`drift_cold_bound=0.2%`（2000ppm）过保守 20×**：真实晶振 worst-case ±100–200ppm。
   **修正**：降到 **0.0004（400ppm）**，留 2–4× 余量；冷档漂移项 400ppm×10s=**4ms**
   （原 20ms）→ 冷档地板 4+2+block+2，block 同源后实测 3ms→**11ms**（原 34ms）。
   **不得重蹈 P1.2d `drift_used≡0`**：cold_bound 保持非零，invalid 档仍 `max(|drift_est|,
   cold_bound)`，valid 档仍 `ff_error_bound`（0.0004，同值但语义不同，独立字段保留）。
3. **T 起步 22ms 需降档**：构造期几何地板用名义 10ms 引擎（480 帧）+ 默认 10ms block
   →10 槽，startup seed `max(min_target, geometric_initial+1)`=11 槽=**22ms**
   （client_runtime.cpp:730）。原降档 6 票/30s 太慢。**修正**：**地板驱动降档**
   （`desired<=floor_slots`，desired 已被地板钉住）走 **2 票/10s** 通道；**抖动驱动降档**
   （desired 高于地板）保持 **6 票/30s**（防锯齿）。**仅 u64**；u16 冻结 6 票。

**预期**：收敛地板 18→**11ms**、冷启 34→**~11ms**、T 起步 22→10s/槽落到 **~12ms**、
arr2spk 48→**~30ms**（回 p11b）。单测：5 个 controller（block 同源 11ms、cold bound
400ppm 18ms[兜底 block10]、cold 档实测 block 11ms、地板驱动 10s 降档、抖动驱动 30s 保持）
+ 1 个仿真（`ColdBound400ppmFloorCoversCrystalDriftTransient`：400ppm 阶跃 dip≈1.47ms，
T=11ms 地板不抽空、PI 稳态 lead≈T）。P1.2d 原 6 测喂 `gap_p99=-1`（兜底 block10）+
drift=0.2%（>新 bound），18/34/16 期望**仍正确**，原子保留 + 注释更新。全量 ctest
**792/792 ×3，0 disabled**（786+6）。

> **P1.3 风险（必须提前说清，用户/同行标注）**：P1.2f 的"实测 3ms"是 **`gap_p99`
> （切片后到达批粒度）**，**不是服务端采集块**。P1.3 协议 v4 通告 `capture_block_frames`
> 若按服务端 pkt=480（10ms）填，会把地板 block 项**重新抬回 10ms→18ms**，抵消本次延迟修复。
> P1.3 必须区分"**采集块**"与"**到达批粒度**"两个量，`capture_block_frames` 用
> "**实测/通告取小且不抽空**"验证，**不要让通告把 block 抬回 10ms**。P1.2f 先用实测
> `gap_p99` 把 T 拉回 ~12ms 验听感；P1.3 换通告后**再对照**（min(measured,announced)
> 无 underrun 才采纳）。

## 6. 接线与文件（克制，单点改）

| 文件 | 改动 |
|---|---|
| `rate_actuator.h/.cpp` | +bl_ewma/I/FF/state 入参；anti-windup/freeze/reset；config +Kp/Ki/τ/margin；`update(lead,target,dt,drift_ff,state)`；`reset()` 清 I+ewma，`freeze()` 停更新 |
| `source_clock_tracker.h/.cpp` | +drift 估计（连续窗 60s EWMA，跳源 gap，drift_valid 严格）；快照 +drift_ppm/drift_valid |
| `playout_controller.h/.cpp` | +`source_drift()` 读快照；`update_target` 地板加漂移项（TC=2/Kp，两档+30s 降档）；state() 已有 |
| `playout_store_stage.cpp` | pull 喂 drift_ff + 按 state() freeze/reset（**no_content 改冻结 ewma，不喂 target**） |
| `playout_policy.h` | 地板漂移项参数化（或 controller 侧合成 floor_ms，`target_ms_for` 纯函数不变） |
| `client_runtime.cpp` | drift accessor 接线；地板 capture_block 走保守值（P1.3 换通告） |
| diag/c_api/JNI/Kotlin | po{} +`drift_ppm`/`drift_valid`/`bl_ewma`/`I`/`drift_floor_ms`（观测，5 字段）；c_api FIELD_COUNT 27→32 + JNI static_assert + Kotlin EXPECTED_FIELD_COUNT 同步；字段一次改净（沿用 P1.1b P6） |

**u16 门控（评审决策 2，已收敛）**：PI+FF **仅 u64**（drift 来自 exact media）；u16 退回
纯 P，由 stage 按 `controller.has_u64_media()` 门控 actuator 模式，七条冻结边界不动。

## 7. 验收（红→绿 + 仿真 + 实机；覆盖 LAN 自适应四况）

1. **0.2% 漂移无斜率**：仿真注入 ±0.2%/±0.5% 源率偏移，60s 内 bl_ewma 无长期斜率、
   ratio 收敛到 drift、lead≈T（稳态误差 <1ms，纯 P ~10ms）。
2. **T 不劣于 P1.1b 且不抽空（v3 口径修正，不承诺 12ms）**：P1.2d 收敛档地板
   `4(FF界)+2(packet)+10(capture_block)+2(margin)=18ms` **高于** p11b 实测 T=12ms，
   `target_ms_for` 的 `[floor,cap/2]` 钳位会把 T **抬到 ~18ms**（不降反升）。主导项是
   保守 `capture_block=10ms`（B 锁定）+ FF 界/margin 的最坏假设；clean LAN 真实漂移 ~8ppm、
   `gap_p99=3ms`，地板是按假设 0.2%/0.04% 漂移定的**安全保守界**，不是 clean-LAN 调优值。
   **P1.2 验收 = T 不劣于 P1.1b 12–14ms 且 0 underrun**；T 绝对值由 **P1.2e e2e 实测
   T/lead/arr2spk** 校准（若 18ms 过度保守 → 把 capture_block 默认调到实测粒度，或收紧
   ff_error_bound/margin，旋钮已参数化），**P1.3 通告真实 capture_block_frames 后再定死 12ms**。
   lead p99 在 T±2ms，0 underrun。**P1.2f 已把收敛地板 18→11ms（§5.1：block 同源 +
   400ppm cold bound + 10s 地板驱动降档），short e2e 验 T→~12ms / arr2spk→~30ms / 听感回 p11b。**
3. **无 30s 振荡**：阶跃/斜坡 drift 下 ratio/lead 无 ~30s 极限环（ζ=1 + 长仿真验证）。
4. **抖动/丢包不劣于 P1.1b**：三段 e2e（正常/滑块/快切各 120s）`po.drop_events`/`resync`/
   `conceal_loss` ≤ 基线 16/0/217；reanc=0；depth==T；T 随抖动抬升、干净慢降；听感双机分耳确认。
5. **源静默/切歌**：ratchet/drop 零重锚（resync=0，SSRC/generation 不变）；静默期冻结 ewma/I，
   恢复首拍无反向修正。
6. **冻结边界全绿**：u16 七条 + P0.6a + P1.1b 状态机测试不动仍绿。
7. **全量 ctest ×3，0 disabled**（基线 761 + P1.2 新增）。

## 8. 阶段拆分（每阶段单独提交，红→绿）

- **P1.2a 仿真骨架 + BL_ewma**：RateActuatorTest 扩对象模型（积分器+drift 注入）；先只加
  BL_ewma（仍纯 P），证锯齿压到 <1ms；no_content 冻结 ewma。**行为不变**（ewma 仅滤波）。
- **P1.2b PI + anti-windup**：加 I（Ki=Kp²/4）+ 条件积分 + freeze/reset + state 门控；
  仿真扫参定 Kp/Ki/τ；0.2%/0.5% 无斜率 + 无 30s 振荡红→绿。u64 门控。
- **P1.2c 漂移前馈**：tracker drift 估计（连续窗、跳 gap、drift_valid 严格）+ 快照 + FF 接线；
  FF 残差收敛、冷启动保守红→绿。
- **P1.2d T 地板漂移项**：update_target 地板 TC=2/Kp + 两档 + 30s 降档；T→12–13ms 红→绿。
- **P1.2e diag 一次改净 + 三段 e2e**：po/c_api/JNI/Kotlin +drift/ewma/I；实机三段对照 P1.1b。
- **P1.2f 地板去保守（§5.1）**：drift_floor block 同源实测 gap_p99 + cold_bound 400ppm +
  地板驱动 10s 降档（u64）；收敛 18→11ms、冷启 34→~11ms；short e2e 验 T/arr2spk/听感回 p11b。

## 9. 评审决策点（v2 收敛状态）

**已收敛（同行评审 + 本稿核对）**：
1. **TC**=`max(time_constant_ms,2/Kp)`=**10s**（闭环瞬态，非 P 律 5s）。✔ 修正 1 采纳。
2. **u16 门控**：PI+FF 仅 u64，u16 纯 P，七条边界不动。✔
3. **FF 来源**：源时钟 Δexact_media/Δarrival（RateAnchor），跳 GapCause::Source/marker 静默；
   不用稳态 ratio 反推（循环依赖+切歌后自骗）。✔
4. **Ki/快攻慢放**：Ki=Kp²/4 起步扫参；先对称再"欠缓冲快攻/恢复慢放"；slew 1%/s，
   anti-windup=条件积分+|I|≤max_ratio。✔
5. **漂移注入**：仿真 ±0.2%/±0.5% 主验收；实机 ~8ppm 自然漂移只作干净对照，不改采集率注入
   （污染 capture 侧证据）。✔
6. **no_content**：冻结 bl_ewma+I，不喂 target。✔ 修正 3 采纳。
7. **两档+30s 降档**：冷启动全 drift 保守、FF 收敛残差档、降档过 30s 干净窗+drift_valid。✔ 修正 2 采纳。

**仍需拍板/仿真定（不阻塞骨架）**：
- **A. 地板界**：用保守 `drift×TC`（T~15ms）还是精确 `drift×TC×e⁻¹`（T~12–13ms）？
  本稿建议保守界起步、扫参后按精确瞬态收紧到 12–13ms。
- **B. capture_block 保守值**：~~P1.2 取批粒度 ~7ms 还是默认 10ms？~~ **P1.2f 已定（§5.1）**：
  drift_floor block 与几何地板同源用实测 `gap_p99`（兜底 10ms），收敛 11ms。P1.3 通告
  `capture_block_frames` 须区分采集块 vs 到达批粒度，取小且不抽空（见 §5.1 P1.3 风险）。
- **C. margin_ms / FF 残差目标**：margin 2ms、FF 残差 ≤0.04% 起步，仿真扫参确认 T 落点。

**实测口径纠正（回同行）**：p11b 末态 `tail_p99=1.00ms`（非 14–15ms，那是 lead 6–7 槽
=12–14ms）；`arr2spk` 稳态 ~29.7ms（范围 7–36.5ms，32.3ms 是段峰值）；`gap_p99=3.0ms`、
`tgt=6 槽=12ms`、`po.ratio≈1.00000`。已据实写入 §1，避免地板/抖动项按错口径估算。

## 10. P1.2 收口（验收记录，2026-11-17 正式 CLOSED）

**P1.2a–f 全部落地，全量 ctest 792/792 ×3，0 disabled，两段 e2e 通过 + 听感确认。**

| 阶段 | commit | 内容 | ctest |
|---|---|---|---|
| 设计 v1→v2 | adee27d→8450f23 | 同行 3 修正（TC=2/Kp、两档+30s 降档、no_content 冻结） | — |
| P1.2a | 57b13a9 | BL_ewma（τ=75ms）+ 仿真骨架，纯 P 行为不变 | 765×3 |
| P1.2b | fbdafdd | PI（Ki=Kp²/4 ζ=1）+ anti-windup + state 门控，PI 退役 deadband | 771×3 |
| P1.2c | 0b6db59 | 漂移 FF（RateAnchor 60s EWMA，drift_valid 严格，跳源 gap/静默） | 780×3 |
| P1.2d | 2e84f97 | T 地板漂移项（TC=10s 两档+30s 降档），修 `drift_used≡0` bug | 786×3 |
| P1.2e | c62cbce | diag 一次改净（po+5 字段，FIELD_COUNT 27→32）+ 三段 e2e | 786×3 |
| P1.2f | a380e7b | 地板去保守（block 同源 gap_p99 + cold_bound 400ppm + 10s 地板驱动降档，u64） | 792×3 |

### 10.1 P1.2e 三段 e2e（修复前基线，暴露方向问题）

正常/滑块/快切各 120s。**恢复门全绿**（reanc=0/resync=0、dropΔ11≤16、closs81≤217 无 latch、
双机 0 warn/error），但 **T 顶 34ms（冷档）、arr2spk 均值 47.7/末 48.9ms（vs p11b ~29.7，+18ms）**。
根因：drift_floor block 写死 10ms（几何地板用实测 3ms）+ cold_bound 2000ppm 过保守 → 由 P1.2f 修。

### 10.2 P1.2f 正常短 e2e（p12f，19:56:52–19:59:56，150 快照）

T 起步 22ms → **按 10s/槽降到 12ms**（`11→10→9→8→7→6` 槽，19:56:52→19:57:37，~45s）。
**整个降档 drift_ok=false（冷档），dfloor 恒 11ms**（400ppm×10s=4 + packet2 + 实测 block3 + margin2）
——T 在 drift_valid 之前就落到地板，证明 #1/#2 load-bearing。drift_ok 首次 true @19:57:52。

| 指标 | p12e（修复前） | **p12f 正常** | p11b 基线 |
|---|---|---|---|
| T 稳态 | 32–34ms | **12ms**（min12/max22/mean13.4） | 12ms |
| arr2spk 均值/末 | 47.7/48.9 | **30.5/29.1** | ~29.7 |
| dfloor 冷档 | 34ms | **11ms**（max11） | — |
| reanc/resync | 0/0 | **0/0** | 0/0 |
| conceal_loss | 81 | **8**（单快照增量 8，无 latch） | 217 |
| drop | 24 | **1**（仅起步） | 16 |
| 客户端 warn/error/fatal | 0 | **0** | 0 |

### 10.3 P1.2f 切歌短 e2e（p12fsw，T0=20:29:00，A/B/C 各 60s，capture trace）

A 正常 60s → B 每 3–5s 快切 60s → C 停切 60s。**验证"切歌反弹再降落"——现在根本不复弹到 34。**

| 段 | T(min/max/mean) | dfloor max | arr2spk(mean/末) | reanc/resync | dropΔ | clossΔ(单快照最大) |
|---|---|---|---|---|---|---|
| A 正常 | 12/22/16.3 | 11.0 | 32.9/28.7 | 0/0 | 1(起步) | 0(0) |
| **B 快切** | **12/12/12** | **11.4** | **29.5/29.6** | 0/0 | 0 | 13(**9**) |
| **C 停切** | **12/12/12** | 11.0 | 28.5/30.1 | 0/0 | 3 | 1(1) |

- **dfloor 全程 max 11.4ms，从未到 34**；**T 快切中/后从未回弹**（直接钉 12，比"短暂回升再降"更好）。
- **drift_ok/dfloor 时间线（决定性证明）**：20:30:01 false→true（A 满 60s 窗）；20:30:41 true→false
  （B 快切重置漂移窗）；20:32:42 false→true（停切后满 60s 连续窗恢复）。**整个 false 期
  （20:30:41→20:32:42，~121s 横跨 B+C）dfloor 恒 11.0ms、T 恒 12.0ms**——p12e 此处会弹回 34。
- reanc=0/resync=0（切歌≠SSRC，capgen=1）；无 latch（closs 单快照最大增量 9，指纹 ~360）；
  恢复经 DropToTarget（drop 共 4：起步 1 + C 段 3），epoch 推进而 reanc 不动。
- **capture trace 记录切歌动作**：48 次 `data discontinuity (96 frames follow)`、disc_ev=48、
  scb=157、ring skip=0、cu_reset=1（起步良性）。客户端 0 warn/error/fatal；服务端 2 条 warning
  均杀客户端后心跳收尾（20:32:57/59），非运行期缺陷。
- 日志：temp/p12f_client.log + temp/p12fsw_client.log（53.9MB）+ temp/s_p12fsw.log（43.2MB trace）
  + stdout 副本 + phases.txt；分析器 temp/analyze_p11b.py（--latency/--p1/--p2/--p3）。

### 10.4 听感与收口判定

**用户分耳（laptop 源 / desktop 回放）确认：正常段延迟回 p11b；快切段"连续、切换干净、质量很好"；
停切段平稳。听感与数据一致 → P1.2 正式 CLOSED（2026-11-17）。**

**LAN 延迟地板结论**：`arr2spk ≈ T(12) + endpoint(10.5) + callback(7) ≈ 29.5ms`。T 已近地板
（dfloor≈10–11，几何地板 10），再往下只能省 1–2ms；**下一档是输出侧（WASAPI endpoint padding +
callback 周期），属设备/后端能力，非速率环能动**。LAN 上"延迟最低"大致 ~28–30ms。LAN 网络延迟
可忽略（T 是缓冲不是网络）；WiFi 更大抖动留 P1.4 实测数据定阈值。

### 10.5 P1.3 约束（写死，进 P1.3 设计前必须遵守）

**核心风险：服务端 `capture_block_frames` 通告的是"采集块"（`pkt=480`=10ms），不是客户端
`gap_p99` 的"到达批粒度"（3ms）。** P1.2f 用 3ms 实测把 T 拉回 12ms；若 P1.3 客户端把通告的
480（10ms）直接当地板 block，地板会从 11ms **抬回 18ms**、T 回 18ms、arr2spk 回 ~36ms——
**刚修好的延迟又丢**。P1.3 必须：

1. **协议明确 `capture_block_frames` 语义 = 采集块大小**，并同时考虑"采集块"与"到达批粒度"两个量
   （一个采集块在 PCM 上切 2–3 个包、Opus 上 1 个包；到达批粒度是切片后的节奏）。
2. **客户端做"实测/通告取小且不抽空"校验**：`block = min(announced, measured_gap_p99)` 或按
   "块内包数/切包节奏"折算；**保留 3ms 实测路径作兜底**。绝不让 480（10ms）通告直接抬地板。
3. **e2e 对照 P1.2f**：T 不得高于 12–13ms、arr2spk 不得高于 ~30ms（否则通告值口径错，回退实测）。
4. **server/C API/Android 同步**；**不改变 P1.1b 状态机 / P0.6a 分类**。

P1.3 设计先行（审过再写代码），把上述语义与取小校验写进协议 v4 设计稿。