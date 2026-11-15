# playback 重构提案：源时钟采样级播放（SCP）

> 状态：**提案**，不是权威设计。权威仍是 `architecture.md` + 代码 + 测试。
> 本文基于 `reflect` 分支当前代码（不是 master 文档）与 `temp/` 下的实机日志写成。
> 目的：给出一个可实现的、自适应低延迟的 playback 设计，并回答"要不要照另一个
> Agent 的 PLL 方案重做"。

---

## 0. 结论（TL;DR）

1. **现在的 playback 不是"方向错了"，而是"capture 的契约变了，播放侧还在用旧的
   离散槽 + 四条重锚去补"。** 虚拟跳变已经把"源时钟连续、内容不连续"这条性质
   立住了，但播放头仍然活在"槽号 = floor(ts / F)"这个量化世界里，恢复动作又是
   不对称的：向前重锚落到"到达前沿"（深度 0），向后重锚落到"最后所见 − target"。
   这两点直接制造了日志里的 underrun 和 late_burst。
2. **我的方案（SCP）**：保留 PacketStore 做纯网络包处理；把播放头改成**媒体帧精
   度**；用"三种播放上下文"取代四条启发式重锚：
   - 有内容：缓冲区水位的 PI 速率环；
   - 源静默（marker 确认）：播放头按 **marker ratchet** 跟随源时钟（每个 marker
     把 `P` 抬到 `marker_ts − T`），恢复时零重锚；
   - 未知断流：**保持播放头**（不推进）做有界 prebuffer，超界才跳到"新内容 − target"；
   - 渲染断流（设备重启）：**向前丢到 target**，一次；
   - 身份变化（SSRC/会话）：resync。
   恢复动作只有一条规则、两个方向（丢到 target / 等够 target），不再有四个猜测。
3. **对另一个方案的判断**：它的**问题意识是对的**（源时钟是权威、虚拟跳变让源断
   档透明、四条重锚是旧契约遗产、marker 应区分源断档与丢包），但作为设计**不完整
   且有几处硬伤**：它没有源静默期的时钟处理、没有欠载恢复、没有渲染断流恢复；它
   把"lead 当成 PLL 相位"而 lead 是采样保持量；它给的 10–20 ms 目标低于 callback
   几何地板；它没有回答 Opus、启动、线程、验收。**在完整性与正确性上，SCP 是它
   的超集**：吸收它正确的删除项，补上它缺的控制与恢复层。若只能二选一，选 SCP；
   若要改动最小，先做 §12 的 P0（其中已经包含它建议的删除项）。

---

## 1. 先对齐事实：capture → wire → client 的真实契约

这一节只写代码里能读出来的东西。文档（`protocol.md` / `architecture.md` §7/§8/§10）
在 master→reflect 过程中没有同步，**不要拿它们判断当前行为**；例如 `protocol.md`
仍写着"长停顿冻结媒体时钟、不产生时间戳跳变"，而代码已经是"虚拟跳变 + PT=98
marker"。

### 1.1 采集侧

| 事实 | 位置 |
|---|---|
| 源媒体时钟 = 已写样本数 + 累计 `skip()` 帧数；锚在 QPC | `capture_timeline.h:6-16, 55-111` |
| QPC 缺口 ≥ 1 ms 判为源丢内容，`skip()` 只推进媒体时钟、**不写 PCM、不合成静音** | `capture_timeline.h:77-97, 149` |
| 静默期 backend 每 20 ms 发一个 `TimelineTick`（空 data + QPC），`push_tick` 按墙钟差额 `skip()` | `capture_timeline.h:155-175`；`wasapi_audio_capture.cpp:1027-1035` |
| 环里两套坐标：样本下标（物理位置）与媒体帧（`sample + cumulative_skip`） | `audio_block_ring.h:10-23`；`audio_block_ring.cpp:96-125` |
| 每流 packetizer 按自己的 `F` 从环里切；媒体时间 = `ring.media_frame_at(first_frame)` | `stream_packetizer.cpp:36-45`；`audio_network_dispatcher.cpp:299-305` |
| 线上 `timestamp = media`（精确）；`sequence = media / F`（**截断**）；两者不保证 `ts = base + seq*F` | `audio_network_dispatcher.cpp:301-305` |
| 源跳变/静默由 dispatch 发 PT=98 clock marker：零负载、`timestamp = 当前媒体位置`、100 ms 节流；内容恢复前先 flush marker | `audio_network_dispatcher.cpp:248-283, 314-318` |
| RTP 12B + 2B 分片头；PT=96 PCM、97 Opus、98 marker；seq 逐 datagram +1 | `network_frame.h:14-40, 58-65` |

**关键性质**：源媒体时钟是**连续、墙钟锚定**的；内容才是不连续的。虚拟跳变让
"切歌 9 ms / 静默 2 s"都表现为"源时钟向前走、这段没有内容"，而不是"时间戳重置"。

### 1.2 接收侧

| 事实 | 位置 |
|---|---|
| `FrameAssembler::frame_index = (unwrap(ts) − base_ts) / F`，**不是** wire seq | `frame_assembler.cpp:108-131` |
| 分片重组后交给播放窗口的 `raw_sequence` 就是 `frame_index` | `udp_client.cpp:304-358` |
| 生产路径 `push(raw_sequence, payload_type, payload, arrival)` 把 **timestamp / ssrc 丢成 0** | `client_runtime.cpp:58-78`（`PlayoutController::push` 的 4 参重载） |
| PacketStore 的"序号"空间 = `frame_index`；Late = `< floor`，OutOfWindow = `>= floor + capacity` | `packet_store.cpp:61-92` |
| 播放头 = `sequence * F + offset`（槽 + 槽内偏移）；lead = `(highest+1)*F − playhead_media` | `playout_clock.h:43-45`；`playout_controller.cpp:846-853` |
| 播放策略 = 慢 target（5 s 评估、2 涨/6 跌票）+ ±1% 速率环 + 掩盖上限 | `playout_controller.cpp:301-366`；`rate_actuator.cpp:17-37` |
| 掩盖：Opus 用 `opus_decode(nullptr,0)` PLC；PCM 重复上一槽 + 整槽淡出；上限 50 ms | `playout_controller.cpp:587-643` |
| 四条重锚：OutOfWindowBurst / LateBurst / TimestampJump / 流中断（pull 间隔） | `playout_controller.cpp:179-208, 235-299, 673-706`；`client_runtime.cpp:817-826` |
| Opus：DTX=0、in-band FEC=0；解码在 **playout pull（RT 线程）** | `media_codec.cpp:108-116, 200-248` |
| 端点：WASAPI 周期 336 帧 = 7 ms，endpoint padding 1.5 周期 ≈ 10.5 ms | `playout_store_stage`/日志 `stream{... ep=336 ...}` |

### 1.3 实机日志给出的量级（不是新测，引用 `temp/`）

- `vol_client.log`：PCM F=96（2 ms），capacity 55 槽 = 110 ms，`lead≈10–11 槽
  (19.5–20.5 ms)`，`tgt=9 槽 (18 ms)`，`arr2spk≈37.3 ms`（store 26.8 + endpoint
  10.5），`reanc=0`；48 次源跳变（`est_tgap=48`, `est_tslot=20283`）**零重锚**。
  → "虚拟跳变 + 掩盖"这条路本身是通的。
