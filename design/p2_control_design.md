# P2 控制设计稿 v2（估计正确性地基 + 控制动力学 + 单位契约）

> 状态：**v2 草稿（已收会商 6 点修正），待复审 → 用户批准 → 派实现**。
> v1→v2 修正：①四分类补 loss_early 负 diff ②快攻击速率统一 ms/s（5ms/s 非 25ms/s）③快降改 ms/s ④F4 移出 P2 验收（只做 0→50ms）⑤#27 列 WP-1.5 P2 前修 + harness 补 StorePlaybackStage/pull cadence ⑥§0 收口口径精确化。
> 权威基线：`design/adaptive_latency_baseline.md`（§6 决策状态/路线图）、`design/p2_pre_stall_dt_observe_design.md`（P2pre 第一档）。
> 旧 doc（`aqua_core/doc/`、`aqua_app/cli/doc/`）禁读。
> 本稿不替代基线，只展开 P2 控制层。所有代码行号以 reflect 分支当前 HEAD 为准（已源码复核）。

---

## §0 动机与收口状态

**已 CLOSED（不再动）**：
- P1 C7 止血 + WP-A…F + ah fix + 合并 e2e（基线 §9）。
- P1.2 地板去保守（a380e7b）。
- P2pre 第一档：WP-1 stall 三分类 / WP-2 now_ns dt / WP-3 observe-only 四字段（b5ef1c8，909 绿）。
- P2pre burst-loss 实机 e2e（**口径精确**）：**A–C 分类 PASS；D 分类 PASS、QoE OPEN（慢爬假收敛）；E 回落 PASS 但慢**。四消费者 per-consumer 分账实机证实（burst 丢包 stall_peak≡0 / T 不棘轮 / loss_gap 攀升；纯延迟 stall_peak≈30 / desired 升）。**D 的"分类 PASS"≠"延迟控制 PASS"**——cur T 摆率未收敛是 P2 要解决的（OPEN1）。

**OPEN（P2 要解决的）**：
1. **控制质量（D 段慢爬假收敛）**：纯延迟阶跃下 desired/floor ~10s 内响应（floor 10→24ms、desired→40ms），但**实际生效 cur T 被摆率限制器钉在 +1 槽/10s**（playout_controller.cpp:643 rise=2 票×5s）。D 末 cur=16 槽(32ms) vs desired=20 槽(40ms)，差 4 槽未收敛；50ms 阶跃需 ~25 槽 → ~250s。**瓶颈是 cur 摆率，不是估计**。这是 P2 第一优先。
2. **估计不对称缺陷（五分类）**：P2pre `is_loss_gap = seq_gap>1 && !source_skip && !excess_gap` 把"丢包 + 亚阈延迟(0<excess<15ms)"整体归 pure loss → 该延迟对 tail/J/arrival **不可见**；负 diff（loss_early） likewise 被漏（v2 补）。
3. **S10 乱序甄别**：`gap_events` 对瞬态 seq 缺口立即计数、不等回填（jitter_estimator.cpp:259-282）→ 乱序被当丢包 → 删 loss 快攻后 tail/gap 直方图偏低 → desired 偏低 → 快攻击会追一个偏低的 desired。**必须先于/伴随快攻击**。
4. **headroom 槽硬编码（多 codec 缺陷）**：`target_headroom_slots=10`（playout_policy.h:148）写死槽数，仅 2ms 成立；Opus 5/10/20ms 的 T_max 算错（见 §2.3）。PCM 2ms 生产不受影响，但属 P1 C7 遗留异类，**P2 开工前先小修**。

**非目标（P2 不做）**：全局 ms 重命名（会毁 PacketStore 槽索引/窗口/播放头整数语义）；FEC(Opus LBRR)/F4 弹性窗/miss 反馈+向下探测（P3+）；P0-2 loss→clean_window→drift floor 间接路径（P3 评估）；GUI/Android（P6）。

---

## §1 目标与范围

**目标函数（不变）**：min T s.t. miss 率 ≤ 1 次/分钟；LAN arr2spk ≤ 25ms 为 headline（输出侧杠杆 P5，P2 不碰）。

**P2 范围 = 两块共设计（估计地基是控制动力学的输入，不可分开验收）**：
- **A 估计正确性地基**：五分类 per-consumer 分账（§3.1，含 loss_early）+ S10 乱序/gap 回填（§3.2）。产出"无偏、按消费者口径正确"的 tail/J/arrival/stall_peak。
- **B 控制动力学**：有界快攻击 + 衰减 reserve + 快降（§4），在 A 的无偏 desired 上把 cur T 快速、有界、可回落地驱动到 desired。

