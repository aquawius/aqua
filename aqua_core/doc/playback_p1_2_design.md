# P1.2 — PI 速率环 + T 地板（一页设计，草稿待评审）

> 状态：**草稿，审过再写代码**。上游契约：`playback_p1_brief.md` §P1.2、
> `playback_redesign_proposal.md` §8.1/§8.3/§15.1。前置：P1.1b 已收口
> （`393ecc9`/`f2c9433`，u64 Recover 状态机 + exact BL=H−P 已是速率环输入）。
> 原则：每阶段红→绿、单独提交、全量 ctest ×3；先仿真扫参再上实机。

## 0. 目标与不改

**目标**：把纯比例速率环升级为 **BL_ewma + PI + 源时钟漂移前馈**，消除漂移稳态误差，
使 **T 安全降到 12ms**（lead≈T，无长期斜率、无 30s 振荡），且恢复指标不劣于 P1.1b。

**不改（冻结边界）**：u16 legacy 路径与 P0.6b/c 七条边界测试；P0.6a 源/丢包分类；
P1.1b 状态机语义（7 态转移、hold/ratchet/DropToTarget/Resync 落点）；协议（v4 留 P1.3）。
PI 只动 **ratio 执行器** 与 **T 设定值地板**，不动 P 落点、不动掩盖选型。

## 1. 现状与根因（为什么纯 P 到不了 12ms）

`RateActuator::update`（rate_actuator.cpp:17）纯比例：`ratio=1+clamp((e∓deadband)/tc, ±1%)`，
`tc=5000ms`、deadband=3ms、slew=1%/s。被控对象是积分器：`dBL/dt ≈ drift − (ratio−1)`
（BL=H−P，drift=源率/设备率−1）。稳态 `ratio−1=drift` → **静态水位误差 = drift×tc**：
源慢于设备 0.2% 时 lead 稳态**低于 T 约 10ms**。为不抽空，T 必须 ≥ 10ms+packet+block+margin
≈ 21ms。**这就是纯 P 下 T 降不到 12ms 的物理原因**（不是抖动，是漂移稳态误差）。
注释（rate_actuator.h:18）"PI 在 30s 周期振荡"是旧尝试：`Ki≈Kp²` → 阻尼比 ζ≈0.5 →
周期 `2π/(Kp√(1−ζ²))≈31–36s`。**过阻尼 `Ki=Kp²/4`（ζ=1）消除该振荡**（见 §2）。

## 2. PI 控制律（§8.3 落地）

每拍 pull 入口（StorePlaybackStage::pull，音频线程）：

1. **BL_ewma**：`bl_ewma += (lead_ms − bl_ewma) × (1 − e^(−dt/τ))`，`τ=50–100ms`。
   先把锯齿 lead（每包跳 F）+ 到达批次噪声压到 <1ms，再进 PI（§15.2 护栏：滤波先行）。
2. **误差**：`e = bl_ewma − T`（T = `rate_target_ms()`，ms）。deadband 内 `e=0`。
3. **前馈**：`drift_ff`（§3，源时钟估计，慢变 60s）。
4. **积分**：`I += Ki·e·dt`，**anti-windup**：`ratio` 顶到 ±max_ratio 时冻结 I（条件积分）；
   I 独立限幅 `|I| ≤ max_ratio`（防 FF+I 叠加越限）。
5. **输出**：`ratio = 1 + clamp(drift_ff + Kp·e + I, ±max_ratio)`；**slew 限幅** 1%/s（沿用）。
   FF 承担漂移主体，**PI 只修残差**（稳态 `I → drift_true − drift_ff`，`e→0`，无双重补偿）。
6. **增益初值**：`Kp=1/5000 ms⁻¹`（沿用 tc=5s）；`Ki=Kp²/4=1e-8 ms⁻²`（临界阻尼，
   闭环 `s²+Kp·s+Ki=0` 重根 `−Kp/2`，整定 ~2/Kp=10s，**无振荡**）。**用 RateActuatorTest
   仿真骨架扫参确认**（注入阶跃/斜坡 drift，看 lead 斜率与 ratio 收敛），不凭感觉。
7. **快攻慢放**：误差大（缺缓冲方向）时允许更快攻（slew 不对称或 deadband 收窄），
   恢复方向慢放——具体 asymmetry 仿真定，先对称跑通再调。