- `p4b_client.log`：同一量级，但 `reanc=1`，原因是 **late_burst**
  （18:55:59.915 `play 35071→35055`，之后 `lead=0`）；同一时刻 `est_gap=0`、
  `mk_conf=61`（所有源跳变都有 marker 佐证）、`reord=0`。→ 这是**干净链路、零丢
  包**下的误触发。
- `p3_client.log`：18:02:27 `reason=out_of_window play 57627→57772`，紧接着
  `lead=0 target=10`。→ 向前重锚落到**到达前沿**，重锚后深度为 0。
- `p3_client.log`：18:01:14 一次 18.1 ms 的 stall，363 ms 后 `late_burst`
  后退 14 槽。→ 这条路径在"真断流"时是需要的，不能简单删掉。

---

## 2. 现状的真实缺陷（按根因排序）

### 2.1 槽量化把"亚槽跳变"变成了隐性速率误差

`media = sample + cumulative_skip`，`skip` 可以是任意帧数（不是 F 的倍数）；
发送端 `seq = media / F`，接收端 `frame_index = (ts − base) / F`，两者都**截断**。
一次 `ts_delta = 479`、`seq_gap = 4` 的跳变（日志里就有）意味着：实际媒体跳了
4.99 槽，播放头只跨 4 槽。每发生一次，播放头就"多走"或"少走"最多 1 槽；一串
跳变（p4b 在 130 ms 内 5 次）可以累积出 1–3% 的等效速率误差，而速率环只有 ±1%
→ 缓冲被抽干 → 播放头越过已接收前沿 → 后续包全部 Late → late_burst。

这不是网络问题，也不是"猜测跳变还是丢包"的问题，是**时间轴精度**问题。单靠
"marker 权威"修不了，因为 marker 只决定"这段是源断档还是丢包"，不改变"播放头
跨了几槽"。

### 2.2 向前重锚落到到达前沿，重锚后深度为 0

`apply_pending_reanchor` 对非 Late 的重锚直接把 `target` 设为触发包自己的
`extended_sequence`（`playout_controller.cpp:242, 267-279`），然后
`advance_play_floor_to(target)` + `clock_.reanchor_to(target)`。播放头落在**最新
到达的包**上，缓冲区深度 = 0，接下来只能靠 ±1% 慢慢重建（30 ms 要 ~3–5 s）。
`PlayoutStreamTest.GapsRecoverAndLargeGapReanchors` 只断言"重锚发生了"，没有断言
重锚后的深度。

### 2.3 向后重锚（LateBurst）是"症状启发式"，而不是时间线规则

它数"连续 Late ≥ 100 ms"（`playout_policy.h:131-135, 235-252`），目标取
`last_seen_extended_ − target`（`playout_controller.cpp:255-266`）。问题是：

- 它**无法区分**"播放头真的越过了源时钟"和"2.1 的量化误差/一次短欠载"；
- `last_seen` 是"见过的最大序号"，包含被拒的迟到包，不等于源时钟位置；
- 它要等 100 ms 的连续 Late 才动，恢复偏慢。

p4b 的误触发就是这三点的合成。

### 2.4 TimestampJump 会因亚槽跳变触发，且同样落到前沿

`client_runtime.cpp:817-826`：`frame_index` 连续、`Δts != F` 时请求
`TimestampJump`，目标 = 新帧的 `frame_index`（前沿）。一个 2.5 ms 的源跳变在
F=2 ms 上就可能满足"frame_index +1、Δts≠F"，于是播放头被前推到新包（深度 0）。
这条路径本来是给"seq 连续但 ts 跳"的残留场景兜底的，但在虚拟跳变 + 槽量化下它
更容易误伤。**应当删除**（只保留观测计数）。

### 2.5 低水位没有兜底：抽干后只能靠 ±1% 慢慢爬

`PlayoutLeadUnderflowTest` 只断言"lead 不回绕、ratio 不饱和"；没有"抽干后怎么
恢复"的动作。抽干后播放头继续按设备节奏前进，源内容持续被判 Late；±1% 在 30 ms
的赤字上要 ~5 s 才补回来，期间持续掩盖。p3/p4b 的 late_burst 之前都有一段连续
掩盖（`conceal start/end ... run=2` 反复出现），就是这个状态。

### 2.6 渲染断流（设备重启）的检测阈值比真实事件大

`restart_threshold_ns()` = `max(100 ms, 3 × pull EWMA)`（`playout_controller.cpp:368-383`），
而 `known_issue.md §34` 记录的设备切换空档是 **70–85 ms**：检测不到，于是 lead
冲高 20–60 槽，只能靠 ±1% 在 15–25 s 内缓降。设备重启是**本机渲染时钟的断点**，
不是源时钟断点，应该用"端点缓冲能撑多久"来定阈值，而不是固定的 100 ms。

### 2.7 目标水位的地板写死 10 ms 采集块，而不是实测/通告

`PlayoutPolicyConfig::capture_block_ms = 10.0`（`playout_policy.h:119`），几何地板
`ceil((callback + 10 ms) / F) + (粗槽 ? 1 : 0)`（`playout_policy.h:22-40`）。实测
采集块是 7 ms（336 帧）时，地板被高估 3 ms；PCM 2 ms 槽上就是 18 ms vs 14 ms 的
差距。这是当前 37 ms 客户端延迟里最容易拿回来的几毫秒。

### 2.8 marker 只被当成一个 bool，精确信息被丢掉

`JitterEstimator::note_marker` 里 `(void)timestamp; (void)arrival_ns;`
（`jitter_estimator.cpp:111-123`）——marker 携带的源媒体位置没有用于任何时钟/缺口
计算。于是：

- 源静默期无法把播放头锁到源时钟，只能让播放头按设备节奏走，长静默后靠 LateBurst；
- 掩盖无法区分"源断档"与"网络丢包"，PCM 源断档也在重复上一槽（日志里
  `pcm fill` 反复出现）；
- 目标水位不知道"这段静默是源的事"，只能靠 estimator 的影子计数。

### 2.9 目标没有"实际欠载"的快速反馈

target 只由 tail p99 / stall peak 驱动（5 s 评估、2/6 票）。一次新的突发（比如
WiFi 第一次拥塞）造成欠载时，要等尾部窗口（2048 包 ≈ 7.5 s）和票数，期间会重复
欠载。master 里有的 `underrun_penalty_slots` 在 reflect 已经没有消费者（只剩
C API/JNI 字段）。

### 2.10 其他（非阻塞，但要记录）

- Opus 在 RT pull 里解码（`playout_controller.cpp:547-567`）；`media_codec.h` 顶部
  注释还写着"解码在 UDP receive strand"，是旧话。需要 decode budget 测试（已有
  `playout_opus_bench_test`），但文档要改。
- `protocol.md` / `architecture.md` 的 §7/§8/§10 仍是 master 语义，必须重写，否则
  下一个 Agent 还会误判。

---

## 3. 设计目标与不变量

### 3.1 目标

- **G1 延迟**：稳态延迟 = `T`（播放窗口深度）+ 端点延迟；`T` 只覆盖"网络/发送节奏
  的抖动"，不覆盖时钟漂移。干净 LAN 上客户端侧（到达→出声）目标 ≤ 30 ms
  （当前实测 37 ms）。
- **G2 漂移**：采集/播放时钟差由速率环吸收，稳态不出现可闻的音高跳变；`±1%`
  不够时由"插/删时间"的极端兜底处理，而不是让缓冲无限漂。