**硬约束（C7 护栏，全程不可破）**：快攻击**有界**（钳 T_max）、**衰减**（reserve 随干净窗衰减，不永久棘轮）、**干净门控**（回落只认干净证据）、**绝不 loss 驱动**（P1 已删 loss 快攻，不得复活）、high_water 用 effective target/bl_ewma（P1 C7 F5 不动）。

---

## §2 单位契约（三层）+ headroom pre-step

### §2.1 三层单位（采纳会商共识，不做全局重命名）

| 层 | 单位 | 量 | 理由 |
|---|---|---|---|
| 媒体/控制精确量 | **frames**（u64） | lead_frames / target_frames / floor_frames / H / P / A_frames | 精确、无量化损失；控制律的"差多少"按 frames/ms 算 |
| 策略/时间常数 | **ms**（double） | 5s 评估门 / 摆率时间常数 / stall_cap44 / max_plc50 / headroom20 / T_max90 / clean 窗30s | 与 ptime 解耦（policy 里 stall_cap/max_plc/threshold 早已 ms 化，:94/:125/:132） |
| 存储/窗口 | **slots**（u32 整数） | capacity_slots / PacketStore 索引 / play_floor / P/H 槽位 | 整数索引/位图，浮点会更糟 |

**控制状态单一真相 = frames（或 ms），`target_packets()` 仅派生**。当前 `current_target_packets_`（槽，playout_controller.cpp:628）是控制态——P2 改为持有 `current_target_frames_`（或 ms），槽数 = ceil(frames / frame_count) 派生给 store/诊断。涨跌票/快攻击按 **ms gap** 计算步长，最后量化到槽。

**诊断口径**：同打 `tgt=17(34ms) desired=20(40ms)`（槽+ms 双显），消除"desired 当 cur"的误读（D 段教训）。

### §2.2 摆率时间常数必须 ptime 不变

当前 +1 槽/10s 在 2ms ptime = 0.2ms/s，在 20ms ptime = 2ms/s（差 10×）。P2 摆率按 **ms/s** 定义（如快攻击 X ms/s、快降 −Y ms/s），与 ptime 解耦；量化到槽只是执行末端。

### §2.3 headroom pre-step bugfix（独立小提交，先于 P2 控制重构）

**bug 实锤**：
- `target_headroom_slots = 10`（playout_policy.h:148，注释"10槽=20ms前向余量"仅 2ms 成立）。
- `max_target_slots() = capacity_slots_ − headroom`（controller.h:293-296，u64 headroom=10 / u16=2，不足兜底 1u）。
- `max_target_ms = max_target_slots() × packet_ms()`（controller.cpp:553-554）。
- capacity_slots 按 110ms 换算：`cap = ceil(110/packet_ms)`。

| ptime | cap(槽) | headroom=10槽 | T_max(槽) | T_max(ms) | 应为 |
|---|---|---|---|---|---|
| 2ms | 55 | 20ms | 45 | **90** ✓ | 90 |
| 2.5ms | 44 | 25ms | 34 | 85 | ~90 |
| 5ms | 22 | 50ms | 12 | **60** ✗ | ~90 |
| 10ms | 11 | 100ms | 1 | **10** ✗ | ~90 |
| 20ms | 6 | 200ms | 1u兜底 | **20** ✗ | ~90 |

**修法（最小）**：
1. `target_headroom_slots` → `target_headroom_ms = 20.0`（时间量，与 stall_cap/max_plc 同风格）。
2. `target_headroom_slots()` 由 ms 派生：`ceil(headroom_ms / packet_ms)`（u64）；u16 冻结路径保持 2 槽不变。
3. T_max 仍 = cap − headroom_slots，但 headroom 来自时间量 → 各 ptime 的前向余量恒 ≈20ms。
4. **新增 ptime 矩阵单测**：2/2.5/5/10/20ms 各断言 `T_max_ms ≈ 90`（容差 ±1 槽量化）、`headroom_ms ≈ 20`。当前 5/10/20ms 必红。

**纠正会商一处证据错误**：`make_c7` 用的是 **`kF=96`（2ms 槽）**（playout_c7_stopgap_test.cpp:32 `constexpr kF=96; // 2 ms 槽`、:52 `create(kCap=55, kF=96,…)`），**不是 480/10ms**。c7 测试 `T_max=45槽×2ms=90ms` 本身就是正确生产几何。bug 没被抓到**不是测试几何错，而是缺 ptime 矩阵覆盖**。故修法是**新增矩阵测**，**不改 make_c7**（它已对）。

