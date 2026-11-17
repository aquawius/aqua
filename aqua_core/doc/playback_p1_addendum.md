# P1.0 Addendum — u64 + exact media + SourceClockTracker 接口（评审通过）

> 状态：**评审通过（2026-11-16）；Commit 1/2/3/4 已落（C4 正式 `fc9306f`）；P0.6c + Step A 已修
> （见 §6）；P1.0b SourceClockTracker 已落（观测，见 §7）**。本文是 P1.0a/P1.0b 的接口/线程契约。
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
- 护栏：P0.6a/P0.6b/P0.6c 保留、T 不降、P1.0 不含 Recover/PI/协议 v4、exact media 只存不用。

## 6. P0.6c — 切歌锁相杂音修复（P1.0a e2e 发现，单独提交）

P1.0a Commit 4 接线后的三阶段 e2e（p10a）暴露一次 ~45s 切歌杂音。**非 u64 回归**
（坐标全程一致），是 P0 既有根因（过渡期播放头自由跑）在特定几何下的两个叠加缺陷：

- **3:1 盲区**：WASAPI 量化消费 × 平滑到达 → 每周期 3 Late + 1 Accepted、偏移 ~3 槽守恒；
  P0.6b deficit = Late − 3×Accepted ≈ −60/s 恒 0，检测器静默 ~30s。
- **压制区**：偏移漂出 3:1 后 deficit 转正投递，但 `first_available` clamp 在 lead=0
  （store 后方空）时把落点抬到 ≥playhead → 闸门压制 ~15s（实测 suppressed 0→42）。

**修复（双信号，不固定归因）**：① Accepted −3 衰减仅在 lead>=target 生效（starving 不衰减）
+ 300ms late 分数窗（>0.5 + lead<target + 窗内 loss 掩盖增量），deficit 与 fraction 谁先满足
谁触发——持续 3:1@500pps fraction 先（50 样本 100ms < deficit 133ms），短暂 stall burst deficit 先
（窗被健康 Accepted 稀释）；② no_content 跳过 first_available clamp（保留 target<playhead，
经典有货路径不动）；③ 触发源 deficit/consecutive/fraction + 压制原因 cooldown/gate 区分计数
进 po{}（`reanc_src`/`supp`）。**Step A 收尾**：fill_growing 改 ring 存每样本 conceal_loss_slots_
快照、窗内增量（原 base 陈旧）；A 补 source 断言 + 强制 fraction 用例（200pps/55% late）。
详见 `known_issue.md §35`。

**验证**：A/A2 红→绿、B/C 绿、强制 fraction 用例绿、6 边界 + SwitchStallStuck 全绿、
全量 ctest **721/721（0 disabled）**；带 `--jb-trace` 重跑三阶段：两次真实切歌 stall→自愈
**128/153ms**（原 45s），`supp=0/0`，高速切歌段无持续 fill。**证据边界**：3:1 锁相确定性证据
是单测 A（fill 修后 fraction 触发）；e2e 两次是 stall+deficit，3:1 未在实机复现。Step A 后
短 e2e（p06c2，75 次慢+快切歌）全部源跳变吸收、0 重锚/0 误触发/supp 0/0/closs 44（本轮无
stall，检测器未上场，fraction 实机翻转待有 stall 的 run）。日志：temp/p06c_client.log +
temp/s_p06c.log（坏跑对照 temp/p10a_client.log + temp/s_p10a.log；Step A 后
temp/p06c2_client.log + temp/s_p06c2.log）。

**护栏**：P0.6c 是止血，治本仍 P1.1a/b + P1.2；P0.6a/b/c 保留到 P1.1b 绿。T 不降、
exact media 只存不用不变。c_api/JNI 本轮未动（区分计数仅进 CLI diag，P1.1b 再上 C 边界）。

## 7. P1.0b — SourceClockTracker + snapshot + GapCause（观测，已落）

按 §1–§4 落地，**纯观测，controller/store/estimator 播放决策一行不改**：

- `SourceClockTracker`（`audio/playback/source_clock_tracker.{h,cpp}`）：push strand 观测
  内容 `(media_sequence, ts, ssrc, arrival)` + marker；自维护 ts 半窗展开求 `exact_source_media`
  （ext_ts−base，余数=sub-slot）；SSRC 变化 → generation++ 重置；gap 单一分类
  `GapCause{Unknown,Source,Network}`（marker 权威，与 estimator P4b 一致）；源静默 marker 置位/内容清除。
