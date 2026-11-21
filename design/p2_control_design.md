# P2 控制设计稿 v3.6（估计正确性地基 + 控制动力学 + 单位契约）

> 状态：**v3.6 — P2 控制/播放 CLOSED（B bf69652 快攻击/快降/reserve/frames + C7/C8 护栏全证 + WP-5 控制三条 54f9630）/ 产品 miss 预算 OPEN（user-accepted residual，不标 ≤1/min 技术达标）**。实网 D（WiFi 自然抖动 miss≈26/min）与 U[0,50]（12252/156/min）failure 数据**保留不删不改断言**。机制双路路由（用户裁定 2026-11-21）：**网络侧 late/loss 46% → P3**（估计上尾/跨度/miss 反馈，留后）；**采集侧源断档 54% → P4**（capture 加固，**accepted residual，P4 先不做**）。**P3/P4 均不启动**，待要做低延迟 WiFi/采集稳定性时再开；输出侧 headline（arr2spk≤25ms）属 **P5 另立**与本次 miss 无关。详见 §5.2 实网 D 结果注 + §6 WP-5 行。
> v3.5→v3.6 收口（用户裁定 2026-11-21，**按控制/播放验收收口，非 miss≤1/min 技术达标收口，两者分开**）：①**P2 控制/播放 CLOSED**——oow0/reanc0/freanc0（C7/C8 未击穿）、4 次采集断档+WiFi 上尾晚到均由 concealment 接住（无崩溃/无重锚风暴）、B 快攻击/快降/reserve 按预期、drop8 仅 high_water 修剪非失稳 → 271 miss **非 B 失败**。②**P2 产品 miss 预算 OPEN，用户接受残余（user-accepted residual）**，不写成「≤1/min 达标」。③**追赶机制口径纠正（关键）**：playback 追的是**缓冲水位/T 与播放节奏**，不是「把丢掉的音频追回来」；采集断档/网络晚到的包**已不可恢复，只能 conceal**；听感「接住了」≠数据恢复，**不得写「miss 被 playback 修好了」**。④miss 两路分开归属：采集侧 147/271=54%=采集链路/P4（非 P3 非 playback）；网络侧 124/271=46%=P3 估计上尾/跨度。⑤**网络侧→P3 留后、采集侧→P4 accepted residual 先不做**；U[0,50]+实网 D failure 数据保留。⑥P5 headline（arr2spk≤25ms）另立与 miss 无关。仅 doc 收口不 push，不启动 P3/P4。
> v3.4→v3.5 收口（实机 D 测量 2026-11-21）：**代表性实网 WiFi 自然抖动 D（无代理，laptop WiFi bind 192.168.120.183→desktop WiFi，~10.5min）miss≈26/min 超 ≤1/min 预算**——P2 产品 miss 在代表性实网亦 OPEN，不能标 representative CLOSED。**机制分账（源码锚定 playout_controller.cpp:1589-1642，miss=conceal_src+conceal_loss 精确闭合 271=147+124）**：①**采集侧源断档 conceal_src=147（54%）**——4 次 server WASAPI 采集停滞簇（09:04:50/09:07:38/09:09:30/09:12:30，各 7-9 次 discontinuity/~190ms）→estimator gap_ev=24→source-concealment 突发（+39/+43/+13/+52），**server net drop=0 非网络丢包**，属采集侧（P4 加固或 laptop 伪影），**P3 估计跨度修不了**；②**网络侧 late/loss conceal_loss=124=fill（46%，late=90）**——WiFi 抖动上尾 vs 薄 T~12ms（floor 主导），span_max 达 51.1ms，**与 U[0,50] harness 同根因（估计上尾覆盖不足）归 P3**。全程 oow0/reanc0/freanc0（C7/C8 守住、B 控制正常、播放健康）。**路由待用户裁定**：P3 修网络侧 46%+U[0,50]；采集侧 54% 需独立调查（WiFi 负载 DPC/NetEase glitch/WASAPI loopback 伪影），不固定归因。
> v3.3→v3.4 修正（用户裁定 2026-11-20）：**§5.2 row2 conceal-miss 预算 stimulus-split 两行**——P2 控制验收（代表性实网/真实 C/D，miss≤1/min）+ P3 鲁棒性验收（U[0,50] worst-case，miss≤1/min 为 P3 目标，before=12252/156/min 失败证据 54f9630）。**U[0,50] 漏尾归 P3**（估计跨度修正 max/上尾覆盖、miss 反馈、向下探测、F4），不在 P2 改 A1/A2。**P2 状态=控制 CLOSED / 产品 miss OPEN**，不整体 CLOSED；不得删 row2 或只改实网后宣全绿（藏最坏缺口）。实机 D 3-5min 由可选改**必做**（判产品闭环）。详见 §5.2 stimulus-split 注 + §6 WP-5 行。
> v3.2→v3.3 修正（peer 2026-11-20 裁定，B 代码保留不改）：**floor-driven fall 的 per-eval 帽是 20ms（4ms/s 是上限，非实际回落率）；实际 clean 回落由 `fall_target=max(desired, floor+reserve)` 的 30s reserve 衰减限速，约 25s；§5.2「干净 30s」从 clean 窗起点计（estimator 排水后），不是刺激沿**。理由：reserve 是安全余量，硬按 4ms/s 降会先烧余量、下次 stall 更易欠载；reserve-gated fall 更保守符合 C7 反棘轮。§2.2/§4.2/§5.2/§7/§8 措辞同步，不得把「有效 4ms/s」写成实际行为（否则 WP-5 报告自相矛盾）。
> v3.1→v3.2 修正：§4.1 残留"20ms→15s ptime 标定"句与 §5.2 frames-exact（50ms 全 ptime 10s）冲突 → 改为**退化备注**（仅退回每拍整槽量化才 15s，frames-exact 验收仍 10s）；§2.2 "量化到槽只是执行末端"措辞同步为 frames 精确累加/槽派生。对方已批准 v3.1 实质内容（关键接线/rise 触发/u16 冻结/timeline 措辞），仅此文档矛盾待修。
> v3→v3.1 修正：①**关键：`TargetInput.loss_events` 接线改 `loss_gap_events`**（现接 gap_events 含乱序→S10 回填不进 clean_window，§3.3）②快攻击触发=`desired>current` gap（含 floor/block，非 only stall/tail，§4.1）③验收 ≤10s 与 20ms 15s 矛盾→frames 精确累加 ptime 独立公式（§5.2，与点 8 耦合）④u16 冻结控制态写明（u64 才切 frames，§2.1）⑤timeline 第二子句计数措辞修正 + timeline_pause_events 后置（§3.1）。
> v2→v3 修正：①timeline 第六类（两子句）+ normal 显式排除 ②stall_threshold 继承动态 `max(5×packet_ms,15)`（规格 bug 非代码 bug）+ 先 stall 后 loss_delay ③五/六分类映射回现有三门（净增量=拆 is_loss_gap + loss_delay 进 J/tail + S10，非推倒）④两 tolerance 分开（loss_tol=2ms vs timeline_tolerance=packet_ms×N）⑤S10 回填窗时间量 50ms + 粗 ptime 乱序测 ⑥快降 anti-sawtooth 帽按 ms（算术自洽）⑦reserve 独立 `target_reserve_ms_` + 30s clean（不共享 drift_floor 计数器）⑧控制态 frames ⑨#27 asio 早戳机制 mini-design ⑩loss 分账键保留 loss_gap 总 ⑪harness 含 StorePlaybackStage+pull cadence+全窗口+噪声建模 ⑫F4 出 P2 验收（只 0→50ms）。
> **指挥 5 增加**：(a) J/tail 门表达式同但 J 的 stall 排除是结构性的（else-of-is_stall），须保留不对称 + 表征测；(b) 快降 −10ms/s 与 20ms/5s 帽矛盾（帽恒绑→有效 4ms/s），统一算术；(c) 控制相关净增量聚焦 tail（J 不进 target_ms_for，仅诊断）；(d) S10 窗是 estimator 记账侧不延迟 playback，harness 须建模 50ms 记账延迟；(e) #27 用户态最早点=IOCP 完成 dequeue 非内核 RX。
> 权威基线：`design/adaptive_latency_baseline.md`（§6 决策状态/路线图）、`design/p2_pre_stall_dt_observe_design.md`（P2pre 第一档）。
> 旧 doc（`aqua_core/doc/`、`aqua_app/cli/doc/`）禁读。
> 本稿不替代基线，只展开 P2 控制层。代码行号以 adaptive 分支当前 HEAD（b526553）为准（已源码复核）。

---

## §0 动机与收口状态

