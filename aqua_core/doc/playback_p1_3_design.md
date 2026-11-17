# P1.3 — 协议 v4 通告 capture_block_frames（一页设计，草稿待评审）

> 状态：**草稿 v1，待评审——审过再写代码**。上游契约：`playback_p1_brief.md` §P1.3
> （"ConnectAck 增 capture_block_frames，协议 v4，client/server/C API/Android 同步；
> 验收：冷启动 T 地板用通告值、v4 兼容绿"）、`playback_p1_2_design.md` **§10.5（写死的四条约束）**。
> 前置：P1.2 已 CLOSED（`e392543`，P1.2a–f 全落地、ctest 792×3、正常+切歌两段 e2e + 听感通过）。
> 原则：每阶段红→绿、单独提交、全量 ctest ×3、0 disabled；先单测钉死口径再上实机。
> **本设计的头号任务不是降延迟，而是"别让通告把 P1.2f 刚修好的地板抬回去"（§1/§4）。**

## 0. 目标与不改

**目标**：把"采集块大小"从**客户端写死的全局假设 10ms** 换成**服务端权威通告**，
让冷启动地板按真实采集几何取值（跨设备/跨后端正确），同时**保证稳态地板与 T 不劣于 P1.2f**
（T≤12–13ms、arr2spk≤~30ms、dfloor≈11ms、0 underrun）。

**不改（冻结边界）**：
- P1.1b 状态机语义（7 态转移、hold/ratchet/DropToTarget/Resync 落点）、P0.6a 源/丢包分类。
- u16 legacy 与 P0.6b/c 七条边界；**u16 的地板 block 路径完全不动**（§4 门控）。
- P1.2 的 PI/FF/漂移地板两档/降档投票（TC=10s、400ppm、地板驱动 2 票 vs 抖动驱动 6 票）。
- `target_ms_for` 仍是纯函数（地板由 controller 侧合成，公式签名不变）。
- **T 变化永不移动 P**；速率环、掩盖选型、重锚落点一律不动。
- 数据面（UDP 音频/分片/marker PT=98）不动；P1.3 只改**控制面握手**。

## 1. 两个量必须分清（实测证据，不是推理）

| 量 | 语义 | 本实验室实测 | 来源 |
|---|---|---|---|
| **采集块** `capture_block_frames` | 服务端 WASAPI 一次真实 packet 交付的帧数（**生产粒度上界**） | **480 帧 = 10ms**（min 96 = 2ms） | `temp/s_p12f.log`：`pkt=480/96/480` ×175 快照、`480/480/480` ×7 |
| **到达批粒度** `arrival_gap_p99_ms` | 客户端相邻两批到达的 P99 空档（**消费侧节奏**） | **3.0ms** | estimator（p11b/p12f 一致） |

**为什么两者差 3×（物理原因，有代码证据）**：一个 480 帧采集块在 PCM 2ms 流上被切成
**5 个 96 帧包**，由**独立 pacing 发送线程**按包时长发出（`audio_network_dispatcher.cpp:49–110`
`PaceWaiter`：Windows 高分辨率可等待定时器，避免 15.6ms 量化；MMCSS Pro Audio + 有界追帧 ≤5）。
**pacing 把生产粒度抹平成到达节奏**，所以客户端看到的空档 ≈ packet(2ms)+调度抖动 ≈ 3ms，
**不是 10ms**。采集块 10ms 只在 pacing 失效（线程饥饿/追帧 burst/设备切换）时才显形为到达空档。

**结论（写死）**：
1. 地板 block 项的物理语义是"**播放头必须扛过的最长无新包空档**"→ **稳态权威是客户端实测 M**，
   不是服务端采集块 A。`playout_policy.h:108–122` 的注释早就写明这一点，并且明写
   "若要按设备取值，应由服务端把采集周期通告到控制面，而不是调低这个全局常数"——**P1.3 正是兑现它**。
2. **A 的正确用途 = 冷启动种子（M 尚未建立）+ 跨设备正确性 + 观测/合理性上界**，
   **不是稳态地板的驱动量**。
