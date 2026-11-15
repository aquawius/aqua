# P1 Brief — playback 治本（一页 + 验收）

> 状态：**草稿，待评审**。详细参考 `playback_redesign_proposal.md`（SCP v2）；P0 状态见
> `playback_p0_decision_record.md` §7。本文是持久化契约，评审后另起会话从 P1.0 实现。
> 原则：每阶段红→绿、单独提交、全量 ctest；不直接大重构。

## 0. 根因与目标

P0 已止血但根因仍在：**播放头过渡期自由跑、不锁源时钟** → 切歌的 stall+源跳变把它推前
几槽 → 两钟同速锁住偏移。P0.6b 让卡死 ~200ms 自愈，没消除"跑前"。P1 用 SourceClockTracker
把播放头锁定到源时钟（治本），并顺带清掉 u16 潜在 wrap 缺陷。

## 1. P1.0 — SourceClockTracker + u64（第一刀）

- **u64 数据路径**：`FrameAssembler.frame_index`(u64) → `UdpClient` handler →
  `push_received_frame` → `PlayoutController::push`(u64 重载) → `PacketStore`（u64 直接作
  extended，`raw_sequence` 只留诊断）→ `JitterEstimator.observe`(u64)。content 路径**删掉/
  绕开** `extend_rtp_sequence`（只保留 raw 入口）。
- **store 收尾**：`reanchor_play_floor_to`/`advance_play_floor_to` 与 producer
  `max_extended` 的对齐问题写进 P1.0——u64 落地后应自然消失，但**验收里点明**。
  `DISABLED_SequenceWrapLatchOnLargeGap` 去前缀转绿。
- tracker 接口：push 侧 `(arrival_ns, ts)`；输出 frontier、source media/rate anchor、
  `GapCause{Source,Network,Unknown}`（单一分类，取代 P0 双信号）、marker/source-silence、
  generation/SSRC、loss 统计；无锁/双缓冲快照；线程所有权 push strand 写、pull/诊断读。
- 模块卡片 + 单测：漂移 / 阶跃 / marker 丢失 / 长 gap 跨 wrap。
- **开工前第一页 addendum**（另一个 Agent 起草、本侧审、再写代码）：`SourceClockSnapshot`
  字段、发布方式（double buffer/atomic index）、tracker API、u64 数据路径、PacketStore/
  estimator 改动、线程所有权、单测清单。
- **验收**：wrap 测试绿 + tracker 单测绿 + 现有 playout/net 全绿 + 全量 ctest。
  **口径**：播放策略不变；u16 wrap 行为按修复改变；现有测试按 u64 适配（不是"行为暂不变"）。

## 2. P1.1 — Recover（正式状态机）

- 把 P0.6b 的 late-rate/lead/fill 信号升级为正式状态：Content / Starved / Prebuffer /
  Recover / SourceSilence / DropToTarget / Resync 转移表。
- **P0.6b 替代关系**：`late_deficit` 是 Recover 雏形，**P1.1 绿之前保留**；P1.1 绿之后
  P0.6b 边界测试由正式状态测试**替代（仍绿），不是直接删**。
- hold/prebuffer/drop 落点与容量约束；源静默 hold/ratchet（播放头跟随 marker 源时钟，
  不自由跑前）。
- **验收**：`SwitchStallStuck` 不再依赖 P0.6b 的 200ms 止血;第二次切歌不再是解锁手段;
  长静默恢复 depth≈T；**源静默 hold/ratchet 与 P0.7 `no_content` 的区分写成同一条验收**
  （静默期播放头跟随源时钟、非内容态不喂错误 lead，二者一致）。

## 3. P1.2 — PI 速率环

- `BL_ewma`（50–100ms）+ PI + 漂移前馈；T 地板 `≥ drift×TC + packet + margin`；
  anti-windup；非内容态冻结积分；drop/resync 重置。
- **验收**：0.2% 漂移注入下 lead 无长期斜率；T 可安全回到 12ms；无 30s 振荡。

## 4. P1.3 — 服务端通告

- `ConnectAck` 增 `capture_block_frames`（**协议 v4**，client/server/C API/Android 同步）；
  客户端 T 地板不再靠 p99 猜。
- **验收**：冷启动 T 地板用通告值；v4 兼容测试绿。

## 5. P1.4 — e2e

- 有线：正常/快速切歌（3–5s 一次×2min）、长静默、设备切换、丢包注入、10min 干净。
- **WiFi：用户侧独立验证（pending）**——阈值待 WiFi 数据再定，本文不拍死。

## 6. 风险与回滚

- P0.6b stopgap **保留到 P1.1 绿**；P0.6a 不回退；T 只在 P1.2 之后降。
- 协议 v4 兼容；Android 是否纳入本轮**评审时定**。
- 每阶段可独立回滚（单独提交）。

## 7. 验收矩阵 / 提交纪律

| 阶段 | 红→绿 关键测试 | 全量 ctest |
|---|---|---|
| P1.0 | SequenceWrapLatch + tracker 单测 | 绿 |
| P1.1 | SwitchStallStuck（无 P0.6b 依赖）+ 长静默 depth≈T | 绿 |
| P1.2 | 0.2% 漂移无斜率 + T=12ms 无振荡 | 绿 |
| P1.3 | v4 兼容 + 冷启动地板 | 绿 |
| P1.4 | 有线 e2e 矩阵；WiFi pending | — |

每阶段单独提交；P0.6b 边界测试在 P1.1 被正式状态替代。**今晚不写 P1 代码，休整后新会话从 P1.0 起。**