**边界**：本 bugfix 只动 headroom/T_max 派生，**不动 target 公式/投票/播放头**（风险低，救 Opus 5/10/20ms）。与 P2 快攻击**分开 commit**（D 慢攻击是独立问题：2ms 下 T_max 本已 90ms，仍 10s/槽，快攻击仍要做）。

---

## §3 估计正确性地基（A）

### §3.1 五分类 per-consumer 分账

**当前缺陷**：P2pre 三分类把 `is_loss_gap`（seq_gap>1 && !source_skip && !excess_gap）整体当 pure loss，**亚阈延迟(0<excess<15ms)被吞**。

**五分类**（diff = excess = arrival_interval_ms − sender_ms；**tol = 2ms**，ptime 独立常数，**不用 packet_ms 当 tol**；stall_threshold=15ms 生产值）：

| 类 | 谓词 |
|---|---|
| pure_loss | seq_gap>1 && !source_skip && \|diff\| ≤ tol |
| **loss_early** | seq_gap>1 && !source_skip && **diff < −tol**（包到得比发送时间轴早） |
| loss_delay | seq_gap>1 && !source_skip && diff > tol && !stall |
| stall | diff > stall_threshold && !is_timeline_gap |
| normal | 其余 |

> **v2 修正（负 diff）**：v1 四分类漏了 `diff < −tol` 的丢包——它既不 pure_loss 也不 loss_delay/stall，会落到 normal 被 tail/J/arrival 全收，再污染一遍。补 loss_early，与 pure_loss 同口径：**不进 tail/J/arrival**，gap_events/loss 计数保留。（等价替代：pure_loss 谓词改 `diff ≤ tol` 含负侧；本稿取显式 loss_early 类便于诊断分账。）tol 在 2/2.5/5/10/20ms 上测；若 5ms 下噪声大再讨论 ptime-aware，不默认 packet_ms。

**per-consumer 口径（关键代码事实：J/tail 吃 diff_ms=excess，arrival 吃 RAW arrival_interval）**：

| 消费者 | 收 | 喂入量 | 位置 |
|---|---|---|---|
| tail_p99 | normal + loss_delay + stall | diff_ms(excess) | jitter_estimator.cpp:413 |
| J(jitter) | normal + loss_delay | diff_ms(excess) | :348 |
| arrival_gap | **只 normal** | RAW arrival_interval | :456 |
| stall_peak | **只 stall** | excess | WP-1 |
| pure_loss + loss_early | **不进 tail/J/arrival** | — | :411 稀释注释正是排除理由 |

**理由**：pure_loss 的 |diff|≈0 会稀释 tail 尾部（:411）；loss_early 的负 diff 同样不是真实抖动，进 tail/J 会污染（且 arrival 吃 RAW interval，放行任何 loss 跨度都污染 → arrival 只收 normal）；loss_delay 是"丢包伴随的真实延迟"，tail/J 应见、arrival 不应见其 RAW 跨度。

**表征测试迁移**：P2pre 4 条 `JitterEstimatorP2preCharacterizationTest` 钉当前语义（临时锚点），P2 落地后随新语义更新/移除（会商已定）。

### §3.2 S10 乱序甄别 + gap 回填

**缺陷**：gap_events 对瞬态 seq 缺口立即计数、不等回填（:259-282）→ 乱序当丢包 → tail/gap 直方图偏低 → desired 偏低。

**修法**：利用已有乱序窗基础设施 `window_bits_`（:173-197），seq 缺口先入窗等待回填，**回填到达则不计 gap/loss**；超窗未回填才判真丢包。乱序与真丢包分离计数。

**时序约束**：S10 **必须先于/伴随快攻击**落地——否则快攻击追一个被乱序压低的 desired，越追越偏低。

**待复审**：回填等待窗时长（与 reanchor_after_rejects/抖动量级权衡）；乱序窗与五分类谓词的交互（reorder 不应误判 loss_delay/loss_early）。

---

## §4 控制动力学（B）

### §4.1 有界快攻击（rise）

**当前**：desired>current → rise_votes++ ≥2 → current+1 槽（:638-660），即 +1 槽/10s。