**已 CLOSED（不再动）**：
- P1 C7 止血 + WP-A…F + ah fix + 合并 e2e（基线 §9）。
- P1.2 地板去保守（a380e7b）。
- P2pre 第一档：WP-1 stall 三分类 / WP-2 now_ns dt / WP-3 observe-only 四字段（b5ef1c8，909 绿）。
- P2pre burst-loss 实机 e2e（**口径精确**）：**A–C 分类 PASS；D 分类 PASS、QoE OPEN（慢爬假收敛）；E 回落 PASS 但慢**。四消费者 per-consumer 分账实机证实（burst 丢包 stall_peak≡0 / T 不棘轮 / loss_gap 攀升；纯延迟 stall_peak≈30 / desired 升）。**D 的"分类 PASS"≠"延迟控制 PASS"**——cur T 摆率未收敛是 P2 要解决的（OPEN1）。
- **headroom pre-step（b526553，已落地 + 对方独立复核通过）**：`target_headroom_ms=20.0` 时间量、u64 `ceil(ms/packet_ms)` 派生、u16 恒 2 槽；ptime 矩阵 6 测；2ms 逐位不变；make_c7 未改；公式/投票/播放头/rate_actuator 未动；Debug/Release 915×2 全绿。详见 §2.3。

**OPEN（P2 要解决的）**：
1. **控制质量（D 段慢爬假收敛）**：纯延迟阶跃下 desired/floor ~10s 内响应（floor 10→24ms、desired→40ms），但**实际生效 cur T 被摆率限制器钉在 +1 槽/10s**（playout_controller.cpp:643 rise=2 票×5s）。D 末 cur=16 槽(32ms) vs desired=20 槽(40ms)，差 4 槽未收敛；50ms 阶跃需 ~25 槽 → ~250s。**瓶颈是 cur 摆率，不是估计**。这是 P2 第一优先。
2. **估计不对称缺陷（六分类）**：P2pre `is_loss_gap = seq_gap>1 && !source_skip && !excess_gap` 把"丢包 + 亚阈延迟(0<excess≤stall_threshold)"整体归 pure loss → 该延迟对 tail/J **不可见**；负 diff（loss_early）likewise 被漏。且 `normal=其余` 会漏掉 timeline（源暂停/marker skip）→ 污染 tail/J/arrival（v3 补第六类）。
3. **S10 乱序甄别**：`gap_events` 对瞬态 seq 缺口立即计数、不等回填（jitter_estimator.cpp:259-282）→ 乱序被当丢包 → 删 loss 快攻后 tail/gap 直方图偏低 → desired 偏低 → 快攻击会追一个偏低的 desired。**必须先于/伴随快攻击**。

**非目标（P2 不做）**：全局 ms 重命名（会毁 PacketStore 槽索引/窗口/播放头整数语义）；FEC(Opus LBRR)/F4 弹性窗/miss 反馈+向下探测（P3+）；P0-2 loss→clean_window→drift floor 间接路径（P3 评估）；GUI/Android（P6）；estimator stall_threshold 代码（已动态正确，v3 只继承不改）。

---

## §1 目标与范围

**目标函数（不变）**：min T s.t. miss 率 ≤ 1 次/分钟；LAN arr2spk ≤ 25ms 为 headline（输出侧杠杆 P5，P2 不碰）。

**P2 范围 = 两块共设计（估计地基是控制动力学的输入，不可分开验收）**：
- **A 估计正确性地基**：六分类 per-consumer 分账（§3.1，含 loss_early + timeline）+ S10 乱序/gap 回填（§3.2）。产出"无偏、按消费者口径正确"的 tail/J/arrival/stall_peak。
- **B 控制动力学**：有界快攻击 + 衰减 reserve + 快降（§4），在 A 的无偏 desired 上把 cur T 快速、有界、可回落地驱动到 desired。

**硬约束（C7 护栏，全程不可破）**：快攻击**有界**（钳 T_max）、**衰减**（reserve 随干净窗衰减，不永久棘轮）、**干净门控**（回落只认干净证据）、**绝不 loss 驱动**（P1 已删 loss 快攻，不得复活）、high_water 用 effective target/bl_ewma（P1 C7 F5 不动）。

---

## §2 单位契约（三层）+ headroom（已落地）

### §2.1 三层单位（采纳会商共识，不做全局重命名）

| 层 | 单位 | 量 | 理由 |
|---|---|---|---|
| 媒体/控制精确量 | **frames**（u64） | lead_frames / target_frames / floor_frames / H / P / A_frames | 精确、无量化损失；控制律的"差多少"按 frames/ms 算 |
| 策略/时间常数 | **ms**（double） | 5s 评估门 / 摆率时间常数 / stall_cap44 / max_plc50 / headroom20 / T_max90 / clean 窗30s / reserve / loss_tol2 / fall_step20 | 与 ptime 解耦（policy 里 stall_cap/max_plc/threshold/headroom 早已 ms 化） |
| 存储/窗口 | **slots**（u32 整数） | capacity_slots / PacketStore 索引 / play_floor / P/H 槽位 | 整数索引/位图，浮点会更糟 |

**控制状态单一真相 = frames（v3 拍板，点 8；仅 u64）**：当前 `current_target_packets_`（槽，playout_controller.cpp:629）是控制态——P2 **u64 路径**改为持有 `current_target_frames_`（u64），`target_packets = ceil(current_target_frames_ / frame_count)` 派生给 store/诊断。涨跌票/快攻击/快降按 **ms gap** 计算步长 → 折 frames **精确累加**（不每拍量化整槽）→ 末端派生槽。**ms 只做策略/公式输入，不做控制态存储**（避免浮点累积漂移；frames 整数精确）。

**u16 冻结路径控制态（v3.1 规格 3，逐位不动）**：
- **u16 继续槽状态 `current_target_packets_` + 原控制律**（纯 P、cap−2、恒 6 票 fall、无地板通道），**不切 frames**。
- `target_packets()`：u64 = `ceil(current_target_frames_/F)` 派生；**u16 仍直接是槽状态**。
- **u16 直喂测试 / C7 / U16 冻结测试不得因 frames 重构改动**（与 headroom u16 恒 2 槽同模式：frames 重构是 u64-only 分支，u16 走原 `else`）。
- WP-4 frames 重构必须 `if (has_u64_media())` 门控，u16 分支逐位保留。

**诊断口径**：同打 `tgt=17(34ms) desired=20(40ms)`（槽+ms 双显），消除"desired 当 cur"的误读（D 段教训）。

### §2.2 摆率时间常数必须 ptime 不变

当前 +1 槽/10s 在 2ms ptime = 0.2ms/s，在 20ms ptime = 2ms/s（差 10×）。P2 摆率按 **ms/s** 定义（快攻击 5ms/s、快降 20ms/拍帽=4ms/s 上限，§4），与 ptime 解耦；**frames 精确累加、槽仅派生显示**（§2.1/§5.2，非每拍整槽量化）。**验收 ±1 槽容差按 ptime 标定**（±1 槽=±packet_ms，只吸收派生量化，不改收敛拍数）。

### §2.3 headroom pre-step（已落地 b526553，对方复核通过）

**bug 实锤（修复前）**：`target_headroom_slots=10` 写死槽数，"10槽=20ms前向余量"仅 2ms 成立；`max_target_slots=cap−headroom`，cap=ceil(110/packet_ms)：

| ptime | cap(槽) | 修前 headroom | 修前 T_max(ms) | 修后 T_max(ms) |
|---|---|---|---|---|
| 2ms | 55 | 10槽=20ms | 90 ✓ | 90（逐位不变） |
| 2.5ms | 44 | 10槽=25ms | 85 | ~90 |
| 5ms | 22 | 10槽=50ms | 60 ✗ | ~90 |
| 10ms | 11 | 10槽=100ms | 10 ✗ | ~90 |
| 20ms | 6 | 10槽=200ms→1u兜底 | 20 ✗ | ~100（cap 取整，±1槽容差） |

**已实施修法**：
1. `target_headroom_slots` → `target_headroom_ms = 20.0`（playout_policy.h:145-150，时间量）。
2. `target_headroom_slots()`（controller.h:289-303）：u64 `ceil(target_headroom_ms/packet_ms)`；u16 冻结恒 2 槽；ptime≤0 兜底 0u。
3. `max_target_slots()` 仍 = cap−headroom_slots（不足兜底 1u），headroom 来自时间量 → 各 ptime 前向余量恒 ≈20ms。
4. ptime 矩阵单测 `playout_headroom_ptime_test.cpp`（5 几何 + u16 冻结 = 6 测）：headroom_ms≈20 / T_max_ms≈90 ±1 槽；非 2ms headroom≠10。

**复核结论（对方独立）**：ceil 派生/u16 恒 2/公式投票播放头 rate_actuator 未动/2ms 逐位不变/make_c7 未改/独立重建 Debug 915 Release 915 全绿/C7+U16 定向 16/16/与 6ee52d2 未混。**make_c7 用 kF=96（2ms 生产几何）本就对，bug 是缺 ptime 矩阵覆盖非测试几何错**（会商已认错收敛）。

**边界**：本 bugfix 只动 headroom/T_max 派生，与 P2 快攻击分开 commit（D 慢攻击独立：2ms 下 T_max 本已 90ms 仍 10s/槽）。**已完成，P2 控制重构在其之上**。

