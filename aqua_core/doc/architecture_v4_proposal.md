# Aqua 架构提案（V4）：打包时长、分片、按客户端编码

> 本文是**规划文档**，描述尚未全部实现的目标。实现状态以源码与测试为准。
> 前序：`architecture_v2.md`（路线图）、`architecture_v3_proposal.md`（评审提案）。
> V4 不修改 V3；V3 中与本文件冲突的决策在 §2 逐条列明并标注撤销原因。

## 1. 决策摘要

1. **打包时长取代帧数**：用户配置的是**一包的毫秒数**（`packet_ms`），不是 `frame_count`。
   `frame_count` 由 server 用会话采样率算出，并在握手中作为**事实**回传；客户端不推导。
   打包时长是音频域概念，MTU 是网络域概念，二者不再混在一个常数里。
2. **打包时长分 codec 独立**：PCM 默认 **2 ms**（允许 2.5 / 5），Opus 默认 **5 ms**
   （允许 2.5 / 10）。会话内每条流的打包时长固定；不同流之间无需同步档位。
3. **网络层负责分片**：一个音频帧允许超过一个 datagram。分片规则按 RTP 的做法
   （见 §5），`seq` 逐 datagram 递增，同帧分片共享 `timestamp`。
4. **按客户端编码**：每个客户端在握手时请求自己需要的 codec/参数；server 为**相同配置**
   复用同一条流（一个编码器 + 一个 SSRC + 一套序号），不同配置各建一条流并各自扇出。
   使用场景上限按 5 个客户端设计。
5. **Server 唯一权威**：请求是意图，回复是事实。`frame_count`、实际 `packet_ms`、
   实际码率、`datagram_payload_bytes`、`ssrc` 全部由 server 给出。
6. **零隐式转换**：PCM 逐字节直通（不转采样率、不混声道、不改位深、不改字节序）；
   客户端在握手中声明能接受的组合，交集为空即**拒绝握手**，不静默降级。
   唯一允许的转换是 codec 的硬性要求：**Opus 必须是 48 kHz**（server 侧、编码前、每条流一次）。
7. **容量以毫秒为权威**：jitter 窗口、起步深度、target 上下限、PLC 上限全部用 ms 表达，
   槽数一律派生。`slot` 永远是"一包"，不是时间量。
8. **旧 JB 路径冻结**：`--legacy-jitter-buffer` 只用于离线对账与逃生，不再获得新能力。
9. **测量纪律沿用 V3**：延迟分项报告、不可相加跨机时钟、不以"缓冲越小越好"为目标。
10. **不做**：DTX、FEC、Opus multistream、per-client 自适应码率、RTCP、完整 RTP 互通、
    跨机时钟同步。见 §9。

## 2. 与 V3 的关系

### 2.1 撤销/替换

| V3 | V4 | 原因 |
|---|---|---|
| §1.3 / §8.1：一次会话一个 codec，"per-client codec 属于另一种成本模型"，§11 列为后做 | **改为按客户端编码**（§1.4、§6） | 使用场景上限约 5 个客户端，多路编码成本可接受；低延迟客户端与省带宽客户端的诉求必须能在同一台 server 上并存。V3 的成本判断在"客户端数无上限"的假设下成立，本项目不采用该假设。 |
| P5：完整 RTP 互通（RFC 3550 全头、RFC 3551 L16、RFC 4571、RTCP） | **只借用 RTP 的分片实践**（§5） | 互通不是当前目标；分片是打包时长改动带来的**必需**能力。保留 RTP 的头部形状与字段语义，是为了将来要互通时不必推翻。 |
| P4：PCM 低延迟档 2.5 ms | **PCM 默认 2 ms**，2.5/5 可选 | 48 kHz/2ch/f32 下 2 ms = 768 B，单包即可；延迟优先。2.5 ms 保留为与 Opus 对齐的档位。 |
| §4.1 `RtpMediaPacket` 含 CSRC/extension/padding 解析 | **保持 12 B 固定头 + 2 B 分片头** | 我们的发送端不产生 CSRC/extension/padding；解析侧只做长度与字段校验，不做通用 RTP。 |

### 2.2 继承