- **G3 台阶**：一次故障最多一次可闻动作；动作有界、有诊断、可回放。
- **G4 统一**：PCM 与 Opus 共享同一条 store / 播放头 / 速率 / 掩盖路径；codec 只
  影响"解码与 PLC 的实现"。
- **G5 可见**：每个动作都有计数器；"未知"与"零"可区分。

### 3.2 不变量

| # | 不变量 | 执行者 |
|---|---|---|
| I1 | wire 的 `timestamp` 是媒体时间的唯一真值；`sequence` 只做排序/落槽 | `FrameAssembler` / `PacketStore` |
| I2 | 播放头的推进者是设备回调；唯一例外是 §5 明确定义的 hold / marker ratchet 动作 | `PlayoutEngine` |
| I3 | store 不做策略；engine 不做存储 | `PacketStore` / `PlayoutEngine` |
| I4 | 一个状态只有一个写者；push strand 与 pull 线程只通过快照交接 | 线程契约 |
| I5 | RT 路径不分配、不加锁、不阻塞；解码有预算 | 代码审查 + 测试 |
| I6 | 每个误差只有一种机制修：漂移→速率；缺内容→掩盖；台阶→恢复动作；身份→resync | 策略表 |

---

## 4. 时间模型：先把"相位"定义对

### 4.1 三个量

```text
P(t)   播放头媒体位置（帧）：当前正在播的源媒体帧号
H(t)   已接收内容的前沿（帧）：最新被接受包的 media + F
BL(t)  = H(t) − P(t)        缓冲区里真实握着的音频（帧）
T      目标水位（帧）：T = ms2frames(target_ms)
e(t)   = BL(t) − T          控制误差
```

**不要**把"源时钟"当成可直接观测的 `S(t)` 去和 `P(t)` 相减来当相位：客户端看不到
"源现在采到哪"，只能看到"最近一个包带的时间戳 + 它什么时候到"。`S(t)` 里必然含
网络 transit，而 transit 的直流分量会被 target 吸收，交流分量正是要被过滤的抖动。
所以：

- **控制回路的相位量是 `BL`，不是 `S − P`**；
- **`S(t)` 只用于三件事**：判断源静默（marker）、估计跳变后的落点、给 target 提供
  "发送节奏"的证据。它不直接进 PI。

这一条是本文和另一个方案最重要的技术分歧：`lead = S − P` 在数学上好看，但 `S` 不
可观测；`BL` 可观测，且正是 PacketStore 里真实存在的音频量。`lead` 的采样保持
（每来一个包跳 F）也不是 PLL 的相位误差，必须先滤波。

### 4.2 为什么 `lead` 现在是"锯齿"

当前 `lead = (highest+1)*F − P`，每来一个包 `highest` 跳 F，包之间 P 线性前进。
它是一个锯齿波：均值 = 平均缓冲深度，峰峰值 ≈ F。3 ms 死区正是为了把锯齿盖住。
如果要把死区降到 1 ms，必须先把 `BL` 过一个 50–100 ms 的 EWMA（或只在每次
callback 入口采样，天然就是"到达后"的值）；这一步是低延迟的关键，因为死区就是
"允许的延迟误差"。

### 4.3 单位

- 策略/配置：毫秒；
- 一切算术：**帧**（`std::uint64_t`）；
- 槽：只在 PacketStore 的内部索引与容量上出现；
- 诊断同时给帧与毫秒，字段名带单位。

---

## 5. 播放上下文与状态机

播放不是"一个 PLL"，而是**三个上下文 + 一条恢复规则**。上下文由"播放头前面有没有
内容 / 有没有 marker / 设备回调还在不在"决定，互斥。

```text
                 ┌──────────────┐
   首包/预填充 → │  Prebuffer   │
                 └──────┬───────┘
                        │ BL ≥ T (+ 一个到达块)
                        ▼
                 ┌──────────────┐   有内容、BL 正常
                 │   Content    │◄──────────────────────┐
                 │  (PI 速率环) │                       │
                 └──┬────┬───┬──┘                       │
        BL≤0 且前沿 │    │   │ BL > T + high_water       │
        有内容(洞)  │    │   │ (渲染断流/积压)           │
                    ▼    │   ▼                           │
             ┌─────────┐ │ ┌──────────────┐              │
             │ Conceal │ │ │ DropToTarget │──────────────┘
             │  (洞)   │ │ │  P=H−T, 淡入 │
             └─────────┘ │ └──────────────┘
                         │ BL≤0 且前沿无内容
                         ▼
                  ┌──────────────┐  marker 确认源静默
                  │  Starved /   │──────────────► SourceSilence
                  │  Prebuffer   │   （P 跟随 marker 钟）
                  └──────┬───────┘
                         │ 新内容到达 / 超时
                         ▼
                 Content / DropToTarget / Resync
```

### 5.1 Content（有内容）

- `P` 每拍按设备请求的帧数前进（这是 I2 的唯一常规例外来源：设备是唯一推进者）。
- 每拍入口：`BL = H − P`（用已接受前沿，不是 `highest+1` 的槽口径；两者差一包，
  统一到帧口径），喂 PI。
- 槽内取包：见 §6 的采样级播放头。
- 缺槽且**前沿有内容**（`H > P`）：这是"已知洞"，按 §7 掩盖并**继续前进**。
- 缺槽且**前沿无内容**（`H <= P`）：进入 Starved，不前进。

### 5.2 Starved / Prebuffer（前沿无内容）

- **不 pull**、`P` 不动，输出淡出到静音（不是 PLC：解码器状态不前进，见 §7.2）。
- 两个出口：
  1. 新内容到达且是"源静默恢复"（marker 确认）：把 `P` 放到 `新内容起点 − T`
     所需的位置（若 T 内容已到；否则 Prebuffer 到够 T），淡入；
  2. 超时（`hold_cap = min(capacity_ms − T_ms − F_ms, 200 ms)`）或 store 已开始
     OutOfWindow：跳到"新内容前沿 − T"（DropToTarget），淡入。
- 为什么要 hold 而不是继续前进：继续前进会让**之后到达的内容全部落在播放头
  后面**，只能靠 LateBurst 事后补救；hold 让"迟到但还没丢"的内容仍然可用，并且
  把"要不要丢"推迟到知道洞有多长之后（新包到达时）。
- 容量约束：hold 期间 store 的 floor 不动，容量 110 ms；`hold_cap` 必须小于
  `capacity − T`，否则新内容会 OutOfWindow。若 producer 报 OutOfWindow，直接
  DropToTarget。

### 5.3 SourceSilence（marker 确认的源静默）

这是本文最关键的"标准化"收益，也是另一个方案没有展开的部分。

- 触发：连续收到 marker、无内容，且最近一次 marker 的到达在 `~2×marker 周期` 内。
- 行为（v0，**marker ratchet**，不引入连续 `S(t)` 估计）：每收到一个 marker，
  `P = max(P, marker_ts − T)`，并把 store floor 推到 `P` 所在的槽；输出静音，
  **不 pull、不推进解码器**；rate 执行器冻结。
  两次 marker 之间（100 ms）`P` 不动；因为输出是静音，`P` 只是媒体标签，不需要
  与设备帧数 1:1。`P` 单调：ratchet 只前进，不回拨——往回拨会让已经输出的时间线
  倒流。
  > 连续 `S_marker(t)` 跟随（`P(t) = marker_ts + (t−arrival)×r − T`）是 v1 的
  > 可选增强，只在实测发现"100 ms ratchet 让恢复深度抖动 > 1 个包"时才需要；
  > 不要一开始就为它引入新的时钟估计器。