---

## §3 估计正确性地基（A）

### §3.1 六分类 per-consumer 分账（点 1/2/3/4）

**当前缺陷**：P2pre 三分类把 `is_loss_gap`（seq_gap>1 && !source_skip && !excess_gap）整体当 pure loss，**亚阈延迟(0<excess≤stall_threshold)被吞**；`normal=其余` 漏 timeline。

**两个独立 tolerance（点 4，不可混用）**：
- **loss_tol = 2ms**（ptime 独立常数）：判 pure_loss / loss_early / loss_delay 的 diff 边界。**不用 packet_ms**。
- **timeline_tolerance = packet_ms × JB_TIMELINE_GAP_TOLERANCE_PACKETS**（jitter_estimator.cpp:244-245，ptime 相关）：判 is_timeline_gap 第二子句的 |diff| 容差。沿用现有，不改。

**动态 stall_threshold（点 2，继承不改代码）**：`stall_threshold_ms_ = max(stall_threshold_packet_periods × packet_ms, stall_floor_ms)`（jitter_estimator.cpp:36-42；默认 packet_periods=5、floor=15）→ **2/2.5ms=15、5ms=25、10ms=50、20ms=100**。**这是规格 bug 非代码 bug**（v2 误写"15ms 生产值"仅 2ms 成立）；v3 继承 `stall_threshold_ms_`，**不改 estimator 阈值代码**。

**计算顺序（点 2，避免循环引用）**：先算 `excess_gap = stall_threshold_ms_>0 && diff_ms > stall_threshold_ms_`（STRICT >，:265-267）与 `is_stall = excess_gap && !is_timeline_gap`，**再**算 loss_delay（其谓词含 `!is_stall`）。

**六分类**（diff = diff_ms = excess = arrival_interval_ms − sender_ms；seq_gap>1 且 !source_skip 为 loss 三类的共同前提）：

| 类 | 谓词 |
|---|---|
| **timeline** | `is_timeline_gap`（两子句：`source_skip` **或** `arrival_gap && seq_contiguous && within_timeline_tolerance`，:262-263） |
| stall | `diff > stall_threshold_ms_ && !timeline` |
| pure_loss | `seq_gap>1 && !source_skip && \|diff\| ≤ loss_tol` |
| **loss_early** | `seq_gap>1 && !source_skip && diff < −loss_tol` |
| loss_delay | `seq_gap>1 && !source_skip && loss_tol < diff ≤ stall_threshold_ms_ && !stall` |
| normal | 其余 **&& !timeline**（显式排除，点 1） |

> **timeline 第六类（点 1）**：v2 `normal=其余` 会把 timeline（源暂停 seq 连续大间隔 / marker skip）漏进 tail/J/arrival。第六类显式捕获**两子句**：①source_skip（marker_preceded，:259）②seq 连续的源暂停（RAW arrival 大、diff≈0、within_timeline_tolerance，I1 保 RAW）。timeline **不进 tail/J/arrival/stall_peak**。补 source pause / marker skip 测试。
> **计数措辞修正（v3.1）**：`timeline_gap_events` 当前**只在 `seq_gap>1 && source_skip` 分支自增**（:274-276）；**第二子句（seq 连续源暂停，seq_gap==1）只 log（:306）不自增 timeline_gap_events**。故"timeline 只进 timeline_gap 计数"对第二子句不准确。若需观测源暂停频次，**新增 `timeline_pause_events`（后置，不影响控制）**；v3.1 不强制。
> **loss_early（负 diff）**：包到得比发送时间轴早，不是真实抖动，与 pure_loss 同口径**不进 tail/J/arrival**，gap/loss 计数保留。tol 在 2/2.5/5/10/20ms 上测；若 5ms 下噪声大再讨论 ptime-aware，不默认 packet_ms。

**per-consumer 口径 + 现有门映射（点 3，关键代码事实：J/tail 吃 diff_ms=excess，arrival 吃 RAW arrival_interval）**：

| 消费者 | 现门（代码） | 现收 | v3 门 | v3 收 | 净增量 |
|---|---|---|---|---|---|
| **J(jitter)** | `if(is_stall){…} else if(!timeline && !loss_gap)`（:326/:346） | normal | else 内 `!timeline && !pure_loss && !loss_early` | normal + **loss_delay** | 拆 loss_gap + 放行 loss_delay |
| **tail_p99** | `if(!timeline && !loss_gap)`（:412，独立） | normal + stall | `!timeline && !pure_loss && !loss_early` | normal + stall + **loss_delay** | 同上 |
| **arrival_gap** | `if(!timeline && !stall && !loss_gap)`（:455） | **只 normal** | **完全不变** | 只 normal | 无 |
| **stall_peak** | 只 stall（:326-337，WP-1） | 只 stall | **完全不变** | 只 stall | 无 |
| **gap_events** | 全量非 marker seq 缺口（:291） | 全量 | **完全不变**（S10 只改判 loss 时机，§3.2） | 全量 | 无 |
| pure_loss + loss_early | — | 不进 tail/J/arrival | 同 | 不进 | 分账键新增（§9） |

> **指挥增加 (a)——J/tail 不对称是结构性的，必须保留**：J 与 tail 的 v3 类排除表达式**相同**（`!timeline && !pure && !early`），但 **J 必须留在 `else of if(is_stall)` 结构里**（:326/:346）才排除 stall（J=normal+loss_delay，**不含 stall**）；tail 是独立 if（:412），stall 通过（tail=normal+stall+loss_delay）。**若把 J 重构成独立门用同表达式，J 会误吸 stall**——这是回归红线。表征测：**stall 样本 → J 不动、tail 动**；loss_delay 样本 → J 动、tail 动、arrival 不动。
> **指挥增加 (c)——控制相关净增量聚焦 tail**：`target_ms_for` 吃 `tail_p99_ms / stall_peak_ms / block_ms(=arrival_gap_p99)`（playout_controller.cpp:608），**不吃 jitter_ms**。J（jitter_ms_out_）只进 est 诊断块。故 **loss_delay→tail 才是控制相关改动**（抬 tail_p99→desired）；loss_delay→J 仅诊断、低风险；arrival 门不变→block 输入不变。回归测试重心放 **tail/stall/arrival**，J 次要。
> **理由**：pure_loss |diff|≈0 稀释 tail 尾部（:411 注释）；loss_early 负 diff 非真实抖动；loss_delay 是"丢包伴随的真实延迟"（excess=arrival−sender，sender 已含丢失包时长，故 excess 是净延迟非 loss 跨度），tail/J 应见、arrival 不应见其 RAW 跨度。

**表征测试迁移**：P2pre 4 条 `JitterEstimatorP2preCharacterizationTest` 钉当前语义（临时锚点），P2 落地后随新语义更新/移除（会商已定）。**新增锚点**：六分类边界（loss_tol=2ms 两侧 / stall_threshold 各 ptime 15/15/25/50/100 边界）+ J/tail stall 不对称 + timeline 两子句 + loss_delay 进 J/tail 不进 arrival。

### §3.2 S10 乱序甄别 + gap 回填（点 5）

**缺陷**：gap_events 对瞬态 seq 缺口立即计数、不等回填（:259-282）→ 乱序当丢包 → tail/gap 直方图偏低 → desired 偏低。

**修法**：利用已有乱序窗基础设施 `window_bits_`（:173-197），seq 缺口先入窗等待回填，**回填到达则不计 loss**；超窗未回填才判真丢包。乱序与真丢包分离计数。

**回填窗 = 时间量 50ms（点 5）**：`window_bits_` 的 64 包是**存储上限非语义窗**；语义回填等待窗 = **50ms**（时间量，ptime 解耦）。
- **粗 ptime 乱序测**：2/5/20ms 各注入乱序，断言回填窗内乱序不计 loss。
- **20ms 边界**：50ms = 2.5 包；若 3 包(60ms)乱序被误判 loss，则窗改 `max(50ms, 3×packet_ms)`（**数据定，不预设**）。
- **指挥增加 (d)——窗是 estimator 记账侧，不延迟 playback**：回填窗只决定"何时把 seq 缺口判 loss vs reorder"，**与 PacketStore 播放投递无关**（不推迟音频）。loss/gap 计数延迟至多 50ms；loss 已不驱动 T（P1 删快攻），对控制良性。**harness 须建模这 50ms 记账延迟**（§5.1），否则仿真 loss 计数时序与实机差。

**时序约束**：S10 **必须先于/伴随快攻击**落地——否则快攻击追一个被乱序压低的 desired，越追越偏低。

**待复审**：乱序窗与六分类谓词交互（reorder 回填后不应误判 loss_delay/loss_early）；50ms 窗与 reanchor_after_rejects/抖动量级权衡（粗 ptime 测数据定）。

### §3.3 loss_events 接线修复（v3.1 关键，S10 验收命门）