**P2**：按 **ms/s 攻击率**攻击，而非固定 +1 槽：
- 定义 `max_rise_rate_ms_per_s = 5`（**v2 修正：5ms/s，不是 v1 误写的 25ms/s**）。每评估拍（5s）rise 步长 = `min(gap_ms, max_rise_rate_ms_per_s × 5s)` = `min(gap_ms, 25ms)`，gap_ms = desired_ms − current_ms，最后量化到槽。
- **算术自洽**：25ms/5s = 5ms/s → 50ms 阶跃 ~10s 追上（2ms ptime）。
- **ptime 标定（v2 修正）**：20ms ptime 下 25ms 步长只能量化成 1 槽=20ms → 50ms 阶跃需 3 槽 ~15s。**验收的 ±1 槽/10s 必须按 ptime 标定**（粗槽量化误差 ±1 槽 = ±packet_ms），不能只写 2ms 结论。
- **衰减 reserve**：攻击买入的余量随干净窗衰减（复用 `drift_floor_clean_votes_`/clean 窗基础设施 :571-579），不永久持有 → 不棘轮。
- **干净门控**：攻击只在 stall/tail 证据驱动下发生，**loss_events 绝不驱动 rise**（P1 删快攻不得复活）。
- **C7/C8 护栏保留**：rise 钳 `max_target_slots`（:648）、desired 钳 T_max（:616）、地板钳 T_max（:597）全部不动。

### §4.2 快降（fall）

**当前**：地板驱动 2 票/10s −1 槽，抖动驱动 6 票/30s −1 槽（:632/667）。E 段 40→14ms 用 ~120s。

**P2（v2 修正：ms/s 不是槽/s）**：干净窗下快降 **`max_fall_rate_ms_per_s = 10`（−10ms/s）**，每 5s 评估步长 = `min(gap_ms, 10×5s=50ms)`，量化到槽；30s 干净窗内回落到 floor。**−2 槽/s 在 2ms=4ms/s、20ms=40ms/s（差 10×），与 §2.2 矛盾，故废弃槽/s 表达**。抖动驱动下降仍保留 anti-sawtooth 慢放（避免追抖动来回摆）。

### §4.3 C7 护栏硬约束（验收红线）

快攻击/快降全程：
- 有界：cur ≤ T_max（任何 ptime）。
- 衰减：reserve 随干净窗衰减，无永久棘轮。
- 干净门控：回落只认干净证据（loss_clean && stall_clean && state_clean，:566-568）。
- 非 loss 驱动：loss_events 不进 rise。
- high_water 用 bl_ewma + effective target（P1 C7 F5 不动）。
- 结构判据（P1 口径继承）：media 无 >1s 冻结 / epoch 停周期自增 / clear ≤5s 出声 / T 单调回落。

---

## §5 验证方法

### §5.1 确定性闭环仿真 harness（P2 前置，deepseek 认可）

**动机**：基线 §V6.4 已证实**实机注入淹没小改进**（注入>>自伤，刺激主导），控制动力学的边际收益在实机难分辨。

**harness（v2 修正：补全闭环组件）**：虚拟时钟驱动 **`JitterEstimator + PlayoutController + PacketStore + StorePlaybackStage` + 虚拟 pull 节奏** 闭环，确定性喂到达序列（可控 delay/loss/reorder/burst），断言 cur T 轨迹 **+ 实际缓冲 lead/BL/rate**。无网络/设备噪声，可复现、可回归。
> **必须含 StorePlaybackStage**（playout_store_stage.h:57，pull/PI dt/rate/lead/BL 都在这层）：v1 只包三件套会让 T 跳、lead/BL/rate 不跟，测不到"T 轨迹"和"实际缓冲"。pull cadence 至少最小版建模（虚拟设备回调节奏），全窗口语义建模（Q8 收敛：全窗口 + pull cadence）。

**到达时间戳噪声（#27，v2 决定：P2 前修，WP-1.5）**：`arrival_ns` 在 udp_client.cpp:200-203 于 **transport-strand 收包 handler 内**取 `steady_clock::now()`（:486 注释明示 handler 跑在 transport strand）→ 含 strand 派发排队延迟 → arrival_interval 自伤噪声 → **tail/stall 输入口径污染**。**不是纯仿真问题，是真实输入口径**，故 P2 前先修（WP-1.5），不只靠 harness 建模噪声。修法方向：捕获点前移到 socket 完成最早点（或内核收包时间戳），表征测试先行钉当前噪声口径。**需独立 mini-design + 批准后实现**（见 §6 WP-1.5）。

### §5.2 轨迹验收判据（新增，替代"末值收敛"误读）

| 判据 | 阈值 |
|---|---|
| 0→50ms 阶跃 | cur T **≤10s** 进 desired±1 槽（**按 ptime 标定**：粗槽 ±1 槽=±packet_ms，20ms ptime 可 ~15s） |
| 爬升期 conceal-miss | ≤1 次/分钟（预算） |
| 干净 30s 回落 | cur T 回到 floor（±1 槽） |
| 全程 loss 棘轮 | 0（loss 段 T 不升） |
| 实机 D 复测 | **3–5min**（120s 不够，慢爬假收敛教训） |

