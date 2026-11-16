# P1.1b 设计（一页+）— Recover 正式状态机（取代 P0.6b/c）

> 状态：**草稿，待评审**。评审通过前不写代码。上游：`playback_redesign_proposal.md` §5（状态机）/
> §7（掩盖）/§8（速率环），`playback_p1_addendum.md` §1（快照）。前置：P1.1a 已落（精确 P/k、
> exact BL=H−P、帧粒度 pull、精确落点 P=H−T、tracker 快照）。
> 目标：把 P0.6b/c 的"症状启发式检测器"升级为**源时钟锁定的恢复状态机**——长静默不漂移、
> 切歌/设备切换零重锚或精确自愈、卡死与瞬时 dip 区分。

## 1. 信号来源（全部读现有原子/快照，无新跨线程写）

| 信号 | 来源 | 线程 |
|---|---|---|
| `BL = H − P`（exact，帧） | P1.1a content_head − clock_.media_frames() | pull 算 |
| `late 分数`（窗内 late/(late+accepted)） | estimator/tracker 快照（P0.6c 窗复用） | push 写、pull 读 |
| `fill 增长` | conceal_loss_slots_ 窗内增量（P0.6c） | push 写、pull 读 |
| `source_silence` / `marker_media` / `gap_cause` | SourceClockSnapshot（P1.0b） | push 写、pull 读 |
| `generation` / `ssrc` | SourceClockSnapshot | push 写、pull 读 |
| `arrival_gap_p99` / `stall_peak` | estimator estimates | push 写、pull 读 |

**线程所有权**：状态机跑在 **pull 线程**（音频回调，控制 P 前进/pull/掩盖）。P 仍消费者独占。
marker ratchet **不跨线程写 P**：tracker 发布 marker_media，pull 线程读快照后自己
`P = max(P, marker_media − T)`。push strand 的 P0.6b/c 检测器在 P1.1b 绿后**移除**（被状态机取代）。
RT：状态机无锁/无分配，O(1)/拍。

## 2. 状态转移表（互斥上下文 + 恢复规则）

```text
Prebuffer ──BL≥T──► Content
Content ──P<m 且 H>P（已知亚槽/丢包洞，前沿有内容）──► Conceal ──P 到 m──► Content
Content/Conceal ──H≤P（前沿无内容，BL≤0）──► Starved ──新内容到达──► Content/DropToTarget
Content ──BL>T+high_water 持续≥2拍 / 渲染断流 / 连续OOW──► DropToTarget
Starved ──marker确认源静默──► SourceSilence
Starved ──hold_cap超时 / producer OOW──► DropToTarget
SourceSilence ──首帧内容到达──► Content（P 与内容起点差∈[0,T]）/ DropToTarget
DropToTarget ──P=H−T 淡入──► Content
任意态 ──generation/SSRC变化 / ts非单调回退──► Resync ──reset+Prebuffer──► Prebuffer
```

**进入/退出判据用组合信号，不用连续计数**：
- **Conceal vs Starved**（评审修正：BL=H−P，故 BL≤0⟺H≤P，不能"BL≤0 且 H>P"）：
  **Conceal** 是 Content 子态——`P<m`（下一包精确起点前的已知洞）且 `H>P`（前沿有内容），
  帧粒度掩盖继续前进；**Starved** 是 `H≤P`（前沿无内容，BL≤0）且无 marker 确认 → hold、P 不动。
  单测须钉：同一帧数下 `P<m` 走 conceal、`H≤P` 走 hold，两者不混。
- **卡死 vs 瞬时 dip**（no_content 升级）：Starved 且 `late分数>0.5 + fill增长` 持续 → 卡死
  （DropToTarget 到 H−T）；BL 短时 0 但 late 分数低 → 瞬时 dip（hold 等內容，不跳）。
  P0.6c 的 no_content clamp 豁免升级为这个正式态判断。
- **DropToTarget 触发**：BL>T+high_water（high_water=max(10ms, arrival_gap_p99)）持续≥2拍，
  或渲染断流（回调间隔>端点撑住时长+周期），或连续 OOW，或 Starved 超时。

## 3. 各态行为

- **Content**：P 每拍按设备请求帧数前进（唯一常规推进者）；BL 喂 PI（P1.2）；缺槽按 §7 掩盖。
- **Conceal**（Content 子态）：已知洞（P<m 且 H>P），帧粒度掩盖（P1.1a P<m 分支）继续前进。
- **Starved/Prebuffer（无 marker）**：**P 完全不动**、不 pull，输出淡出静音（不推进解码器，§7.2），
  等内容。hold_cap=min(capacity_ms−T_ms−F_ms, 200ms)；hold 期 store floor 不动（容量约束）。
