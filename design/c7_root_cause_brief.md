# C7 自激崩溃 — 根因阐述与 target 控制律问题（供双 Agent 会商）

> **状态（2026-11-18）**：问题阐述稿，**非已批准设计**。指挥 Agent 基于子 Agent 只读调查
> + 本地三组受控复现写成，关键因果环节已逐条对源码复核。用户将本稿交另一 Agent 审议，
> 双方以证据为准收敛结论；**收敛并经用户批准前不动实现代码**。
>
> **会商补遗（2026-11-18 晚）**：双方已收敛。本稿两处错误已修正——①F2 公式应为
> `max(H, A_frames) − T_frames` 且前跳分支须移除 H clamp（:1228-1230，否则 F2 归零）；
> ②"50ms ramp 需 T≈62 槽"混淆单向时延与 jitter（62 应为 ms=31 槽；ramp 实测 T 零净变化）。
> **重磅实测：乱序被 gap_events 当丢包（jitter_estimator.cpp:259-282 不等待回填）→
> U[0,50] 零丢包下快攻 ≤1.24s 顶满 T、24s 锁死**——WiFi 微扰即 C7 完整通路。
> 测量数据、新登记 S10、收敛后 P1 五项方案与验收口径见基线 **§8**（权威）。
>
> **会商约定**：
> - 权威基线 = `design/adaptive_latency_baseline.md`（as-is 架构 §1、缺陷登记册 §2、P0 验收 §7）。
>   `aqua_core/doc/`、`aqua_app/cli/doc/` 旧文档过时误导，**禁读**。
> - `AGENT.md` 的 RT 契约（§4.4）、播放窗口不变量（§5）、地址语义（§6）仍是硬约束。
> - 战役目标函数：**min T s.t. miss 率 ≤ 预算（≤1 次可闻掩盖/分钟）**；不做自适应码率。
> - 反驳请给 file:line 或日志/复现证据；推测标注"待验证"。
> - 范围 core + CLI；GUI/Android 不改不验收但不得破坏编译。可 commit 禁 push。

---

## 1. 系统几何（会商所需的最小背景，全部经源码核实）

### 1.1 链路与参数

```
server: WASAPI loopback 采集(~10ms 引擎周期=硬地板) → 编码线程切 F 帧 → pacing 发送
wire:   RTP 样 14B 头(seq u16, ts u32, ssrc u32) + 分片；PCM 2ch/48k, F=96 帧=2ms/包, 500 包/s
client: 单 ioc 线程收包 → SSRC 首包钉扎 → seq 半窗展开 → FrameAssembler(ts→u64 media)
        → arrival_observer(JitterEstimator + SourceClockTracker + update_target 每包调用)
        → PacketStore(定容环, cap=55 槽=110ms, 连接时定死)
RT pull: PacketStore::pull → 解码/PLC/填补 → 接缝淡化 → ±1% 分数重采样 → WASAPI
```

- 采集块 10ms 在 PCM 上切 **5 包突发**到达（block 项的实测来源）。
- 线上 ts 粒度 = 发送帧 F；marker（PT98）周期 100ms，源 gap/静默的权威分类信号。

### 1.2 PacketStore 窗语义（`aqua_core/src/net/packet_store.cpp`）

- push 接受条件：`floor ≤ extended < floor + cap`（:86-88；copy 后复查 :149-152；
  发布后复查 :177-179，越窗则撤回槽位报 OutOfWindow）。
- `advance_play_floor_to`：**只前进** CAS（:299-308）。
- `reanchor_play_floor_to`：**无条件 store，允许回退**（:310-314）。
- `media_frontier_`（内容头 H 的来源）：**只在 Accepted 时前进**（:193-198，注释自证
  "只记真正被接受的 u64 包"）。
- pull 遇空洞也前进 floor（:289-294）→ 丢包永久跳过，无等待/重传（S2）。

### 1.3 播放时钟与两个头（`playout_controller.cpp`）

- P = `clock_.media_frames()`，按交付帧数前进（设备时钟未闭环，S7）。
- **内容头 H** = `store_->media_frontier() + F`（u64 路径，:1081-1083）——**被拒包不推进 H**。
- **到达头 A** = `last_seen_extended_`（po.frontier）——**被拒包也推进**（:183-190，注释：
  "被拒的越窗包也要记……数据其实在更远处"）。