- 为什么需要（容量算术）：长静默不处理时，播放头按设备节奏走，漂移 =
  `|r_dev − r_src| × 静默时长`。0.1% × 10 min = 600 ms，0.5% × 22 s = 110 ms
  （= 当前 capacity）。超过 capacity 后恢复内容直接 `OutOfWindow`，今天的实现
  会重锚到前沿（深度 0）。ratchet 把 `P` 钉在 `S − T` 的 100 ms 内，恢复内容永远
  在窗口内；短/中静默（vol 日志里的 480 帧跳变）根本走不到这条路径，现有设备
  时钟播放头已经够用。
- 触发边界：只有"没有内容、且 marker 确认是源静默"才进这条路径；如果内容还没
  播完（`BL > 0`）就收到 marker，仍然走 Content/Conceal，不 ratchet——否则会在
  还有声音的时候把播放头往前拨，产生可闻的跳变。
- 为什么 ratchet 可以这么做：这段时间没有内容，`P` 只是一个媒体标签；设备要的是
  静音，两者不需要满足"输出帧数 = 媒体帧数"。这正好解决长静默的时钟漂移：
  - 当前实现让 `P` 按设备节奏走，30 s 静默 + 0.1% 漂移 = 30 ms 相位误差，恢复时
    要么 LateBurst，要么欠载；
  - 跟随 marker 钟，恢复时 `P = 源位置 − T`，内容正好落在目标深度，**零重锚、
    零 prebuffer、延迟不变**。
- 出口：第一帧内容到达 → 直接进 Content（若 `P` 与内容起点的差在 [0, T] 内），
  否则按 §5.4 的规则微调。
- marker 丢失：用最后一次 marker 的外推 + 名义速率；超过 `2×marker 周期` 仍无
  marker/内容 → 视为未知断流，进 Starved。

### 5.4 DropToTarget（高水位 / 大台阶）

- 触发（任一，且持续 ≥ 2 拍，避免单次 callback 迟到误判）：
  - `BL > T + high_water_ms`（`high_water_ms = max(10 ms, 1×arrival_gap_p99)`）；
  - 设备回调间隔超过"端点能撑住的时长 + 一个周期"（渲染断流，见 §8）；
  - producer 连续 OutOfWindow（前沿超过 floor+capacity）；
  - Starved 超时。
- 动作：`P = clamp(H − T, first_available_media, H)`（**永远减 T，不是落到 H**；
  也不能落到 store 窗口之前：如果可用内容不足 T，落到最早可用内容并标记
  `fast_start`）。把 floor 推到 `P` 所在的槽，清空当前槽缓存，淡入。
  计 `drop_events` / `drop_frames`。
- 代价：丢掉 `drop_frames` 的音频（通常是设备断流的时长减去 T）。这是低延迟产品
  的正确取舍，但要有旋钮（`drop_policy = jump | drain`，`drain` 用临时 2–5% 速率
  在 200 ms 内消化）。

### 5.5 Resync（身份变化）

- SSRC 变化 / 会话重建 / 服务端时间线 id 变化（若 §9 增加该字段）/ 媒体时间戳
  非单调回退。
- 动作：停 pull、`PacketStore::reset`（双方静止或由控制线程编排）、清状态、
  Prebuffer 重新开始。计 `resync_events`。

### 5.6 启动

- 首包：记录锚点，进入 Prebuffer。
- Prebuffer 门槛：`BL ≥ T`（不是 `target_packets` 的槽数；用帧）。
- 起始位置：`P = H − T`（用帧，不是 `highest − target_slots`）；若可用内容不足
  T，则 `P = H`（立即开播 + 快速启动），并在诊断里标记 `fast_start`。
- 淡入 1–2 ms；epoch 不增（开播不是时间线断裂）。

---

## 6. 采样级播放头（修 2.1 的根）

### 6.1 目标

`P` 以**帧**为单位，包的 `timestamp` 是内容起点；槽只是 store 的索引。
不再用 `sequence*F + offset` 作为媒体时间。

### 6.2 取包

设当前槽号 `k`（engine 自己的 slot cursor，等于 store 的 extended sequence），
从 store `pull(k)` 得到包（或 Missing）。包的精确媒体起点 `m` 来自
`StoredPacket.timestamp`（u32，配合 `P` 解回绕；或直接存 extended ts，见 §9.2）。

```text
if P < m:           先输出 (m − P) 帧的"洞"（按 §7 分类：源断档/丢包）
if m ≤ P < m+F:     从 (P − m) 偏移开始拷，最多到 m+F
if P ≥ m+F:         这个包已经被播过头了（不应发生；计入 late_gap 并跳过）
```

- 洞的长度由"下一个包的 m"决定，**不再由 seq 差决定**，所以 479/480/481 的亚槽
  余数被精确计入；不再需要"对齐到 F"的发送端改动。
- 槽号 `k` 每跨一个"包边界"递增 1；`P` 与 `k` 解耦。跨槽时不需要 `current_slot_`
  整槽拷贝，直接按帧偏移拷；`F` 不再等于输出粒度。
- 长洞（> `max_conceal_ms`）：不要逐槽掩盖，直接 `P = m − T`（在静音里跳），
  这就是 §5.4。

### 6.3 为什么不在发送端把 skip 对齐到 F

可以做（`skip` 向上取整到 F 的倍数，代价是每次跳变多声明 ≤F−1 帧的洞），但它
会引入"每流各自的 F"问题（PCM 2 ms 与 Opus 5 ms 共享一条采集流），并且仍然
需要在接收端处理"包边界不在 F 网格"的情况。采样级播放头是更彻底的修法，且对
现有 wire 零改动。

---

## 7. 掩盖：先分类，再选实现

### 7.1 分类

| 情形 | 判据 | 动作 |
|---|---|---|
| 源断档（切歌/静默） | marker 佐证；或洞的长度与 marker 的 `ts` 差一致 | **淡出 → 静音 → 淡入**；不调用 PLC |
| 网络丢包 | 无 marker，洞是 F 的整数倍，且前沿有内容 | Opus PLC / PCM 重复+淡出，上限 `max_plc_ms` |
| 未知断流 | 无 marker、无内容（Starved） | 不前进；静音；按 §5.2 出口 |
| 乱序/重复 | store 分类 | 不掩盖；store 排序 |

### 7.2 为什么源断档不能走 Opus PLC（codec 状态论据）

Opus 编码器在源断档时**没有编码洞里的内容**：它只编码了洞前的最后一块和洞后的
第一块，内部状态从"洞前"直接接到"洞后"。解码器如果对洞调用 `opus_decode(NULL,0)`
（PLC），它会用**合成帧**推进内部状态；再解码洞后第一包时，解码器的状态和编码器
的状态已经不一致（编码器没有那些合成帧）。结果是洞后的一段会有相位/能量偏差，
听感上就是 PL C 之后常见的那一下"糊"。

所以：**源断档 = 静音，不碰解码器状态；网络丢包 = PLC，推进解码器状态**。这不是
口味问题，是对齐 codec 状态机的必要动作。PCM 无状态，但同样应该用淡出而不是重复
上一槽（重复会制造"嘟"的周期感，现有注释也承认这一点）。