- `SourceClockSnapshot`（POD，§1 全字段一次列全）：double buffer + 原子索引发布
  （push 写 inactive、release 翻 index；任意线程 acquire 读，允许落后一拍）。
  `playhead_media/offset/loss_events/late_deficit` 由接线层读现有原子访问器填入
  （playhead=play_sequence×F 槽量化，offset P1.1a 才精确；loss=estimator gap_events；
  deficit=controller `late_deficit()` 新增观测访问器，push strand 同线程读）。
- 接线：ClientRuntime 拥有 tracker，arrival/marker 两条 tap 喂它，快照进 diag po{} 的 `scp` 字段。
  **estimator/store 不反写 tracker；controller 只读快照（P1.0b 尚未消费，P1.1a/b 才用）**。
- 单测 10：首包/漂移（exact 与槽量化分离）/marker 源跳变/marker 丢失判 Network/连续无 gap/
  长 gap 跨 ts wrap/generation 切换/双缓冲发布透传/marker 媒体与静默/reset 保留 generation。
- 顺手清 `late_win_conceal_` u32→u64（对齐 conceal_loss_slots_，消除窄化）。
- 验收：tracker 11 绿（含 late/reorder 不回退）+ 全量 ctest **732/732（0 disabled，连续 3 次）**
  + P0.6b/c 边界仍绿；store/estimator diff 为空；T 不降、exact media 只存不用、不含 Recover/PI/协议 v4。
  c_api/JNI 未动（P1.1b 再上）。短 e2e 确认 scp{} 渲染 + 行为不变（待跑）。
- **P1.0b 收尾小修（单独提交）**：`exact_source_media_` 原对每包更新（late/reorder 会拉回），
  移进 `advances` 分支保证单调（P1.1a/b/P1.2 读它）+ late/reorder 不回退单测。
- **既有 flaky 稳定化（单独提交，与 P1.0b 无关）**：`AudioNetworkDispatcherRingTest.
  EachStreamSlicesAndSendsTheSharedRing` 整包顺序失败/隔离通过——根因是断言假设
  `connected_snapshot()` 按创建序（实际 published 容器迭代序，会翻 [b,a]）；改排序后顺序无关比对。
  修后连续 3 次全量 732/732。

## 8. P1.1a — 采样级播放头（进行中，设计 v2 已评审，6 阶段）

设计 `playback_p1_1a_design.md`（v2 评审通过）。**exact media 自本轮起 pull 消费**
（P1.0a "只存不用" 的唯一松动护栏；T 仍不降、P0.6a/b/c 保留、锁源/PI 仍不做）。

- **Phase 1（`b057081`）**：PlayoutClock 内部 P（精确帧）/k（槽）/m（包起点）解耦；
  未喂 set_packet_start 时 m=k×F，旧 API 对齐流行为不变；新增 set_packet_start/
  reanchor_to_media/jump_to_media/frames_remaining_in_packet；4 映射单测（P 槽中间、
  H−T 非 F 倍数 depth==T、跨包尾 m+F、对齐回归）。736×3。
- **Phase 2（`93efd84`）**：pull 帧粒度三分支（P<m 亚槽洞→P=m→偏移 P−m 拷包；P≥m+F 跳过）；
  load_next_slot 喂 m=media_frame（==0 回退 k×F，u16 legacy/帧 0 安全）；advance 跨包 m+=F
  （连续包假设，修亚槽多跨）；frames_before/after 改 media_frames。量化根因（479/480/481
  余数被丢）已修。3 亚槽单测。739×3。
- **Phase 3（进行中）**：P<m 洞 P0.6a 分类（source_gap_until_media_ 存恢复包精确起点，
  槽×F 会漏判亚槽洞）→ 源静音 conceal_src / 网络帧粒度 fill conceal_loss；conceal 槽当量
  计数（洞触及每槽 +1，跨槽计多槽）；sample_at/set_sample 改 span（写 fill 到 dst 不破坏
  真实包）；store first_available_media()（Missing 洞按下一已知 m，不用 m+=F 猜测）。
  源/网络亚槽洞分类 + 槽当量计数单测。