- lead BL = H − P（:1459-1462）。速率环对 BL−T 误差做 PI(Kp=1/5000ms) + FF(drift)，
  ±1% 限幅执行（`playout_store_stage.cpp`）。
- u64 序号映射：`sequence = (unwrap(ts) − base_ts)/F`（`frame_assembler.cpp:108-133`）。
  unwrap 锚定首帧、展开基准只前进；**整条链不读 epoch、不读 floor**。
  epoch 纯诊断计数（`playout_clock.h`，reanchor 时 ++）。

### 1.4 T 环（设定值控制律）

- 公式：`T = max(tail_p99, min(stall_peak, 44ms)) + block + packet`，
  钳 `[floor, cap − 2×packet]`（`playout_policy.h:190-204`；上限注释自认"留两包余量防 OOW"）。
- **升**：loss_events 每 +1 → T 立即 +1 槽，无冷却无日志，clamp cap−2
  （`playout_controller.cpp:511-519`）；否则 5s 评估 2 票/10s +1 槽。
- **降**：地板驱动 2 票/10s −1 槽（=0.1 槽/s）；抖动驱动 6 票/30s −1 槽。从不探到估计值以下。
- loss_events = 无 marker 佐证的 seq 缺口（`jitter_estimator.cpp:253-276`），
  每包到达经 `client_runtime.cpp:867-871` 喂入。

### 1.5 恢复状态机（pull 每拍，仅 u64；`playout_controller.cpp:1147-1248`）

- `frontier_empty = H ≤ P`（:1149-1150）。
- **SourceSilence ratchet**（:1166-1198）：frontier_empty + marker 权威源静默 →
  P 前跳到 marker 外推 − T（`jump_to_media`，**不 bump epoch**）；marker >2 周期未到转 Starved。
- **Starved hold/drop**（:1199-1209）：frontier_empty 且无源静默 →
  `oow(consecutive_out_of_window_≠0) || stuck(late_fraction>50%+fill_growing) || hold 预算耗尽`
  → DropToTarget；否则 hold（P 冻结）。
  hold 预算 = `min(cap − T − packet, 200ms)`（:765-774）——**T=cap−2 时仅 2ms=1 包**。
- **高水位**（:1156-1161, :1210-1211）：`BL > T + max(10ms, arrival_gap_p99)` 持续 ≥2 拍
  → DropToTarget。判据用**瞬时 BL**。
- **DropToTarget 动作**（:1222-1248）：
  `p_target = clamp(H − T, first_available_media, H)` → `reanchor_play_floor_to(k)` +
  `clock_.reanchor_to_media`（**epoch++**）→ 清槽淡入、计 drop/drop_fr、fast_start（深度<T 立即播）。
  **锚是 H，不是 A。**
- push 侧 u64 重锚全禁用（:245, :368, :433-440）：恢复只由 pull 状态机接管。
- 其他逃生路：长洞跳（:1291-1316，需 `first_available_media` 非空）；
  Resync（:999-1025，需 generation/SSRC 变化——C4 钉扎下不可达）；
  stream-restart（:1028-1061，需 pull 断流）。

---

## 2. 现象与证据

### 2.1 双机 e2e（2026-11-18 凌晨，P0 试验台验收中暴露）

拓扑：laptop server（loopback 采集网易云音乐，UDP 53150）→ 同机损伤代理（listen 53160，
ctl TCP 53161）→ desktop client（--udp-force-port 53160）。日志 `temp/p0_client_full.log`。