3. **风险复算（用户/同行标注的那条）**：若把 A=480 直接当 block 喂地板——
   - 几何地板：`ceil((callback 336 + 480)/96) = 9 槽 = 18ms`（现 `ceil((336+144)/96)=5 槽=10ms`）；
   - 漂移地板：`4(FF界)+2(packet)+10(block)+2(margin) = 18ms`（现 11ms）；
   - `effective_floor=max(几何,漂移)=18ms` → **T 回 18ms、arr2spk 回 ~36ms，P1.2f 白做**。
   **两条地板链都会抬，不只是漂移那条**——这是本设计必须同时钉住两处同源的原因（§5）。

## 2. 协议 v4（wire）

- `control_protocol.h:38` `kProtocolVersion` **3 → 4**；帧头注释补 "v4 加入采集块通告"。
- `ConnectAck`（`control_protocol.h:181–202`）新增 **`std::uint32_t capture_block_frames = 0`**，
  位置固定在 **`opus_bitrate_kbps` 之后、`reject_reason` 之前**（定宽前缀内，变长 `server_can` 仍在尾部）。
  **0 = 服务端未通告**（合法值，客户端退回实测/默认；不是哨兵错误）。
- 编解码（`control_protocol.cpp:322–379`）**原子改净**：encode 写 u32、decode 读 u32，
  保持"字段不足/越界/尾部多余字节一律 false"的严格解析原则（不放宽 `r.empty()`）。
- **语义写进头文件注释**：本字段 = **服务端采集块帧数上界**（生产粒度），
  **≠ 客户端到达批粒度**；客户端**不得**直接用它替换实测 block（§4）。
- **版本兼容（决策点 D）**：`parse_header`（`control_protocol.cpp:202–226`）对版本不符直接
  `nullopt` → 连接被关，对端看到"网络断了"。`StatusCode::UnsupportedVersion` 至今**无人发出**
  （`control_protocol.h:114–118` 明写）。本稿推荐**硬 bump v4**（实验室两端同部署，v3↔v4 明确失败
  优于静默错配），并在客户端/服务端各加一条**版本不符的可读日志**（不改 parse_header 的严格语义）。
  "v4 兼容绿"的落地含义 = **`capture_block_frames=0` 的向后语义兼容** + 协议/握手测试全绿，
  **不是 v3/v4 混跑**（若评审要求混跑，需另设计版本协商，属额外范围）。
- 协议**无服务端推送**（请求/响应严格交替，`control_protocol.h:18–20`）→ 通告是**握手期快照**。
  采集设备切换后块大小可能变（96↔480），**不会重新通告**；Resync 只重置 store 不重握手。
  因此通告只影响冷启动兜底，稳态由实测主导——**这是可接受的，写进注释与文档**。

## 3. 服务端通告源（决策点 A）

两个现成量，均已线程安全可读（`capture_manager.h:221 info()` / `:224 stats()`）：
- `AudioCaptureInfo::frames_per_buffer`（`audio_capture.h:54–57`）——名义缓冲/周期。
- `AudioCaptureStats::packet_frames_max`（`audio_capture.h:123–125`，
  `wasapi_audio_capture.cpp:785–801` 每真实 packet CAS 更新）——**本次运行观测上界**，
  per-run 重置（`:169–175`），无样本时 0。

**推荐通告值**：`A_frames = max(info().frames_per_buffer, stats().packet_frames_max)`；
两者皆 0 → 通告 0（未通告）。**取上界而非众数/last**，与 `playout_policy.h:116–119`
"本字段语义是相邻两次推送之间最长空档的上界，取上界而不是众数"一致。

**接线**：capture 在 `server_runtime.cpp:546` 已启动，控制面在 `:609–646` 组装、`:647` 启动
→ Connect 发生时采集几何已可用。`ControlServerConfig`（`control_server.h:57–75`）新增
**采集块 provider**（`std::function<std::uint32_t()>` 或轻量原子指针，**在 Connect 时读**，
不在构造期钉死），`control_server.cpp:482–535` 成功分支填 `ack.capture_block_frames`。
拒绝分支不填（保持 0）。`ConnectResult`（`control_client.h:64–84`）+ 同名字段，
`control_client.cpp:171–193` 搬运；**`is_valid()` 不把它列为必需**（0 合法，不得因未通告而拒连）。

## 4. 客户端 block 解析：取小且不抽空（决策点 B/C/E）