- **Phase 4（进行中）**：backward 重锚**双路径**——u64（media_frontier>0）精确落点
  P_t=H−T_frames（H=media_frontier+F 亚槽），k_t=floor(P_t/F)，reanchor_to_media 保留槽内偏移
  + reanchor_play_floor_to(k_t)，clamp 用 first_available_media，gate 用 exact P；
  **u16（media_frontier==0）保持原始槽基**（last_seen−target 含拒绝包、gate/clamp 按槽），
  行为与 P1.1a 前完全一致（RestartUnderrunRecovery 依赖此口径——曾误用 producer_highest+1
  致回归，已修）。no_content 豁免两路径保留。Missing 长洞精确跳 P=m_next−T
  （first_available_media 真值 + max_plc cap，store 空不跳）。单测：u64 backward P_t=530
  精确（非 480）/BL==576==T/槽 lead holding 基线；Missing 长洞跳 P=2688/depth==192==T。
  **发现**：exact 落点后槽 gate buffered=highest−k 与 exact BL 失配（5<6 holding）——
  Phase 6 改 exact BL gate 修。startup prefill 保持槽基（行为不变）。
- **Phase 5（进行中）**：Opus 解码帧内偏移（Phase 2 pull 已 codec-agnostic，按 P−m 拷解码帧）；
  P<m 亚槽洞 Opus PLC 分支（decode_plc 外推 F 帧取洞帧，hole>F 分多次；失败回退静音），
  替代 Phase 3 的 Opus 静音 conceal_loss。**提醒 1 修**：store 加 has_u64_media() 显式标志
  （收到 u64 media_sequence 置位），backward 双路径用它判定（media_frontier==0 与 u64 首包
  m=0 歧义消除）。mock decoder 单测：Opus 亚槽洞 PLC（0x7F 图样）/帧内偏移分次 pull 字节 exact；
  真实 Opus 测试零回归。
- **Phase 6（代码落地，e2e 待跑）**：exact BL 量纲一次改净——content_head H（u64=media_frontier+F，
  u16=(highest+1)×F）；published_lead_frames_=H−P；ready gate u64 用 exact BL>=target_frames
  （修 P4 槽 gate 5<6 holding 失配）、u16 保留 ready_to_play 槽基；start_depth=H−P；P0.1 prefill
  u64 jump_to_media(H−T)、u16 jump_to 槽基。P0.6b/c starving/late_burst/fraction 读 published_lead
  随 exact 量纲（packet-count 信号不变；u16 边界测试用 u16 push→published_lead 不变→全绿）。
  验收测试：479/480/481×40 包循环 reanchor=0/forward_jumps=0（量化根因修复）；depth==T 由 P4
  测试覆盖（backward BL==576==T、Missing 跳 depth==192==T）。RestartUnderrunRecovery u16 回归绿。
  **e2e 验收通过（p11a，带 trace，三阶段 + 末尾 capture 切设备）**：正常/快速切歌自愈
  **96–232ms**（坏跑 45s）；conceal_loss 最大单拍增量 95 槽（latch 指纹是持续 ~360/拍）→
  **无量化 late_burst latch**；supp gate 全程 0（58 次压制全 cooldown，无 clamp 压制）；
  reanc_src=11/0/0 deficit；scp e/F=floor=f exact 一致；末尾 capture 切设备 ~2.1s 恢复
  （短暂杂音，P0.3 设备切换路径，恢复好）。20 重锚全自愈、18 stall。日志 temp/p11a_client.log
  + temp/s_p11a.log。**P1.1a 收口**：量化根因（亚槽余数丢失→累积偏移→late_burst latch）
  单测 + 实机双重验证修复；下一步 P1.1b（Recover 正式取代 P0.6b/c）。

## 9. P1.1b — Recover 正式状态机（设计 v2 评审通过 + §9 可行性确认，6 阶段）

设计 `playback_p1_1b_design.md`（v2 评审通过 `fd6e9f6`，可行性 §9 `a6b535d`）。
pull 线程状态机用 exact BL + late 分数 + fill + source_silence 直接决定 hold/ratchet/
DropToTarget，绿后取代 push-strand P0.6b/c（P0.6a 源/丢包分类永久保留）。