| 时刻 | 事件 |
|---|---|
| 00:32:27 起 | 干净段：T 11→13→8 槽（地板驱动下降），miss=0；**但 6 次 DropToTarget**（drop_fr≈3137 帧，conceal=0）——干净 LAN 不该丢音频 |
| ~00:33:57 | 注入 `set down loss 0.01`（代理记账 drop_loss 累计 586 ≈1%×注入窗，精确） |
| +8s | **T 8→53 槽（16→106ms=cap−2）**，loss 快攻无日志，S1 棘轮实锤 |
| ~00:34:10 | 崩溃态开始：oow≈496/s（≈全部到达包）、miss≈538/s、fill≈210/s、sil≈27723 帧/s（~55-60% 输出静音）、**epoch=drop 逐位相等 76/76→1233/1233**、arr2spk 钉 10.5ms（pull 时 store 空，纯端点延迟） |
| 00:34:24 | 音乐 gap → marker（mk_rx 0→7）→ SourceSilence ratchet 前跳逃出一次，**1s 内再锁死**（T 仍 53） |
| 00:35:53 | `clear down` 清除全部损伤 |
| +30s~结束 | **不恢复**：T 钉 49-53、oow 仍≈500/s、epoch 涨到 1233；tr p99 被污染到 27ms |

关键 po 快照（00:34:2x）：
```
po{lead=15(29.0ms) tgt=53(106.0ms) epoch=76 ... oow=4573/615/496.0 miss=4949/668/538.8
   fill=2245/261/210.5 sil=232567/34374/27723.3 frontier=56405 media=5011296 ...
   play=52187 arr2spk=10.50 play_age=0.00 drop=76 drop_fr=378950 drift=-473.9 dfloor=11.9}
```
解读：media/96 = 52201 槽 = 内容头 H；play=52187 → lead≈14 槽；
**frontier(A)=56405 比 H 超前 ~4200 槽 = 8.4s**——store 停止接纳很久，网络仍在送达。
A−H 正是锁死已持续的时长×500 槽/s。

### 2.2 本地受控复现（desktop 单机三进程，子 Agent 执行，进程已清理）

刺激：`temp/c7_stimulus.wav`（8s 和弦循环）；日志 `temp/c7_client.log`（实验 A）、
`temp/c7_client3.log`（实验 B/C）、`temp/c7_server.log`、`temp/c7_impair.log`。

- **实验 A（1% 长注入）**：干净基线 T=8-10、oow=0、epoch=0 → 注入后 **7.6s T 顶 53**
  （净升 ≈5.9 槽/s ≈ 1%×500 事件率）→ +13.8s **首 OOW（lead=53，tr p99 仅 2-4ms，网络干净）**
  → +16.3s 完全锁死（media 冻结 2627956、epoch=drop、oow≈500/s、sil≈55%）→
  锁死 3min53s 后 clear → **再观察 47s 无任何恢复**（T 仅 0.1 槽/s 缓降 53→48，
  media 纹丝不动，A−H 达 140641 槽=281s）。
- **实验 B（提前 clear，隔离必要条件）**：T=17 时注入 1% **仅 3s** → T 峰 39（余量 16 槽=32ms）
  → clear → **oow 全程 0、media 连续前进、T 按 1 槽/10s 回落、播放完全恢复**。
  期间一次孤立 DropToTarget（drop_fr=529 帧，miss/oow/fill=0）——受控重演干净段误触发（§6）。
  **结论：T 未顶 cap−2 时 1% 丢包只造成短暂 conceal，不崩且可恢复。变量唯一 = T 是否顶 cap。**
- **实验 C（0.1% 慢棘轮）**：T=36 时注入 0.1% → 净 ≈0.37 槽/s 爬升（+0.5 快攻 −0.1 衰减，
  与理论吻合）→ 46s 顶 53 → +4s 首 OOW → **57s 完全锁死**（同指纹）。
  **结论：崩溃不需要 1% 丢包——任何持续丢包只要事件率 > 衰减率就必崩，只是时间问题。**

---

## 3. 已验证因果链（每环 file:line + 日志证据）

**环 1｜S1 快攻把 T 棘轮顶到 cap−2。**
`playout_controller.cpp:511-519`：loss_events 每 +1 → T +1 槽，无冷却、无幅度上限，
clamp cap−2=53。降侧 0.1 槽/s（:594-602）。1% 丢包 ≈5 事件/s → 净 +5 槽/s → 7.6s 顶满（实测）。

