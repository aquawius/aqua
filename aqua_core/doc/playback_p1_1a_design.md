# P1.1a 设计（一页+）— 采样级播放头

> 状态：**草稿 v2，待评审**（v1 评审补 4 点：P↔k 映射 / 未知洞 / exact BL 阈值 / 帧粒度 conceal 计数）。
> 评审通过前不写代码。上游：`playback_p1_addendum.md` §1–§4、`playback_redesign_proposal.md`
> §4（时间模型）/§6（采样级播放头）/§2.1（槽量化根因）。前置：P1.0b tracker（`exact_source_media`
> 单调）、`media_frame` 已随包存储、flaky dispatcher 已清（732×3）。

## 1. 根因与目标

**根因（§2.1）**：播放头媒体时间用 `sequence×F + offset`（槽量化）。源跳变常非 F 整数倍
（479/480/481，F=96），store 按 `frame_index=media_frame/F` 量化到槽，**亚槽余数被丢** →
多次切歌累积偏移 → 量化型 late_burst、跳变后 depth≠T。P0.6b/c 是症状止血。

**目标**：`P` 以**帧**为单位、与槽 cursor 解耦；洞长由下一包精确起点 `m` 定，亚槽余数精确计入。
**验收：无量化型 late_burst；任意跳变后 depth==T（帧）。**

## 2. 坐标模型

```text
P   播放头精确媒体位置（帧，u64），独立于槽网格
k   槽 cursor（= store extended sequence = frame_index），每消费一个包 +1
m_k 槽 k 包的精确媒体起点 = StoredPacket.media_frame；m_k = k×F + r_k，r_k∈[0,F) 亚槽相位
H   内容前沿精确媒体 = frontier media_frame + F；BL = H − P（控制相位量，§4.1）
T   目标水位（帧）= target_slots × F
```

### 2.1 exact P ↔ store floor/k 映射（评审点 1）

store 全是槽/sequence 单位：`pull(k)`、`advance_play_floor_to(k)`、`reanchor_play_floor_to(k)`、
`first_available()`（返回槽号）。`pull(k)` 返回槽 k 的包（`extended_sequence==k`）或 Missing，
并把 floor 推进到 k（消费后 k+1）。**P 是帧，k 是槽，二者靠包的 m_k 桥接**：

| 操作 | exact 量 | 槽量 | 规则 |
|---|---|---|---|
| 取包 cursor | P | `k = floor(P/F)` 起 | pull(k) 得 m_k，按 §2.2 三分支 reconcile；消费完 `P=m_k+F, k++` |
| 包内偏移 | P−m_k | — | `m_k ≤ P < m_k+F` 时从 P−m_k 帧拷（不再整槽拷） |
| 重锚/prefill 落点 | `P_t = H − T` | `k_t = floor(P_t/F)` | `reanchor_play_floor_to(k_t)`（后退）/`advance_play_floor_to(k_t)`（前进）；P=P_t；pull(k_t) reconcile |
| first_available clamp | — | 槽号 | 经典路径 clamp k_t 到 first_available 槽；**P0.6c no_content 豁免保留**（lead==0 跳 clamp）；exact P_t 在槽内位置不变 |

**k=floor(P/F) 而非 ceil**：m_k≈k×F+r_k，floor 给 P 所在名义网格槽；实际 m_k 可能 >P（亚槽洞，
pull 出洞）或 ≤P（包内拷），三分支兜底。store floor=k_t 回收 <k_t 槽，与 exact P_t 槽内位置解耦。

**必做单测（phase 1/4 先写）**：`P 落在槽中间 + 重锚 H−T 非 F 倍数`——F=96、H=1000、T=150 →
P_t=850、k_t=floor(850/96)=8；验证 pull reconcile、`BL=H−P=150==T` 精确、floor 设到 8、
亚槽余数 r_k 不丢。

### 2.2 取包三分支 + 未知洞（评审点 2）

```text
pkt = store.pull(k)
Packet(m=m_k):
  P < m:        输出洞 [P, m)（精确帧，含亚槽余数），按 §4.1 分类；P=m
  m ≤ P < m+F:  从 P−m 拷到 m+F
  P ≥ m+F:      已播过头 → late_gap 计数，k++，P 不动，重试
  消费完:       P=m+F, k++
Missing（m_k 未知，评审点 2）:
  下一已知起点 = first_available() 槽的 media_frame（store 是"实际存了什么"的权威；
                tracker.latest_gap 仅佐证分类，不作 pull 主源）
  有下一包 m_next: 洞 [P, m_next)，cap = max_conceal_ms
  洞 > cap:       静音跳 P = m_next − T（§5.4），不逐帧无限掩盖
  无下一包(store 空): no_content，P 按设备速率填静音前进（有界），内容到达后 reconcile
```

**分类（P0.6a 帧粒度）**：洞区间与 controller `source_gap_until`（转 exact media）/`source_silence`
比对 → 源断档（静音、不碰解码器状态）；否则网络丢包（PCM fill / Opus PLC）。tracker.latest_gap.cause
与 gap_cause 佐证。源/丢包决定掩盖实现，不改洞长。