- **Phase 1（`feec0d5`）**：状态机骨架 + Starved hold。
  - 新增 `PlayoutState{Prebuffer,Content,Conceal,Starved}`（pull 线程独占分类，每拍 O(1)，
    `published_state_` 原子发布）；`PlayoutPullResult.state` + `state()` 诊断 accessor。
    `holding` 语义不变（仍只表 prefill），Starved 看 state。
  - **hold 仅 u64 exact 路径**（`has_u64_media()` 分支）：u16 槽基完全冻结——P0.6b/c 边界
    （SwitchStallStuck/LateFraction*/ClassicLateBurst 等）依赖 stall 期 P 自由前进形成卡死态，
    若 u16 也 hold 会破坏冻结回归。u64 是 P1.0a C4 起的生产路径。
  - **Starved 判据**：`u64 && started_ && H≤P && !source_silence && consecutive_out_of_window_==0`。
    OOW 排除忠实设计 §2 转移表（"producer OOW" 是 Starved 退出触发）：Phase 1 退出落到 legacy
    自由前进（DropToTarget 未建），同时保住 `U64PushLargeGapMapsExtendedWithoutReanchor`
    （OOW 拒绝后空洞仍前进）回归。source_silence 排除 → Phase 2 才接 marker ratchet。
  - **hold 动作**（设计 §9 改动点 1/2）：ready gate + start 块之后、pull 循环之前拦截；
    P 完全不动、不 pull、不推进解码器、输出静音、store floor 不动；`continuity_pending_`+
    last_samples_=0（恢复首拍从 0 淡入，与 Missing 同语义）。while 条件加 `!hold_beat` 跳过循环。
    forward_jumps 判据加 `!hold_beat` 豁免（P 不动但交付静音帧会误报）。lead/BL 仍由公共尾部
    发布（=0）→ `no_content()` true → 速率环喂 neutral lead（rate 冻结，P0.7 既有路径）；
    play_age 不在 hold 拍计算（不用陈旧 arrival）。
  - **hold_cap**（设计 §3/§8）：`min(capacity_ms−T_ms−F_ms, 200ms)` 换算帧；`hold_frames_`
    累计 hold 交付帧，超 cap 退出 hold 走 legacy 自由前进（Phase 3 改 DropToTarget）；
    有内容/源静默/prefill 清零（新 episode）。reset() 清 hold_frames_/state_。
  - **改动点 3（SourceSilence ratchet）/4（DropToTarget clamp）属 Phase 2/3，本轮未做**；
    P0.6a/b/c push 检测器与 apply_pending_reanchor 完全未动（双跑对照）。T 不降、exact media
    pull 消费不变。
  - 必测两条（先红后绿）：`StarvedHoldFreezesPlayheadAndRecoversAtDepth`（hold 5 拍 P 不动/
    forward_jumps 不增/每拍满帧无 xrun/BL 发布 0/恢复 BL=480 零重锚）；
    `KnownHoleConcealsWhileFrontierEmptyHolds`（同 192 帧：P<m 走 Conceal P 前进+conceal_loss，
    H≤P 走 Starved P 不动+零掩盖，不混）。红证据：legacy 自由前进 P=384≠192/missing=2/conceal=2。
  - 全量 ctest **750/750 ×3**（基线 748 + 新增 2），0 disabled；aqua_playout_tests 200 绿
    （u16 边界 + U64PushLargeGap 全保持）。
- **Phase 2（`d460e0d`）**：SourceSilence marker ratchet（设计 §3/§9 点 3）。
  - `PlayoutState` 加 `SourceSilence`；controller 持 `const SourceClockTracker*`
    （`set_source_clock`，pull 只读快照取 marker_media，**不跨线程写 P**）。
  - **SourceSilence 门控**：`u64 && started_ && H≤P && source_silence_ && tracker!=null`。
    BL>0（H>P）不进分支 → Content（marker 也不 ratchet，避免有声拨头跳变）。
  - **ratchet**：`P=max(P, marker_media−T)` 单调只前进；`reanchor_play_floor_to(k)` +
    `jump_to_media(P,k)`（k=floor(P/F)，**floor 同步**否则恢复包 OOW；jump_to_media 不 bump
    epoch——ratchet 非时间线断裂）；m 由恢复后 load_next_slot 喂真实值。两 marker 间
    （elapsed≤100ms）P 不动；输出静音/不 pull/不推进解码器；forward_jumps 豁免（ss_beat）；
    lead/BL 公共尾部发布 0（rate 经 no_content 冻结）；play_age 不算（不用陈旧 arrival）。
  - **marker 丢失**：>1 周期（100ms，kSourceMarkerPeriodNs=CLOCK_MARKER_THROTTLE 契约）
    末次 marker+名义率外推 S；>2×周期无 marker/内容 → 转 Starved（P 完全不动，hold）。
  - **接线**：marker observer 补 `tracker->publish()`——静默期只有 marker 无音频，arrival
    observer 的 publish 不触发，不补则 pull 读到陈旧 marker_media（ratchet 失效）。
    `source_clock_` 声明移到 `playout_store_` 之前 → 析构更晚，tracker 比 controller 长寿
    （pull 持裸指针，by construction）。
  - 三条红→绿测试：`SourceSilenceRatchetPinsPlayheadAndRecoversZeroReanchor`（长静默 600ms
    >capacity，P 钉 S−T/两 marker 间不动/SourceSilence 不落 Starved/fj 豁免；恢复零重锚
    depth==T，floor 同步→恢复包 Accepted 非 OOW）；`SourceSilenceMarkerLossExtrapolatesThenStarves`
    （+150ms 名义率外推 P=12576，+250ms>2×周期转 Starved P 冻结）；
    `SourceSilenceMarkerWithContentAheadStaysContent`（BL>0 走 Content 不 ratchet）。
    红证据：legacy 自由前进 state=Content≠SourceSilence、P 跑偏。
  - 全量 ctest **753/753 ×3**（750 + 新增 3），0 disabled；u16 回归 + P0.6b/c 边界全保持
    （SourceSilenceDoesNotTriggerDeficit 绿）。P0.6a/b/c 与 apply_pending_reanchor 仍未动；T 不降。