**状态门控（§15.1 硬规则，接 P1.1b state()）**：
- Content：PI 正常。
- Starved/Prebuffer/SourceSilence（hold/ratchet 拍）：**冻结 I**（现 no_content 喂 neutral
  lead 已使 e=0；显式 freeze 保 I 不被静默期残差推动）。
- DropToTarget/Resync/渲染断流：**重置 `I=0`、`ratio=1`、bl_ewma 重播种**（落点后 depth==T，
  从干净状态重新收敛）。一拍内 {PI, Drop, hold} 最多一个生效（状态机已保证）。

## 3. 漂移前馈估计（SourceClockTracker，RateAnchor 已预留）

`RateAnchor{media, arrival_ns, nominal_rate_hz}`（source_clock_tracker.h:28，注释明写
"P1.2 漂移前馈锚点"）现仅首包播种。P1.2 增 **drift 估计**：

- 在 **连续无源跳变** 窗口上，`source_rate = Δexact_source_media / Δarrival_ns × 1e9`；
  `drift_ppm = (source_rate/nominal_rate − 1) × 1e6`。**60s EWMA** 慢估。
- **跳过源 gap**：`latest_gap.cause==Source` 或 marker 静默期 **暂停累积**（虚拟跳变会
  虚增 Δmedia，污染率估计）；gap 后重播种锚点。generation 变化重置。
- 快照增 `drift_ppm`（double/int32）+ `drift_valid`（窗口足够长且干净才 true）。
  controller 暴露 `source_drift()` 读快照；StorePlaybackStage 喂给 actuator。
- **drift_valid=false（冷启动/切歌后）→ FF=0，PI 独自扛**；此时 T 地板用全 drift 保守项
  （§4），FF 收敛后地板慢放回 12ms。FF 精度目标：残差 ≤0.04%（保 T=12ms，见 §4）。

## 4. T 地板（设定值下限，只改 T 不动 P）

现 `target_ms_for`（playout_policy.h:172）地板 = `geometric_floor_slots×packet_ms`
（callback+capture_block，实验室桌面 ≈12ms）。P1.2 在地板加 **漂移瞬态项**：

```
T_floor = max(geometric_floor,                      // callback + capture_block（既有）
              drift_used×TC + packet_ms + capture_block_ms + margin_ms)
```

- **TC = 速率环时间常数 `time_constant_ms`（5000ms）**：残差漂移在被积分清零前累积的窗口。
- **drift_used**：`drift_valid ? |drift − drift_ff|（残差） : |drift_est|（全量，保守）`。
  FF 准确（残差 ≤0.04%）→ `0.0004×5000=2ms` → 项 = 2+2+7+margin(2) ≈ 13ms，与 geometric
  取 max ≈ **12–13ms**。FF 未收敛 → 全 drift（0.2%×5000=10ms）→ 地板 ~21ms（安全），
  60s 干净后慢放。**这是 T 能安全回 12ms 的关键：FF 把漂移瞬态项压小。**
- **capture_block_ms**：P1.2 用实测 `arrival_gap_p99`（estimator，已有）/保守默认 10ms；
  **P1.3 协议 v4 通告 `capture_block_frames` 后替换**（冷启动即用通告值）。
- **margin_ms**：安全余量（初值 2ms，仿真/实机定）。
- 落地：`update_target`（push strand，5s 评估）算地板经 `set_target_floor_ms` 写原子；
  快攻（丢包/Starved 抬 T）慢放（30s 干净降 T）沿用 §8.1，**地板项随 drift_valid 慢放**。

## 5. 接线与文件（克制，单点改）

| 文件 | 改动 |
|---|---|
| `rate_actuator.h/.cpp` | +bl_ewma/I/FF 入参/anti-windup/freeze/reset；config +Kp/Ki/τ/margin；`update(lead,target,dt,drift_ff)` 或 `set_drift()`；`reset()` 清 I+ewma |
| `source_clock_tracker.h/.cpp` | +drift 估计（连续窗 60s EWMA，跳过源 gap）；快照 +drift_ppm/drift_valid |
| `playout_controller.h/.cpp` | +`source_drift()` 读快照；`update_target` 地板加漂移项（读 drift）；state() 已有 |
| `playout_store_stage.cpp` | pull 喂 drift_ff + 按 state() freeze/reset I（现仅 no_content） |
| `playout_policy.h` | `target_ms_for` 地板参数化漂移项（或 controller 侧合成 floor_ms，公式纯函数不变） |
| `client_runtime.cpp` | drift accessor 接线；地板 capture_block 仍走实测（P1.3 换通告） |
| diag/c_api/JNI/Kotlin | po{} +`drift_ppm`/`bl_ewma`/`I`（观测）；**字段一次改净 + static_assert 守护**（沿用 P1.1b P6 纪律） |