- 自有 TCP 控制面（不承载音频），版本化消息、严格长度校验、明确拒绝。
- `CaptureBackend` 只交真实样本与设备时间；不 packetize、不编码、不补 PLC。
- `CaptureClock` 是 timestamp 与 extended sequence 的唯一分配者；Packetizer 不分配 identity。
- `PacketStore` 只做有界乱序存储；不解码、不掩盖、不决定 target。
- `PlayoutController` 决定 prefill 与 target（ms），给出 deadline；`Decoder/PLC` 严格按播放顺序。
- `PlaybackFormatStage` 在解码之后做端点格式映射，不让会话格式依赖本地设备几何。
- §4.2 的队列诊断要求：`depth_ms`、`hwm_ms`、`oldest_age_ms`、drops、late drops。
- §10 验收矩阵与 §7.3 的漂移纪律（不允许多个环纠同一个误差）。

### 2.3 V3 阶段中已完成的部分

`P1`（PacketStore/Playout 边界）、`P2`（PCM playout 与 PlaybackFormatStage）、`P3`（Opus 有序解码与 PLC）
已落地：store 为默认播放路径，JB 冻结为 legacy。V4 的阶段计划从这些成果之上开始（§8）。

## 3. 目标架构

```text
Server
  CaptureBackend (WASAPI)  ── real PCM block + device position + QPC
        │
        ▼
  [FormatStage]  仅 Opus 且设备 ≠ 48k 时存在（speexdsp，显式 SRC，报 group delay）
        │
        ▼
  CaptureClock   timestamp + extended seq（唯一 identity owner）
        │
        ▼
  Packetizer    按 packet_ms 切帧（F = round(ms × rate / 1000)）
        │
        ▼
  AudioFrameQueue (SPSC, bounded)
        │
        ▼
  Dispatcher ── 每个 tick 把同一帧喂给所有流
        ├── stream A: PCM 48k/2ch/f32/2ms      ssrc A, seq A, encoder A
        ├── stream B: Opus 48k/2ch/5ms/64kbps  ssrc B, seq B, encoder B
        └── …
              │ 每条流各自：
              ▼
        FrameFragmenter（1..N datagram，按 1400 B）
              │
              ▼
        Fan-out（该流的订阅者）
              │
              ▼
        UDP / TCP-RFC4571

Client
  UDP/TCP → FrameAssembler（按 timestamp 重组，按 frame_index 供 store）
        │
        ▼
  PacketStore (bounded) → PlayoutController (ms target) → Decoder/PLC
        │
        ▼
  RateActuator + StreamResampler（±1%，同采样率微调）
        │
        ▼
  PlaybackFormatStage → 设备
```

**模块边界（只认自己的那个时钟）**

| 模块 | 只应知道 | 不应知道 |
|---|---|---|
| CaptureBackend | 设备格式、设备周期 | 打包时长、MTU、codec |
| FormatStage | 设备格式 → 会话格式 | 打包时长、MTU、客户端 |
| Packetizer | 打包时长 → F 帧 | MTU、codec、分片 |
| Codec | 自己的帧尺寸/参数约束 | MTU、设备、分片 |
| Fragmenter / Assembler | 一帧的字节数 → N 个 datagram | 音频格式、codec、F |
| PacketStore / Playout | 每槽一帧、时间容量（ms） | 编码器、链路 MTU |
| Dispatcher | 流表、到期时刻、订阅者 | 音频内容、设备 |

## 4. 打包时长

`frame_count = round(packet_ms × sample_rate / 1000)`，最小值与上限由 `config` 校验。
`packet_ms` 的**实际值** = `frame_count × 1000 / sample_rate`，可能与请求略有差异
（44.1 kHz 下 2 ms → 88 帧 = 1.995 ms）。**握手回传实际值，客户端以回传为准。**

48 kHz 下的字节数（payload，未含 14 B 头）：

| packet_ms | 帧数 | 2ch f32 | 8ch f32 | 2ch s16 | 包率 | 分片数(1400B) |
|---|---|---|---|---|---|---|
| 2 | 96 | 768 | 3072 | 384 | 500 | 1 / 3 / 1 |
| 2.5 | 120 | 960 | 3840 | 480 | 400 | 1 / 3 / 1 |
| 5 | 240 | 1920 | 7680 | 960 | 200 | 2 / 6 / 1 |