**缺口实锤**：`TargetInput.loss_events` 现接 `estimates.gap_events`（client_runtime.cpp:893 第三字段）。`loss_events` 唯一用途 = clean_window（playout_controller.cpp:567 `loss_clean = loss_events==上次值` → :572 喂 drift floor clean 窗；:518 注释"loss_events 只保留 clean_window 用途，不再驱动 T"）。而 `gap_events`（jitter_estimator.cpp:291）计**所有非 marker seq 缺口含瞬态乱序**，§9 又定 gap_events 全量不变。两者合取 → **乱序先 gap_events++ → S10 回填后 loss_gap_events 不增 → 但 loss_events 仍拿 gap_events → loss_clean=false → drift floor clean 窗仍被重置 → S10 想避免的"乱序污染 clean"没真正发生**。

**修法（接线 + 回填一起落，归 A2/S10 WP）**：
```
TargetInput.loss_events = estimates.loss_gap_events   // 回填后已剔 reorder（:527 已发布，无需新字段）
gap_events 只留诊断/全量统计（不进 loss_events）
```
- `loss_gap_events`（:296）只计 `is_loss_gap`；S10 回填使瞬态乱序**不计 loss_gap**（gap_events 仍计，诊断全量）。
- **语义澄清（非阻塞）**：`is_loss_gap = !excess_gap`，故 loss_gap_events = pure+early+delay（diff≤stall_threshold），**不含 stall 伴随缺口**（excess_gap）。但 clean 窗是 `loss_clean && stall_clean && state_clean` 合取（:572），`stall_clean = stall_peak_ms<=0`（:568）——stall 伴随缺口抬 stall_peak → stall_clean=false 兜住，**改接线不漏判 stall，clean 窗仍受保护**。

**验收测（S10 核心，非命名）**：
- 乱序回填后 `loss_events` 不增、drift floor clean 窗不重置（drift_floor_clean_votes_ 不清零）。
- 真丢包（超窗未回填）`loss_events` 增、clean 窗重置。
- stall 伴随缺口（excess_gap）→ loss_events 不增但 stall_clean=false → clean 窗仍重置（合取保护）。

---

## §4 控制动力学（B）

### §4.1 有界快攻击（rise）

**当前**：desired>current → rise_votes++ ≥2 → current+1 槽（:638-660），即 +1 槽/10s。

**P2**：按 **ms/s 攻击率**攻击，而非固定 +1 槽：
- `max_rise_rate_ms_per_s = 5`。每评估拍（5s）rise 步长 = `min(gap_ms, 5×5s=25ms)`，gap_ms = desired_ms − current_ms，折 **frames 精确累加**（`step_frames=min(gap_frames, 25ms×rate)`，不每拍量化整槽），`target_packets=ceil(frames/F)` 仅派生显示（点 8，§2.1）。
- **算术自洽（frames-exact，ptime 独立）**：25ms/5s = 5ms/s → 50ms 阶跃 = 2400 frames、每拍 +1200 frames → **2 拍=10s，全 ptime 一致**（验收公式与前置见 §5.2）。
- **退化备注（非验收口径）**：**仅当实现退回每拍整槽量化**（旧槽态病）时，20ms ptime 下 25ms 步长→1 槽=20ms、50ms 需 3 拍 ~15s。**frames-exact 口径下验收仍为 10s（§5.2），不取 15s**；±1 槽容差只吸收派生显示量化（±packet_ms），不改收敛拍数。
- **衰减 reserve（点 7，独立计数器）**：攻击买入的余量存 `target_reserve_ms_`（**独立字段**），随 **30s clean 窗**衰减，不永久持有 → 不棘轮。**不共享 `drift_floor_clean_votes_` 计数器**（共享 clean **判据**可以——loss_clean && stall_clean && state_clean，:566-568；但 reserve 的衰减票独立计，避免与 drift floor 的 clean 票互相干扰）。
- **触发条件（v3.1 规格 1 修正）**：rise 触发 = **`desired_ms > current_ms` 的 gap**（代码事实 playout_controller.cpp:639 `if (desired > current)`）。desired 来自 `target_ms_for(tail_p99, stall_peak, block, floor)`（:609）——**floor/block 单独抬 desired 也触发快攻击**，不只 stall/tail。v3 "only stall/tail" 措辞错（会漏 D 的 floor 10→24/block16 驱动→仍慢爬），废弃。
- **唯一禁止**：**`loss_events` 直接驱动 rise**（P1 已删 loss 快攻不得复活）。loss_events 只进 clean_window（§3.3），不进 target_ms_for/rise，故 desired>current 触发天然 loss-无关。
- **floor/block-only step harness 测（v3.1 新增）**：无 stall、纯 floor/block 抬 desired 的阶跃，断言快攻击按 5ms/s 收敛（非 10s/槽慢爬）。若决定 floor/block 只走普通投票，须写明并解释 D 的 50ms 阶跃为何不靠它（本稿取快攻击统一覆盖 desired gap）。
- **C7/C8 护栏保留**：rise 钳 `max_target_slots`（:648）、desired 钳 T_max（:616）、地板钳 T_max（:597）全部不动。

### §4.2 快降（fall，指挥增加 (b) 算术自洽）

**当前**：地板驱动 2 票/10s −1 槽，抖动驱动 6 票/30s −1 槽（:632/667）。E 段 40→14ms 用 ~120s。

**P2（ms 单一真相 + anti-sawtooth 帽，点 6）**：
- 干净窗下快降，每 5s 评估步长 = `min(gap_ms, max_fall_step_ms)`，**`max_fall_step_ms = 20ms`（时间量，非槽）**，折 frames 累减，末端量化到槽。
- **帽是上限，非实际回落率（v3.3 peer 裁定）**：20ms/拍 = **4ms/s 上限**（理论 `max_fall_rate_ms_per_s=10`→50ms/5s 仅标注，不让实现以为一拍降 50ms）。**实际 clean 回落由 reserve 门控限速**：`fall_target = max(desired_frames, floor_frames + reserve_frames)`，reserve 随 30s clean 窗线性衰减（6 拍），故 clean 回落约 **25s**（reserve 衰减绑定，20ms 帽少绑定）。**不得把「有效 4ms/s」写成实际行为**。
- **reserve-gated 理由（peer 2026-11-20）**：reserve 是攻击买入的安全余量；若硬按 4ms/s 降会先烧掉余量，下一次 stall 更易再欠载。reserve-gated fall 更保守，符合 C7 反棘轮。
- **anti-sawtooth 理由**：2ms 下一拍降 50ms=25 槽 → DropToTarget 一次丢 25 槽音频可闻；帽 20ms=10 槽更平滑。
- **30s 回落验算（v3.3 按 reserve 限速重标）**：clean 窗起点（estimator 排水 stall_peak==0 && desired==floor，约刺激沿+10s）后，reserve 6 拍线性衰减→约 25-30s 达 floor±1。实证 RecoveryFall golden clean 锚 t190→t215=**25s≤30s** ✓。**「干净 30s」从 clean 窗起点计，非刺激沿**（脏窗不衰减 reserve，物理正确）。
- **粗 ptime 上限矩阵（点 6）**：2/2.5/5/10/20ms 各测每拍降步长 ≤20ms（量化 ±1 槽），20ms ptime 下 20ms=1 槽（最粗，帽即 1 槽/拍）。
- 抖动驱动下降仍保留 anti-sawtooth 慢放（避免追抖动来回摆）。

### §4.3 C7 护栏硬约束（验收红线）

快攻击/快降全程：
- 有界：cur ≤ T_max（任何 ptime）。
- 衰减：reserve 随 30s clean 窗衰减，无永久棘轮。
- 干净门控：回落只认干净证据（loss_clean && stall_clean && state_clean，:566-568）。
- 非 loss 驱动：loss_events 不进 rise。
- high_water 用 bl_ewma + effective target（P1 C7 F5 不动）。
- 结构判据（P1 口径继承）：media 无 >1s 冻结 / epoch 停周期自增 / clear ≤5s 出声 / T 单调回落。

---

## §5 验证方法

### §5.1 确定性闭环仿真 harness（P2 前置，点 11）

**动机**：基线 §V6.4 已证实**实机注入淹没小改进**（注入>>自伤，刺激主导），控制动力学的边际收益在实机难分辨。

**harness（点 11，补全闭环组件）**：虚拟时钟驱动 **`JitterEstimator + PlayoutController + PacketStore + StorePlaybackStage` + 虚拟 pull cadence** 闭环，确定性喂到达序列（可控 delay/loss/reorder/burst），断言 **cur T 轨迹 + 实际缓冲 lead/BL/rate**。无网络/设备噪声，可复现、可回归。
> **必须含 StorePlaybackStage**（playout_store_stage.h:57，pull/PI dt/rate/lead/BL 都在这层）：只包三件套会让 T 跳、lead/BL/rate 不跟，测不到"T 轨迹"和"实际缓冲"。pull cadence 至少最小版建模（虚拟设备回调节奏），**全窗口语义建模**（Q8 收敛：全窗口 + pull cadence）。
> **S10 记账延迟建模（指挥增加 (d)）**：harness 须建模 §3.2 的 50ms loss 记账延迟，使仿真 loss/gap 计数时序与实机一致。
> **#27 噪声建模（点 11）**：#27 先于 harness（输入口径干净后 harness 才对准实机）**或** harness 显式建模当前 strand 排队噪声（参数化，可仿真 pre/post-#27 两口径）。**不能口径漂移**——harness 的 arrival 噪声口径必须与实机当前（或 #27 修后）一致，二选一并写明。