**环 2｜窗余量 < 固有突发 → 首个 OOW。**
T=53 时 push 窗余量 cap−T = 2 槽 = 4ms；采集块 5 包突发=10ms + tr 抖动 2-6ms →
突发头部包 `extended − floor ≥ cap` 被拒（`packet_store.cpp:86-88, :177-179`）。
稳态 floor≈P≈H−T，窗上界≈H+2；突发头瞬时冲到 H+3..H+5 → 必然越窗。
**不是网络恶化，是 T 自己把窗挤爆**（首 OOW 时 tr p99 仅 2-4ms）。
证据：本地 10:33:40.528 lead=53 首现 oow=8.9/s；e2e 00:34:10.601 lead=52 oow=5.6/s。

**环 3｜头部包被拒 → 内容头 H 冻结。**
H 只随 Accepted 前进（`packet_store.cpp:193-198`）；A（po.frontier）被拒也前进
（`playout_controller.cpp:183-190`）→ 全拒后 H 冻结、A 以 500 槽/s 发散。
证据：本地 10:33:43.008 起 media 冻 2627956，frontier 110975→168015 持续 +500/s；
e2e media 冻 5011296、frontier 56405（超前 4200 槽）。

**环 4｜P 追平冻结 H → frontier_empty + oow → DropToTarget。**
`frontier_empty = H ≤ P`（:1149-1150）；Starved 分支 `oow || stuck || hold 耗尽` → drop
（:1199-1205）。consecutive_out_of_window_ 只有 Accepted 清零（:192-194），锁死期无 Accepted。
hold 预算此时仅 2ms（:765-774，110−106−2），一拍耗尽。
证据：play 振荡 27322..27371 = [H−53, H]，lead 振荡 0..53，周期 ≈113ms（epoch 增速 8.9/s 实测）。

**环 5｜DropToTarget 锚 = 冻结 H → 全拒自激。**
`p_target = H − T`（:1224），fam clamp 在 store 空时不生效（:1225-1227）；
`reanchor_play_floor_to(k)` 允许回退（`packet_store.cpp:310-314`）；epoch++（:1233）。
锁死几何：floor ∈ [H−T, H]，窗上界 ≤ H+55；A = H+Δ，Δ 以 500 槽/s 增长。
**Δ > 55（H 冻结后 ~0.11s）后，对任意 floor 都有 A ≥ 窗上界 → 100% 拒绝**。
每个 drop 周期 Δ 再涨 ~56 槽，不可逆。
证据：oow≈500/s、epoch=drop 逐位相等（8/8→2393/2393）、fill≈201-241/s（25 槽 PLC 上限×8.9 周期/s）、
sil≈55-60%、arr2spk=10.5ms（store 空）。

**环 6｜速率环 Reset 维持 ratio≈1，锁死稳态。**
DropToTarget → 速率环 Reset（I=0、ratio=1、ewma=T，`playout_store_stage.cpp:12-27`）。
P 以名义率扫过 T 槽需 106ms，与到达率 1:1，几何关系每周期复现 → 周期 ~113ms 自激振荡。

---

## 4. 被证伪的假设（指挥原始猜想，供对方免于重走弯路）

**"epoch++ 移动 unwrap 锚点/seq 映射造成正反馈"——不成立。**
u64 直通（P1.0a）：`sequence = (unwrap(ts) − base_ts)/F`（`frame_assembler.cpp:108-133`），
unwrap 锚定首帧、基准只前进，**不读 epoch、不读 floor**。epoch 纯诊断计数。
**epoch=drop 逐位相等是恒等式而非因果环**：该阶段 DropToTarget 是唯一 epoch 源
（干净段 1/1..6/6，锁死段 8/8..2393/2393，本地与 e2e 双实锤）；其他 epoch 路径全部不可达（§5）。
真正的正反馈环是**几何的**（环 3-5）：drop → floor 回拨到冻结 H−T → 全 OOW → 饥饿 → drop。

---

## 5. 不可逆性证明与逃生路盘点

**命题**：H 冻结后一旦 A−H > cap，任何 T 衰减都无法恢复。
**证明**：接受条件 A < floor+cap；DropToTarget 的 floor ≤ H（锚=H−T，fam≤H）；
故窗上界 ≤ H+cap。A−H > cap ⇒ A ≥ 窗上界 ⇒ 全拒 ⇒ H 继续冻结 ⇒ A−H 继续增长。∎
实测：clear 后 47s，T 53→48，oow 恒 500/s，media 不动，A−H=140641 槽。