Opus 的合法帧长 = {2.5, 5, 10, 20, 40, 60} ms；**一个包恰好装一个 Opus 帧**。
PCM 无此约束，任意 `packet_ms` 只要落在配置范围内。

## 5. 分片与重组

按 RTP 的做法：**每个 datagram 就是一个 RTP 包，`seq` 逐包 +1**；同一帧的所有分片共享
`timestamp`；分片由 payload-format 头描述（与 H.264 FU-A 的定位相同）。

```text
[0]      type
[1]      M | PT
[2..3]   sequence        (u16 BE，逐 datagram)
[4..7]   timestamp       (u32 BE，同帧相同，媒体时钟)
[8..11]  SSRC
[12]     frag_index      (0-based)
[13]     frag_count      (>=1；单分片为 (0,1))
[14..]   payload ≤ 1400 B
```

- 分片大小**固定 1400 B payload**，在握手能力集里通告（`datagram_payload_bytes`）；不做 PMTU。
- 重组键 `(ssrc, timestamp)`；`frag_index == frag_count - 1` 视为完成。
- 重组超时 = `max(20 ms, 2 × packet_ms)`；超时丢弃整帧，计一次 missing。
- **帧序号由 timestamp 派生**：`frame_index = unwrap(timestamp) / frame_count`。
  这样即使一帧的所有分片都丢失，下一帧的下标依然正确——store 看到的缺口数永远等于真实丢帧数。
  这是不用"首分片 seq 作帧号"的原因（丢一帧会让 seq 跳 N，把 1 个缺口数成 N 个）。
- 单分片帧也必须带分片头（`(0,1)`），保持解析路径唯一。

## 6. 按客户端编码

### 6.1 流与共享

流的身份 = `(codec, sample_rate, channels, encoding, packet_ms, opus_bitrate_kbps)`。
键相同即复用同一条流：一个编码器、一个 SSRC、一套序号、一组订阅者。
新增订阅者不重建编码器；订阅者全部离开后流可以关闭（是否保留由实现决定，倾向立即关闭）。

会话（`session_id`）绑定一条流（`stream_id`）；一个客户端一个会话。
广播 = 向该流的订阅者集合逐个发送（同一份 datagram）。

### 6.2 调度

每条流有独立的 `next_send`；dispatcher 用最小堆按到期时刻调度，**一次唤醒发送所有到期流的所有订阅者**。
包率预算：5 个客户端各 500 pps = 2500 datagram/s，逐包唤醒不可接受。

### 6.3 握手（一次往返）

```text
Client → Server : REQUEST
    protocol_version
    client_name
    desired    := { codec, sample_rate, channels, encoding, packet_ms,
                    opus_bitrate_kbps, max_datagram_bytes }
    acceptable := 同结构候选集合（有序，GUI 可给次选）

Server → Client : ACCEPT | REJECT
    ACCEPT: stream_id, ssrc, sample_rate, channels, encoding,
            frame_count, packet_ms, opus_bitrate_kbps,
            datagram_payload_bytes, udp_endpoint, timestamp_base
    REJECT: code（no_common_format / codec_unsupported / rate_unsupported /
                  channels_unsupported / packet_ms_out_of_range / bitrate_out_of_range /
                  server_full）
            detail（人类可读，GUI 直接显示）
            server_can := server 当前能提供的清单
```

拒绝必须结构化且带 `server_can`：per-client 编码意味着"换个格式再试"是常态而非异常。

## 7. 格式转换边界

- **PCM：零转换。** 采样率、声道、位深、字节序一律原样。客户端声明 `(rate, ch, enc)` 集合，
  捕获格式不在集合内 → `REJECT(rate_unsupported | channels_unsupported)`。
- **Opus：只做 48 kHz 归一。** `speexdsp`，server 侧，编码之前，每条 Opus 流共享一次。
  声道只接受 1 或 2；>2 声道 + Opus → `REJECT(channels_unsupported)`（不做静默下混，
  也不做 Opus multistream）。