**单一真相**：runtime 侧算出 `effective_block_ms` 一次，**几何地板与漂移地板共用同一个数**（§5）。

```
A_ms = announced_frames × 1000 / sample_rate      // 0 = 未通告
M_ms = estimator.arrival_gap_p99_ms               // <0 = 未建立

if (!u64)                    block = legacy(M_ms, cfg.capture_block_ms)   // 冻结，完全不动
else if (M_ms >= 0)          block = min(A_ms, M_ms)  if A_ms > 0 else M_ms
else if (A_ms > 0)           block = A_ms                                // 冷启动用通告
else                         block = cfg.capture_block_ms                // 10ms 兜底
block = max(block, packet_ms)                                            // 物理下界：至少一个包
```

**关键性质（必须写进测试与文档，避免误判 P1.3 的收益/风险）**：
- **`min(A,M)` 在 M≤A 时恒等于 M**。本实验室 A=10ms、M=3ms → **block=3ms，与 P1.2f 逐位相同**。
  **取小规则由构造保证不会丢掉 P1.2f 的延迟成果**，e2e 门（T≤12–13/arr2spk≤~30）预期**平凡通过**。
- **唯一会改变稳态的方向是 M>A**（WiFi 大抖动 / pacing 失效）：此时 `min` 把 block **压到 A 以下于实测**，
  是**降地板**、有抽空风险。**本稿推荐 P1.3 先不 cap**：`M>A` 时保留 M（即 `block=M`），
  把"cap 到 A"留到 **P1.4 有 WiFi 实测数据 + 不抽空验证**再开（决策点 C）。
  理由：block 与 jitter 项（tail_p99/stall）口径不同，M 里混着网络抖动，
  在没有数据前把 M 压到 A 属于**用假设替代实测**，正是 P1.2e 犯过的错。
- **冷启动才是通告真正起作用的地方**：A<10ms 的设备（Android AAudio 小 burst、低延迟 WASAPI 采集）
  → 冷档地板比今天写死 10ms **更低、起步更快**；A>10ms 的设备 → 冷档**更高更安全**
  （今天写死 10ms 会抽空）。**本实验室 A=10ms = 今天的默认值 → 冷启动行为等价**。
- **诚实定位**：**P1.3 在本 LAN 上是"行为等价 + 冷启动种子换成真值 + 口径正名"，不是延迟改进**。
  延迟已在 P1.2f 到位（LAN 地板 ~28–30ms 由输出侧决定，见 P1.2 §10.4）。不承诺新的延迟收益。
- **决策点 B（冷启动折算，可选）**：另一条路是按"块内包数/切包节奏"折算
  `A_eff = max(packet_ms, A_ms / ceil(A_ms/packet_ms))`（≈packet_ms，pacing 健康时的到达节奏）。
  起步更快，但**首批包常成批到达**（pacing 未稳/追帧），冷启动就乐观有抽空风险。
  **本稿推荐冷启动用保守 A**，折算留作扫参选项。
- **决策点 E（不抽空的可操作化）**：若评审坚持运行期 cap（M>A 取 A），则必须配
  **underrun watchdog**：xrun / Starved hold-cap 超时 / stuck→DropToTarget 在 `block<M` 期间发生
  → latch 回退 `block=max(A,M)`，30s 干净窗才解除。**本稿推荐 P1.3 不做 watchdog**（因为不 cap），
  避免为不存在的场景加机制；P1.4 开 cap 时一起做。

## 5. 接线：两条地板链同源（防 P1.2f 那类两口径 bug 复发）