- **SourceSilence（marker 确认）**：**P 只随 ratchet 前进**（不是自由跑、也不是完全不动）：
  每收到 marker（pull 读快照 marker_media），`P=max(P, marker_media−T)`，floor 推到 P 槽；
  输出静音、不 pull、不推进解码器、rate 冻结。**两 marker 间（100ms）P 不动**；
  **P 单调只前进、不回拨**（回拨会让已输出时间线倒流）。marker 丢失：末次 marker+名义率外推；
  >2×marker周期无 marker/内容 → 转 Starved（P 完全不动）。
  > **Starved vs SourceSilence 的 P 语义写死**：Starved=完全不动；SourceSilence=随 marker ratchet
  > 单调前进。实现时不能把 SourceSilence 写成 hold（否则长静默又漂回去）。
  触发边界：仅"无内容 + marker 确认源静默"；BL>0 时收到 marker 仍走 Content（不 ratchet，
  避免有声时拨头跳变）。
  **收益**：长静默 P 钉在 S−T 的 100ms 内，恢复内容永远在窗口内，**零重锚/零 prebuffer/延迟不变**
  （修当前 P 按设备节奏走→漂移→OOW→重锚深度0）。连续 S(t) 跟随是 v1 可选增强，v0 不引入时钟估计器。
- **DropToTarget**：`P=clamp(H−T, first_available_media, H)`（复用 P1.1a 精确落点；永远减 T
  不落 H；可用内容<T 落最早可用+fast_start）。floor 推 P 槽、清当前槽、淡入。计 drop_events/frames。
  旋钮 drop_policy=jump|drain（drain 临时 2–5% 速率 200ms 消化）。
- **Resync**：generation/SSRC 变化/ts 非单调回退 → 停 pull、PacketStore::reset（控制线程编排双方静止）、
  清状态、Prebuffer 重来。计 resync_events。tracker generation 变化丢旧快照（P1.0b 已支持）。

## 4. 与 P0.6b/c 的替代关系

- P0.6b（late_deficit）/P0.6c（fraction 窗 + no_content clamp 豁免）是 push-strand 症状检测器，
  投递 backward reanchor。**P1.1b 状态机在 pull 线程用 exact BL + late分数 + fill + source_silence
  直接决定 hold/ratchet/DropToTarget**，不再需要 push 投递重锚。
- **替代顺序**：P1.1b 状态机绿（边界 + 新用例 + e2e）后，移除 push-strand P0.6b/c 检测器
  （update_late_deficit/fraction 窗/reanchor_request 投递）；apply_pending_reanchor 的 backward
  分支由 DropToTarget/Resync 取代。**保留** P0.6a 源/丢包分类（掩盖选型仍用）。
- 过渡：P1.1b 实现期 P0.6b/c 仍在（双跑对照），绿后才删。reanc_src/supp 计数过渡期保留对账。

## 5. u16/u64 双路径

- u64（has_u64_media）：exact BL + 精确落点 + marker ratchet（marker_media exact）。
- u16：保持槽基（BL=(highest+1)×F−P、落点槽、ratchet 用 marker_ts×F 网格）。
  RestartUnderrunRecovery 等 u16 回归全绿。状态机逻辑共用，量纲按 has_u64_media 分支。

## 6. 验收矩阵

| 项 | 判据 |
|---|---|
| P0.6b/c 边界 | SwitchStallStuck/LateFraction*/NormalThinLead/LateRateHigh 全绿（替代前双跑） |
| 源静默 hold | 长静默（>capacity）P 钉 S−T，恢复零重锚、depth==T、延迟不变 |
| 卡死 vs 瞬时 dip | 卡死（late分数高+fill增）→DropToTarget；瞬时 dip（late分数低）→hold 不跳 |
| Resync/设备切换 | generation 变化→reset+Prebuffer；capture 切设备自愈（对照 p11a ~2.1s） |
| DropToTarget | 高水位/渲染断流 P=H−T，drop_frames 计数，淡入 |
| u16 回归 | RestartUnderrunRecovery + 槽基边界全绿 |
| 无量化 late_burst | 479/480/481 循环 reanchor=0（P1.1a 已证，保持） |
| e2e | 带 trace 三阶段 + 长静默 + 设备切换：scp.gap/sil、reanc（应趋零）、conceal_loss、lead |