- 转换延迟必须进入延迟账本（§8.4），不得只报"能跑"。
- `RateActuator`（±1%，同采样率）与 `FormatStage`（48 kHz 归一）是两个东西，**不合并**：
  前者吸收时钟漂移，后者满足 codec 要求。

## 8. 阶段计划

每阶段单独完成：实现、边界测试、Debug/Release 构建、CTest 全绿、文档更新、可回滚。
不改线上格式的阶段不得夹带 wire 改动。

### P1 — 打包时长取代 F（不动线上格式）

- 配置/CLI/GUI：`packet_ms`（PCM 2/2.5/5，Opus 2.5/5/10）；`frame_count` 由 server 派生。
- 握手回传 `frame_count` 与**实际** `packet_ms`；客户端以回传为准（现有 ConnectAck 字段扩展）。
- 容量/target/起步深度改为 ms 权威、槽数派生。
- 诊断同时打 ms 与槽。
- Exit：2 ms 与 5 ms 在 PCM 上各有一次完整运行，报告 pps、lead、欠载、PLC 次数；
  与 3.65 ms 基线对比；`packet_ms` 与实际值差异在 44.1 kHz 上被正确回传。

### P2 — 分片/重组（改线上格式，协议版本 +1）

- 14 B 头、`frag_index/frag_count`、`seq` 逐 datagram。
- `FrameAssembler`：按 `(ssrc, timestamp)` 重组、超时丢弃、`frame_index` 由 timestamp 派生。
- `PacketStore` 的 payload 上界从 MTU 常量改为"帧最大字节"（由会话格式与 `packet_ms` 派生）。
- Exit：8ch/2 ms（3 分片）与 2ch/5 ms（2 分片）在真机跑通；丢失单个分片 → 恰好 1 帧 missing；
  丢失整帧 → 恰好 1 帧 missing；乱序到达可重组；重组超时不泄漏内存。

### P3 — 按客户端编码 + 握手协商（已落地）

**已实现**（提交 `01fcf05`…`11c666e`）：

- `StreamTable`：配置键 = {codec, rate, channels, encoding, packet_us, opus_kbps}，
  同键共享一条流（一个编码器、一份 datagram、一个 SSRC），引用计数归零即释放；
  释放后再加入得到**新** id/SSRC（不复用旧身份）。
- `negotiate()`：按 `desired` → `acceptable` 顺序裁决；全失败时返回 **desired** 的原因
  + `server_can` 清单；"合法但没槽位"与"配置非法"是两种不同的拒绝。
- 协议 v3：`Connect` 携带候选列表（每项 18 B 定长），`ConnectAck` 回传
  `stream_id / ssrc / frame_count / packet_us / 实际码率 / reject_reason / server_can`。
  **应答报的是这条流的值**，不是会话的——报错会让客户端按错误帧长/编解码器建播放。
- 发送侧：`AudioBlockRing`（一写多读、按帧计数、覆盖最旧）+ 每流 `StreamPacketizer`
  （自己的帧长、自己的游标、掉队即 resync 并计数）+ 每流编码器 + 每流发送时刻表。
  `--dispatch-source ring` 启用；帧队列路径保留为默认（见下）。

**Exit 验证**：

| 场景 | 结果 |
|---|---|
| PCM + Opus（同 5 ms） | `scripts/e2e_two_clients.ps1` PASS：401.1 / 201.0 pps，缺帧 0 |
| PCM 5 ms + PCM 2 ms | `... -DispatchSource ring -SecondClientPacketMs 2` PASS：400.8 / 500.8 pps，缺帧 0；服务端 694 帧/s |
| 同配置两客户端 | 共享同一条流（同 `ssrc`），日志可见 |
| 5 客户端 × 500 pps（2 ms） | 服务端 `enc=499.7/s`、`bc=499.7/s`：**一帧只编一次**，扇出 5 份；5 个客户端各 500 pps、缺帧 0 |
| 拒绝路径 | Opus 2 ms / 不同帧几何 → 结构化原因 + `server_can` |

**默认数据源：块环**（`--dispatch-source ring`）。空闲机器上 20 s × 3 次实测：