五条逃生路全部堵死：
1. push 侧 u64 重锚禁用（:245, :368, :433-440）——被拒包不触发任何前跳；
2. DropToTarget 锚 = 冻结 H（:1224），**不读 A（po.frontier 明明知道数据在更远处）**；
3. 长洞跳（:1291-1316）需 first_available_media 非空——store 全空 → nullopt；
4. Resync（:999-1025）需 generation/SSRC 变化——C4 首包钉扎下不可达；
5. stream-restart（:1028-1061）需 pull 断流——pull 持续"播放"PLC/静音，从未断流。

**唯一例外 = SourceSilence ratchet**（:1166-1198）：源 gap → marker → P 前跳到 marker 外推−T
（jump_to_media 不 bump epoch）。e2e 00:34:24 实锤逃出一次，**但 T 仍 53、几何不变，1s 内再锁死**。
这证明锁死是**结构性必然**（T≈cap 必崩），不是不可逆状态 latch。
本地 loopback 拓扑存在 client→server 回声环，锁死期源"永不静默"→ 无 marker → 连一次性逃逸都没有
（复现 marker 行为需独立音源，见 §12.8）。

---

## 6. 干净段 6 次 DropToTarget（e2e 00:32:27-00:33:49）

全部是 **high_water 误触发**（:1156-1161 → :1210-1211），非饥饿：六次 drop 时
miss/oow/fill/conceal 全 0，drop_fr≈481-548 帧≈5-5.7 槽=一个采集块突发幅度，sil 突发=336 帧=1 拍。
触发几何：T 阶跃下降后 PI 速率环 ~5s 时间常数（Kp=1/5000ms）使 lead 滞后高于 T 约 2ms，
叠加稳态偏差 1-3ms，再加 10ms 突发 → 瞬时 BL 越过 T+10ms 阈值两拍。drop 集中在 T fall 后
~0.6-0.9s 与此吻合。**本地受控重演**（实验 B）：clear 后 27s、lead/T 收敛过渡中孤立一次 drop
（drop_fr=529、lead=37 vs T=36、bl_ewma=71ms、瞬时 bl+突发≈84ms > 阈值 82ms，miss/oow/fill=0），
与 e2e 同指纹。

---

## 7. 最小触发条件（定量，三组实验隔离）

- **棘轮条件**：持续 loss_events 率 > 0.1/s（T 地板衰减率）。@500 包/s 即
  **持续丢包率 > ~0.02%**。崩溃时间 ≈ (cap−2−T₀)/(500×loss−0.1) + lead 追赶滞后（~4-10s）。
  1% → ~16s；0.1% → ~57s（均实测吻合）。
- **锁死条件**：T 达 cap−2 后余量 2 槽=4ms < 采集块突发 10ms + 抖动 → OOW → H 冻结 →
  A−H 超 cap（~0.1s）后不可逆。
- **充分性**：实验 A/C 崩溃、B 不崩，变量唯一（T 是否顶 cap）。
- 推论：**加大 clamp 余量或给快攻限速只能推迟崩溃**；只要"T 可逼近 cap"+"drop 锚=冻结 H"
  +"无前向重锚"三者仍在，任何持续丢包终将崩溃。

---

## 8. target 控制律结构性评估（回应用户担忧："严格依照时间线一定会出现问题"）

四条结构性缺陷，均有代码+实验证据：

1. **开环计数驱动，无实测反馈**：T 升由 loss_events 计数（:511-519），不看 miss/OOW 是否真发生；
   T 降由 5s 投票。控制量 T 与被控对象实际损伤（conceal/miss）之间没有闭环。
2. **clamp 防线名存实亡**：`playout_policy.h:199-202` 注释自认留两包余量防 OOW，
   但 2 槽=4ms **< 采集块固有突发 10ms**。上限 `cap − 2×packet` 在块状到达模型下必然失守（A/C 实锤）。