### 7.3 上限与时序

- 连续掩盖按**毫秒**上限（现有 `max_plc_ms` 语义保留）；超限淡出到静音，不制造
  "像音频"的假信号。
- 接缝淡化 1–2 ms；淡入从 0 开始（不是从上一槽末样本），因为中间隔了静音。
- 已知洞的掩盖长度由 `m − P` 决定，可能不是 F 的整数倍；PLC 只用于**完整的 F**，
  剩余不足 F 的部分用静音补齐（避免解码器状态与媒体时间错位）。

### 7.4 Opus 自带能力怎么用

| 能力 | 用不用 | 理由 |
|---|---|---|
| PLC (`opus_decode(NULL,0)`) | **用** | 这是丢包掩盖的最佳实现；我们只负责"什么时候调" |
| in-band FEC | 默认**不用** | Opus 的 in-band FEC 只在 SILK/hybrid 模式下生成；产品默认的 2.5/5 ms 是 CELT，用不上；10/20 ms 也要看实际模式。真要用 FEC，先做丢包注入实测，并把它作为"lossy" profile 的可选开关，不要默认开 |
| DTX | **不用** | 会产出 0 字节包，破坏"一包 = F 帧媒体单元"的契约；源静默已由 marker 表达，局域网也不缺这点带宽 |
| `OPUS_SET_PACKET_LOSS_PERC` | **用**（按实测丢包率设） | 让编码器为预期丢包优化；不改变时间线 |
| lookahead / delay | **测量并记账** | libopus 的 `OPUS_GET_LOOKAHEAD` 等 ctl 能给出编解码器 lookahead；把它进延迟账本，不要猜。它是每个包的常数项，进不了 target，但必须让用户看见 |
| Opus 自带 jitter buffer | **不存在** | libopus 只有编解码 + PLC；缓冲/时钟/调度必须自己做 |

结论：**Opus 只拿走"编码 + PLC（+ 可选 FEC）"，时间线、缓冲、速率、恢复全部自己
做**；这样 PCM 与 Opus 才能共用一条路径。另一个方案没有回答这一层。

---

## 8. 目标水位、速率环与渲染断流

### 8.1 T 的公式（全部用实测/通告，不用魔法 10 ms）

```text
arrival_gap_p99   = 到达间隔的 p99（排除 marker 分隔的源静默区间）
transit_p99       = |到达间隔 − 发送间隔| 的 p99（排除 stall / 源断档）
block_ms          = 服务端通告的采集块（§9.1）；没有通告时用 max(实测 arrival_gap_p99, 7 ms)
callback_ms       = 后端实际 callback 帧数 / 采样率（不是名义 10 ms）

T_cadence = max(block_ms, arrival_gap_p99) + transit_p99 + guard_ms
T_floor   = callback_ms + max(block_ms, arrival_gap_p99)      // 一拍回调 + 一个到达块
T         = clamp(max(T_cadence, T_floor), T_min, capacity_ms − 2×F_ms)
```

- `T_floor` 是**硬地板**：一次 callback 会在开头就消耗 `callback` 帧，下一批数据
  要等一个到达块；低于它必然每拍抽空。当前 `geometric_floor_slots` 已经表达了
  这件事，只是 `block` 写死 10 ms。
- `T_cadence` 是"网络/发送节奏"项；`transit_p99` 是尾部；`guard_ms` 取 1–2 ms。
- 用帧计算，最后向上取整到 F 的整数倍（store 的槽几何）；**不要**用"槽 × packet_ms"
  中间量。

### 8.2 快攻慢放

- **快攻（必须按原因门控）**：只有"**网络丢包**的掩盖"或"**网络** Starved"才抬
  `T`；**源断档（marker 佐证）永不抬 `T`**——否则切歌/暂停会把延迟越抬越高。
  marker 的分类因此有两个用途：掩盖选型 + target 门控。动作是
  `T = max(T, 当前 BL 峰值 + 1×F)`（上限 capacity−2F），并重置衰减计时。这比
  "等 tail 窗口"快一个数量级。
- **慢放**：连续 `clean_window`（例如 30 s）无丢包、无 stall、无 Starved，才允许
  `T -= 1 槽`（或按 0.5 ms/s 的慢速率），并且要过滞回（`T` 不低于 `T_floor`，
  不低于"近期 BL 的 p1"）。
- 不要把 `T` 做成"追着抖动摆"的快速控制器：抖动是瞬时的，`T` 是秒级预算。

### 8.3 PI 速率环

- 输入：`e = BL_ewma − T`（`BL_ewma` 时间常数 50–100 ms，采样在每拍 pull 入口）。
- 输出：`ratio = 1 + Kp·e + I`，`e` 用毫秒；`I` 是积分项。
- 限幅：`|ratio − 1| ≤ max_ratio`（默认 1%）；斜率限幅（1%/s）；抗积分饱和
  （顶到限幅时冻结 `I`）；恢复动作/Resync 时重置 `I`。
- 初值建议：`Kp = 1/5000 ms`（与现有一致，时间常数 5 s），`Ki = Kp²/4`
  （过阻尼，消除漂移的稳态误差）；具体值用现有 `RateActuatorTest` 的仿真骨架
  扫参，不凭感觉。
- 为什么现在没有积分项：现有注释说 PI 会在 30 s 周期振荡。那更可能是**测量**的
  问题（锯齿 lead + 5 s 评估 + 槽级动作），不是积分本身的问题。先把 `BL_ewma`
  做出来，再上慢积分；如果仍然振荡，退回纯 P + 靠 §5.4 的离散兜底。
- 漂移前馈：用 60 s 窗口的 `BL` 斜率估计 `drift_est`，把 `I` 的初值设成它；
  PI 只修残差。

### 8.4 渲染断流检测

- 输入：`pull` 间隔 EWMA、端点 `output_buffering_frames` / `endpoint_latency_ns`、
  后端 stream generation。
- 阈值：`render_gap_ms = max(2×callback_ms, endpoint_buffer_ms + callback_ms + slack)`。
  端点能撑 `endpoint_buffer_ms`，超过它设备已经吃空，之后的墙钟时间就是"设备丢了
  的时间"；此时 `P` 没动而源在动，`BL` 冲高。
- 动作：`BL > T + high_water_ms` 持续 2 拍 → DropToTarget；如果 stream generation
  变了（设备重启），即使 `BL` 没到阈值，也强制一次 DropToTarget（因为设备的缓冲
  已经重置，旧的"端点延迟"记账不再成立）。
- 这直接修 `known_issue.md §34`：70–85 ms 的断流会被 `endpoint_buffer(10.5) + 7 + slack`
  ≈ 20 ms 的阈值抓住，恢复是一次 drop，而不是 15–25 s 的缓降。

---

## 9. 线格式 / 控制面的最小改动

### 9.1 采集块通告（推荐，低风险）

`ConnectAck` 增加 `capture_block_frames`（服务端采集后端实际/典型 packet 帧数，
比如 336；也可再给 `capture_block_ms`）。客户端用它做 `T_floor` 的初始值，并且
在启动日志/诊断里显示。没有它也能用实测 `arrival_gap_p99`，但冷启动会保守。

### 9.2 marker 的精确化（推荐）