- **Phase 3（`eb29caa`）**：DropToTarget + 卡死 vs dip + hold_cap/OOW 退出改造
  （设计 §5.4/§9 点 4）。
  - `PlayoutState` 加 `DropToTarget`；`drop_events_/drop_frames_` 计数 + accessor，
    `result.drop_frames/fast_start`。
  - **DropToTarget 动作**：`P=clamp(H−T, first_available_media, H)`（fam≤H−F<H 天然不落 H；
    可用内容<T 落最早可用 + fast_start，depth<T）；`reanchor_play_floor_to(k)` +
    `reanchor_to_media(P,k)`（真跳变 epoch++）；清槽淡入；`started_` 保持 true（fast_start
    立即开播，不回 prefill）；drop 拍输出静音淡入、下一拍 Content 从落点开播。
  - **触发**（仅 u64）：Starved 几何下 OOW（consecutive_out_of_window_>0）/ 卡死
    （late_fraction_pct_>50 && fill_growing_）/ hold_cap 超时 → DropToTarget（**取代 Phase 1
    的 legacy 自由前进**，设计 §5.2）；高水位 BL>T+max(10ms,arrival_gap_p99) 持续≥2拍 →
    DropToTarget。瞬时 dip（late 分数低）→ Starved hold 不跳。
  - **信号发布**（P0.6c 口径复用，检测逻辑不变）：`update_late_deficit` 发布
    `late_fraction_pct_`（窗内 late×100/count，样本不足=0）+ `fill_growing_`（conceal_loss
    窗内增量）；`update_target` 发布 `arrival_gap_p99_ms_`。push 写、pull 读。
  - **双跑遮蔽（重要）**：卡死判据与 P0.6c fraction_fire 同信号，P0.6c push strand 先投递
    backward reanchor、pull 入口先应用 → 遮蔽 DropToTarget。卡死→DropToTarget 的隔离验证
    在 **Phase 5 移除 P0.6b/c 后**（届时卡死唯一出口 DropToTarget）。Phase 3 测试断言
    "信号喂入 + 恢复发生（drop 或 reanchor）"。
  - **范围决策**：drop_policy v0 仅 jump（drain 旋钮推迟）；渲染断流保留现有 P0.3
    stream_restart 路径（Phase 4 Resync/设备切换再精确化 u64 H−T），不在 Phase 3 重写。
  - 五条红→绿测试：高水位 P=H−T 精确 depth==T；clamp H−T<first_available 落最早可用
    fast_start depth<T；hold_cap 超时→DropToTarget；OOW 退出→DropToTarget；卡死 vs dip
    （dip hold P 不动零 drop / 卡死信号>0.5+恢复）。红证据：legacy 无 drop/自由前进。
    **U64PushLargeGap 回归更新**：第二拍 OOW 后从 legacy 自由前进改为 DropToTarget（u64
    OOW 退出被取代的行为；OOW 映射核心断言保留，drop 与 reanchor 分开计数）。
  - 全量 ctest **758/758 ×3**（753 + 新增 5），0 disabled；aqua_playout_tests 208 绿
    （u16 回归 + P0.6b/c 边界全保持）。P0.6a/b/c firing 与 apply_pending_reanchor 未动；T 不降。