3. **涨跌极端不对称 + T 与 cap 刚性耦合**：+1 槽/事件（可达 5/s）vs −1 槽/10s；
   cap 固定 55，T→cap 即 push 窗余量→0。"lead≈T" 的控制目标与 "A−floor<cap" 的接受约束
   在高 T 区直接冲突。
4. **恢复动作锚错参考系**：DropToTarget 用内容头 H（OOW 期冻结）而非到达头 A，
   使"恢复"动作变成周期自激振荡器。**时间线硬跳本身不是错——错在锚了一个冻结的量、
   且把硬跳当成唯一恢复手段。**

**结论：控制律需要重构**（与基线 P2/P3 对齐）：lead 反馈软调节为主（速率环已有基础设施），
时间线硬跳仅保留给真断流/真积压；T 与 cap 解耦；丢包→FEC/PLC 预算、抖动→T 两路解耦；
miss 闭环 + 向下探测对齐 min-T 目标。**epoch/unwrap 映射无需修**（P1.0a 已正确解耦，§4 证伪）。

---

## 9. 修复选项（不实现，供会商；按优先级）

| # | 选项 | 改动点 | 效果/代价 |
|---|---|---|---|
| F1 | **T 上限远离 cap**（止血） | `playout_policy.h:202` 与 `controller:514` clamp 改 `cap − 突发槽 − 抖动余量 − 安全`（如 cap−10=45 槽=90ms） | 直接消除锁死几何；代价：高丢包下 T 钉 45、miss 略升但不崩；**与 S4 弹性冲突**（50ms 时延坡道需 T≈62 槽>45，clamp 会牺牲 WAN 弹性，见 §10 Q1） |
| F2 | **DropToTarget 锚改到达头 / OOW 前向重锚**（止血） | :1224 用 `max(H, A−T)`（注意 A 是槽、H 是帧，量纲统一）；consecutive_oow 超阈值时 `reanchor_play_floor_to(A−T)`（函数已支持前跳，epoch++ 语义保留=真丢音频） | 打破 H 冻结环，锁死可自愈；A 已是现成观测。**触发谓词需精确定义**，避免瞬态突发误丢健康缓冲（§10 Q2） |
| F3 | **miss/OOW 闭环取代事件计数快攻 + 向下探测**（控制律重构主体，P2/P3） | :511-519 改实测损伤驱动；干净窗向下探测 T，miss 即弹回+冷却 | 消除单向棘轮；对齐 min-T 目标；需与 P2 丢包/延迟解耦、Opus FEC 协同 |
| F4 | **弹性容量 / T-cap 解耦**（P3，或提前？） | cap 随 T 增长或窗余量独立预算（重分配移出 RT） | 根除 T→cap 挤压；改动面大（store 定容环）；是 F1 牺牲弹性的正解（§10 Q1） |
| F5 | **high_water 判据排除采集块突发** | :1157 阈值加突发幅度，或用 bl_ewma 替代瞬时 bl | 消除干净段 6 次误 drop；低风险；代价：真高水位检出变慢（§10 Q4） |
| F6 | **drop 后速率环 Reset/PI 滞后优化** | `store_stage:12-27` Reset 策略、Kp | 减少 T 阶跃后 lead 过冲，降低 F5 残留误触发 |

**指挥推荐**：F1+F2+F5 作为 P1 内 C7 止血（同时移除锁死两个必要条件，崩溃被结构性阻止而非推迟）；
F3/F4 按路线图 P2/P3 推进（解决棘轮延迟钉死 S1，本次根因评估作为其设计输入）；F6 视 F5 残留而定。
**对方若主张不同顺序（如 F4 提前、或直接重构），请给论据。**

---

## 10. 提请对方 Agent 重点审议的问题

- **Q1（F1 余量与 S4 弹性）**：T_max 取常数 cap−10 是否够？余量是否应由实测突发
  （block/gap_p99）动态导出？50ms 时延坡道下 T 需求≈62 槽 > 45 → clamp 牺牲弹性。
  **F4 弹性容量是否应提前到 P1 与止血同批**，还是接受 P1 阶段 WAN 弹性受限、P3 补？