> **F4 边界（v2 决定）**：**P2 控制验收只做 0→50ms**（不撞 cap）。**delay100 归 F4/P3**，单独设计、单独验收；P2 不声称 100ms 可用。若产品要求 100ms 进 P2，F4 必须是**独立 WP**，不能作为"最小版"混进控制改动。这样快攻击验收不会撞 cap，也不把 D 的 50ms 结论外推到 100ms。

### §5.3 实机 e2e（加分项，主判据=仿真+单测+ctest）

双机 LAN+代理拓扑（基线/lab memory）：burst 可存活档 B=0.5/50、C=0.35/30（心跳判死约束 p¹⁰，lab memory）；delay `set down delay 0 50` 持续 stall 对照。报告补 **desired 与 cur tgt 双列**。

---

## §6 WP 切分与 commit 顺序

| 序 | WP | 内容 | commit |
|---|---|---|---|
| 0 | **headroom pre-step** | §2.3 headroom_ms + ptime 矩阵测 | 独立小提交（**已派，先于 P2**） |
| 1.5 | **#27 到达时间戳** | §5.1 捕获点前移 + 表征测（**P2 前修**） | 独立 mini-design→批准→实现 |
| 1 | **仿真 harness** | §5.1 虚拟时钟闭环（含 StorePlaybackStage+pull cadence）+ 轨迹断言 | test-only |
| 2 | **A1 五分类** | §3.1 per-consumer 分账（含 loss_early）+ 表征迁移 | 估计地基 |
| 3 | **A2 S10** | §3.2 乱序窗/gap 回填（先于/伴随 B） | 估计地基 |
| 4 | **B 控制动力学** | §4 快攻击(5ms/s)+衰减reserve+快降(−10ms/s)（ms 单一真相） | 控制（依赖 A1/A2） |
| 5 | **验收** | §5.2 轨迹仿真（0→50ms）+ 实机 D 复测 3-5min | doc |

**依赖**：B 依赖 A1/A2（无偏 desired）；headroom(0) 独立先行（已派）；**#27(1.5) 先于 harness/估计**（输入口径干净后 harness 才对准实机）；harness(1) 是 B 的验证前置。**F4 不在 P2**（delay100→P3 独立 WP）。

---

## §7 风险/边界/残留

- **P0-2 残留（P3）**：loss→clean_window→drift floor 间接路径（u64-only，raw_drift>400ppm 时 T 可变）。E 末 drift-507/dfloor12.4 是延迟扰动后漂移 EWMA 恢复中，**非 stall 棘轮**（stall=0）。P2 不写"任何 loss 通路都断"过强表述。
- **FEC/F4/miss 反馈/向下探测（P3+，v2 决定）**：P2 不做。T_max=cap−headroom 是安全帽；S10 修正后 delay100 desired~56 槽>cap → **delay100 归 F4/P3 独立 WP**，P2 验收只做 0→50ms 不撞 cap（§5.2）。P2 不声称 100ms 可用。
- **心跳判死（P6）**：重 burst 下 ACK 丢失致 client 优雅退出（设计退出非崩溃），会话韧性 P6。
- **#27 到达时间戳噪声（v2 决定：P2 前修 WP-1.5）**：transport-strand 派发后取 steady_clock 的自伤噪声污染 tail/stall 输入口径，P2 前先修（§5.1/§6），不只靠 harness 建模。

---

## §8 待复审开放问题（v2 已收敛项移除）

**v2 已定**：tol=2ms（ptime 独立）；快攻击 5ms/s；快降 −10ms/s；F4 归 P3（P2 只 0→50ms）；#27 P2 前修 WP-1.5；harness 含 StorePlaybackStage+pull cadence+全窗口语义。

**仍开放（复审拍板）**：
1. tol=2ms 在 5ms ptime 下若噪声大，是否 ptime-aware（待 ptime 矩阵测数据，不默认 packet_ms）。
2. S10 回填等待窗时长；乱序窗与五分类谓词交互（reorder 不得误判 loss_delay/loss_early）。
3. 衰减 reserve 的衰减时间常数（复用 30s clean 窗？独立常数？）；攻击率 5ms/s 已定。
4. 控制态单一真相 frames vs ms 取舍（frames 精确但大数；ms 直观但浮点）。
5. **#27 捕获点具体方案**（socket 完成最早点取 now vs 内核收包时间戳 SO_TIMESTAMPNS）——需独立 mini-design + 表征测钉当前噪声口径。
6. loss_early 诊断分账键名（与 loss_gap/pure_loss 计数如何并列呈现）。