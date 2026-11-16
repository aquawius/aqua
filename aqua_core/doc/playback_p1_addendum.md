# P1.0 Addendum — u64 + exact media + SourceClockTracker 接口（评审通过）

> 状态：**评审通过（2026-11-16）；Commit 1/2/3 已落**。本文是 P1.0a/P1.0b 的接口/线程契约。
> 详细背景见 `playback_p1_brief.md` 与 `playback_redesign_proposal.md`。

## 1. SourceClockSnapshot（POD，无分配）

| 字段 | 类型 | 消费方 |
|---|---|---|
| `generation` / `ssrc` | u64 / u32 | P1.1b Resync（身份变化丢旧快照） |
| `valid` | bool | 所有（未建立时不喂控制） |
| `frontier_media` | u64 | **P1.1b** Recover 落点、**P1.2** BL=frontier−playhead |
| `frontier_arrival_ns` | u64 | **P1.2** 到达节奏/漂移估计 |
| `exact_source_media` | u64 | **P1.1a** 采样级播放头、**P1.1b** 源时钟锁定 |
| `rate_anchor`（media+arrival+名义率） | struct | **P1.2** 漂移前馈、**P1.1b** 静默外推 |
| `playhead_media` + `offset` | u64 + u32 | **P1.1a** 亚槽相位、**P1.2** BL |
| `marker_media` / `marker_arrival_ns` | u64 / u64 | **P1.1b** 源静默 hold/ratchet |
| `gap_cause` | enum{Source,Network,Unknown} | **P1.1b** 掩盖选型/Recover（单一分类） |
| `source_silence` | bool | **P1.1b** hold/ratchet、与 P0.7 no_content 区分 |
| `loss_events` / `late_deficit` | u64 / i64 | **P1.1b** Recover（P0.6b 信号升级） |
| `latest_gap`（起点/长度/cause） | struct | **P1.1a** 洞长、**P1.1b** 恢复落点 |

**前向兼容要求**：P1.1a 要 exact media+playhead offset；P1.1b 要 frontier/gap_cause/
source_silence/loss；P1.2 要 frontier_arrival+rate_anchor+playhead。一次列全，避免返工。

## 2. u64 + exact relative media 数据路径

`FrameAssembler`（已有 frame_index u64 + ext_ts）算 `media_frame = ext_ts − base_timestamp_ext_`
（relative exact，`frame_index = media_frame / F`，余数=sub-slot）→ `AssembledFrame.media_frame`
→ `UdpClient` handler 传 `(frame_index, media_frame)` → `push_received_frame`（**不截 u16**）
→ `PlayoutController::push(u64 media_sequence, u64 media_frame, …)` → `PacketStore.push_u64`
（u64 直接作 extended，**不走 extend_rtp_sequence**）→ `JitterEstimator.observe(u64)`。
`raw_sequence` 仅留 wire 诊断；`drop_audio_percent` hash 输入 u16→u64（注入行为变，注释写明）。

**PacketStore**：`PacketStoreInput.media_sequence`(optional<u64>，**0 合法首帧不当哨兵**) +
`media_frame`(u64)；`push_u64` 重载；max_extended/play_floor/preplayout_span 全 u64；
StoredPacket/Slot 加 media_frame。reanchor/advance_play_floor 与 producer max 对齐问题
u64 下消失（**验收点明**）。**`push_u64` 是便利重载**，只设 raw/media_sequence/media_frame
（timestamp/ssrc 为 0），仅供 store 单测/简单场景；**生产路径（Commit 2/4）走带完整
`PacketStoreInput`（含 timestamp/ssrc）的 `push`**，避免接线误用。

## 3. estimator u64 分类回归清单（语义逐项不变）

`observe(u64 media_sequence, u32 ts, u32 ssrc, i64 arrival)`；max_ext_/window_bits_/seq_gap u64，
**不再 extend_rtp_sequence**。逐项不变：
- `seq_gap = u64差`；`seq_contiguous = (gap==1)`；
- window_bits_ 64 包窗口 duplicate/reordered/late 语义不变；
- marker_preceded / source_skip / timeline_gap / stall 判定顺序不变；
- mk_conf/mk_heur/mk_only、est_gap/est_tgap/est_tslot、tail_p99/arrival_gap_p99/stall_peak 口径不变；
- observe_timeline_jump（P0.2）prev_seq/seq u64，`seq==prev+1` 语义不变。
- **回归**：现有 estimator 单测全绿 + p3/p4b/p0a trace 逐项对 mk_*/est_* 一致（wrap 边界按修复
  改变需写明）。
- **Commit 3 落地**：estimator 44 单测（38 既有断言不变 + 6 新：大 gap 方向/marker 源跳变、
  跨 wrap 缺口×2、超 u16 连续、混合 trace 全计数快照）+ timeline_jump 7 新单测。
  p3/p4b/p0a 离线 replay harness 不在仓库，**未跑 trace**（commit message 注明）。
  wrap 边界行为变化（修复）：>半窗大 gap 不再被重扩展误判 late（110000→44464）；
  相隔 65536 的序号不再因 u16 别名误判"相邻"（timeline_jump 误计数）。

## 4. RT-safe 发布

double buffer + atomic index；push strand 写、pull/诊断读；RT 侧无锁/无分配/无撕裂；
generation 变化丢旧快照。tracker 只做源时钟观测+分类，**不拥有播放头/策略**；controller 只读
快照；estimator/store 不反向写 tracker。

## 5. 提交拆分 / 护栏

- **P1.0a**：store u64（Commit 1，只动 store，controller 仍 u16，可回滚）→ controller u64
  （Commit 2）→ estimator u64（Commit 3，最危险单独）→ 接线（Commit 4）→ e2e（Commit 5）。
  每步红→绿、单独提交、全量 ctest；Commit 1 后基线 691→**693/693（wrap 转绿 +1、MediaFrame 新测 +1，0 disabled）**；
  Commit 2 后 **697/697（0 disabled）**：reset 清 media_frame 测试 +1（随小修提交）、controller u64
  新测 +3（大 gap 映射 / exact media+完整元数据 / 跨 wrap 播放）。controller u16 旧路径保留，
  生产仍走 u16（Commit 4 才切换）。Commit 3 后 **710/710（0 disabled）**：estimator 新测 +6、
  timeline_jump 新测 +7；estimator/observer/timeline_jump 已 u64，controller 仍 u16。
- **P1.0b**：tracker+snapshot+GapCause+接线（观测，行为不变）。
- 护栏：P0.6a/P0.6b 保留、T 不降、P1.0 不含 Recover/PI/协议 v4、exact media 只存不用。