| 文件 | 改动 |
|---|---|
| `client_runtime.h/.cpp` | 存 `connect_result_.capture_block_frames`；新增 `std::atomic<double> effective_block_ms_`（control/push 写、diag 读）+ `resolve_capture_block_ms()`（§4 规则，u64 门控读 `playout_store_->has_u64_media()`）；`sync_geometric_floor()`（`:1159–1216`）的 `capture_block_frames`（`:1196–1204`）改用**同一个解析值**换算帧数；`setup_playback` 冷启动种子（`:720–737`）的名义 block 也用通告值（有则用，无则沿用 `sample_rate/100`） |
| `playout_controller.h` | `TargetInput`（`:288–296`）+ **`double capture_block_ms = -1.0`**（<0=未提供，沿用现路径）；不新增 setter（地板仍走 `set_target_floor_ms`） |
| `playout_controller.cpp` | `update_target`（`:532–574`）的 `measured_block_ms` 改为**优先取 `input.capture_block_ms`**（runtime 已解析的单一真相），<0 时退回今天的 `arrival_gap_p99_ms`/`cfg.capture_block_ms`；`drift_floor` 与 `block_ms` 继续共用它（P1.2f 同源不变）；`block_ms=max(block, pull_interval_ewma)` 保留 |
| `playout_policy.h` | `capture_block_ms=10.0`（`:122`）**保留为无通告兜底**，注释更新为"P1.3 起优先用服务端通告；本值仅 A=0 时兜底"；`geometric_floor_slots`（`:22–43`）与 `target_ms_for`（`:190–204`）**签名/实现不动** |
| diag/c_api/JNI/Kotlin | §6 一次改净 |

**u64 门控**：通告只参与 u64 路径；u16 的 `sync_geometric_floor` 与 block 解析**逐字保持现状**
（七条冻结边界不受地板数值变化影响）。**每拍/每次 sync 动态判定**（`has_u64_media()` 是动态标志，
首 u64 push 才置位，构造期静态门控不可行——P1.2b 已踩过）。

## 6. 观测一次改净（沿用 P1.1b/P1.2e 的"字段一次改净"纪律）

- **`aqua_client_stream_diag_t`**（`aqua_capi.h:831–869`）"服务端通告的远端格式"组
  （`:860–865`）+ **`uint32_t remote_capture_block_frames`** → `AQUA_STREAM_DIAG_FIELD_COUNT` **28→29**。
- **`po{}`** + **`block_ms`**（生效 block，单一真相）→ `AQUA_STORE_DIAG_FIELD_COUNT` **32→33**。
  （`floor`/`dfloor`/`gap_p99` 已有，不重复加。）
- 全链同步：`client_runtime` 快照填充（`:1825–1839` remote 组）→ `snapshot_view` 渲染
  （stream 组 `rblk=`、po `blk=`）→ capi 结构体+清单宏+映射 → **JNI `static_assert` 29/33 + values 索引**
  → **Kotlin `EXPECTED_FIELD_COUNT` 29/33 + 新字段**（`AquaJcDiag.kt` 等）。
- 单位口径：帧数原样 u32；`block_ms` 跨 JNI 用 µs（×1000，与既有 ms 字段一致）。
- **Android 构建验证属用户侧**（JNI/Kotlin 机械同步 + static_assert 守护，本仓不跑 Gradle）。

## 7. 验收（红→绿 + 实机门）

**单测（新增/扩展，全部先红）**：
1. **协议**：v4 帧头版本=4；ConnectAck  round-trip 含 `capture_block_frames`（含 0 与非 0）；
   **字节布局断言**（新字段在 opus_bitrate_kbps 后、reject_reason 前）；尾部多余字节仍拒绝；
   v3 帧被 parse_header 拒绝（版本不符语义钉死）。
2. **服务端**：Connect 成功时 ack 带 `max(frames_per_buffer, packet_frames_max)`；
   两者皆 0 → 通告 0；拒绝分支通告 0；provider 在 Connect 时读（改 stats 后新连接拿到新值）。
3. **客户端握手**：`ConnectResult.capture_block_frames` 搬运；**0 不影响 `is_valid()`**（不得拒连）。
4. **block 解析（核心，钉死 §4 每一条）**：
   - **A=480(10ms)、M=3ms → block=3ms**（**取小不抬地板**，P1.2f 成果回归钉）；
   - **几何地板不被通告抬高**：callback=336/F=96/rate=48000，A=480+M=3ms → **5 槽=10ms**（不是 9 槽=18ms）；
   - **漂移地板同源**：同输入 → dfloor **11ms**（不是 18ms）；`effective_floor=10→max(10,11)=11`；
   - **冷启动 M 未建立 + A=480 → block=10ms**；**A=192(4ms) → block=4ms**（跨设备收益）；
   - **A=0（未通告）→ 退回 cfg 10ms**（向后语义兼容）；
   - **M>A（M=15ms,A=10ms）→ block=15ms**（P1.3 不 cap，决策点 C 的推荐落地）；
   - **物理下界**：A=48(1ms)、M=0.5ms → block≥packet_ms(2ms)；
   - **u16 冻结**：同输入下 u16 的 block/几何地板与 P1.2f 逐位相同（通告不参与）。