## 7. 分阶段（每阶段红→绿、单独提交、全量×3）

1. 状态机骨架（Content/Starved/Prebuffer/Conceal）+ hold（P 不动）+ 信号读取，u16/u64 双路径。
   **phase 1 必测 hold 不变量**：hold 期 P 不动/输出静音 → `forward_jumps_` 不增长（判据
   "P 前进帧数==交付帧数" 在 hold 期豁免）、rate_actuator 冻结、无 xrun；lead/BL 仍发布
   （供 diag/下一态判断）但不喂 PI；play_age/arr2spk 不用 hold 期陈旧值算健康度。
   单测："hold 5 拍 → forward_jumps 不增、无 xrun、恢复后 BL 正确"。
   另测"已知洞 vs 前沿无内容"：同帧数 P<m 走 conceal、H≤P 走 hold，不混。
2. SourceSilence marker ratchet（P=max(P,marker_media−T)）+ 长静默零重锚单测。
3. DropToTarget（H−T 复用）+ 卡死 vs 瞬时 dip 判据 + no_content 升级。
4. Resync（generation/reset/Prebuffer）+ 设备切换单测。
5. 移除 P0.6b/c push 检测器（绿后）+ apply_pending_reanchor backward 清理。
6. PI 接口预留（P1.2）+ 验收矩阵 + 带 trace e2e（长静默/设备切换/切歌）。

## 8. 风险

- hold（P 不动）改变"P 每拍前进"不变量 → forward_jumps 检测/速率环/lead 口径需复核。
  **phase 1 就钉死**：hold 期 forward_jumps 豁免、rate 冻结、lead/BL 仍发布但不喂 PI、
  play_age/arr2spk 不用 hold 陈旧值（见 §7 phase 1 单测）。
- marker ratchet 跨线程：必须 pull 读快照自写 P，不能 push 写 P（竞争）。
- 移除 P0.6b/c 时机：状态机未稳前双跑，避免恢复能力真空。
- hold_cap 容量算术：必须 < capacity−T，否则 hold 期新内容 OOW。

## 9. 评审可行性确认（核到当前代码，Phase 1 另起一段专注做）

设计 v2 评审通过、可行。评审对照当前 pull 代码确认 4 个真实改动点（新段落开工直接用）：

1. **forward_jumps hold 豁免**（`playout_controller.cpp:1195-1198`）：判据
   `frames_after−media_before != produced`，hold 期 P 不动但 produced>0 会每拍误报
   forward_jumps++。phase 1 须在状态机给 hold 期豁免（或只在 Content/Conceal 推进路径计）。
2. **ready 后拦截 hold**（`playout_controller.cpp:979-980`）：`ready=seeded&&(started_||bl>=target_frames)`，
   Starved 时 started_ 通常 true → ready true → 正常 pull 继续 load_next_slot。状态机必须在
   **ready 之后、正常 pull 循环之前**拦截 Starved/SourceSilence，直接输出静音返回，否则 hold 不生效。
3. **SourceSilence ratchet 的 floor/k 对齐**：`max(P,marker_media−T)` 后须同时
   `reanchor_to_media(P,k)`（或 jump_to_media）+ `reanchor_play_floor_to(k)`，m 由下次
   load_next_slot 喂真实值；否则 P 前进 floor 没跟上，pull(k) 落 floor 之前。**按 P1.1a
   reanchor_to_media 路径做，别新造**。
4. **DropToTarget clamp**：`clamp(H−T, first_available_media, H)` 与 P1.1a apply_pending_reanchor
   精确落点同数学；可用内容<T 落最早可用+fast_start，**别落 H**（depth 0 回 P0 老问题）。
   phase 3 测试覆盖"H−T < first_available"几何。

**节奏共识**：本轮从 Step B 到 P1.1a 收口 + P1.1b 设计跨度已大；Phase 1 是 pull 循环根本改造
（hold 改"P 每拍前进"不变量，牵动 forward_jumps/rate/lead/RestartUnderrunRecovery），RT 关键、
需反复红→绿迭代 → **另起一段专注做**。新段落从 Phase 1 起按 §7 六阶段推进；phase 1 先写
"hold 5 拍 forward_jumps 不增 + 已知洞 vs 前沿无内容不混"测试，再动 pull 循环。