**到达时间戳噪声（#27，WP-1.5，P2 前修，点 9 + 指挥增加 (e)）**：
- **现状**：`arrival_ns` 在 udp_client.cpp:200-203 于 **transport-strand 收包 handler 内**取 `steady_clock::now()`（:486 注释明示 handler 跑在 transport strand，asio `bind_executor(strand)`）→ 含 strand 派发排队延迟 → arrival_interval 自伤噪声 → **tail/stall 输入口径污染**。
- **asio 机制（点 9，非简单挪一行）**：收包**完成 handler 挂 io_context executor**（不绑 strand），handler 内**先取 `now()`**，**再 post 进 strand 并携带该戳**。这样早戳在 strand 排队**之前**取，隔离排队延迟。**不是把 :200 那行往上挪**——bind_executor 使 handler 本就跑在 strand 上，必须改 executor 绑定 + post 携戳。
- **指挥增加 (e)——用户态最早点 = IOCP 完成 dequeue，非内核 RX**：早戳仍含内核→用户态完成端口 dequeue 延迟，只是不含 strand 排队。早戳 vs strand 内戳隔离的是 **strand 排队那一段**；剩余 IOCP dequeue 是用户态不可避免底噪，非 #27 能修。
- **测量先行（点 9）**：量化早戳 vs strand 内戳的排队延迟分布。**Windows 不假设 SO_TIMESTAMPNS**（无此 socket 选项），先用户态。**若 strand 排队 <0.5ms → 降级为 harness 建模噪声**（不修代码，避免无收益改动）；≥0.5ms 才修。
- **✅ 测量裁定（2026-11-20，WP-1.5a 实机三相 293 窗，peer+用户批准）**：arrival_noise p99≈16–22µs（A 干净/B CPU100%/C 应力+delay），**0/293 窗 ≥0.5ms 门控，全局 max 298µs<500µs**；queue_only p99 10–16µs 独立非零分布；零丢包三相 PASS。有效性闭环：1.5a-pre rehearsal（off-strand+拥塞 queue_only 83–95ms）+ 生产拥塞表征测（60ms strand 阻塞 queue_only/arrival_noise≥20ms PASS，判别假低）+ receive 自身不制造排队（其它 strand 任务占用已被 queue_only p99 覆盖）。**→ 走 1.5c 降级：1.5b 早戳修代码取消；harness 参数化建模 arrival_noise（p50≈10µs/p99≈16–22µs/保守 max≈298µs B 相），口径=实机当前 :200 戳（含 arrival_noise），不漂移**。生产宏 AQUA_ARRIVAL_EARLY_MEASURE 默认 OFF 逐位等价已就位。详见 design/p2_wp15_arrival_timestamp_design.md §8 + temp/p15a_validity_report.md。
- **表征测试先行**钉当前噪声口径。**需独立 mini-design + 批准后实现**（§6 WP-1.5，可与 v3 并行起草，实现等 v3 批准）。

### §5.2 轨迹验收判据（替代"末值收敛"误读，点 12）

| 判据 | 阈值 |
|---|---|
| 0→50ms 阶跃 | cur T 进 desired±1 槽 **≤ `ceil(gap_ms/25ms)×5s`**（50ms→**10s，ptime 独立**；frames 精确累加前置，见下） |
| 爬升期 conceal-miss（**P2 控制验收**，代表性实网/真实 C/D） | ≤1 次/分钟（预算）；**stimulus-qualified（v3.4）：适用代表性实网小抖动，非 U[0,50] 最坏合成** |
| 爬升期 conceal-miss（**P3 鲁棒性验收**，U[0,50] worst-case） | ≤1 次/分钟为 **P3 目标**；当前 baseline **before=爬升 12252/min、最安静 jitter 分钟 156/min、恢复 0**（54f9630 表征，**失败证据非绿过**）；归 P3 估计跨度/miss 反馈/向下探测/F4，**不在 P2 改 A1/A2** |
| 干净 30s 回落 | cur T 回到 floor（±1 槽）；**从 clean 窗起点计（非刺激沿），实际由 reserve 30s 衰减限速约 25s（v3.3）** |
| 全程 loss 棘轮 | 0（loss 段 T 不升） |
| 实机 D 复测 | **✅ 已测（v3.5，2026-11-21，WiFi 自然抖动无代理 ~10.5min）：miss≈26/min（271 槽）≫≤1/min → 产品 miss OPEN（user-accepted residual，不标技术达标）**。机制双路：采集侧源断档 54%（conceal_src=147，4 次采集停滞簇，net drop=0）+ 网络侧 late/loss 46%（conceal_loss=124，late=90，span_max 51.1ms）。**v3.6 终路由：网络侧→P3 留后、采集侧→P4 accepted residual 先不做；控制/播放 CLOSED**。详见下方实网 D 结果注 |

> **stimulus-split + P2 状态（v3.4，用户裁定 2026-11-20）**：WP-5 控制三条 PASS（爬升 6s/clean 锚+25s 回落/reserve 14→0 无棘轮/oow0），但 **U[0,50] 最坏合成刺激下 miss 超预算 3 个数量级是真实缺口**——根因 desired~18-19 槽=36-38ms **< 50ms 抖动跨度**，上尾迟到成洞；**B 快攻击/快降/reserve 只把 cur 追到 desired，desired 本身不够 B 无法修**，属估计 sizing/跨度覆盖非 B 动力学。裁定：**选项 2 口径 + 选项 1 归属配对**——row2 拆 stimulus-qualified 两行（上表），U[0,50] 漏尾归 P3（估计跨度修正 max/上尾覆盖、miss 反馈、向下探测、F4 弹性边界），不在 P2 回头改 A1/A2。**P2 状态=控制动力学 CLOSED / 产品 miss 预算 OPEN**；**P2 整体不宣布 CLOSED**，直到至少满足其一：①代表性实网 C/D miss≤1/min；②P3 跨度/miss 反馈把 U[0,50] 拉回预算。**不得删 row2 或只改「实网」后宣全绿（等于藏最坏缺口）**。54f9630 是 row2 失败证据 artifact，不放宽断言、不改生产硬过。**（v3.6 收口 2026-11-21 取代「整体不 CLOSED 直到①②」前置：用户接受残余 → 控制/播放 CLOSED、产品 miss OPEN（user-accepted residual，不标技术达标）；网络侧 46%→P3 留后、采集侧 54%→P4 accepted residual 先不做；row2 failure 数据仍保留不删。）**