5. **controller**：`TargetInput.capture_block_ms` 优先于 `arrival_gap_p99_ms`；<0 时退回旧路径；
   `block_ms=max(block, pull_interval_ewma)` 保留；P1.2d/f 原 11 个地板/降档测试**期望值不变仍绿**
   （它们喂 `gap_p99`，新字段默认 -1 → 走旧路径，**原子保留不重写**）。
6. **diag**：stream 组 29 字段 / po 33 字段渲染 + capi 映射 + JNI static_assert（编译期守护）。

**实机门（对照 P1.2f，两段短 e2e，用户驱动 stimulus + 提前告知可闻）**：
- **正常 120s**：T 起步→**≤12–13ms** 稳态、`blk=3ms`、`rblk=480`、dfloor **≈11ms**、
  arr2spk **≤~30ms**、lead≈T、reanc=0/resync=0、closs 无 latch（单快照增量 ≪360）、xrun=0、0 warn/error/fatal。
- **切歌 ABC 各 60s（capture trace）**：T 全程 **≤12–13ms 不回弹**、dfloor **≤~11.4ms（绝不到 18/34）**、
  arr2spk ~29–30、reanc/resync=0、drop/closs 不劣于 P1.2f（4/14，单快照最大 9）。
- **冷启动轨迹**：记录 T 种子与降档时间线，确认**通告值参与冷档**且降档仍走地板驱动 2 票/10s。
- **任一指标劣于 P1.2f → 判定通告口径错，回退实测路径**（§4 的 A=0 分支即回退开关），不静默接受。
- **全量 ctest ×3，0 disabled**（基线 792 + P1.3 新增）。

## 8. 阶段拆分（每阶段单独提交，红→绿）

- **P1.3a 协议 v4 编解码**：版本 4 + ConnectAck 字段 + 严格 round-trip/布局测试。**纯编解码，无行为**。
- **P1.3b 服务端通告 + 客户端搬运**：provider 接 capture info/stats、ack 填值、ConnectResult 字段、
  握手日志打印通告值。仍**不参与地板**（行为不变，可观测）。
- **P1.3c block 单一真相 + 两地板同源**：§4 解析 + §5 接线（几何/漂移共用），u64 门控，
  **核心回归钉"A=480 不抬地板"**。这是唯一改行为的一阶段。
- **P1.3d diag/C API/JNI/Kotlin 一次改净**：stream 28→29、po 32→33，全链 + static_assert。
- **P1.3e 实机两段 e2e 对照 P1.2f + 收口**：正常/切歌、冷启动轨迹、听感分耳确认；
  结果写进本文件 §10 验收记录，**单独提交收口文档**。

## 9. 评审决策点（请拍板）

- **A. 通告源**：`max(info().frames_per_buffer, stats().packet_frames_max)`（推荐，上界语义）
  vs 仅 `packet_frames_max`（早期可能欠通告）vs 仅名义 `frames_per_buffer`（可能与实际不符）。
- **B. 冷启动 block**：保守用 A（推荐）vs 按块内包数折算到 ≈packet_ms（起步更快、首批成批到达有风险）。
- **C. M>A 是否 cap 到 A**：**推荐 P1.3 不 cap（保留 M）**，cap + watchdog 留 P1.4 WiFi 数据后再开。
  与用户"取小"要求的差异**仅在 M>A 区间**；M≤A 区间两者完全一致（本 LAN 即此区间）。**需明确认可。**
- **D. 版本策略**：硬 bump v4 + 版本不符可读日志（推荐，两端同部署）vs 真 v3/v4 混跑协商（额外范围）。
- **E. underrun watchdog**：P1.3 不做（推荐，因不 cap）vs 现在就做（为 P1.4 预置）。
- **F. 通告刷新**：握手期快照、设备切换不重通告（推荐，协议无推送）vs 另加推送/重握手（改连接模型，超范围）。

## 10. 验收记录（待 P1.3e 填写）

（空——设计审过、代码落地、实机通过后再写。收口须用户听感确认，不得单方面收口。）