| 数据源 | lead p50 | 欠载 | 缺帧 | 环侧跳过 |
|---|---:|---:|---:|---:|
| ring（默认） | 17.8 / 18.5 / 18.9 ms | 0 | 0 | 0 |
| queue（对比） | 15.9–18.8 ms | 0–3 | 0–3 | — |

选块环是因为它是**唯一**能服务"每条流不同打包时长"的路径，而它与队列路径实测等价。

**定位到的一处真实缺陷**：新流原先从 `readable_from_frame()`（环里最旧的帧）开始，
等于一出生就落后 200 ms（环容量）。之后任何一次调度抖动都会让写者覆盖它还没读的数据
——实测偶发 `ring_skip=1440` 帧（30 ms 音频），对端正好少收 15 个包、表现为"偶尔缺帧"。
改成从 `written_frames()`（写头）开始后，三次 20 s 复测 `ring_skip=0`、缺帧 0。

早期在负载机器上观测到的"16 次欠载"已定位为**测量口径错误**：`e2e_latency.ps1` 把
`psv.miss`（缺帧/丢包）当成了欠载打印，两者是不同的故障方向。脚本现在分开报
`欠载`（jb.und_ev）与`缺帧（丢包）`（psv.miss）。

**未做**：GUI 尚未显示协商结果（stream_id / 实际 codec / 实际打包时长）。

### P4 — Opus 48 kHz 归一与延迟账本（进行中）

**已落地**：

- 拆分"设备格式"与"会话格式"两个字段：`capture_format_`（采集后端给的）与
  `effective_format_`（编码器/packetizer 认的）。Opus 会话固定 48k，采集侧用
  speexdsp 把 44.1k → 48k，群延迟 0.917 ms 记入日志与账本名目 `resample`。
- **播放侧不自己做 SRC**：共享模式下 WASAPI 允许请求与混音格式不同的几何
  （`IsFormatSupported` 返回 `S_FALSE` = 引擎可重采样）。客户端按**会话格式**
  （48k）开设备，由音频引擎转到 44.1k 混音格式。代价是那段转换延迟不可见，
  所以启动日志明确写出"device mix is 44100 Hz but the session is 48000 Hz …
  that conversion latency is not accounted"。

实测（本机设备 44.1 kHz）：PCM 44.1k → 到达→出声 **56.9 ms**、lead 31.8、0 欠载/缺帧；
Opus 48k（引擎重采样）→ **48.3 ms**、lead 22、0 欠载/缺帧。

**未落地**：延迟账本的其余分项（capture block / packetizer / queue / dispatcher /
network / store / decode / endpoint）逐项可见且总和可核对；目前只有 resample 一项进日志。
- 延迟账本：capture block / packetizer / queue / dispatcher / network / store / decode /
  resample / endpoint，逐项可读且总和可核对。
- Exit：44.1k 采集 + Opus 会话在真机跑通；账本各项有实测值；不出现未记账的转换延迟。

### P5（可选）— RTP 语义收口

只有当出现互通需求时才做：全 RTP 头解析、L16 标准 PCM、RFC 4571、RTCP 最小子集。
在此之前不再扩展 wire 字段。

## 9. 明确不做

- DTX、FEC、Opus multistream、per-client 自适应码率（ABR）。
- RTCP、SDP、完整 RTP/RTCP 互通、跨机时钟同步（NTP/PTP）。
- PCM 的任何转换（采样率/声道/位深/字节序）。
- 系统级 SRC（只允许显式 FormatStage）。
- 第二个 playback ring / 第二个实时 producer。
- 以音频内容推断设备故障。

## 10. 验收矩阵（V4 增量部分）

| 维度 | 必测 |
|---|---|
| packet_ms | PCM 2 / 2.5 / 5；Opus 2.5 / 5 / 10 |
| 分片 | 1 / 2 / 3 / 6 片；单分片丢失；整帧丢失；乱序；重组超时 |
| 多流 | 2 条不同配置同时在线；同配置共享；拒绝路径 |
| 格式 | PCM 直通（多声道 f32/s16）；Opus 48k 归一（44.1k 采集）；>2ch 拒绝 |
| 容量 | 同一 `capacity_ms` 在 2 / 5 ms 下槽数不同但时间相同 |
| 度量 | pps、`swait`、lead p50/p99、und、PLC、missing/fill、账本分项 |
