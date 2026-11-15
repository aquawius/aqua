# Playback P0 施工决策记录（decision record）

> 状态：**施工依据**，一页纸。完整设计见 `playback_redesign_proposal.md`（SCP v2）。
> 本文钉死 P0 的契约、不变量、范围、验收，避免"假失败"（验收写错）与"假成功"
> （改一行 clamp 就当修好）。P0 不做结构性重构；那是 P1。

## 1. 契约（以代码为准，文档旧语义不作数）

- 源媒体时钟 = 已写样本 + 累计 skip，锚 QPC；**连续、墙钟锚定**；内容才不连续。
- wire `timestamp` = 媒体时间唯一真值；`sequence` = media/F 截断，**只做排序/落槽**；
  不保证 `ts = base + seq*F`（亚槽余数存在）。
- 虚拟跳变：源断档 seq+ts 同跳、不写 PCM、不合成静音；marker（PT=98）注解源时钟。
- `protocol.md` / `architecture.md` §7/§8/§10 仍是 master 旧语义（静默补样本/时间线
  标记退休），**事实性错误现在改**；架构语义等 P0/P1 实测后重写。

## 2. 不变量（I1–I6）

| # | 不变量 |
|---|---|
| I1 | wire timestamp 是媒体时间唯一真值；sequence 只排序/落槽 |
| I2 | 播放头推进者是设备回调；唯一例外是明确定义的恢复动作 |
| I3 | store 不做策略；engine 不做存储 |
| I4 | 一个状态只有一个写者；push strand 与 pull 线程只经快照/原子交接 |
| I5 | RT 路径不分配/不加锁/不阻塞；解码有预算 |
| I6 | 一个误差只有一种机制修：漂移→速率；缺内容→掩盖；台阶→恢复；身份→resync |

## 3. 执行器所有权三规则（防多机制打架）

1. 一拍内 `{PI 修正, DropToTarget, hold}` **最多一个**生效。
2. `T` 变化**永不移动 P**；掩盖**永不改变 ratio**。
3. Drop/Resync 重置 PI 积分；Starved/SourceSilence 冻结积分。
- 配套：**原因分类只做一次**。`GapCause{Source,Network,Unknown}` 由单一 tracker 产出，
  掩盖选型与 target 快攻读同一枚举，不在 estimator/engine 各判一次。

## 4. P0 范围（7 项，按依赖排序）

1. `PacketStore::first_available()`（Ready-only 扫描，O(capacity)，nullopt=无包，
   陈旧读注释）；主要给 backward 选 first_playable + 诊断，forward 主路径不依赖。
2. **P0.1 重锚→重新 prefill**（不是 clamp）：forward `origin=target`、backward
   `origin=max(seen−T, first_playable)`；`reanchor_to(origin)` + floor + `started_=false`，
   **复用现有 `!started_` 开播路径**等够 T 再以 lead==T 开播。
3. **P0.2 删 TimestampJump 动作**（保留观测计数）；亚槽跳变交给速率环/掩盖。
4. **P0.6+P0.5** marker 精确 (ts,arrival) → 单一 GapCause；掩盖选型（源断档→静音不碰
   解码器状态；丢包→PLC/fill）；target 快攻**只对 Network**，Source 永不抬 T。
5. **P0.7 neutral lead**：no_content_mode 下喂 actuator neutral lead(=target) 或冻结
   ratio；进出 reset resampler/accum/last_pull。**不声称阻止长静默漂移**（hold/ratchet 是 P1）。
6. **P0.3 渲染断流阈值** = endpoint_buffer + callback + slack，2 拍滞回，render_gap 计数。
7. **P0.4** T 的 block 用实测 arrival_gap_p99（协议通告留 P1）。

**P0 不碰**：采样级播放头、状态机、LateBurst 删除、协议 v4、architecture 重写。

## 5. 验收（A–E；红→绿）

- **A（p4b 亚槽）**：五连 479/480/481 亚槽跳变 → TimestampJump 重锚 0 次、epoch 不变、
  无 drop。late_burst 允许出现，但其后恢复必须 prefill 到 T，不是零深度。
- **B（p3 大跳）**：大跳重锚 → epoch+1、**不落 H**、`started=false` 直到 T、开播 lead==T、
  无"零深度开播后连续 underrun"。**注意**：+145 槽=290ms > capacity 110ms，H−T 落在空洞，
  clamp 也救不了 → 所以是"重锚→prefill"，不是"重锚那一拍 depth==T"。
- **C（渲染）**：70ms 断流 → 恰好 1 次恢复、lead 1s 内回 T±2。
- **D（分类）**：源断档 → conceal_source↑、target_changes 不↑；网络丢包 → conceal_loss↑、
  T 最多抬一次。
- **E（干净 10min）**：无 TimestampJump、无渲染重锚、T 稳定、无 underrun。

**P1 才验收**：无"量化型 late_burst"、任意跳变后 depth==T、长静默 ratchet、BL_ewma/PI。
（P0 既不换采样级播放头也不删 LateBurst，量化根因仍在 → "no late_burst" 与 "depth==T"
都是 P1，不是 P0。）

## 6. 施工纪律

每步**先红后绿、单独提交**；只跑相关回归（Playout*/PacketStore*/RateActuator*/
AudioNetworkDispatcher*）+ 最后全量 ctest。Step 0 先写两条红测试（A 亚槽、B 大跳）确认红。
P0 完成跑两机 p3/p4b 收指标表，冻结 P0，再定 P1 采样级播放头切法。

## 7. P0 冻结状态（2026-11-16）

**已修（提交 a0b6d85→c70226e）**：P0.1 重锚→prefill；P0.2 删 TimestampJump 动作；
P0.3 渲染断流几何阈值；P0.4 实测 arrival_gap_p99 地板；P0.5/P0.6 GapCause + target
门控（源断档永不抬 T）；P0.6a 源断档坐标修复（gap_until 用恢复包真实 store 序号）；
P0.6b late-rate 卡死止血（late_deficit 渐衰 + lead<target + 200ms 冷却 → backward
reanchor）。全量 ctest 691/691（1 个 DISABLED 为 P1 u16 项）。

**P0.6b 实机验证**：快速切歌期间 conceal_loss 稳定不涨（修复前同场景涨到 6573）；
卡死态 ~200ms 内 backward reanchor 自愈（reanc=2 拉回），不再依赖"再切一首"消音；
误触发边界 5 用例全绿（buffer 充足/源断档/正常比例/关闭/连续 burst 不重复）。

**已知限制（P1 治本）**：
- **根因**：播放头过渡期自由跑、不锁源时钟 → 切歌的 stall+源跳变把它推前几槽。
  P0.6b 只是让卡死能自愈，没消除"跑前"本身。
- **放大器**：薄 T（P0.4 降到 12ms）+ P0.7 neutral lead 让触发概率/持续变大。
- **P0.6b 是止血**：可能多一次 ~20ms 后退重锚；detector 是 P1 Recover 的雏形，不丢。
- **u16 独立潜在缺陷**：frame_index 截 u16 + store 重扩展，gap>半窗选错 wrap
  （DISABLED_SequenceWrapLatchOnLargeGap 已确认红）→ P1 u64 直通 + reanchor 对齐 max。
- **WiFi 未验证**：P0 实机只在 LAN 验证。

**P1 范围（先出范围/验收，不直接大重构）**：SourceClockTracker（u64 直通、到达前沿、
GapCause）→ Recover（把 P0.6b 的 late-rate/lead/fill 升级为正式状态）→ PI 积分项
（让 T 安全降到 12ms）→ 长静默 hold/ratchet + 服务端 capture_block_frames 通告。