- 生产路径把 `AssembledFrame.timestamp`（以及 extended ts）传给 `PlayoutController::push`；
  PacketStore 已经能存 `timestamp`（`PacketStoreInput::timestamp`），只是现在被
  传成 0（`client_runtime.cpp:75`）。`PlayoutController::push` 的 6 参重载已经存在，
  把 `timestamp/ssrc` 接上即可；`FrameAssembler` 内部已经算过 extended ts，只需在
  `AssembledFrame` 里暴露出来（或者用 u32 + `P` 解回绕，见 §6）。
- `JitterEstimator::note_marker` 不要 `(void)timestamp/arrival`：把 marker 的
  `(arrival, ts)` 交给 SourceClockTracker（§10），用于 §5.3 的静默跟随。
- marker 的 PT=98 保持私有 payload type：这是私有 RTP profile 内的动态 PT，合法；
  不要为了"更标准"引入 RTCP/SDP——那会把控制面的职责拆成两套。要做的是**把
  marker 写进 protocol.md 与能力位**，让"更 RTP"体现在"字段语义清晰、可按 profile
  协商"，而不是"看起来像 RFC 3550"。

### 9.3 时间线 id（可选）

如果未来服务端可能在同一 SSRC 下重建时间线（目前不会：设备切换保持 ring/时间线），
在 marker 或 ConnectAck 里加 `timeline_id`，客户端据此 Resync。现在可以不加，
但要给 SSRC/非单调 ts 留一条 Resync 路径。

### 9.4 协议版本

`ConnectAck` 是严格解码、拒绝尾部多余字节（`protocol.md:34`）。新增字段必须
**升版本（v4）**或走 capability 门控的扩展块；不要偷偷在尾部追加。reflect 是大
版本，升 v4 可以接受，但要把服务端/客户端/C API/Android 一起改。

---

## 10. 组件与线程

```text
push strand (UDP receive)                    pull thread (audio callback)
─────────────────────────                    ────────────────────────────
UdpClient                                     PlayoutEngine
  → FrameAssembler (ext ts, frame_index)        → 读 SourceClockSnapshot (无锁快照)
  → SourceClockTracker (新)                    → 槽取包 / 采样级播放头 P
      · 内容/ marker 的 (arrival, ts)          → 状态机 (Content/Starved/…)
      · 源静默判定                             → 掩盖 / PLC
      · gap 分类（源/丢包）                     → PI 速率环 + 重采样
      · target 评估 (5s / 快攻)                 → 写诊断（原子）
  → PlayoutController::push (raw seq, ts, PT)  ← 只读 store 的 SPSC 消费者侧
      → PacketStore (SPSC, 无策略)
控制线程
  → 设备几何 / target floor / 设备重启事件（atomic 发布，不碰 P）
```

| 组件 | 负责 | 不负责 |
|---|---|---|
| `SourceClockTracker`（新） | `(arrival, ts)` 历史、marker 静默、gap 分类、target 输入 | 播放头、存储 |
| `PacketStore` | 排序、持时、Late/OutOfWindow 分类 | 任何策略 |
| `PlayoutEngine`（现 `PlayoutController` 重构） | `P`、状态机、恢复动作、掩盖选择 | 存储、设备生命周期 |
| `Concealer` | PCM fill / Opus PLC | 决定何时掩盖 |
| `RateActuator` | PI + 重采样 | 缺口、重锚 |
| `StorePlaybackStage` | 输出几何 / 速率执行 | 策略 |
| `PlaybackManager` | 设备生命周期 / 路由 | 播放窗口 |

**快照交接**：push 写一个 double-buffer 的 `SourceClockSnapshot`（内容前沿、marker
ts/arrival、静默标志、target、gap 分类），用原子索引发布；pull 每拍读一次，允许
"落后一拍"，不允许撕裂。RT 线程不重试、不等待。

**store 的改动**：只加"精确媒体时间"（`StoredPacket.timestamp` 已经存在，生产路
径传值即可）与一个可选的"不推进 floor 的 peek"——实际上 §5.2 的 hold 可以**不
pull** 实现，所以 peek 不是必须的。这样 PacketStore 的 SPSC 契约完全不变。

---

## 11. 诊断与验收

### 11.1 必须可见

- 相位：`BL_ms`（p50/p99）、`BL_ewma_ms`、`T_ms` 及其分量（cadence/floor/guard）、
  `rate_ratio`、`drift_ppm`。
- 事件：`starved_events/ms`、`prebuffer_events/ms`、`drop_events/frames`、
  `insert_events/frames`、`conceal_source_ms`、`conceal_loss_ms`、`resync_events`、
  `render_gap_events/max_ms`。
- 分类：`source_gap_events/frames`、`loss_events/frames`、`marker_missing_events`。
- 延迟账本：`capture_block_age`（server）、`encode`、`send_pacing`、`transit_min`、
  `store`、`decode`、`endpoint`；分段报告，不相加。

### 11.2 验收矩阵

| 场景 | 期望 |
|---|---|
| 干净 LAN 10 min | 0 underrun / 0 drop / 0 resync；`BL_p99` 在 `T±2 ms`；`ratio` 收敛到漂移值 |
| ±0.5% 时钟漂移注入 | 30 s 内 `ratio` 稳定，`BL` 无长期斜率；无 drop |
| 0.1–2% 丢包 | 只 conceal（Opus PLC），不 drop；`T` 抬一次后稳定 |
| 源跳变 1/9/50/500 ms | ≤50 ms：掩盖；>50 ms：静音处跳；**0 次 late_burst** |
| 500 ms 网络断流 | 1 次 Starved→Prebuffer 或 DropToTarget；1 s 内回 `T`；之后无连续 Late |
| 70–500 ms 渲染断流 | 1 次 DropToTarget；1 s 内回 `T`；不出现 15–25 s 缓降 |
| 设备切换 | 延迟在 1 s 内回到 `T`（按 drop_policy） |
| PCM/Opus × 2.5/5/10/20 ms | 同一套策略行为一致；只换解码/PLC |
| 长时间源静默 30 s | SourceSilence（marker ratchet）；恢复时 `BL≈T`，0 重锚 |

### 11.3 测试

- 新增：`source_clock_tracker_test`（漂移/阶跃/marker 丢失/源静默）、
  `playout_media_playhead_test`（亚槽跳变、479/480/481、洞的精确长度）、
  `playout_recovery_test`（Starved/Prebuffer/DropToTarget 的边界与深度）、
  `playout_render_gap_test`（70 ms 断流）。
- 修改：`GapsRecoverAndLargeGapReanchors` 增加"重锚后 depth == T"的断言；
  `PlayoutRestartTest` 保留（它证明恢复动作是必要的）。
- 删除：`TimestampJump` 相关用例（改为"亚槽跳变不重锚"）、LateBurst 的启发式用例
  （改为"长时间线台阶在静音处恢复"）。
- 回归：`playout_opus_bench_test` 的 decode 预算；RT 无分配（现有纪律）。

---

## 12. 分阶段落地

### P0（低风险，先拿收益；1–3 天）

1. **向前重锚落到 `clamp(H − T, first_available, H)`**（`playout_controller.cpp:242/267`），
   加 depth 断言；可用内容不足 `T` 时落 `first_available` 并标 `fast_start`。
2. **删除 TimestampJump 动作**（保留观测计数）；亚槽跳变交给速率环/掩盖。
3. **渲染断流阈值**改成 `endpoint_buffer + callback + slack`；加 `render_gap` 计数。
4. **T 的 `block` 不再写死 10 ms**：先用实测 `arrival_gap_p99`；服务端通告
   `capture_block_frames` 放 P1（要升协议版本，不要卡 P0）。