- **Phase 4（`c2b96d2`）**：Resync（generation/SSRC 变化）+ 控制线程 reset 编排
  （设计 §5.5）。
  - `PlayoutState` 加 `Resync`；`resync_pending_`（pull 置位/控制线程清）+ `resync_events_`
    （累计，与 drop/reanchor 分开）+ accessor；`service_resync()`（控制线程编排入口）。
  - **判定源**：pull 读 tracker 快照 `generation`（SSRC 变化由 tracker generation++ 表达），
    `have_generation_` 建立后 generation 变化 → 置 resync_pending_。**ts 回退不单独判**
    （亚槽/大 gap 会误判，提醒 2）；同 SSRC 的 ts 回退 generation 不变 → 不 Resync。
  - **pull 不 reset**：Resync 待处理期 pull 只输出静音、P 不动（reset 需双方静止，不能在
    pull 线程做）。
  - **控制线程编排**（提醒 1，关键线程模型）：`service_playback_resync()`（poll_control 每
    tick 检查 resync_pending_）post 一个 **ioc 任务**：`playback_->stop()`（join 音频回调
    → pull 静止）→ `service_resync()`（reset→Prebuffer）→ `playback_->restart()`（同设备
    stop 幂等+start，复用 config/callback → 重新攒 T）。**push 静止由单 ioc.run() 线程保证**：
    所有模型（c_api/GUI control==ioc；CLI control≠ioc 但 push 仍在 ioc）都是单 ioc.run()
    线程，ioc 任务与 UDP strand handler 串行 → 任务执行期间 push 静止。c_api/GUI 任务排在
    poll_control 返回后（异步不死锁）；CLI 任务在 ioc 线程，lifecycle_mutex_ 串行播放操作。
    经 callback_gate_ 保活。
  - **设备切换不混**（提醒 3）：Phase 4 只做 Resync（源身份变化）+Prebuffer；现有 P0.3
    渲染断流路径（restart_on_error，store 结转不清空）保留不重写。Resync 走 reset（清 store），
    设备切换走 P0.3（结转）——两条路径区分。resync_events/drop_events/reanchor_count 分开计数。
  - 两条红→绿测试：`ResyncOnGenerationChangeRebuffersToTarget`（SSRC 变化→generation→
    Resync 静音等待 P 不动→service_resync→Prebuffer 重新攒 T→Content；resync_events=1 /
    drop=0 / reanchor=0）；`TsRegressionWithoutGenerationChangeDoesNotResync`（同 SSRC ts
    回退不 Resync）。红证据：禁用 generation 检测→resync_pending 不置位/state 非 Resync。
  - 全量 ctest **760/760 ×3**（758 + 新增 2），0 disabled；aqua_playout_tests 210 绿
    （u16 + P0.6b/c 边界保持）。P0.6a/b/c 与 apply_pending_reanchor 未动；T 不降。
  - **待实机验证**：runtime 编排（ioc 任务 reset+restart）需真机 SSRC 变化/设备切换 e2e
    确认（单测覆盖 controller 层；多线程编排靠线程模型推理 + 实机）。drop/resync 计数 po
    诊断 surface 留 Phase 6（c_api/JNI 边界，handoff 收尾项）。