> **实网 D 结果（v3.5，2026-11-21，代表性 WiFi 自然抖动）**：拓扑 laptop server `--ipv4 192.168.120.183 --capture loopback --log-level trace`（WiFi bind，ah-fix build）→ desktop client `--rpc-ip 192.168.120.183 --request-codec pcm --request-packet-ms 2 --jb-capacity-ms 110`（WiFi 直连，**无代理无注入**），SSH 控制走 LAN。用户网易云正常播放（无切歌刺激）。运行 09:02:01→09:12:35 ~10.5min（300s 计时窗 09:02:39→09:07:39 含在内，编排延迟延长）。server cstate=active 全程 558 快照（无 quiescent，非采集饥饿），net drop=0（无真实网络丢包）。
> **总量**：miss=271、late=90、conceal_src=147、conceal_loss=124=fill、gap_ev=24、oow=0、reanc=0、freanc=0、po.drop=8（high_water 修剪）、epoch=8。**overall≈25.8/min，稳态（t≥60s）≈26/min ≫ ≤1/min**。
> **机制分账（源码锚定 playout_controller.cpp:1589-1642：`is_source=source_silence_‖P<source_gap_until_media_`→conceal_source_slots_，否则网络丢包→conceal_loss_slots_，两路均 missing_slots+=；miss=conceal_src+conceal_loss 精确闭合 271=147+124）**：
> | 路 | 槽数 | 占比 | 证据 | 归属 |
> |---|---|---|---|---|
> | 采集侧源断档 | conceal_src=147 | 54% | 4 次 server 采集停滞簇（09:04:50/09:07:38/09:09:30/09:12:30，各 7-9 discontinuity/~190ms）→gap_ev 突发（+7/+7/+2/+8=24）→conceal_src 突发（+39/+43/+13/+52），时间锁定；net drop=0 | **采集侧（P4 加固/laptop WASAPI 伪影），P3 估计跨度修不了** |
> | 网络侧 late/loss | conceal_loss=124=fill | 46% | late=90（trickle min1+10/min4+21/min8+38），WiFi 抖动上尾 vs 薄 T~12ms（floor 主导），span_max 51.1ms（09:10:51 到达跨度离群→tgt 14→40） | **P3 估计上尾覆盖/miss 反馈（与 U[0,50] harness 同根因）** |
> **裁定（v3.6 用户收口 2026-11-21，按控制/播放验收非 miss 技术达标）**：代表性实网 WiFi D 超预算 → **P2 产品 miss 预算 OPEN（user-accepted residual），不标 ≤1/min 技术达标、不标 representative CLOSED**；但 **P2 控制/播放 CLOSED**（oow0/reanc0/freanc0 → C7/C8 未击穿、B 快攻击/快降/reserve 按预期、drop8 仅 high_water 修剪、4 次采集断档+WiFi 上尾均由 concealment 接住无崩溃/无重锚风暴 → 271 miss 非 B 失败）。**终路由（分开归属）**：**网络侧 46%（conceal_loss=124，late90/span_max51.1ms）→ P3**（估计上尾/跨度/miss 反馈，与 U[0,50] harness 同根因，**留后不启动**）；**采集侧 54%（conceal_src=147，4 次 server 采集停滞簇，net drop=0，非网络非估计 sizing）→ P4**（capture 加固，**accepted residual，P4 先不做**；根因 WiFi 负载 DPC/NetEase glitch/loopback 伪影待 P4 开启时再查）。**追赶机制口径（不得过强）**：playback 追的是**缓冲水位/T 与播放节奏**，非「追回丢失音频」；断档/晚到包**已不可恢复只能 conceal**，听感「接住了」≠数据恢复，**不得写「miss 被 playback 修好了」**。**U[0,50]+实网 D failure 数据保留不删不改断言**；P3/P4 均不启动（待低延迟 WiFi/采集稳定性需求再开）；输出侧 headline arr2spk≤25ms 属 **P5 另立**与 miss 无关。日志 temp/wp5d_client.log+stdout、temp/wp5d_server.log、分析 temp/analyze_wp5d.py。

> **优先级裁定（用户 2026-11-21，v3.6 收口后补充；双口径不变，仅定后续优先级）**：**capture 是不可修的上游天花板，playback 已做到该做的，不再让 playback 为 capture 背 miss KPI**。①**P3 不是 P2 产品 miss 的 closure 手段**——即使 P3 把网络侧 46% 全修掉，总 miss 仍被采集侧 54% 压住，**不可能回到 ≤1/min**；故 P3 重定位为**可选「网络侧体验优化」**（WiFi 强鲁棒性），**留后、不用它承诺 ≤1/min**，以后要做再开设计。②**P4 capture accepted residual**——若只能换硬件/换采集路径则投入产出比低，**先不做**，除非换采集路径/硬件否则不投入。③**下一步优先 P5 输出侧**——clean 段 arr2spk≈29.5ms，瓶颈是 **endpoint+callback 非 T**；**P5 是唯一还能由软件控制、且不影响 capture 的 headline 杠杆**；若目标仍是 LAN arr2spk≤25ms，**P5 先于 P3/P4**。④**P6 可选**（会话/心跳/健康提示，UI 区分「源断档」vs「网络晚到」有价值）**但不是现在**。**miss 两路永远分开说**：采集侧 54%=P4/采集链路（playback 修不了）；网络侧 46%=P3 估计上尾（playback 只能 conceal 不能恢复数据）；追赶=追水位/T/节奏非追回音频（不得写「miss 被 playback 修好」）。

> **验收公式与 frames 控制态耦合（v3.1 规格 2，解决 ≤10s vs 20ms 15s 矛盾）**：
> "20ms→15s" 的前提是 **rise 每拍量化整槽**（旧槽态：25ms 步长→1 槽=20ms，50ms 需 3 拍）。但**点 8 已把控制态改 frames**：rise 按 `step_frames = min(gap_frames, 25ms×sample_rate/1000)` **精确累加**，`target_packets=ceil(frames/F)` 只派生显示。故 50ms gap=2400 frames、每拍 +1200 frames → **2 拍=10s，ptime 无关**；20ms 下 eval1 后派生 ceil(1200/960)=2 槽 vs desired 3 槽，**差 1 槽已进 ±1 容差**。
> **验收公式**：`收敛 ≤ ceil(gap_ms / (max_rise_rate_ms_per_s×5s)) × 5s = ceil(gap_ms/25ms)×5s`（frames 精确、ptime 独立）；±1 槽容差吸收派生量化。**前置 = frames 精确累加（点 8）**——若实现退回每拍整槽量化，20ms 才退化 ~15s（那是旧槽态病，非 frames 态）。harness 按公式逐 ptime 断言（2/2.5/5/10/20ms 均 50ms→10s）。
> 对方建议 `max(10s, ceil(gap_ms/5ms)×5s)` 量纲错（50ms/5ms×5s=50s），弃用；分档 ≤15s@20ms 仅作"退回整槽量化"的退化备注，非 frames 态验收口径。
> **快降公式（v3.3 帽上限 vs 实际）**：fall frames 精确，**帽上限** `≤ ceil(gap_ms/20ms)×5s`（90→12ms=78ms→4 拍=20s，ptime 独立）——**仅当 reserve 不绑定时成立**。**实际 clean 回落由 `fall_target=max(desired, floor+reserve)` 的 30s reserve 衰减限速，约 25s（从 clean 窗起点计）**，20ms 帽少绑定。验收按 clean 锚 +30s 断言（实证 25s），不按 4ms/s 帽公式断言实际回落率（§4.2）。

> **F4 边界（点 12）**：**P2 控制验收只做 0→50ms**（不撞 cap）。**delay100 归 F4/P3**，单独设计、单独验收；P2 不声称 100ms 可用。S10 修正后 delay100 desired~56 槽>cap(55) → 必须 F4 弹性窗。若产品要求 100ms 进 P2，F4 必须是**独立 WP**，不能作"最小版"混进控制改动。

### §5.3 实机 e2e（控制验收主判据=仿真+单测+ctest；**产品 miss 闭环判据=代表性实网 D，v3.4 必做**）

> **v3.4**：控制动力学三条主判据仍是 harness/ctest；但 **P2 产品 miss 预算是否闭环必须由代表性实网（LAN/WiFi 真实小抖动，非 U[0,50] 最坏合成）实机 D 3-5min 判定**——实网 miss≤1/min→P2 可标 representative network CLOSED/worst-case P3；超→直接进 P3。U[0,50] worst-case 的 miss 缺口归 P3，不要求 P2 实机复现该最坏档来判产品闭环。
> **v3.5 实网 D 已测（WiFi 自然抖动 ~10.5min）：miss≈26/min 超预算 → representative network 亦 OPEN**。机制双路（采集侧源断档 54% + 网络侧 late/loss 46%），网络侧归 P3、采集侧独立待裁定（详 §5.2 实网 D 结果注）。**「超→进 P3」分支触发，但 P3 单独修仅覆盖网络侧 46%；采集侧 54% 需独立路由（用户裁定）**。
> **v3.6 用户收口（2026-11-21）**：**P2 控制/播放 CLOSED / 产品 miss OPEN（user-accepted residual，不标 ≤1/min 技术达标）**。终路由：网络侧 46%→P3（留后）、采集侧 54%→P4（accepted residual，先不做）；P3/P4 均不启动。追赶机制口径：playback 追水位/T/节奏，conceal≠数据恢复，不得写「miss 被 playback 修好」。failure 数据保留。P5 headline（arr2spk≤25ms）另立。

双机 LAN+代理拓扑（基线/lab memory）：burst 可存活档 B=0.5/50、C=0.35/30（心跳判死约束 p¹⁰，lab memory）；delay `set down delay 0 50` 持续 stall 对照。报告补 **desired 与 cur tgt 双列**。

---

## §6 WP 切分与 commit 顺序