**u16 处置（评审决策点）**：RateActuator 为 u16/u64 共享。建议 **PI+FF 仅 u64 生效**
（drift 来自 exact media，u16 无）；u16 退回纯 P（保冻结边界行为不变）。由 stage 按
`controller.has_u64_media()` 门控 actuator 模式。**待评审确认**（备选：u16 也上 PI 无 FF，
但需重验七条边界，风险高，不推荐）。

## 6. 验收（红→绿 + 仿真 + 实机）

1. **0.2% 漂移无斜率**：仿真注入 ±0.2%（及 ±0.5%）源率偏移，60s 内 `bl_ewma` 无长期斜率、
   `ratio` 收敛到 drift、`lead≈T`（稳态误差 <1ms，纯 P 是 ~10ms）。
2. **T 安全回 12ms**：干净 LAN + FF 收敛后 T 设定 =12ms，lead p99 在 T±2ms，0 underrun。
3. **无 30s 振荡**：阶跃/斜坡 drift 下 ratio/lead 无 ~30s 周期极限环（ζ=1 验证 + 长仿真）。
4. **不劣于 P1.1b**：三段 e2e（正常/滑块/快切，各 120s）`po.drop_events`/`resync`/
   `conceal_loss` ≤ P1.1b 基线（16/0/217）；reanc=0；depth==T；听感用户双机分耳确认。
5. **冻结边界全绿**：u16 七条 + P0.6a 分类 + P1.1b 状态机测试不动仍绿。
6. **全量 ctest ×3，0 disabled**（基线 761 + P1.2 新增）。

## 7. 阶段拆分（每阶段单独提交，红→绿）

- **P1.2a 仿真骨架 + BL_ewma**：RateActuatorTest 扩被控对象模型（积分器 + drift 注入）；
  先只加 BL_ewma（仍纯 P），证明锯齿压到 <1ms。**行为不变**（ewma 仅滤波，deadband 沿用）。
- **P1.2b PI + anti-windup**：加 I（Ki=Kp²/4）+ 条件积分 + freeze/reset；仿真扫参定 Kp/Ki/τ；
  0.2%/0.5% 漂移无斜率 + 无 30s 振荡红→绿。u64 门控。
- **P1.2c 漂移前馈**：tracker drift 估计（连续窗、跳 gap）+ 快照字段 + FF 接线；
  FF 残差收敛、冷启动保守红→绿。
- **P1.2d T 地板漂移项**：update_target 地板 + drift_used 快攻慢放；T→12ms 红→绿。
- **P1.2e diag 一次改净 + 三段 e2e**：po/c_api/JNI/Kotlin +drift/ewma/I；实机三段对照 P1.1b。

## 8. 评审决策点（请拍板）

1. **TC 定义**：取 `time_constant_ms`(5s) 还是 BL_ewma 窗(50–100ms)？本稿取 5s（残差漂移
   累积窗），配 FF 残差 ≤0.04% 保 12ms。若取 ewma 窗则地板项极小（~0.2ms），更激进。
2. **u16 门控**：PI+FF 仅 u64（推荐，保冻结）vs u16 也上 PI（需重验边界，不推荐）。
3. **FF 来源**：源时钟 Δmedia/Δarrival（本稿，RateAnchor）vs 稳态 ratio 反推（避跳变污染
   但循环依赖）。本稿取源时钟 + 跳 gap 暂停。
4. **Ki 与快攻慢放 asymmetry**：Ki=Kp²/4 临界阻尼起步，扫参微调；攻/放 slew 是否不对称仿真定。
5. **drift 注入 harness**：实机无 0.2% 自然漂移（实验室残差 ~8ppm），验收靠仿真注入 +
   实机干净跑对照。是否需实机漂移注入（改采集率/重采样）另议。