- **Phase 5（`2c5fa86`）**：移除 u64 的 P0.6b/c push 投递 + backward 承接，
  恢复由状态机接管；**u16 legacy 冻结保留 P0.6b/c**（设计 §4/§5，用户裁定）。
  - **范围裁定（生产 vs legacy 划界）**：生产是 u64（P1.0a 起，有 exact media clock）；
    u16 是 raw sequence 兼容路径（media_frame=0，无 exact P/H）。状态机扩 u16 需另做槽基
    版本（H−T/marker_media−T/H≤P）=解冻 u16+重写 7 条冻结边界，低价值高风险。故 **Phase 5
    只删 u64 legacy，u16 旧检测保留**（design §5「状态机逻辑共用、量纲按 has_u64_media
    分支；u16 保持槽基」）。**u16 的 P0.6b/c 移除是未来单独任务（可随 P1.3 协议 v4 评估），
    后续勿误删 u16 检测。**
  - **信号发布留、投递按路径分**：`update_late_deficit`/fraction 窗继续算并发布
    `late_fraction_pct_`/`fill_growing_`（u64 状态机卡死判据用），但 `reanchor_request_`
    投递只对 `!has_u64_media()`（u16）生效。`push_impl` 的 OOW/Late 投递同样 u64 早退
    （计数 consecutive_out_of_window_/consecutive_late_ 仍更新，状态机 OOW 判据读）。
  - **apply_pending_reanchor backward 只服务 u16**：u64 backward（含手动 request_reanchor
    LateBurst）按 has_u64_media 早退压制（supp gate++）；u64 落点数学已移除（DropToTarget
    复用同一 H−T clamp）。u16 backward 槽基落点保留（RestartUnderrunRecovery 口径）。
    forward（OutOfWindowBurst/TimestampJump）保留（u16 push 投递 + 手动请求）。
  - **双跑遮蔽在 u64 消失**：u64 fraction_fire 不再投递 → 卡死唯一出口 DropToTarget。
    Phase 3 Test C 卡死部分升级为隔离断言（drop_events>0 且 reanchor_count 不增）。
  - **u64 手动 backward 测试改挂 DropToTarget**：`BackwardReanchorLandsExactMediaDepthT`
    → `DropToTargetLandsExactMediaDepthT`（OOW 触发，核心落点 P=530/k=5/BL==576 保留，
    改断言 drop_events=1/reanchor_count=0）。
  - **P0.6a 源/丢包分类保留**（note_source_gap/source_gap_until/conceal_src/loss，掩盖选型
    仍用）；reanc_src/supp 过渡计数保留（u16 侧对账）。
  - 验收：u16 七条边界全绿（SwitchStallStuck/LateFraction*/NormalThinLead/LateRateHigh/
    ClassicLateBurst/RealConsecutiveLateBurst/AStructuralLateBurst/BackwardReanchorNotSuppressed，
    冻结不动）；u64 DropToTarget 5 条 + 卡死隔离 + Resync 2 条绿。全量 ctest **760/760 ×3**，
    0 disabled；aqua_playout_tests 210 绿。T 不降。