| 序 | WP | 内容 | commit | 状态 |
|---|---|---|---|---|
| 0 | **headroom pre-step** | §2.3 headroom_ms + ptime 矩阵测 | 独立小提交 | **已完成 b526553（复核通过）** |
| 1.5 | **#27 到达时间戳** | §5.1 asio 早戳机制 + 排队测量 + <0.5ms 降级门 + 表征测 | 独立 mini-design→批准→实现 | **✅ 测量完成→1.5c 降级批准（2026-11-20）；1.5b 取消；生产宏 OFF 已就位；harness 噪声建模随 WP1** |
| 1 | **仿真 harness** | §5.1 虚拟时钟闭环（StorePlaybackStage+pull cadence+全窗口+S10 记账延迟+#27 噪声口径）+ 轨迹断言 | test-only | **✅ WP-1 收口（2f9b838，指挥独立审核）**：真实生产类闭环、push 序+TargetInput 八字段逐字镜像 ClientRuntime、零墙钟固定种子逐位确定；pre-B golden baseline 复现 C/D/E 慢爬（+1槽/10s、120s gap=4 未收敛、地板慢降）供 B 翻转；1.5c 噪声模型校准 p50≈10/p99≈20/max≈294µs，clean ON/OFF 轨迹逐位同（1.5c 收口证据随此提交，无空提交）；S10 50ms 记账延迟 hook（仅记账不动播放）。Debug/Release 各 935/935（919+16 新）0 disabled、宏 OFF、flake×3 双配置零失败、零生产改动。**B 验证前置已就绪** |
| 2 | **A1 六分类** | §3.1 per-consumer 分账（loss_early+timeline）+ 现有门映射 + J/tail 不对称表征 + 表征迁移 | 估计地基 | **✅ CLOSED（0828916，指挥独立审核+双配置 ctest）**：六分类谓词逐字对齐 §3.1、先 stall 后 loss_delay、loss_tol=2ms ptime 独立、阈值代码继承不改；J 留 else of is_stall（红线）/tail 独立同表达式收 stall+loss_delay/arrival·stall_peak·gap_events 门不变/loss_gap 总账逐位等价（三账互斥和=总账）；分账键末尾追加保 ABI（C API/JNI/GUI 后置）；4 表征迁移+9 SixWay 新锚点（timeline 两子句/loss_early/±2ms 取等/ptime 矩阵 15/15/25/50/100 STRICT>/分账和=总账/总账 diff 扫掠等价）。Debug/Release 各 944/944（935+9）0 disabled、宏 OFF、flake×3 双配置零失败、clean/delay-no-loss harness 逐位不变、零控制律改动。**未动 loss_events 接线(A2)/S10/target 公式投票播放头 rate(B)/u16** |
| 3 | **A2 S10 + loss_events 接线** | §3.2 乱序窗 50ms/gap 回填 + 粗 ptime 乱序测 + **§3.3 loss_events 改接 loss_gap_events + clean 窗验收测**（先于/伴随 B） | 估计地基 | **✅ CLOSED（指挥独立审核+双配置 ctest）**：estimator 延迟承诺 pending 固定环 32（零分配 RT 契约，溢出强制承诺最旧=存储护栏非语义窗）；有效窗=max(JB_REORDER_BACKFILL_MS=50ms,3×packet_ms) 时间量（20ms 3 包边界对照实验实证：平窗 50ms 误计 1 包、max=60ms 全回填）；observe 顶部每包 flush deadline<=arrival、behind reordered 分支按 seq 范围抵扣 unfilled（duplicate/late 不抵扣）；gap_events/missing_packets 即时全量不变（§9）、loss_gap_*（含三分账）延迟承诺、class 随观测拍 A1 谓词沿用（class3=stall 关闭只计总账保 A1 口径）；client_runtime TargetInput.loss_events 改接 loss_gap_events（tracker.publish gap_events 确认纯诊断 dsc.loss_events 不动）；controller.cpp 零逻辑改动（仅 .h 注释）。A1 谓词/顺序/J else-of-is_stall/tail·arrival·stall_peak 门零改动；A1 立即总账测 flush-aware 合法更新（重复包探针 +200ms，behind 早退不动时间统计，谓词不改）。10 S10 新测（窗内/超窗自然到期/部分回填/重复抵扣/ptime 矩阵 50/50/60/20ms 边界/stall 不入 pending/reset 清/分账随承诺/环溢出）+3 clean 窗验收（真实 controller+estimator 先收敛 18ms：乱序回填不清票含反事实旧接线弹 34ms/真丢包清票须重攒 6 票/stall 合取保护）+2 PostA2（clean 跨接线开关逐位同/delay-only 每拍 fed==0）；harness 默认 OFF 保 pre-B golden 逐位不变、reorder golden 合法翻转（loss_gap>1000→0）、S10 hook 重语境（post-A2 ON+delay0 避免双延迟+legacy leg）。Debug/Release 各 959/959（944+15）0 disabled、宏 OFF、flake×3 双配置 100/100 零失败、clean/delay-no-loss 逐位不变。**未动 A1 谓词/controller rise·fall·投票·播放头·rate·target 公式(B)/u16** |
| 4 | **B 控制动力学** | §4 快攻击 5ms/s + 独立 reserve + 快降 20ms 帽(有效4ms/s) + frames 控制态 | 控制（依赖 A1/A2） | **✅ CLOSED（bf69652，指挥独立审核+双配置 ctest）**：u64 控制态单一真相 `current_target_frames_`（push 独占 plain，每拍 `ceil(frames/F)` 派生发布到既有 atomic 槽态，audio 读路径签名不变；re-seed 自愈 frames==0‖ceil≠published，forced-T 钩子早退不碰 frames）；rise 触发 desired>current gap（含 floor/block）每拍 `step=min(gap,25ms×rate/1000=1200frames@48k)` 精确累加（取代 2 票×5s+1 槽），钳 max_frames；fall **clean 门控**（!clean 持 T 不降）`fall_target=max(desired, floor+reserve)`，floor-driven 快降 `min(gap,20ms 帽=960frames)` 有效 4ms/s、jitter-driven 保 6 票/30s−F 慢放；**独立 reserve** base=risen−floor 线性 6 拍 30s 衰减（独立 `target_reserve_clean_votes_` 不共享 drift_floor 票，仅共享 clean 谓词），non-clean 重置票 base 保持，reset 清零无跨流棘轮；u16 else 逐位冻结（current+1 无钳/2 票/6 票/frames==0/reserve==0）；C7 loss 不驱动 rise/C8 rise·desired·drift_floor 钳 T_max/high_water bl_ewma 全在。policy +3 常数 max_rise_rate_ms_per_s=5/max_fall_step_ms=20/target_reserve_decay_ms=30000。estimator/S10/接线/target_ms_for/播放头/rate 全未动。golden PreB→PostB 4 翻转（DelayStep ±1 收敛/RiseCadence 多槽快攻击签名/NoiseOn 快爬/RecoveryFall clean 锚点+30s 回落+reserve 衰减）+3 方向锚保绿；6 严谨 B 锚点（frames-exact 首拍恒 1200 帧 ptime 矩阵/fall 帽 960 绑定/reserve 18→0 线性+drift floor 恒 11ms 独立计数器/floor-block-only 快攻击/u16 冻结逐位）。Debug/Release 各 965/965（959+6）0 disabled、宏 OFF、flake×3 双配置 174/174 零失败。**peer 已确认（2026-11-20，接受 reserve-gated fall，B 代码保留）（开放项 3 落地）：reserve gate fall → clean 回落 reserve 衰减限速 ~25-30s（帽少绑定），§5.2「干净 30s」从 clean 窗起点（estimator 排水 ~刺激沿+10s）计** |
| 5 | **验收** | §5.2 轨迹仿真（0→50ms）+ 实机 D 复测 3-5min | doc | **✅ 控制/播放 CLOSED（54f9630 test artifact 967×2 绿 + 实网 D oow0/reanc0/freanc0）/ 产品 miss OPEN（user-accepted residual，不标 ≤1/min 技术达标）（v3.6 用户收口 2026-11-21）**：控制三条爬升 6s≤10s/clean 锚+25s≤30s/reserve 14→0 无棘轮/oow0/loss 腿 T≡5 全 PASS；**🔴 U[0,50] row2 miss 超预算（爬升 12252/min、最安静 156/min）= 失败证据保留不删不改断言**，stimulus-split（§5.2 v3.4）。**✅ 实网 D 已测（v3.5，WiFi 自然抖动 ~10.5min）：miss≈26/min（271 槽）超预算**；机制分账（miss=conceal_src147+conceal_loss124 精确闭合，源码 playout_controller.cpp:1589-1642）：**采集侧源断档 54%（4 次采集停滞簇，net drop=0）→ P4 accepted residual 先不做** + **网络侧 late/loss 46%（late90/span_max51.1ms）→ P3 留后**（同 U[0,50] 根因）；oow0/reanc0/freanc0/drop8 high_water → C7/C8 守住、B 控制正常、271 miss 非 B 失败。**追赶机制口径：playback 追水位/T/节奏，conceal≠数据恢复，不得写 miss 被 playback 修好**。**P3/P4 均不启动**（待低延迟 WiFi/采集稳定性需求再开）；P5 headline arr2spk≤25ms 另立与 miss 无关（详 §5.2 实网 D 结果注） |

**依赖**：B 依赖 A1/A2（无偏 desired）；headroom(0) 已完成先行；**#27(1.5) 先于 harness/估计**（输入口径干净后 harness 才对准实机）；harness(1) 是 B 的验证前置。**F4 不在 P2**（delay100→P3 独立 WP）。**v3 复审通过 + 用户批准前不派控制实现（A1/A2/B）；#27 mini-design 可并行起草但实现等批准**。

---

## §7 风险/边界/残留