- **Q2（F2 触发谓词）**：锚改 `max(H, A−T)` 在以下场景的语义是否都正确：
  ① 真断流（A 也停）→ 退化为现行为 H−T，OK？
  ② marker 源静默期（SourceSilence 优先）→ F2 不得抢跑 marker 权威分类；
  ③ 瞬态突发 OOW 但 store 仍有健康内容 → 前跳会丢缓冲音频，
  谓词是否应限定 `frontier_empty && consecutive_oow ≥ N`（N 取多少？hold 预算耗尽兜底是否保留）？
  ④ A−T 落点早于 first_available_media 时的 clamp 顺序？
- **Q3（epoch 语义）**：F2 前跳是真丢音频，epoch++ 保留是否正确？
  诊断上如何区分"止血前跳"与"正常 DropToTarget"（新增 reason 计数？）？
- **Q4（F5 判据）**：阈值加突发幅度 vs 改用 bl_ewma，哪个对真高水位（切歌后积压、
  设备重启后水位）检出延迟更小？2 拍判据是否保留？
- **Q5（控制律重构边界）**：F3 的 miss 闭环与 P2 丢包/延迟解耦、P3 向下探测的接口如何切分，
  才能避免 P1 止血改动在 P2/P3 被推倒？F1/F2 是否是重构的严格子集（不返工）？
- **Q6（验收充分性）**：§11 判据是否足以证明"结构性阻止"而非"推迟"？
  是否需要补 0.02% 临界丢包长跑（>10min）与时延坡道+丢包复合注入？
- **Q7（观测点）**：§12 盲区中哪些必须在止血实现同批补（否则验收无法归因）？
  指挥倾向：DropToTarget 触发分支+五量 RT 日志、loss 快攻日志、po 增 floor/ah/consecutive_oow。

---

## 11. 验收建议（止血落地后）

1. 重跑 §13 三组实验 + 双机 e2e 1% 丢包 60s：
   - oow 不发散（有界，clear 后归零）；media 前沿不冻结（有到达即前进）；
   - **clear 后 ≤5s 恢复**（T 回落、miss 归零、音频连续）；
   - epoch 不再周期性自增（drop 仅发生在真损伤/真积压）；
   - 干净段零 DropToTarget（F5）；clean miss ≤1 次/分钟。
2. ctest 全绿 + RT 契约审查（pull/push 路径新增代码无分配无锁）。
3. LAN e2e 无回归（arr2spk 基线 ~29-30ms 不劣化；P1.2f 口径）。
4. （Q6 若采纳）0.02% 临界长跑 + 坡道×丢包复合注入。

---

## 12. 观测盲区（现有日志不够之处；补观测属实现阶段，收敛后决定）

1. **DropToTarget 无 RT 日志**：只有 po 累计 drop/drop_fr，看不到触发分支
   （oow|stuck|hold|high_water）与 H/P/fam/p_target/A 五量。本调查靠 po 振荡反推。
2. **loss 快攻无日志**（:511-519）：rise/fall 投票有日志（:609-630），快攻没有——T 突跳无法直接归因。
3. **PlayoutState 不在 po 快照**：Starved/Recover/Normal 只能从 sil/fill 间接推断。
4. **floor 与 A−H 不可直接观测**：floor 只能从 play 反推；建议 po 增 `floor=`、`ah=`
   （frontier − media/F）——**ah 是锁死的最早期指标（Δ>cap 即不可逆）**。
5. **consecutive_out_of_window_ 瞬时值不在 po**：无法区分持续越窗与偶发越窗。
6. **high_water 用瞬时 bl，po 只有 bl_ewma**：drop 时刻 2 拍判据无法直接复核（§6 靠几何推算+受控重演）。
7. **试验台自身限制**（非 core bug）：代理 ctl 命令无时间戳日志；client endpoint 只学习一次永不更新
   （`aqua_app/tools/udp_impair/relay.cpp:84-88`），client 重启后下行发死端口；向死端口发包引发
   Windows ICMP WSAECONNRESET 污染后续 receive（实测新 client 心跳被丢、3 拍判死退出）。
   建议代理支持端点重学 + 禁用 SIO_UDP_CONNRESET + ctl 时间戳（`relay.cpp:179` 附近）。