## 3. 边界：P1.1a 做 / 不做

- **做**：精确 P + 帧粒度 pull + 洞按 m + 重锚精确落点（P=H−T，depth==T）。exact media 从
  "只存不用"变"pull 消费"（**唯一松动护栏**，T 仍不降，P0.6a/b/c 保留）。
- **不做**：锁源/hold/ratchet（P1.1b）、PI BL 控制（P1.2）。P 仍按设备速率自由跑（±1% 执行器）。

### 3.1 exact BL 下 P0.6b/c 阈值复核（评审点 3，不留到 P1.1b）

`published_lead_frames_` 改发 **exact BL=H−P**（H 用 exact frontier）。锯齿：H 每包跳 ~F、
P 连续 → BL 峰峰 ≈F（量级同前但精确，亚槽可见）。

- **packet-count 信号不变**：deficit（50 late）、fraction（>0.5、50 样本）、consecutive（50 late）
  按包计数，与 lead 单位无关。
- **lead<target starving 门**用帧：target_frames=T_slots×F 精确；BL 精确比较比槽量化细 <F。
- **phase 6 必做**：exact BL 下复核 `SwitchStallStuck`/`LateFraction*`/`NormalThinLead`/
  `LateRateHighButBufferFull` 全绿；新增"exact BL starving 门"边界测试（BL 在 target 附近
  亚槽振荡不误触发/不漏触发）。阈值若需调，给出依据，不静默改。

## 4. RT 与掩盖

- pull 在音频回调：帧粒度拷无锁/无分配（store pull 返回 owned payload，零分配）；`current_slot_`
  整槽缓冲改按包帧偏移拷。
- 长洞（>max_conceal_ms）直接 P=m−T 静音跳，不逐帧掩盖。
- Opus：解码器产 F 帧，包内偏移 P−m 在解码帧内取；PLC 外推帧按帧切。

### 4.1 帧粒度 conceal 计数口径（评审点 4）

现 `conceal_src/loss` 按**槽**计（load_next_slot 每缺槽 +1）。帧粒度后洞可亚槽/跨槽：

- **口径决定**：`conceal_src/loss_slots_` 保持**槽当量**——一个洞触及的每个槽 +1（亚槽洞触及
  1 槽计 1，跨槽洞计多槽），与现有槽计数语义兼容；内部另记帧粒度洞长供诊断。
- **P0.6c 联动**：`fill_growing` 用 `conceal_loss_slots_` 窗内增量——槽当量口径下仍随洞增长，
  fraction 双信号不漂移。**phase 3/6 必做对照测试**：帧粒度洞 → conceal 槽当量计数符合预期；
  `LateFraction*`/`fill_growing` 在帧粒度洞下仍正确触发。

## 5. 风险

1. pull/load_next_slot RT 重写回归风险最高 → 6 阶段、每阶段红→绿+全量。
2. 帧粒度掩盖改 conceal 口径 → §4.1 对照测试，P0.6c 双信号复核。
3. P0.6b/c lead 阈值基于槽量化 → §3.1 exact BL 复核，边界测试不删（P1.1b 才取代）。
4. 重锚 exact 落点与 P0.1 backward clamp/first_available/P0.6c no_content 豁免交互 → §2.1 映射单测先写。

## 6. 分阶段（每阶段单独提交、红→绿、全量 ctest 连续 3 次）

1. **PlayoutClock 精确 P + k 解耦** + **§2.1 P↔k 映射单测先写**（P 单调、跨包 k++、offset=P−m、
   P 槽中间 + H−T 非 F 倍数落点）。
2. pull 帧粒度 + 洞按 m + **未知洞 cap/静音跳**（PCM；479/480/481 亚槽洞精确、depth==T）。
3. 帧粒度掩盖 + **§4.1 conceal 槽当量对照测试**（PCM fill / 长洞跳 / fill_growing 复核）。
4. 重锚精确落点 + **§2.1 落点单测**（P0.1 prefill / backward / no_content 豁免重验）。
5. Opus（解码帧内偏移 + PLC）。
6. **§3.1 exact BL 阈值复核** + 验收测试（无量化 late_burst / 任意跳变 depth==T）+ 带 trace
   三阶段 e2e（**含 P1.0b scp{} 确认，不单开**）+ P0.6b/c 边界绿。

## 7. 验收与护栏

- **无量化型 late_burst**：479/480/481 循环不累积偏移、不触发 late_burst。
- **任意跳变后 depth==T**：源跳变/重锚后 BL 精确==T（帧）。
- P0.6b/c 边界 + SwitchStallStuck + LateFraction* + NormalThinLead 仍绿（exact BL 复核后）；
  全量 ctest 连续 3 次绿（含 flaky 修复）。
- **护栏**：T 不降；P0.6a/b/c 保留到 P1.1b；**exact media 本轮起 pull 消费**（addendum §7 记录
  这一唯一松动）；锁源/PI 仍不做。
- **e2e**：带 trace 三阶段，同时确认 `scp{}` 的 v/g/f/e/ph/gap/sil/mk 与行为基线（P1.0b 观测
  并入本轮，不单开 session）；conceal/lead/reanc 与基线对照。