- **P0-2 残留（P3）**：loss→clean_window→drift floor 间接路径（u64-only，raw_drift>400ppm 时 T 可变）。E 末 drift-507/dfloor12.4 是延迟扰动后漂移 EWMA 恢复中，**非 stall 棘轮**（stall=0）。P2 不写"任何 loss 通路都断"过强表述。
- **FEC/F4/miss 反馈/向下探测（P3+）**：P2 不做。T_max=cap−headroom 是安全帽；S10 修正后 delay100 desired~56 槽>cap → **delay100 归 F4/P3 独立 WP**，P2 验收只 0→50ms 不撞 cap（§5.2）。
- **心跳判死（P6）**：重 burst 下 ACK 丢失致 client 优雅退出（设计退出非崩溃），会话韧性 P6。
- **#27 到达时间戳噪声（P2 前修 WP-1.5）**：transport-strand 派发后取 steady_clock 的自伤噪声污染 tail/stall 输入口径；asio 早戳机制 + 排队测量 + <0.5ms 降级 harness（§5.1/§6）。
- **J/tail 门不对称回归（指挥增加 (a)）**：J 的 stall 排除是 else-of-is_stall 结构性，重构须保留，表征测钉死。
- **快降帽算术（指挥增加 (b)，v3.3 peer 修正）**：20ms/拍帽 = **4ms/s 上限**（非 headline 10ms/s，亦非实际回落率）；**实际 clean 回落由 reserve 30s 衰减限速约 25s**（fall_target=max(desired,floor+reserve)，帽少绑定）。

---

## §8 复审拍板状态（v3 收敛）

**v3 已定（会商 12 点 + 指挥 5 增加）**：
- 六分类（含 timeline 两子句 + loss_early）+ normal 显式排除 timeline。
- 动态 stall_threshold 继承 `max(5×packet_ms,15)`，先 stall 后 loss_delay，不改阈值代码。
- 映射回现有三门（J else-of-stall / tail 独立 / arrival 不变 / stall_peak 不变 / gap_events 不变）；净增量=拆 is_loss_gap + loss_delay 进 J/tail + S10。
- 两 tolerance 分开：loss_tol=2ms / timeline_tolerance=packet_ms×N。
- S10 回填窗 50ms 时间量 + 粗 ptime 乱序测（20ms 下若 3 包误判→max(50ms,3×ptime) 数据定）；窗是记账侧不延迟 playback。
- 快攻击 5ms/s；快降 20ms/5s 帽（**4ms/s 上限**，10ms/s 仅理论上限；**实际 clean 回落 reserve 限速约 25s，v3.3**）。
- reserve 独立 `target_reserve_ms_` + 30s clean（共享判据不共享 drift_floor 计数器）。
- 控制态 frames（`current_target_frames_`，target_packets=ceil(frames/F) 派生，诊断双显 ms+slots）。
- #27 asio 早戳（io_context executor 取 now→post strand 携戳）+ 排队测量 + Windows 不假设 SO_TIMESTAMPNS + <0.5ms 降级 harness；用户态最早点=IOCP dequeue。
- loss 分账键保留 loss_gap 总 + 新增 pure/early/delay（§9）。
- harness 含 StorePlaybackStage+pull cadence+全窗口+S10 记账延迟+#27 噪声口径（不漂移）。
- F4 出 P2 验收（只 0→50ms，delay100 归 F4/P3）。
- J/tail stall 不对称结构性保留 + 表征测；控制相关净增量聚焦 tail（J 仅诊断）。

**v3.1 复审修正（1 关键 + 3 规格 + 1 措辞）**：
- **关键 §3.3**：`TargetInput.loss_events` 改接 `loss_gap_events`（现 gap_events 含乱序→S10 回填不进 clean 窗）；gap_events 仅诊断；stall 伴随缺口由 stall_clean 合取兜住；归 A2 WP + clean 窗验收测。
- **规格 1 §4.1**：rise 触发 = `desired>current` gap（含 floor/block，非 only stall/tail）；唯一禁 loss_events 直接驱动；floor/block-only step harness 测。
- **规格 2 §5.2**：≤10s vs 20ms 15s 矛盾根源 = 每拍整槽量化假设；frames 精确累加（点 8）→ `ceil(gap_ms/25ms)×5s` ptime 独立 50ms→10s；对方公式量纲错弃用；分档 15s 仅退化备注。
- **规格 3 §2.1**：u64 才切 frames；u16 槽态原律逐位冻结、target_packets u16 仍槽、u16 测不动；WP-4 `has_u64_media()` 门控。
- **措辞 §3.1**：timeline 第二子句（seq 连续源暂停）当前只 log 不自增 timeline_gap_events；timeline_pause_events 后置不影响控制。

**仍开放（复审/数据定）**：
1. loss_tol=2ms 在 5ms ptime 下若噪声大，是否 ptime-aware（待 ptime 矩阵测数据，不默认 packet_ms）。
2. ~~S10 回填窗 50ms 在 20ms ptime 下若 3 包(60ms)乱序误判~~ **已决（A2 数据定）：窗=max(50ms,3×packet_ms)，20ms 3 包边界对照实验实证平窗 50ms 误计 1 包、max=60ms 全回填（TwentyMsThreePacketBoundaryProvesMaxWindow）；乱序窗与六分类交互已测（reorder 回填不误判 loss_delay/early，stall 伴随缺口不入 pending）**。
3. ~~reserve 衰减时间常数细节（30s clean 窗已定；衰减步长/曲线待 harness 标定）~~ **已决（B bf69652 落地+ harness 标定）：base=risen−floor_frames（攻击买入余量），独立票线性 6 拍 30s 衰减 reserve=base×(6−votes)/6，fall_target=max(desired, floor+reserve)。实证 ReserveDecaysOver30sCleanNoRatchetU64（18→15→12→9→6→3→0，drift floor 恒 11ms 证独立计数器）+ RecoveryFall golden（clean 锚 t190→t215 达地板 25s≤30s）。peer 已确认（2026-11-20，接受 reserve-gated fall，B 代码保留）：reserve gate fall → clean 回落由 reserve 衰减限速 ~25-30s（20ms 帽少绑定），「有效 4ms/s」是帽上限非实际回落率；§5.2「干净 30s」从 clean 窗起点（estimator 排水 ~刺激沿+10s）计。**
4. ~~#27 strand 排队实测分布~~ **已决（2026-11-20）：1.5a 实测 p99 16–22µs≪0.5ms → 1.5c 降级，噪声建模随 harness WP-1（2f9b838），1.5b 取消**。
5. ~~**B 前非阻塞（peer 2026-11-20 提醒）**：harness `sync_geometric_floor` 是 1Hz 更新，生产 `poll_control` 是 500ms~~ **已决（B 前置 2c7c450）：harness floor 同步解耦到独立 500ms 网格（引用 runtime::RUNTIME_CONTROL_POLL_INTERVAL），drain_before 双网格按虚拟时间归并、整秒先 floor 同步后 snapshot，per_second 保 1Hz；7 golden 经 post_a2() 接线后轨迹逐位不变（仅 Reorder fed-counter 语义翻转），B 地板驱动快降轨迹仿真与实机 cadence 已对齐无 2× 采样差**。
6. **非阻塞边界（peer 2026-11-20 A1 复核）**：`stall_threshold_ms_ <= 0`（禁用 stall 检测）时 `is_loss_delay` 谓词 `diff <= stall_threshold_ms_` 恒空 → loss_delay 分账为空，pure+early+delay ≠ loss_gap 包数（诊断分账不全）。J/tail/arrival 控制口径仍对（只是不排除 pure/early）。生产默认阈值 >0 不影响 A2/B；若 CLI 允许 0 且要分账严格，后续把 loss_delay 谓词改 `diff>tol && !is_stall`（或 disabled 时归入 delay）并补测。

---

## §9 诊断分账键（点 10）

**保留 + 新增（末尾追加，保 ABI；C API/JNI/Kotlin 同步另行 WP，P2 先 core+CLI）**：
- `loss_gap_events`（**保留总**）= pure + early + delay（与当前 is_loss_gap 口径逐位等价：seq_gap>1 && !source_skip && diff≤stall_threshold = !excess_gap）。**P2pre `loss_gap_events=1` 测试不破**。
- 新增 `loss_pure_events` / `loss_early_events` / `loss_delay_events`（分账，和=loss_gap_events）。
- `gap_events`（**全量不变，仅诊断**，非 marker seq 缺口；S10 只改判 loss 时机不改 gap 全量计数）。**不再接 `TargetInput.loss_events`**（v3.1 §3.3：loss_events 改接 loss_gap_events，否则乱序污染 clean 窗）。
- `timeline_gap_events` / `timeline_gap_packets`（现有，第六类计数沿用）。
- 控制态诊断：`tgt=<slots>(<ms>) desired=<slots>(<ms>)` 双显 + `reserve_ms` + `drift_floor_ms`（现有）并列。

> 分账键命名待复审确认（loss_pure_*/loss_early_*/loss_delay_* 前缀）；C API 索引末尾追加，kDiagFormat 递增 + 改名表（client_diagnostics_snapshot.h:27-28 约定）。