8. **本地 loopback 回声环**：client 输出回声进 server 采集，锁死期源"永不静默"，
   掩盖 marker 逃逸路径（e2e 有、本地无）——复现 marker 行为需独立音源或接受此差异。

---

## 13. 复现步骤与资产（desktop 单机，无需 laptop/SSH）

```bash
# 三进程（Debug 二进制已就绪，ctest 823/823 绿；路径若不符用 find 定位）
cmake_build/windows-x64-debug/aqua_app/Debug/aqua_server_cli.exe \
  --ipv4 127.0.0.1 --ipv6 none --tcp-port 53150 --udp-port 53150 \
  --capture loopback --log-level debug --log-file temp/c7_server.log
cmake_build/windows-x64-debug/aqua_app/tools/udp_impair/Debug/aqua_udp_impair.exe \
  --listen-port 53160 --upstream-host 127.0.0.1 --upstream-port 53150 \
  --ctl-port 53161 --seed 42 --log-file temp/c7_impair.log
cmake_build/windows-x64-debug/aqua_app/Debug/aqua_client_cli.exe \
  --rpc-ip 127.0.0.1 --rpc-port 53150 --udp-force-port 53160 \
  --log-level debug --log-file temp/c7_client.log
# 注入/清除/读stats（本机有 Python；--log-file 必须正斜杠，反斜杠被 bash 吃掉）
python -c "import socket; s=socket.create_connection(('127.0.0.1',53161)); s.sendall(b'set down loss 0.01\n'); s.close()"
python -c "import socket; s=socket.create_connection(('127.0.0.1',53161)); s.sendall(b'clear down\n'); s.close()"
# 结束：MSYS_NO_PATHCONV=1 taskkill /F /IM aqua_server_cli.exe 等
```

- 刺激：`temp/c7_stimulus.wav`（winsound 循环；静音源会走 SourceSilence 路径，注意区分）。
- 代理方向判定：`--upstream-host` 必须等于 server UDP socket 源地址（此处 127.0.0.1）。
- 资产：temp/c7_client.log（A）、temp/c7_client3.log（B/C）、temp/c7_server.log、temp/c7_impair.log；
  e2e 对照：temp/p0_client_full.log、temp/impair_e2e.log、temp/p0_proxy_stats_final.json、temp/p0_phases.txt。
- 实验变量：注入时机（T 峰是否顶 cap）、loss 率（0.001/0.01）、clear 时机。
  **不要改源码加日志**——现有 debug+po 足够；缺观测点见 §12，由会商决定。

---

## 14. 证据索引（会商快速定位）

| 主题 | 位置 |
|---|---|
| loss 快攻（无日志） | playout_controller.cpp:511-519 |
| 5s 评估/涨跌票 | playout_controller.cpp:520-632 |
| T 上限 clamp（2 包余量注释） | playout_policy.h:199-204 |
| push 窗判定/复查 | packet_store.cpp:86-88, 149-152, 177-179 |
| media_frontier 仅 Accepted | packet_store.cpp:193-198 |
| floor 只前进 vs 无条件 reanchor | packet_store.cpp:299-308 vs 310-314 |
| A（被拒也前进） | playout_controller.cpp:183-190 |
| H = media_frontier + F | playout_controller.cpp:1081-1083 |
| 恢复状态机（ss/hold/drop/high_water） | playout_controller.cpp:1147-1214 |
| DropToTarget 动作（锚=H−T，epoch++） | playout_controller.cpp:1222-1248 |
| hold 预算 = min(cap−T−packet,200ms) | playout_controller.cpp:765-774 |
| push 侧 u64 重锚禁用 | playout_controller.cpp:245, 368, 433-440 |
| 长洞跳/Resync/stream-restart | playout_controller.cpp:1291-1316 / 999-1025 / 1028-1061 |
| unwrap 不读 epoch/floor | frame_assembler.cpp:108-133 |
| 速率环 Reset | playout_store_stage.cpp:12-27 |
| loss_events 定义/喂入 | jitter_estimator.cpp:253-276; client_runtime.cpp:867-871 |
| e2e 崩溃全程 | temp/p0_client_full.log 00:33:57-00:36:27 |
| 本地三组实验 | temp/c7_client.log; temp/c7_client3.log |