5. **target 快攻**：一次已知丢包掩盖/Starved 就抬 `T`（上限 capacity−2F）。
6. **marker 精确值**接进 tracker（至少用于"源断档 vs 丢包"的掩盖分类）。
7. **源静默时不把 lead=0 喂给速率环**（冻结 ratio 或按漂移估计），避免静默期把
   播放头越拖越偏。

P0 做完，p4b 的 late_burst、p3 的 out_of_window 零深度、§34 的 15–25 s 缓降都应该
消失或大幅缓解；它已经包含另一个方案建议的"删 TimestampJump / marker 权威"。

### P1（结构性，1–2 周）

8. `SourceClockTracker` + snapshot 交接。
9. `P` 改成媒体帧（采样级播放头；§6）。
10. 状态机（Content / Starved / Prebuffer / SourceSilence / DropToTarget / Resync）。
11. `BL_ewma` + PI + 前馈；target 快攻/慢放完整化。
12. 删 `LateBurst` / `OutOfWindowBurst` 的启发式动作（保留分类计数），统一到
    §5.4 的一条规则。

### P2

13. Opus FEC/20 ms 档的 lossy profile（可选）；decode budget 实测；文档重写
    (`protocol.md` / `architecture.md` §7/§8/§10)；双机 10 min/2 h 验收。

---

## 13. 与另一个方案（PLL / 源时钟锁定）的对比

### 13.1 它说对了什么（应当吸收）

1. **源媒体时钟是连续、墙钟锚定的；内容才是不连续的。** 这是整个设计的支点，
   和 capture 的虚拟跳变一致。`vol_client.log` 48 次源跳变、0 重锚证明了这条性质。
2. **四条重锚 + 比例启发式是旧契约遗产。** 尤其是 `TimestampJump` 和 LateBurst，
   在虚拟跳变之后确实容易误伤（p4b 的 zero-loss late_burst 是证据）。
3. **marker 应区分源断档与丢包。** P4b 已经把 estimator 的分类改成 marker 权威，
   但播放动作还没用上；这是对的下一步。
4. **缓冲只扛抖动，不扛漂移；漂移交速率。** 这与现有 target 公式的意图一致，也
   是低延迟的关键。
5. **职责分离**（速率/掩盖/target/重锚）与"删比加多"的方向是对的。

### 13.2 它的问题（按严重度）

**A. 它把 `lead = S − P` 当成 PLL 相位，但 `S` 不可观测。**
客户端只能看到 `(arrival, ts)`；`S(t)` 里含 transit，而 transit 的直流会被 target
吸收、交流就是抖动。真正可观测、可控制的相位量是 `BL = H − P`（就是现在的 lead），
它还是**锯齿**（每包跳 F）。不先滤波就把死区降到 1–2 ms，PI 会被锯齿和到达批次
噪声推动。它的"环路滤波器"没有定义滤波器、没有积分项、没有抗饱和，实际上就是现
有的比例执行器换了个名字。

**B. "重锚塌成一条（只在 SSRC 变 / 无 marker 的 ts 重置）"会删掉必要的恢复。**
- **长网络断流**：> target 的断流会让播放头越过源，之后所有包都 Late；没有恢复
  动作就会永久停在 underrun（±1% 补不回，而播放头还在按设备节奏前进）。p3 的
  18.1 ms stall → 363 ms 后 late_burst 就是这条路径的真实证据；问题不是"该不该
  有恢复"，而是"触发/落点要对"。
- **渲染断流**：设备重启 70–85 ms，`lead` 冲高；它的"lead>capacity 溢出"兜底
  根本够不到（capacity 110 ms），`known_issue §34` 的 15–25 s 缓降会原样保留。
  `playout_restart_test.cpp:207-224` 的 500 ms pull 暂停用例证明这类事件需要一次
  显式恢复（注意它测的是**渲染断流**，不是网络断流）。
- **源静默**：它说"源断档→静音/淡出"，但没有说播放头在静默期怎么走。如果按设备
  节奏走，长静默就会积累时钟漂移；如果停下，恢复时要 prebuffer，而它没有定义。
- **低水位**：它只写"lead<0 欠载兜底"，没有定义兜底动作。如果只是掩盖，播放头
  继续前进，缓冲永远回不到 target（见 §2.5）。

**C. 它给的 10–20 ms 目标低于 callback 几何地板。**
`T_floor = callback + max(block, arrival_gap)`；WASAPI 336 帧 callback（7 ms）+
7 ms 采集块 = 14 ms，PCM 2 ms 槽取整到 14–16 ms，Opus 5 ms 取整到 15 ms。把 target
设到 10 ms，每拍 callback 都可能抽空。它没有提"一拍回调能消耗多少"这个约束，这是
一个会直接导致 underrun 的具体错误。

**D. 它没有处理槽量化（2.1）。**
它说"播放头相对源时钟定位，不再从 seq 窟窿反推"，但现有播放头是 `sequence*F+offset`，
`sequence = floor(ts/F)`；479/480/481 的余数仍然会丢。这不是"启发式"的问题，是
时间轴精度的问题；不改成采样级播放头（或发送端对齐），PLL 也修不了。

**E. 它没有回答 Opus、启动、线程、验收。**
用户明确问"Opus 自带功能 vs 自研"；它没有区分 PLC/FEC/DTX/lookahead，也没有说
decode 放哪、budget 多少。它还缺启动/预填充、设备重启、线程所有权、诊断与测试；
这些是 SCP 补上的部分。

**F. 它的"一条重锚"方向对，但落点没定义。**
"SSRC 变 → 重锚"如果落到 `H`（像现在的 OutOfWindow 一样），还是零深度；必须
落到 `H − T`，或者 Prebuffer 到 `T`。这是最容易在实现时踩的坑。

### 13.3 评分

| 维度 | SCP（本文） | PLL 方案 | 说明 |
|---|---|---|---|
| 对 capture 契约的忠实度 | 高 | 高 | 都抓住了"源时钟连续" |
| 实际降低稳态延迟 | 高（4–7 ms） | 低/无 | 它的 10–20 ms 不可实现；现有公式已接近 |
| 抗网络断流 | 高（Starved/Prebuffer） | 低 | 它没有欠载恢复 |
| 抗渲染断流 | 高（端点阈值 + drop） | 无 | 它没提 |
| 长源静默 | 高（marker ratchet） | 低 | 它没有静默期时钟 |
| 时间轴精度 | 高（采样级） | 中（仍槽化） | 479/480 余数 |
| 控制律 | 高（BL_ewma + PI + 快攻） | 低（比例换名） | 没有滤波/积分/抗饱和 |
| Opus | 高（PLC/FEC/DTX/decode 决策） | 无 | 用户明确的点 |
| 实现风险 | 中（P1 有重构） | 低（但会回归） | P0 可先落地 |
| 可测试/可观测 | 高 | 低 | 它没给指标 |

> **修正（评审后）**：低延迟的**原理**双方共享（缓冲只扛抖动、漂移交速率、地板用
> 实测）。SCP 的 4–7 ms 增益来自把地板做对（10 ms → 7 ms）与修相位量化/死区，
> 不是来自不同的延迟理论。SCP 真正胜出的是**完整性与正确性**（恢复层、采样级
> 时间轴、codec 状态），不是"另一个延迟原理"。评分表的"稳态延迟"一栏应按此理解。

