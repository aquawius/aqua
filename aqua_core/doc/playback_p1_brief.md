# P1 Brief — playback 治本（一页 + 验收）

> 状态：**评审通过（2026-11-16）；P1.0 addendum 已评审通过**。详细参考
> `playback_redesign_proposal.md`（SCP v2）；P0 状态见 `playback_p0_decision_record.md` §7；
> P1.0 接口/线程细节见 `playback_p1_addendum.md`。本文是持久化契约。
> 原则：每阶段红→绿、单独提交、全量 ctest；高风险序号线独立验证。

## 0. 根因与目标

P0 已止血但根因仍在：**播放头过渡期自由跑、不锁源时钟** → 切歌的 stall+源跳变把它推前
几槽 → 两钟同速锁住偏移。P0.6b 让卡死 ~200ms 自愈，没消除"跑前"。P1 治本三件：
**u64 序号**（修 wrap 潜在缺陷）、**采样级播放头**（修 sub-slot 量化）、**SourceClockTracker
+ Recover + PI**（播放头锁源时钟）。注意 **u64 修 wrap，不修 sub-slot**——后者靠 P1.1a。

**exact relative media**：assembler 的 `ext_ts − base_timestamp_ext_`（相对精确媒体帧），
`frame_index = media_frame / F`，余数即 P1.1a 要的 sub-slot。P1.0a 起一路存下去（先存不用）。

## 1. 提交顺序（高风险序号线先行，独立可回滚）

`P1.0a → P1.0b → P1.1a → P1.1b → P1.2 → P1.3 → P1.4`

### P1.0a — u64 + exact media（行为保持，不含 tracker）
- `PacketStoreInput` 增 `media_sequence`(u64 frame_index，optional/独立重载，**0 是合法首帧
  不当哨兵**) + `media_frame`(relative exact media)；`raw_sequence` 只留 wire 诊断。
- `push_u64` 直接用 u64 作 extended，**不走 extend_rtp_sequence**；max_extended/play_floor/
  preplayout_span 全 u64；StoredPacket/Slot 加 media_frame。
- 数据路径：`FrameAssembler.frame_index+media_frame` → UdpClient handler → push_received_frame
  → PlayoutController::push(u64) → PacketStore(u64) → JitterEstimator.observe(u64)。
- estimator 分类语义逐项不变（见 addendum 回归清单）；observe_timeline_jump prev/seq u64。
- `DISABLED_SequenceWrapLatchOnLargeGap` 去前缀转绿（110000→110000）；reanchor 与 producer
  max 对齐问题 u64 下消失（验收点明）。
- **验收**：wrap 绿 + store/controller/estimator/assembler/UDP/runtime 单测绿 + 全量 ctest
  **≥693/693（0 disabled）**。播放策略不变；u16 wrap 按修复改变；现有测试按 u64 适配。
- 拆分提交：store → controller → estimator（最危险，单独）→ 接线；各自可回滚。

### P1.0b — SourceClockTracker + snapshot + GapCause（观测，行为不变）
- tracker：push 侧 `(arrival_ns, ts)`；输出 frontier、exact source media/rate anchor、
  `GapCause{Source,Network,Unknown}`（单一分类取代 P0 双信号）、marker/source-silence、
  generation/SSRC、loss/deficit；无锁双缓冲快照，push strand 写、pull/诊断读。
- 快照前向兼容 P1.1a/P1.1b/P1.2（字段见 addendum）。
- **验收**：tracker 单测（漂移/阶跃/marker 丢失/长 gap wrap）绿 + 全量 ctest；行为不变。

### P1.1a — 采样级播放头（行为改变）
- 用 exact media_frame 的亚槽余数，播放头媒体帧精度；洞长由下一包起点定（不再 floor 到槽）。
- **验收**：**无量化型 late_burst**、**任意跳变后 depth==T**（decision record 的 P1 项）。

### P1.1b — Recover 正式状态机
- Content/Starved/Prebuffer/Recover/SourceSilence/DropToTarget/Resync 转移表；P0.6b
  late_deficit 升级（**P1.1b 绿前保留 P0.6b**，绿后边界测试由正式状态测试替代仍绿，非删）。
- 源静默 hold/ratchet（播放头跟随 marker 源时钟）；与 P0.7 no_content 区分同一验收。
- **验收**：SwitchStallStuck 不依赖 P0.6b 200ms 止血;第二次切歌非解锁手段;长静默 depth≈T。

### P1.2 — PI 速率环
- BL_ewma(50–100ms)+PI+漂移前馈；T 地板 `≥drift×TC+packet+margin`；anti-windup；非内容态
  冻结积分；drop/resync 重置。**验收**：0.2% 漂移 lead 无长期斜率；T 安全回 12ms；无 30s 振荡。

### P1.3 — 服务端通告
- ConnectAck 增 capture_block_frames（**协议 v4**，client/server/C API/Android 同步）。
  **验收**：冷启动 T 地板用通告值；v4 兼容绿。

### P1.4 — e2e
- 有线：正常/快速切歌(3–5s×2min)、长静默、设备切换、丢包注入、10min 干净。
- **WiFi：用户侧独立验证（pending）**，阈值待数据。

## 2. 护栏

- P0.6a/P0.6b 保留到 P1.1b 绿；T 只在 P1.2 后降；P1.0a **不含 tracker/Recover/PI/协议 v4**，
  exact media 只存不用。
- u64 store 与 estimator 各自可单独回滚；store 绿了再动 controller/estimator。
- 协议 v4 兼容；Android 是否纳入本轮评审时定。

## 3. 验收矩阵

| 阶段 | 红→绿 关键测试 | 全量 ctest |
|---|---|---|
| P1.0a | SequenceWrapLatch + store/controller/estimator/接线 u64 | ≥693/693 |
| P1.0b | tracker 漂移/阶跃/marker 丢失/wrap | 绿 |
| P1.1a | 无量化 late_burst + 任意跳变 depth==T | 绿 |
| P1.1b | SwitchStallStuck 无 P0.6b 依赖 + 长静默 depth≈T | 绿 |
| P1.2 | 0.2% 漂移无斜率 + T=12ms 无振荡 | 绿 |
| P1.3 | v4 兼容 + 冷启动地板 | 绿 |
| P1.4 | 有线 e2e；WiFi pending | — |