- **Phase 6（`2f43ce2`；带 trace e2e 通过，P1.1b 收口）**：PI 接口预留 + diag surface 一次改净
  + 验收矩阵。
  - **PI 接口预留（克制，不动 T/rate 行为）**：`rate_target_ms()` accessor（=target_packets×
    packet_ms，速率环设定值）；exact BL（`lead_frames()`=H−P）已是 StorePlaybackStage
    RateActuator 输入（P1.1a P6 接好）。RateActuator 仍纯比例（刻意无积分，注释见
    rate_actuator.h）；**PI 控制律 P1.2 才实现**。单测 RateTargetMsExposesSettingValue。
  - **diag surface 一次改净**：`po{}` 加 `drop_events/drop_frames/resync_events`（与 reanc/supp
    同口径）；snapshot_view 渲染 `drop/drop_fr/resync`；c_api `aqua_client_store_diag_t`
    FIELD_COUNT 24→27 + 映射；JNI aqua_jni.cpp static_assert 27 + values[24-26]；Kotlin
    AquaStoreDiag EXPECTED_FIELD_COUNT 27 + dropEvents/dropFrames/resyncEvents。**reanc_src
    在 u64 下显示 0/0/0**（push 不再投递），drop/resync 才是 u64 恢复信号——c_api/JNI 消费者
    读新字段，不误读旧语义。单测：snapshot_view drop/resync 渲染 + capi 新字段。
    （JNI/Kotlin 机械同步，static_assert 守护；Android 构建验证待用户侧。）
  - **验收矩阵（u64/u16 分栏）**：
    - **u64（生产，状态机）**：无量化 late_burst（NoQuantizationLateBurstOnSubSlotStream）/
      depth==T（DropToTargetLandsExactMediaDepthT、MissingLongHoleJumpsToNextMinusTarget）/
      长静默零重锚（SourceSilenceRatchetPinsPlayheadAndRecoversZeroReanchor）/ 卡死 vs dip
      隔离（DropToTargetStuckVsTransientDip，drop>0 reanchor 不增）/ Resync
      （ResyncOnGenerationChangeRebuffersToTarget、TsRegressionWithoutGenerationChangeDoesNotResync）/
      DropToTarget（HighWater/ClampFirstAvailableFastStart/HoldCapTimeout/ProducerOutOfWindow）/
      Starved hold（StarvedHoldFreezesPlayheadAndRecoversAtDepth、KnownHoleConcealsWhileFrontierEmptyHolds）。
    - **u16（legacy 冻结，只跑边界，不新增状态机断言）**：SwitchStallStuck/LateFraction*/
      NormalThinLead/LateRateHigh/ClassicLateBurst/RealConsecutiveLateBurst/AStructuralLateBurst/
      BackwardReanchorNotSuppressed/RestartUnderrunRecovery。
  - 全量 ctest **761/761 ×3**（760 + PI 预留 1），0 disabled。
  - **带 trace e2e 验收通过（2026-11-17，两机实验室：laptop 192.168.111.111 USB-LAN 有线
    server/capture，desktop client/playback；53150 TCP+UDP；client `--jb-trace`，server
    `--log-level info`）**。三段各 120s（按交接约定，非长静默/设备切换）：
    ① 正常播放歌曲 10:42:40–10:44:59 ② 有间隔点击音量滑块 10:44:59–10:47:09
    ③ 快速切换歌曲 10:47:09–10:49:36。stimulus 由用户驱动，出声前 heads-up。
    - **逐段（po{} 快照差分；drop=po.drop_events，closs=conceal_loss）**：

      | 段 | 快照数 | reanc Δ | drop Δ | resync Δ | closs Δ | 单快照 closs 峰值 | scp.sil=1 |
      |---|---|---|---|---|---|---|---|
      | ① 正常 | 113 | 0 | 1（startup） | 0 | 0 | 0 | 13/113 |
      | ② 滑块 | 106 | 0 | 9 | 0 | 67 | 17 | 60/106 |
      | ③ 快切 | 119 | 0 | 6 | 0 | 128 | 35 | 11/119 |

    - **全程累计（末快照，u64 生产口径）**：`reanc=0/0/0`、`reanc_src=0/0/0`、`supp=0/0`、
      **`po.drop_events=16` / `po.drop_frames=26523`**、`po.resync_events=0`、
      `conceal_loss=217`、单快照 conceal_loss 峰值 **35**、`render_gap=0`、`fwd=0`、
      `epoch=16`；client **0 warn/error/fatal**。server：cstate active 368 / quiescent 105 /
      silent 7，`capgen=1`（本轮无 capture 设备切换），`disc_ev=132`，qst ticks 40516。
    - **字段口径核对点（防 c_api/JNI 误读）**：末快照 `net.drop=0/0/0.0`、`dropinj=0` 是
      **注入丢包率（T/D/R 口径，无 `--drop-audio-percent` 时为 0）**，与恢复信号
      **`po.drop_events=16` / `po.drop_frames=26523`（DropToTarget 次数/帧数）不同口径**。
      "16 次 / 26523 帧" 必须读 `po.drop_events`/`po.drop_frames`（c_api 27 字段、JNI/Kotlin
      dropEvents/dropFrames），不可读 `net.drop`/`dsp.drop`。
    - **resync=0 解释**：快速切歌保持 SSRC/generation 不变（源跳变 ≠ 流身份变更），
      不触发 Resync，符合设计；恢复经 DropToTarget 落点 depth==T。
    - **对照 p11a 基线**：reanc 20→**0**、reanc_src 11→**0/0/0**、supp 58/0→**0/0**、
      conceal_loss 866→**217**（↓4×）、单快照 closs 峰值 95→**35**（latch 指纹 ~360/snapshot，
      本轮无 latch）；切歌自愈 p11a 96–232ms → 本轮 DropToTarget 落点 lead≈tgt **≤1s 即时
      constructive heal**（② 段末 lead==tgt==12ms，depth==T）。本轮三段不含设备切换，
      p11a "capture 切设备 ~2.1s" 基线未被本规程触发。
    - **听感**：用户双机分耳独立确认正常，延迟水平与 p11a 保持一致（perceptual PASS）。
    - **证据**：`temp/p11b_client.log`（601668 行）/ `temp/s_p11b.log`（535 行，scp 自
      laptop C:\aqua\logs\s_p11b.log）/ `temp/p11b_phases.txt`（段边界）；分析脚本
      `temp/analyze_p11b.py`（po{} 差分 + scp 解析，已在 p11a 上复现基线校验）。
      **temp/ 日志不入库。**
    - **收口前重建核对**：旧 PID 54500（桌面 debug 残留 server）已停；干净全量重建
      Debug，`aqua_server_cli.exe` 重链接成功（10:12:29，4,494,848 bytes，已部署 laptop
      C:\aqua\bin）；全量 ctest **761/761 ×3**（92.79/92.48/93.53s），0 disabled，复确认。
  - **P1.1b 正式收口**（6 阶段代码 + 带 trace 三段 e2e + 听感均通过；收口提交 `393ecc9`）。
    下一步 P1.2（PI 速率环 + T 地板 → 12ms），先出一页设计审过再写代码。