### 13.4 结论

- **作为完整设计：SCP 更好。** 它不是"再加一层"，而是把现有组件放回正确的位
  置：store 只处理网络包，播放头活在媒体帧域，源时钟只做参考/分类，恢复只有一条
  规则两个方向。P0 就能修掉 p3/p4b 里看到的具体缺陷。
- **作为方向文档：PLL 方案有价值。** 它的"源时钟权威 + 删启发式 + marker 分类"
  应该被吸收；但它不能按字面实现——"重锚塌成一条"必须以"Starved/Prebuffer +
  DropToTarget + SourceSilence"为前提，否则会把现在能恢复的断流变成永久 underrun。
- **建议**：以 SCP 为骨架，把 PLL 方案的删除项作为 P0；不要先写"一条重锚"的
  状态机再补欠载恢复，顺序反了会返工。

---

## 14. 风险与开放问题

1. **PI 稳定性**：100 ms callback 的慢设备上，`BL_ewma` 的时间常数与环路增益要重
   新扫参；P0 先用纯 P，P1 再上积分。
2. **SourceSilence 的 marker ratchet**：`P` 在静默期不与输出帧数一致，诊断要明确
   标记 `media_paused`；如果未来要做"静默期也保持媒体时钟严格 1:1"（比如录音对
   齐），这个设计要改。
3. **DropToTarget 的可闻性**：设备切换后丢 70–85 ms 是否符合产品预期？`known_issue
   §34` 把它列为"可接受"，但需要真机听感确认；保留 `drain` 选项。
4. **Opus FEC**：20 ms SILK 档的收益要用丢包注入实测，不要凭文档。
5. **解码在 RT**：`playout_opus_bench_test` 已测；如果 p99 接近 callback 的 50%，
   要考虑"提前解码到 PCM 槽"的二级队列（会引入延迟，需权衡）。
6. **协议 v4**：`ConnectAck` 加字段必须升版本；客户端/Android/C API 同步。
7. **文档债**：`protocol.md` 的"静默补样本/时间线标记退休"、`architecture.md`
   §7/§8/§10 的旧语义必须重写；否则下一个 Agent 还会按 master 的语义设计。

---

## 附录 A：关键代码位置

```text
capture_timeline.h            55-111, 155-175
audio_block_ring.h            10-23, 61-63
stream_packetizer.cpp         14-46
audio_network_dispatcher.cpp  248-283, 299-319, 354-393
network_frame.h               14-40, 58-65
frame_assembler.cpp           108-131
udp_client.cpp                265-282, 297-358
client_runtime.cpp            58-78, 802-881, 1349-1425
packet_store.cpp              61-92, 208-287
playout_clock.h               43-45, 61-74
playout_controller.cpp        141-208, 235-299, 301-366, 537-643, 645-896
playout_policy.h              22-40, 42-56, 74-193, 225-252
rate_actuator.cpp             17-37
playout_store_stage.cpp       62-158
jitter_estimator.cpp          111-123, 230-251, 285-322, 393-426
media_codec.cpp               108-116, 200-248
known_issue.md                462-490
```

## 附录 B：日志证据

```text
temp/vol_client.log   18:23:03  po{lead=10..11 tgt=9 arr2spk=37.3 reanc=0}
                      18:22:02  多次 "source skip (marker)" + "conceal ... (pcm fill)"
temp/p4b_client.log   18:55:59.915  reanchor late_burst play 35071->35055
                      19:05:13      reanc=1 late=66 est_gap=0 mk_conf=61
temp/p3_client.log    18:01:14      stall 18.1ms -> 363ms 后 late_burst
                      18:02:27      out_of_window play 57627->57772, 随后 lead=0
```

---

## 15. 评审后修订（v2，2026-11-15）

与另一方案作者对齐后：接受四点，修正两处，补三条 P0 护栏。

### 15.1 执行器所有权（防"三机制打架"）

这是 P1 最大的落地风险：PI 速率环、target 快攻慢放、6 上下文状态机都在纠同一个
缓冲水位。`architecture.md §8.3` 的"不要引入第三套自适应"必须落成下表，而不是
口号。

| 状态 | 谁能改 P | 谁能改 ratio | 谁能改 T | 允许 pull/decode |
|---|---|---|---|---|
| Content | 设备回调 | PI | 仅 push strand | 是 |
| Starved / Prebuffer | 不前进（hold） | 冻结 | 仅"网络"原因可快攻 | 否 |
| SourceSilence | marker ratchet | 冻结 | 否 | 否 |
| DropToTarget | 一次跳变 | 重置 1.0 / I=0 | 否 | 跳后是 |
| Resync | 重置 | 重置 | 重置 | 否（先 reset） |
| 渲染断流 | 一次跳变 | 重置 | 否 | 跳后是 |

三条硬规则：

1. 一拍内 `{PI 修正, DropToTarget, hold}` **最多一个**生效；
2. `T` 的变化**永不移动 P**；掩盖**永不改变 ratio**；
3. Drop/Resync 必须重置 PI 积分；Starved/SourceSilence 期间冻结积分。

状态机不是"第三套自适应"：它只决定**这一拍用哪个执行器**，不决定目标值。目标值
仍由 §8.1 的慢评估给出；速率由 §8.3 的 PI 给出；掩盖由 §7 给出。三者不互相替代。

### 15.2 接受的四点

1. **多机制打架**：见 §15.1；P1 先写转移表 + 仿真，再写代码。
2. **SourceSilence 过度设计**：§5.3 改为 **marker ratchet**（每 marker 一次
   `P = max(P, marker_ts − T)`），不引入连续 `S(t)` 估计；连续跟随降级为 v1 可选。
   短/中静默（vol 的 480 帧跳变）不需要它，现有设备时钟播放头够用；它只解决
   "长静默漂移超过 capacity"的容量问题（0.1% × 10 min = 600 ms > 110 ms）。
3. **PI 稳定性是假设**：P0 纯 P；`BL_ewma` 先证明能把锯齿压到 <1 ms；积分只在
   "60 s 干净 + 残差同号"后启用，且必须有 anti-windup / 非内容态冻结 / drop 重置。
4. **评分表措辞**：见 §13.3 的修正；延迟原理双方共享，SCP 胜在完整性/正确性。

### 15.3 补充的三条 P0 护栏

- **target 快攻按原因门控**：只有网络丢包 / 网络 Starved 抬 T；源断档（marker）
  永不抬 T（§8.2）。这是 marker 分类的第二个用途。
- **向前重锚落点 clamp**：`P = clamp(H − T, first_available, H)`，可用内容不足 T
  时落 `first_available` 并标 `fast_start`（§5.4）。
- **协议字段不阻塞 P0**：`capture_block_frames` 要升 v4、牵动 client/server/
  Android/C API；P0 先用实测 `arrival_gap_p99`，通告放 P1（§9.1 / §12）。

### 15.4 文档顺序

不要现在写"权威"的 architecture 重写。先写一页 decision record（契约、不变量、
P0 范围、验收），P0 做完拿到实测数字，再写完整设计并重写 §7/§8/§10。现有文档
就是"先写后改"变陈旧的；不要重复这个顺序。事实性错误（protocol.md 的"静默补
样本 / 时间线标记退休"、PT=98、ts 不保证落在 F 网格）与设计无关，可以现在就改。
