# Aqua 低延迟音频架构提案（V3，供实施规划）

> 本文是对 master 原始架构、当前 reflect 分支实现及 `architecture_v2.md` 的评审结果，不代表已实施行为。
> master 上的设计文档是原设计基线；reflect 上的代码和测量是试验现状。实施时应明确记录取舍，不要把两者混为一套已完成事实。

## 1. 决策摘要

1. 保留自有 TCP 控制面，继续解决 gRPC/protobuf 在 GitHub Actions 上的构建磁盘成本问题。控制面不承载音频。
2. 把媒体面升级为**真正按标准映射的 RTP**：RFC 3550 RTP 头与解析、RFC 7587 Opus、RFC 3551 标准 PCM payload、明确的流描述；TCP 媒体用 RFC 4571 分帧。RTP 本身不规定连接协商，Aqua 的控制面仍需传递标准 RTP session description。
3. 保留 PCM / Opus 两种用户选择，但一次媒体会话只用一个 codec/profile。广播场景继续编码一次、多个接收端共享；按客户端各自选 codec 会要求多路编码/分发，属于另一种成本模型。
4. 将当前 `JitterBuffer` 拆成**包重排存储、播放时钟/决策、解码/PLC、样点修正**四个职责。不要复制一套带独立水位目标的第二个 jitter buffer。
5. Opus decoder 必须按播放顺序、由单一线程访问。缺包在播放 deadline 到达时调用 PLC。FEC 是可选的延迟换抗丢包策略；DTX 需要明确的信令和时间线行为，第一版不启用。
6. 低延迟 preset 的明确起点定为 PCM 2.5ms（120 samples @ 48 kHz）和 Opus 5ms（240 samples @ 48 kHz）；它们是默认候选值，仍须在 P0/P4 用目标设备和网络验证稳定性，不能表述为所有设备和网络的保证。
7. 把当前累计的诊断字段、长跑脚本、trace replay 和设备生命周期机制当作迁移资产。先定契约和验收，再按阶段迁移，不一次重写全部 runtime / frontend。

## 2. 现状审查

### 2.1 改动规模与分层

当前 `reflect` 相对 `origin/master` 有 39 个提交，约 140 个变更文件（约 +11.7k / -4.7k 行）。核心变化包括：

- 自有 TCP 控制协议替换 gRPC/protobuf，删除生成链和相关构建依赖；
- `StreamProfile`、PCM/Opus codec、RTP-shaped 数据头、TCP media、timeline marker；
- CaptureTimeline、QPC/设备位置、源静默状态；
- 延迟单位毫秒化、目标控制器、速率执行器/resampler、PLC 前置 concealment、splice 和 reanchor；
- 更完整的端到端分段诊断、长跑分析和实测脚本；
- C API / Android、CLI、桌面 GUI 的配置与诊断接线。

所以这是一次已经有大量实现和测量支撑的架构试验，不是只改了一点的工作区草稿。当前工作区另有未跟踪的 `.workbuddy/`，本文不涉及它。

### 2.2 已有坚实基础，建议保留

- **采集与播放的 push/pull 边界**：WASAPI capture 给出变长块、设备位置和 QPC；播放后端以设备 callback 索取样本。
- **设备生命周期**：CaptureManager / PlaybackManager 用 generation 区分旧流迟到事件，设备切换和 session 生命周期分开。
- **时间戳与序号分开**：CaptureTimeline 维护媒体 timestamp，AudioPacketizer 维护 sequence；源空洞可以使 timestamp 跳跃而不伪造丢包。
- **实时路径约束**：不在 audio callback 里做网络 I/O、锁等待或同步日志；dispatcher 在非 RT worker 编码与发送。
- **SPSC 队列和有界存储**：生产者/消费者所有权明确，计数器可对账。
- **控制面瘦身**：严格长度校验、版本化消息、上限和每请求应答适合小型 LAN 产品，也避免 gRPC 的构建负担。
- **实测与复现工具**：`scripts/e2e_latency.ps1`、长跑漂移分析和 jitter trace harness，比单纯调参更有价值。
- **同进程 codec 与 transport 选择**：服务端统一编码一次，客户端 transport 可选，广播开销可控。

### 2.3 当前主要架构债

1. **JitterBuffer 职责过载**：`jitter_buffer.cpp` 约 1,880 行，混合 sequence 槽存储、reorder、启动、目标水位、Fill/Drop、低侧 hold、缺包重复淡出、能量匹配、splice、reanchor、修正预算、诊断计数。策略变化需要触碰 RT 消费路径。
2. **Opus 的 decoder 时机不正确**：`ClientRuntime` 在网络收包回调立即 `decode(payload,F)`，然后将 PCM 放入 JB。Opus 状态不跟随播放顺序处理缺包，PLC 无从表达；包一旦解码，缓冲里只剩 PCM。
3. **固定 F 混合了三个概念**：设备 callback/block 大小、codec 输入 frame size、RTP packetization interval。V2 把 F 叫媒体量子是进步，但 API 仍将每包固定 PCM 帧数、codec frame、JB slot 绑定。
4. **时钟所有权没有完全收敛**：时间戳由 CaptureTimeline 推进，序号由 Packetizer 分配；两个对象通过回调同步变化。语义正确，但 CaptureClock 尚未成为唯一的“媒体单位分配者”。
5. **RTP 只有标准头形状，尚非通用互操作**：`NetworkFrame` 固定只生成 `0x80`（不支持 CSRC、extension、padding），只允许 M=0，PT=96/97/98 被硬编码；PCM 是内部字节序裸流；UDP heartbeat 还是自定义 5 字节消息。没有标准 payload description/SDP，也没有 RTCP。
6. **TCP RTP 分帧不是标准分帧**：当前 TCP media 第二条连接直接发送 RTP-shaped bytes；RFC 4571 定义了 RTP/RTCP over TCP 的长度分帧。第二条连接的选择是合理的，可保留并改用标准 framing。
7. **控制器的实验阶段与产品参数混在一起**：CLI/C API/GUI 暴露了不少 JB 内部调节参数。算法实验可保留，但普通用户界面应以少数明确的 latency/resilience preset 为主。
8. **播放设备实际缓冲仍有平台差异**：WASAPI 已尝试 IAudioClient3 最小共享周期；AAudio 请求 LOW_LATENCY 并记录 burst / xrun，但目前只设置 buffer capacity，没有调节实际 buffer size。
9. **测量名称容易被理解成完整跨机 E2E**：客户端 `age/e2e` 是到达后等待和端点延迟；服务端 `swait` 是帧入队时间到 dispatcher 取出帧、开始处理的时间，发生在编码和 socket send 之前。它衡量排队/pacing 等待，不是入队到线上发出的完整时间。两机时钟未同步，所以不能把二者直接相加并称为真实采集到扬声器延迟。
10. **Opus Profile 验证仍不完整**：普通 Opus encoder/decoder 只支持 mono/stereo，但当前 StreamProfile 的 Opus 合法性主要校验 48k、编码类型和帧长，没有把 channel count 限制为单/双声道。多声道需明确拒绝或实现 Opus multistream。
11. **RT callback 的 scratch 超界路径已修复，仍需防回归**：`ab248e9` 移除了 callback 内 `resize()`；超出预分配契约时记 overflow 并退回直通 pull。需用边界测试确保所有 callback 路径仍无分配，并评估 fallback 对音频质量/速率修正的影响。
12. **TCP media 队列的 in-flight/pending 所有权已修复，仍需防回归**：`ab248e9` 在开始异步写之前将帧从 pending deque 移出，由完成回调持有 in-flight frame；队列满只丢尚未开始写的 pending frame。旧实现确实会在溢出时移除 in-flight 队头，随后完成回调再跳过一个未发送 pending frame；但 in-flight frame 由回调的 shared ownership 保活，因此不能简单说成线上实际丢了两帧。更准确的缺陷是额外漏发一帧且 drop 计数归因错误。回归测试应校验线上发送序列和每类计数。
13. **媒体声道格式与客户端播放端点绑得太紧**：捕获端 mono profile 会直接要求回放端也打开 mono；本机 stereo shared endpoint 因此启动失败（`AUDCLNT_E_UNSUPPORTED_FORMAT`）。媒体格式保持协商值，在 Playout/Decoder 之后增加独立 `PlaybackFormatStage`，按 endpoint 格式做 channel map；不要让 JitterBuffer 或 RTP profile 依赖本地播放设备几何。首轮边界为同 rate/encoding 的 identity 与 mono→stereo；不做 SRC/sample conversion。WASAPI 的 endpoint mix profile 在启动前查询；候选路由必须完全匹配已配置 profile，不匹配的显式切换在停当前流前拒绝，自动 fallback 不启动不兼容候选。AAudio 暂时保持 session-format identity，因为当前设备管理器不提供 endpoint profile 查询。

## 3. 对 Architecture V2 的修改建议

### 3.1 保留的决策

- D1：自有 TCP 控制面，保持小协议、严格解码、硬上限和明确版本兼容策略。
- D2：Opus RTP 时钟 48k；如果 capture/playback 设备不是 48k，由显式 FormatStage 做 SRC，而不是 WASAPI 隐式转换。
- D5：用户配置按毫秒表达 packetization / playout 目标；存储内部允许用固定容量槽，但不要把 slot 当物理时间。
- D7–D9：清晰的 IP family / endpoint 推导，避免两套地址权威。应重新确认控制 TCP 与 RTP UDP 的端口/地址要求是否还适合目标部署。
- D12：一次运行/会话固定 codec，协商明确拒绝不支持的 profile，不静默降级。
- SPSC 和 CaptureTimeline 的设备时间戳、源状态与会话时间线分离。

### 3.2 建议重写或撤销的决策

- **D3 / PT=98 timeline marker**：保留现有 marker 作为 Aqua profile 的显式“源时间线静默/无真实采样”事件。PT=98 位于动态 payload type 范围，但必须在有版本的 `MediaDescription` 中声明其 Aqua 专用语义；它不是标准 Opus/PCM payload，也不能仅凭 PT 数值与第三方互通。CaptureBackend 仍只交真实样本，marker 属于时间线事件，不得合成 PCM。收到 marker 时，播放器必须按时间推进且输出静音，不记为网络丢包或触发网络惩罚；Opus decoder 如何跨 marker 推进（按时长 PLC 后丢弃输出，或长静默后 reset）需在实现前确定并覆盖测试。第三方互通 profile 可改用有效静音媒体或协商的标准 DTX 语义；不要在内部架构拆分时改变 wire format。
- **D6：只把单体 JB 拆成 SlotStore + Controller + Concealment 仍不够**：Opus 必须让压缩包进入 playout deadline 逻辑，并在有序播放时解码。核心边界应按 packet storage / playout / decoder / sample processing 拆，不只是重排现有 1,880 行。
- **D10：先别承诺“控制律唯一、ASRC 固定开启”**：保留 ASRC 作为可插拔 actuator；先以计数器证明两端时钟漂移和控制方向，再决定 rate actuator 默认值。当前环回 410ppm 是本机 playback/capture 时钟差估算，不代表所有双机链路。
- **D11：TCP media second connection + RFC4571 framing**，不要把媒体复用进控制连接。这样 TCP HOL 不会阻塞控制 keepalive；媒体连接队列必须有界，且慢客户端不可反压共享广播编码路径。
- **I7：profile 可固定 ptime，但 RTP 包不能永远假设固定 F 是 wire truth**。通过 Opus TOC/RTP timestamp 解释 packet duration；PCM duration 可从 payload bytes + signaling 几何获得。当前第一版可限制固定 ptime 来简化，但接口不能把“固定 F PCM slot”写死到 transport、decoder 和 JB 三层。
- **I11：codec 需提供更多描述**：不是“控制律只需 F 与 concealment quality”。至少有 codec clock rate、合法声道/packet duration、payload parser、最大 packet size、decoder behavior、PLC/FEC 能力、ptime/bitrate/signal 参数，以及 packet-to-samples 的映射。
- **S8 阶段**：应由“自定义 TCP 媒体 + caps 选 drop/hold”改成“RFC4571 RTP/TCP 分帧 + transport-specific late packet policy”。TCP 有序不等于不会过期；播放端应丢弃已错过 deadline 的陈旧包并恢复到当前媒体时间，不能等待队列追平。
- **V2 阶段表需重排**：S4/S5 的旧目标（JB 内部拆分、ASRC 开启）不可视为已经完成或完整验收。reflect 上很多实现已存在，但包级 playout/PLC/RTP 互操作尚未完成。

## 4. 建议的目标架构

```text
Server
┌────────────────────────────────────────────────────────────────────────────┐
│ Capture Backend (WASAPI implemented; other capture backends are future)    │
│ 真实 PCM block + device position + monotonic timestamp + state events     │
└───────────────┬────────────────────────────────────────────────────────────┘
                ▼
┌──────────────────────┐   ┌─────────────────────┐
│ FormatStage (optional)│ → │ CaptureClock        │
│ explicit SRC/channel │   │ timestamp + seq + SSRC│
└──────────────────────┘   └──────────┬──────────┘
                                      ▼
                           ┌─────────────────────┐
                           │ Packetizer          │  fixed/configured ptime
                           └──────────┬──────────┘
                                      ▼
                           bounded PCM frame queue (SPSC)
                                      ▼
                           codec encoder worker (one encode per shared stream)
                                      ▼
                           RTP packetizer / RTCP sender
                                      ▼
                     UDP RTP/RTCP or TCP RFC4571 connection

Client
UDP/TCP transport → RTP parser + session/PT validator → owned bounded RTP packet store
                                               │                 ▲
                                               │                 │ RTCP reports
                                               ▼                 │
                             Playout Clock + Deadline Controller
                                               ▼
                               ordered Decoder / PLC / optional FEC
                                               ▼
                         sample-rate/clock correction (optional)
                                               ▼
                         PlaybackFormatStage (endpoint rate/channels/format)
                                               ▼
                          WASAPI IAudioClient3 / Android AAudio callback
```

### 4.1 领域对象和模块契约

| 模块 | 输入 / 输出 | 应做 | 不应做 |
|---|---|---|---|
| CaptureBackend | OS callback → `CaptureEvent` | 交付真实 PCM、设备 sample position、QPC/steady time、error/state generation | 不 packetize、编码、补 PLC、选网络策略 |
| FormatStage | device PCM → session PCM | 只做明确配置的 SRC / channel map / sample conversion，报 group delay | 不偷偷依赖系统 SRC；无转换时 identity |
| CaptureClock | capture events → timed audio spans | 唯一分配 RTP timestamp 与 extended sequence；处理真实 gap、设备重启 epoch、rounding remainder | 不持有 socket、不做 latency policy |
| Packetizer | timed PCM spans → codec input packet | 按 `ptime` 切片，复制/引用生命周期可证明；不引入等待超过形成一个 packet 的时间 | 不分配时间戳/序号、不处理网络 |
| Codec | PCM packet ↔ encoded packet / decoded samples | 提供 packet duration/geometry、encode/decode、PLC/FEC 能力和 bounded storage contract | 不持有 socket/packet buffer/playout clock |
| RTP packetizer/parser | media packet ↔ standards-compliant RTP | PT map、seq/timestamp/SSRC、CSRC/extension/padding、长度/格式校验 | 不做设备格式转换或 jitter target 决策 |
| Transport | RTP/RTCP packet ↔ bytes | UDP datagram 或 TCP RFC4571，限制接收/发送积压，统计队列年龄 | 不解析 codec 内容；TCP 状态不泄漏到 codec |
| PacketStore | RTP packet + arrival metadata | 有界乱序窗口、重复/迟到/窗口溢出识别、固定内存所有权 | 不解码、不 conceal、不决定用户 target |
| PlayoutController | timestamp/arrival/jitter + device pull | 选启动 prefill 和 target delay (ms)，给出 packet deadline；transport policy 可注入 | 不操作 codec 状态，不直接改样点 |
| Decoder / PLC | next due packet or missing interval | 严格顺序调用 decoder；丢失时产出恰当时长 PLC；FEC 只在策略允许时尝试 | 不访问网络；不因等包阻塞 audio callback |
| ClockActuator | PCM + ppm/rate | 仅吸收真实 capture/render clock drift；无漂移时 unity | 不作为 jitter absorption 的第二个 feedback loop |
| PlaybackFormatStage | session PCM → endpoint PCM | 首轮只支持同 rate/encoding 的 identity 与 mono→stereo；预分配、每次 pull 内映射，无独立排队 | 不修改 RTP/session format，不改变 Playout/JB 时钟；其余格式组合明确拒绝 |
| PlaybackBackend | requested output span ← callback | 给出 callback size、actual buffer size、engine period、xrun/callback cost | 不做网络 buffer 管理或控制器调参 |

一个 `RtpMediaPacket` 的建议语义：`extended_sequence`, `timestamp32`, `ssrc`, `payload_type`, `arrival_monotonic`, `payload_length`, 固定上限 owned payload bytes；payload bytes 不在异步回调返回后指向 socket 临时 buffer。解码后的 `PcmSpan` 语义包含 sample rate、channels、format、sample count 和媒体起始时间。

### 4.2 Buffer 规则

- **唯一可调的 jitter window** 在压缩/媒体包域，以 ms 表示；按 packet duration 映射到固定容量槽。当前 PCM+Opus 共用 PCM slot 数据结构的思路应替换为 codec packet buffer。
- PacketStore 只存网络 packet，不缓存另一份目标播放时间。调度器目标对应 PacketStore 里预计等待的媒体时间。
- 如果 decoder 在 playback callback 内运行，则不需要额外 PCM ring；callback 请求多少样点，就从 playout 路径及时生成多少样点。
- 如果 decoder 放到非 RT worker，则 `DecodedAudioQueue` 是线程交接，不是第二个 jitter buffer：容量建议先按 1–2 个设备 burst 起步，消费时钟唯一来自设备；其占用进入延迟诊断，队列满时有确定的过期策略。
- 所有队列都必须报 `depth_ms`, `high_water_ms`, `oldest_item_age_ms`, `drops`, `late_drops`, `producer/consumer overrun`。稳定积压不能被“容错”参数隐藏。

## 5. RTP 标准化方案

### 5.1 数据面

- RTP 固定头已按大端写出，但 parser 需按 RFC 3550 解析 V/P/X/CC、M/PT、sequence、timestamp、SSRC、CSRC list、header extension、padding；不能只认 12-byte header 或 `0x80`。
- PT 96–127 是动态映射，不是自动互通。由 versioned control `MediaDescription` 或可选 SDP 描述 PT → codec / clock rate / channels / fmtp / ptime。Opus 使用 RFC 7587，RTP clock rate 恒 48000；接收端去重后按序交给 decoder。
- PCM 的标准互通 profile 采用 RFC 3551 L16 signed PCM，payload 按 network byte order。WASAPI 内部 F32 转 L16 会量化到 16-bit 并增加格式转换/字节序处理，但每声道带宽减半；若需保真优先，可再评估 L24。当前 F32LE 或任意 PCM passthrough 可作为明确标识的 Aqua 私有 profile，不能宣称标准 PCM RTP 兼容。内部 capture format 与 wire PCM format 解耦。
- Opus 先限定一/二声道、固定 ptime（首选 5ms=240 samples，10ms=480 作为稳定 preset）；要支持超过两声道就实现 Opus multistream 和明确 channel mapping。固定 ptime 是产品限制，不代表 RTP 格式本身只能固定时长。
- SSRC 每个发送 stream 随机且稳定到 stream 结束。RTP sequence 每发一个 RTP packet 加一；timestamp 表示该 packet 第一个 sample 的 RTP clock 时刻，二者绝不互相推导。
- PT=98 marker 保留为 Aqua 专用、显式协商的时间线事件，不属于通用 RTP 音频 payload。第三方互通 profile 不发送该私有 marker，改用标准音频 payload/有效静音表示。DTX 若以后开启，必须协商并接受“没发包不能区分 DTX 与丢包”的事实；诊断可用控制面或 RTCP，不能假装 RTP packet 有独立来源 kind。

### 5.2 RTCP 与 session signaling

- RTCP 不进入低延迟媒体路径，也不阻塞内部拆分/PLC。内部 profile 第一阶段继续用现有控制面 heartbeat/接收端统计；不得称为 RTCP。若 P5 的目标是完整 RTP session 互通，则在该里程碑实现 RTCP SR/RR、SDES CNAME、BYE 等最小子集；复杂拥塞控制另行评估。
- UDP RTP/RTCP 可在同一或相邻端口部署；若使用 mux，按标准区分 RTP/RTCP，需做碰撞规则测试。媒体 endpoint/端口由现有控制面下发。
- Aqua TCP 控制信令继续自有协议即可；增加明确版本、payload mapping、ptime、transport/framing、codec fmtp。若希望第三方工具互通，可选择传 SDP 字符串/标准属性子集；不用因此引入 gRPC。
- TCP media 继续第二条连接，采用 RFC 4571 长度分帧 RTP/RTCP。写队列保持 bounded；已交给 TCP kernel 的数据无法撤回，所以慢客户端必须被判迟到并允许重连/重新预滚，不能让它反压其他客户端。

## 6. Codec 与 concealment 策略

### Opus

- `OpusDecoder` 是有状态的，同一个实例只能由一个线程按媒体顺序访问。UDP receive 线程只校验和存压缩 payload；不能立即解码后假设到达顺序就是播放顺序。
- 默认 PLC：在 playout deadline 缺包时用 null/zero-length decode 产生一个准确缺失时长。PLC 不需要等待下一包，但仍要求 decoder 线程序列化。
- 默认 FEC 关闭。若启用，profile 配置 expected packet loss、encoder FEC；接收端仅在下一包已到且 playout 目标允许多等时解前一包 FEC。弱网 preset 接受对应的额外延迟，LAN low-latency preset 不启用。
- 默认 DTX 关闭。静默压带宽应作为独立能力和不丢失时间线语义的设计，不等价于“空 payload RTP 包”。
- `OPUS_APPLICATION_AUDIO` 对音乐/通用播放合适；不要强制 signal=MUSIC 覆盖语音内容。首版用 AUTO，或提供 music/voice 场景选择；对语音应用再评估 VOIP。
- 查询实际 lookahead 并记入 codec delay 诊断，不使用固定常数。记录 encode/decode CPU p50/p99/max 与 callback budget。

### PCM

- PCM 作为 passthrough 仍是无损、低 codec delay 的选项，但必须明确 wire PCM representation。标准 L16 的 network endian 转换属于打包/格式边界；用户看到的“PCM”无需承诺 capture 字节零拷贝。
- 首轮仅保证当前实现确实能处理的声道数/format组合。高声道和 F32 先作为私有 profile 或以后扩展，防止“可协商但设备/标准无法播放”。

## 7. 低延迟优化策略

### 7.1 优先级从已测结果出发

现有 `architecture_v2.md` 的新测量比早期段落更有用；下列都是 V2 记录的历史样本，不能替代当前分支 HEAD 的 P0 基线：

- Opus F=480/10ms 改为 F=240/5ms，记录的 target 从约 40ms 降至 25ms，客户端 `e2e` 从约 55.4ms 降至 42.6ms；
- PCM F=120/2.5ms 的客户端 `e2e` 记录约 36.5ms，较 F=175/3.65ms 约 43.4ms 更低；
- UDP Opus 10 分钟欠载率低，但 lead/age 有约 7ms 的缓慢上爬；PCM 长跑近零斜率；
- 发送端 pacing 曾从 Opus 40ms 入队等待降到约 4.6ms，说明 server backlog 是一度的主因。

这里的客户端 `e2e` 是**客户端到达→端点出声估算**，不含跨机网络时间；数据来自本机环回/测试设备，不是 Wi-Fi/跨机保证。Packet interval 是已验证的重要旋钮，但需要与设备 callback 和平均 CPU 一起比较。

### 7.2 Capture 和发送

- 保留 WASAPI IAudioClient3 共享模式最小合法周期、MMCSS 和 callback cost 观测；设备/驱动支持范围不同，启动日志应报告请求周期与实际周期。
- capture 回调保持有界：时间戳读取、FormatStage（如必须）、预分配 packetization copy、SPSC enqueue。编码与 socket 写在 worker，不在 capture RT 线程执行。
- Packetizer 的形成延迟以 packet 的最后样本到齐为下界；不要因为等“完整 10ms capture block”额外再等一次完整 packet。对每包记录首/末样本 capture 时间、包完成时间、enqueue/send 时间和采集块大小分布。ptime 与 capture block 不整除会形成跨块等待，但其上界取决于实际块序列/相位，不能仅凭名义 B 推成固定公式。先测真实麦克风路径；只有证明对尾延迟有显著贡献时才尝试调整 ptime 或对齐块边界，因为驱动回调大小可变且设备周期约束不同。比较“当前 packet 完成即发”与“按媒体时间 pacing”两种策略，pacing 不得把已完整可发的包人为留在队列一个 packet interval。
- Server per-stream queue 设目标容量和最大 age，超时/过期时丢旧音频并计数；fan-out 中每个 TCP client 有单独 bounded queue，慢 client 不影响 UDP 或别的 client。
- RTP packet/payload 编码目前非 RT，先不做 allocator 微优化；若 profiler 显示压力，再用固定池替代每包 vector/shared_ptr 分配。

### 7.3 Playout 和漂移

- Playback callback 是唯一播放节拍，不允许 network queue 决定何时调用设备。
- Prefill/target 起始值从当前低延迟配置测量推导；调目标看抖动尾部、late/underrun 与声音质量，不追求“buffer occupancy 越小越好”。用户可选 `Low latency` / `Balanced` / `Loss tolerant`，避免暴露十余个控制器常量。
- Normal jitter 通过 target 和有限 packet reorder 吸收；短时缺包到期后立即 conceal/PLC；大缺口 reanchor；不要在稳态频繁整包 fill/drop。
- Clock drift 单独测量/修正。先比较累计 capture samples、playback samples、播放设备 clock position，窗口对齐；仅当有持续 skew 证据时启用轻量 ASRC。要避免 RateActuator、TargetController、JitterEstimator 三个环试图纠正同一误差。
- 若使用 ASRC，目标输入输出保持 sample position 连续；所有 fill/drop/reanchor 都计数，不允许 concealment 改写媒体 timestamp。

### 7.4 Playback backend

- Windows 继续先使用 WASAPI shared + IAudioClient3 可用的最低引擎周期；以实际引擎周期、padding、GetStreamLatency、callback cost 为观测。需要 bit-exact 或特定设备时才评估 exclusive 模式；不要把 exclusive 当默认。
- Android AAudio：LOW_LATENCY 成功后读 frames-per-burst 和当前 buffer size；测量期间逐步尝试 burst 的小整数倍（例如从 2–3 bursts 开始），根据 xrun 自适应上调；实际 size 与 xrun 一起记录。容量上限不等于运行时目标 buffer size。
- 两平台都要记录回调请求帧数分布、实际 buffer size、xrun/overrun、callback p99/max 时间。驱动安全优先级由后端负责，buffer target 不应由 JB 读取平台专用细节后自行猜。

## 8. 配置和产品边界

### 8.1 用户层

- Server 启动选择 `pcm` 或 `opus`；每个 session 明确传送解析后的 profile。广播服务的一次运行统一 codec，不能一个客户端悄悄改成另一种。
- PCM profile 首版建议 `L16`。Opus profile 首版建议 mono/stereo、48000 RTP clock、5ms/10ms ptime 可选。
- Client 选择 media transport（UDP 默认；TCP 可靠但对迟到包有 HOL 风险）与 latency preset。
- DTX/FEC、packetization 的高级选项可藏在 advanced/experimental 设置；普通用户不需要手工填写 target controller 的内部参数。

### 8.2 内部 API / Android / GUI

- 保持 Core 的 server/client 拆库，不让 UI 依赖 packet buffer 或 Opus C structs。
- C API 保持 append-only/版本化策略；profile choice、latency preset、transport enum 在 C 边界显式转换，诊断 ABI 使用稳定字段。不要因内部类拆分重做 JNI 全链路。
- CLI parser、桌面 GUI settings、Android settings 共享同一组公开配置概念；默认值/验证只能有一个权威来源。
- 内部 trace / codec 设置留给 Core tests / diagnostic run，不要把实验旋钮全部发布成产品 CLI。

## 9. 实施阶段与停止条件

每阶段单独完成实现、边界测试、Debug build/CTest、Release build、文档更新；阶段之间保持可回滚。不要并行改 UI、wire protocol 和 playout 行为。内部媒体模型可先采用 RTP 字段语义，但在性能 refactor 完成并建立可比结果前，不改变线上封包格式。

### P0 — 固定设计基线和指标

- 确认 master 是原设计文档/旧代码基线，reflect 是试验现状；V2 中逐项标记历史数据、当前代码事实和待实现目标。早期约 60/100ms、修前 40ms server pacing 不代表当前值；修后约 4.6ms 也只是历史观测，不能替代当前 HEAD 复测。
- 在当前分支 HEAD 重跑 PCM/Opus、UDP/TCP、packet interval、device period 矩阵；保存原始日志和 commit/profile/设备/网络元数据。分开列 server queue wait、客户端 arrival-to-play、endpoint buffer、capture block age。两机未同步时钟的 steady_clock 指标不可相加。
- 麦克风吞吐量用至少 60 秒窗口交叉核对累计交付帧数/steady elapsed、单调 `device_position` 增量/QPC 增量，并记录 `DATA_DISCONTINUITY`。此前短采样约为 47.8–48.2k frames/s，不支持“45.5k / 5.3% 欠速”结论；新的 64.46s 有效 epoch 交叉核对已明确关闭这项疑问（见下）。不要以某个短窗口的 callback rate × 名义包长代替帧率证据。
- 保留 `ab248e9` 两项修复并增加确定性回归覆盖：RT callback scratch 超界无分配及 fallback 计数；TCP 在途帧/pending 分离、队列溢出实际发送序列和 drop accounting。
- 在 P0 测 Opus encode/decode 的 p50/p99/max 与目标设备 callback budget，尤其测 decoder 最坏时是否适合 callback；用离线 benchmark 或低扰动采样，不能为了直方图在 RT 路径加锁/分配。
- 建立真实单机 electrical/acoustic loopback：播放已知 chirp/transient，经物理输出到输入（或独立 USB loopback），在同一采集时钟上记录返回信号，以互相关测总延迟；标注设备/路径。普通软件 loopback 若不包含物理输出端点，不能冒充完整端到端值。
- Exit: 当前 HEAD 有可复现 baseline 表、CPU/设备数据和每段 latency 预算；P0 不改 wire format 或播放行为。

**P0 麦克风时钟核对（2026-11-09，本机 WASAPI input，Windows x64 Debug）**

以 `cmake --build --preset windows-x64-debug --target aqua_server_cli --parallel 8` 构建后，运行
`scripts/capture_clock.ps1 -Seconds 65 -Tag default-input-qpc-valid`。本机默认输入是
`麦克风 (5- lifeme Hi-Fi Audio 3)`，1ch/48kHz/F32，WASAPI endpoint buffer 738 帧；日志为
`temp/capture-clock/20261109-183100-default-input-qpc-valid.log`。同一 `capgen=1`、`posepoch=2`
有效 epoch 跨 64.4647624s，`pos_invalid=0`：`Δdevice_position=3,094,224`，`Δposfr=3,094,224`
（差为 0），`ΔQPC=64.4647624s`，对应约 **47,998.688 frames/s（−27.34 ppm vs 48k）**。
steady-clock 帧游标给出 48,002.057 frames/s；诊断行 `captured_frames` 差分给出 47,996.276
frames/s。快照字段为独立原子读，首末边界有一个 packet 量级的不确定性，但所有结果都在
48k 附近，设备位置增量与捕获帧游标完全一致；此前按回调次数推导的 45,467 frames/s / 5.3%
欠速不是实际采集吞吐。测量期间 `disc_ev=1` 是启动时边界，此后 epoch 稳定；未跨边界计算速率。

**P0 基线矩阵（commit `0f2e023`，本机环回，Debug，各 25s，`scripts/p0_matrix.ps1`）**

吞吐一律用**累计计数器差分 / 实际经过时间**。下表延迟仪表跳过前 5 个诊断快照后，对剩余约 17 个窗口的每窗口值取均值；快照间隔约 1.24s。每个窗口的 `swait` mean/p99/max 是该窗口内逐帧 enqueue→dispatcher dequeue/start 统计（尚未编码、未执行 socket send）。`backlog_ms` 则是快照时刻的 `queue.depth_slots × packet_interval`；depth 是瞬时未完成消费的槽数，可能包含 dispatcher 正在处理的那一帧，不是 oldest packet age 或队列驻留时间分布。

| 组合 | 采集 帧/s | 拉出 帧/s | 包/s | swait (ms) | sampled backlog (ms) | play_age | arr2spk | lead 槽 | 欠载 |
|---|---|---|---|---|---|---|---|---|---|
| pcm-udp-默认(175) | 47,906 | 47,841 | 273.6 | 3.6 | 4.1 | 30.6 | **45.9** | 7.3 | 2 |
| pcm-udp-f120 | 47,994 | 48,028 | 399.8 | 13.0 | 14.3 | 23.9 | **39.3** | 7.7 | 1 |
| pcm-tcp-默认(175) | 47,996 | 48,066 | 274.2 | 10.6 | 8.6 | 20.9 | **36.3** | 5.3 | 1 |
| pcm-tcp-f120 | 47,994 | 47,846 | 399.9 | 11.1 | 11.2 | 18.5 | **33.9** | 7.1 | 2 |
| opus-udp-f480 | 47,994 | 48,006 | 100.0 | 5.9 | 6.5 | 33.3 | **48.6** | 3.1 | 0 |
| opus-udp-f240 | 48,004 | 47,920 | 199.9 | 5.3 | 5.6 | 23.9 | **39.2** | 4.1 | 7 |
| opus-tcp-f480 | 48,009 | 48,004 | 100.0 | 5.0 | 5.3 | 39.1 | **54.5** | 4.1 | 0 |
| opus-tcp-f240 | 47,996 | 48,043 | 199.9 | 9.0 | 10.0 | 23.6 | **39.0** | 4.7 | 0 |

判读：

1. **八组的采集与拉出都在 48k ±0.2%**，没有任何组合出现"入不敷出"。这条同时把
   "5.3% 欠速"彻底关掉，也说明执行器在环回上确实无事可做。
2. **小包稳定地降 arr2spk**：PCM 45.9→39.3（UDP）、36.3→33.9（TCP）；Opus 48.6→39.2（UDP）、
   54.5→39.0（TCP）。降低来自结构下限，而不是把 playout 时钟调快。
3. **PCM/UDP 小包这一组出现更高的服务端 enqueue→dequeue 等待，但因果未定**：均值从
   3.57ms 升到 12.95ms；PCM/TCP 只从 10.55ms 升到 11.09ms，Opus/UDP 从 5.91ms 降到
   5.33ms，Opus/TCP 从 4.98ms 升到 9.03ms。因此不能据此断言是 `MAX_CATCHUP_SENDS`
   导致小包 swait 上升。该常量并非“每次调用最多发 2 包”：代码将其乘以 packet interval，
   用作正常 pacing schedule debt 的时间钳位/重锚阈值；高水位追赶则按 `interval / 3`
   逐包加速。它允许的绝对 schedule debt 随 ptime 变化，可能影响行为，但本次矩阵未记录
   schedule lateness、重锚原因或追赶 episode 时长，无法确认其贡献。
4. **P0 阈值诊断值有误**：这次日志的 `cu_depth/cu_low` 来自编译期默认常量 8/2，
   而不是 `ServerRuntime` 按 20ms/6ms 水位和实际 ptime 换算出的生效值。按本次 profile，
   PCM F175 为 6/1，PCM F120 为 8/2，Opus F480 为 2/0，Opus F240 为 4/1。故旧日志
   的 `catchup_on`（约 1.24 秒快照时的瞬时状态）不能配合错误的 8/2 解读；
   `catchup` 是该窗口内追赶发送的包数，不是 episode 次数或持续时间。
5. 要区分 capture burst 与 dispatcher 调度欠账，还需逐包 enqueue→dequeue age、enqueue 时
   queue depth、实际 `next_send` lateness/reanchor 次数、catchup 进入/退出和持续时长；
   再结合已有的 encode timing，才能评估是否有编码/worker 执行成本。当前 `backlog_ms` 是
   快照时队列深度折算值，不是包年龄分布。
6. **Opus f240 在 UDP 上出现 7 次欠载/25s**（f480 为 0）。240 帧的包在 5ms 边界上更密，
   环回上偶发抖动就会顶到水位下限；这需要在目标设备上确认是否可接受，或配合稍高的
   min_target。
7. Opus-TCP 的 arr2spk 比 UDP 高约 6–15ms（f480 尤其明显：54.5 vs 48.6），与 TCP 媒体
   通道的缓冲行为一致，符合"TCP 是可靠性选项、不是低延迟保证"的定位。

**P0 补充矩阵：PCM F120/F175 pacing 归因（2026-11-09，本机 tone loopback，Windows x64 Debug）**

为核对小包 `swait` 上升是否来自 `DISPATCH_PACING_MAX_CATCHUP_SENDS` 或毫秒水位迟滞，使用
`scripts/pacing_matrix.ps1 -Seconds 25 -SkipStartupSec 5 -Tag pcm-watermark-ab2`，交替跑
PCM F120/F175 × UDP/TCP 各 3 次。12/12 轮成功；每轮 25s，丢弃前 5 条诊断行后剩 17 个窗口，
首末时间戳跨度 19.8–19.9s。原始日志在
`temp/e2e/server-20261109-190427-pcm-watermark-ab2-*.log` 和对应 client 日志，汇总 CSV 为
`temp/e2e/pacing-matrix-20261109-190427-pcm-watermark-ab2.csv`。窗口指标为快照后 17 个样本的
均值（swait p99 是每窗口 p99 再取均值）；最大值保留单窗口峰值。有效 runtime 水位为 F120 8/2、
F175 6/1 slots，分别约 20/5ms 与 21.9/3.65ms。

| 轮次 | 组合 / 水位 | swait mean / window-p99 mean / max (ms) | enq-before mean / p50 / p99 (slots) | dequeue-start mean / p50 / p99 (slots) | catchup sends / entries / reanchors / debt clamps |
|---|---|---:|---:|---:|---:|
| 01 | UDP F120 8/2 | 9.00 / 15.74 / **115.62** | 3.1 / 3.0 / 6.4 | 4.1 / 4.0 / 7.3 | 83 / 1 / 1 / 0 |
| 02 | UDP F175 6/1 | 14.36 / 21.56 / **103.83** | 3.5 / 3.1 / 5.4 | 4.4 / 4.1 / 6.4 | 68 / 2 / 2 / 0 |
| 03 | TCP F120 8/2 | 11.52 / 22.50 / **112.88** | 4.1 / 4.0 / 9.1 | 5.1 / 5.0 / 10.1 | 1,985 / 305 / 305 / 0 |
| 04 | TCP F175 6/1 | 10.35 / 17.91 / 34.60 | 2.4 / 2.1 / 5.1 | 3.4 / 3.1 / 6.1 | 1,015 / 152 / 152 / 0 |
| 05 | TCP F175 6/1 | 10.27 / 17.91 / 23.33 | 2.4 / 2.1 / 5.0 | 3.4 / 3.1 / 6.0 | 1,013 / 150 / 150 / 0 |
| 06 | TCP F120 8/2 | 11.03 / 18.44 / 28.80 | 4.0 / 4.0 / 7.1 | 4.9 / 5.0 / 8.1 | 1,896 / 301 / 301 / 1 |
| 07 | UDP F175 6/1 | 7.41 / 10.97 / 11.71 | 1.5 / 1.6 / 2.7 | 2.5 / 2.6 / 3.6 | 0 / 0 / 0 / 0 |
| 08 | UDP F120 8/2 | 10.08 / 13.74 / 14.39 | 3.5 / 3.5 / 5.0 | 4.5 / 4.5 / 6.0 | 0 / 0 / 0 / 0 |
| 09 | UDP F120 8/2 | 11.48 / 15.27 / 15.66 | 4.1 / 4.0 / 5.8 | 5.1 / 5.0 / 6.7 | 0 / 0 / 0 / 0 |
| 10 | UDP F175 6/1 | 8.31 / 11.56 / 12.52 | 1.8 / 2.0 / 3.0 | 2.8 / 3.0 / 4.0 | 0 / 0 / 0 / 0 |
| 11 | TCP F175 6/1 | 10.58 / 17.97 / 20.86 | 2.4 / 2.2 / 5.0 | 3.4 / 3.1 / 6.0 | 964 / 151 / 151 / 0 |
| 12 | TCP F120 8/2 | 11.01 / 18.27 / 20.37 | 3.9 / 4.0 / 7.0 | 4.9 / 5.0 / 8.0 | 1,772 / 287 / 287 / 0 |

边界说明：`enq-before` 是被接纳 push 前读取的 producer queue depth；对应的 `enq-after` 均值为
before+1（consumer 可能立即消费，因此不能用单次 after 值推驻留时间）。`dequeue-start` 在消费回调
入口读取 `head-tail`，包含当前待处理帧，是剩余 backlog 样本，不是 oldest packet age。`catchup`
列是窗口内 active catch-up 发送包数 / active episode 进入数；`reanchor` 含 catch-up 退出时重锚；
`debt-clamp` 是正常绝对时刻表的欠账钳位。swait 定义为 enqueue→dispatcher dequeue/start，发生在
encode 与 socket send 之前。

**结论：目前没有证据把小包 swait 上升归因于 `MAX_CATCHUP_SENDS` 或水位迟滞，不能据此调参。**
窗口水位换算后的 high/low 时间区间接近；F120 dequeue depth 大约多 1–2 槽，但单包时间为 2.5ms，
而 F175 为 3.646ms，按时间换算后剩余队列量相近。稳态后两轮 UDP 中 F120 swait 为 10.08/11.48ms，
F175 为 7.41/8.31ms；TCP 后两轮分别约 11.0ms 和 10.3–10.6ms，差异小于首轮间波动。UDP 第 1/2
轮的 103–116ms 峰值是异常首轮样本，已保留供审计，但不代表稳态。TCP 追赶发送/重锚显著多于 UDP，
F120 也多于 F175；然而 debt clamp 总共仅 1 次（TCP F120 第 2 轮），因此常规 schedule debt clamp
不是这些窗口里的主要解释。统计仍不能把 burst geometry、dispatcher 调度成本和 catch-up threshold
的因果贡献分离；336 帧/48kHz 的 capture callback 约 7ms，一次会形成约 2.8 个 F120 包或 1.92 个
F175 包，capture burst 是应继续观测的候选因素。后续若要判定因果，应在同一窗口增加 enqueue
interarrival/burst 统计、dispatcher dequeue→send 完成耗时及 catch-up active 总时长；这批数据本身
只说明剩余 backlog 与 swait 同向变化，不证明两者的直接因果关系。

**P0 首批数据（2026-11，`2019c47` 计时插桩，本机环回 UDP，各 20s，Debug 构建）**

| codec | F | 编码 mean / p99 / max (µs) | 解码 mean / p99 / max (µs) |
|---|---|---|---|
| PCM | 175 | 0 / 0 / 0（passthrough） | 0 / 0 / 0 |
| Opus | 480（10ms） | 190.6 / 267.4 / **316.8** | 67.8 / 113.3 / **143.8** |
| Opus | 240（5ms） | 118.6 / 187.0 / **244.6** | 41.5 / 78.7 / **130.2** |

判读（Debug，Release 只会更快）：

- **解码最坏 144µs**，而设备周期约 3.6–7ms → 占预算 2–4%。**结论：Opus 解码可以留在
  playback callback 内，P3/P4 不需要 decoder worker 与 handoff ring**（仍应在 Release
  下复测一次，并把 5ms/2.5ms 包长的最坏值一并记录）。
- **编码最坏 317µs**，相对 3.65–10ms 的包间隔是 3–9% → 编码留在 dispatcher worker 即可，
  即使内联也不至于挤爆采集回调。
- PCM passthrough 的编解码开销为 0，这是 PCM 在极低延迟下仍有一席之地的原因。

测量方法：`CodecTiming`（4µs 桶、128 格的无锁直方图，RT 线程只做加法与分桶），
服务端 `dsp{enc_us,enc_p99_us,enc_max_us}`，客户端 `jb{dec_us,dec_p99_us,dec_max_us}`。
`CodecTimingTest.PercentilesAndReset` 钉住分位数与"读后清零"的契约。


### P1 — 内部 PacketStore / Playout 边界（线上格式保持不变）

- **按 codec 分阶段迁移，不能把“PCM 行为保持”外推到 Opus。** 当前 PCM decoder 是 passthrough，Opus decoder 却在接收线程按到达顺序解码；把压缩 Opus 包改成 playout 顺序解码会改变乱序/丢包时的 decoder state。P1a 先迁 PCM identity；Opus 暂时留在显式 `LegacyOpusIngressAdapter`（arrival-order decode → 旧 PCM playout storage），并记录它不提供 ordered decode/PLC。P1b/P3 再独立迁移 Opus compressed payload、按 playout 顺序解码与 PLC。不得在 P1 文案中宣称 Opus 已保持行为不变或已完成 ordered decoder。
- 不要并行叠加两个完整持时窗口。PacketStore 替换现有 JitterBuffer 的槽存储，容量沿用当前 resolved `capacity_slots`；迁移期可保留 JitterBuffer facade/旧 playout policy，但底层只保留一个有界窗口。不得另建可积累媒体延迟的 PCM ring；callback pull 继续是唯一播放时钟。
- PacketStore 输入应接收 wire metadata（raw seq16、raw RTP timestamp32、SSRC、PT、arrival time、payload span），在固定预分配槽中**复制拥有 payload**，不保留 UDP receive span 或 TCP 可复用 frame buffer 的借用引用。返回明确结果：accepted、duplicate/slot conflict、late、out-of-window/reanchor candidate、invalid/oversize；先对齐现有 JitterBuffer 的 late、slot-busy、far-ahead sanity/reanchor 与 deadline-high-drop 语义，再逐项改变策略。容量沿用当前配置与窗口，不能在旧 JB 旁再加一份。
- 序号扩展最终应在公共 ingress/store 边界统一：UDP 当前扩展 16-bit seq（以最大已见值为基准，支持乱序）；临时过渡修复 P1.2a 已在 TCP reader 做同样的 max-seen 扩展，但所有权尚未移入统一 ingress。扩展器只负责顺序；绝不以 `seq × F` 推断媒体时间。保留 raw timestamp32，在需要差分处用 wrap-aware 算术；timestamp 跳变/源静默与网络缺包分别表达。
- PT=98 必须保留为带 seq/timestamp 的零 payload timeline marker。当前 runtime 把它折叠成 F 帧静音 PCM，再进入 JB；新边界应保留 marker kind，按时输出静音并推进 playout，但不计为丢包/PLC。PCM 与 Opus 的普通 packet payload 则拥有其编码字节或由兼容 adapter 转换后的 PCM；不得把 marker 当空洞。
- PlayoutController 在设备 callback 的 pull 上推进唯一 playhead，承担启动/目标深度、按 deadline 取包、缺包结果与当前播放窗口语义。target 的估计仍由接收观测侧计算并通过明确接口更新；P1 先把当前 JB 的 HOLD/FILL/DROP、reanchor、重复/淡出 concealment、sample splice 等旧行为包在兼容 facade 中，不顺带重写策略。RateActuator/StreamResampler 和 PlaybackFormatStage 继续留在现有 callback 链位置。
- 最小 API 草案：`push(PacketView) -> StoreResult`（同步复制 borrowed payload，固定内存）；`pull(expected_ext_seq, output/deadline) -> {packet|marker|missing, metadata}`（非阻塞、无等待）。存储结果应可区分重复/迟到/容量冲突/无效包；真实包、marker、missing 是不同 playout outcome。PCM P1a 可把 identity bytes 从 PacketStore 直接送进当前 playout facade，不引入 decoder worker/ring。
- **统计口径分层。** `UdpClient::audio_frames_accepted` 是协议/身份门通过并交付 callback 的网络帧数，不代表 decoder 成功或 JB 入槽；TCP 当前有 `frames_received`，但缺同等的 runtime ingress 计数。`JitterEstimator` 统计观察到的网络序号/时间戳（即使后续 JB 拒绝），而 `JitterBuffer` 的 `push_accepted/rejected_*` 与 `source_frames_pushed/consumed` 统计存储/播放头。迁移时保持分母名称和边界，新增 PacketStore 结果计数；packet-domain 对账应覆盖 malformed/identity rejection + store accepted/rejected，而不是把 estimator 的 packet count 当存储成功数。音频样本账按 packet kind 分开：accepted PCM/decoded packet 每包 F 样本，marker 每包 F 个源时间线样本但输出静音，missing/conceal 是播放生成样本；reanchor/skip/flush 的丢弃原因需单列。
- **不变量与验收。** 固定 trace 需覆盖 UDP/TCP raw seq wrap（65535→0）、timestamp wrap（`0xffffffff`→0）、乱序、重复、迟到、超窗口、marker、源静默 timestamp 跳变和缺包；证明 PacketStore 拥有 payload（接收缓冲覆写后内容不变），同一 UDP/TCP packet trace 得到相同扩展序号与分类。PCM identity 切换前后对齐播放样本 hash、首播/目标/lead、conceal/reanchor/drop 计数与分段延迟；Opus 另设乱序 trace，明确当前 arrival-order legacy 与未来 ordered path 的行为差别。
- 实施顺序：P1.0 冻结当前 PCM UDP/TCP 与 Opus 到达顺序 trace/counters；P1.1 新增类型与固定拥有型 PacketStore（暂不接运行路径）；P1.2 公共 ingress 元数据/序号扩展，保持当前 runtime adapter；P1.3 仅替换 PCM 的 JB 存储，并保留旧 playhead 策略 facade，离线重放比较 hash；P1.4 接入 PCM callback pull 做 A/B；Opus 继续旧 adapter，之后单独实施有序 compressed store/decoder/PLC，并明确其行为变化验收。
- **P1 不做：** RTP wire/header/PT/TCP framing 迁移；FEC/DTX；默认 packetization、水位或目标延迟调参；Opus PLC；第二个持时 sample buffer/handoff ring；capture/playback clock correction 改写。
- **Exit:** 当前 wire 下 PCM UDP/TCP trace 可复现并对账，sample hash 与旧路径一致；payload ownership、序号 wrap/乱序分类和 marker 语义有确定性证据；callback 不等待、不分配、不引入第二窗口。Opus 的退出条件单列到 P3，不以 PCM 验收替代。

#### P1 调用链核对（当前 HEAD）

当前数据路径与最初的“packet store → decoder → sample handoff”图有一项关键差异：**Opus 已在 JB 之前、接收线程上解码**；JB 目前存的是 PCM slot，不是压缩 packet。P1 必须按上述 PCM/Opus 分阶段处理。

| 阶段 | 当前实现 / 线程 | 所有权与变换 |
|---|---|---|
| UDP 收包与 wire 校验 | `UdpTransport::do_receive` 在 Asio receive strand 上调用 `UdpClient` handler；`NetworkFrame::decode` 解析固定 12-byte RTP-like header | `NetworkFrame` payload 是接收 datagram 的 borrowed span；PT 96/97/98、seq16、timestamp32、SSRC 被解析，无 header extension/CSRC/padding |
| TCP 收包与 framing | `TcpMediaClient::read_loop` 单 reader thread，先读 8-byte control framing，再读 body 并解析相同 NetworkFrame | body 写进复用的 `frame_buffer_`；payload 是该 buffer 的 borrowed span，handler 返回后可被下一帧覆写；TCP 保序。P1.2a 后 `FrameInfo` 同时提供 raw seq16 与 reader-local extended seq64 |
| 发送侧序号 / 时间戳 | `AudioNetworkDispatcher` 把 `AudioFrame.sequence` 截为低 16 位，把 `AudioFrame.timestamp + rtp_timestamp_offset` 截为 u32；marker 与媒体包共用此时间轴 | Capture/packetizer 的 sequence 与 sample timestamp 是独立字段；RTP sequence 连续计 packet，timestamp 是首样本媒体时刻加随机流偏移。源静默可使 timestamp 跳变，禁止用 sequence×F 重建 |
| 接受门与观测 | UDP `UdpClient` 先做 payload/PT、endpoint、SSRC 门；arrival observer 把 raw seq16/timestamp32 交给 `JitterEstimator`。TCP 在 runtime callback 里先调用同一 observer | `JitterEstimator` 自己做 seq 扩展/乱序/重复/gap 与 timestamp wrap/transit 观测；其计数表示观察到的网络流，不表示 JB 接受 |
| 序号到 playout store | UDP `UdpClient` 在 `udp_client.cpp` 扩展 seq16；TCP `read_loop` 用同一 helper 按 max-seen 扩展，再交给 Runtime | 两者都以 ext64 进入 JB；TCP `FrameInfo.raw_sequence` 单独供 estimator 使用。P1.2a 是 client-local 过渡修复，最终扩展所有权仍迁入共同 ingress/PacketStore |
| 解码 / marker | `client_runtime.cpp::push_received_frame` 在 UDP strand 或 TCP reader thread 上执行；空 payload 直接推 F 帧静音，非空 payload 调 `MediaDecoder::decode` | PCM passthrough；Opus 解码器状态按**到达顺序**推进。Opus 解码结果为 decoder-owned scratch span，JB push 同步复制。marker PT98 在此丢失 kind/timestamp，只剩静音 PCM slot |
| 存储与消费 | `JitterBuffer::push` 在接收线程复制 PCM 到预分配固定槽；`ClientRuntime::pull_session_playback` 从 WASAPI/AAudio device callback 调 `JitterBuffer::pull` | JB 当前同时承担 bounded seq-slot 存储/reorder、startup/target/HOLD/FILL/DROP/reanchor/concealment/splice 与计数；不保留 RTP timestamp 或 `AudioFrame.kind`。pull 是播放节拍 |
| callback 后级 | runtime 的 RateActuator/StreamResampler 与本地 `PlaybackFormatStage` 在同一设备 callback 路径 | 继续维持当前顺序；不因 P1 增加持时队列。PlaybackFormatStage 是最近单独落地的 endpoint channel map，不属于 packet storage |

**现有计数责任：** UDP transport 计 datagram bytes/packets；`UdpClient` 计 malformed、payload mismatch、unexpected sender、accepted audio、最大扩展 seq 的 gap/missing；TCP 计 `frames_received/malformed_frames`，但不向 client snapshot 暴露对等的 accepted/store 计数。`JitterEstimator` 计网络观察的 gap/duplicate/reordered/late 与 jitter/transit；`JitterBuffer` 计 push accepted/rejected（late/slot-busy/invalid/sanity）、source frames pushed/consumed、concealment、reanchor、pull 输出。`push_received_frame` 当前忽略 decoder 空结果与 `jb->push()` 返回值，所以 ingress accepted、decode success、store accepted 是三个不同边界；P1 需保留边界并可对账。统计只允许在唯一 owner/边界累加，避免 UDP wrapper 与 store 双计。

#### P1.1 状态：独立 PacketStore 核心已实现，尚未接线/验收

- 新增 `aqua/net/packet_store.h/.cpp`，并只加入 `aqua_client_core` 编译源列表；PacketStore 尚未接入任何 callback。P1.2a 仅修改 TCP `FrameInfo` 的序号元数据和 Runtime 对 raw/ext 两值的使用；JitterBuffer、decoder、UDP 路径及 wire/profile 未改动。
- `push(PacketStoreInput)` 对输入 borrowed payload 同步复制进固定槽（每包 payload 上限沿用 `config::UDP_AUDIO_PAYLOAD_BYTES`）；保存 raw/ext sequence、timestamp32、SSRC、PT、arrival_ns 和 payload。结果区分 Accepted、Duplicate、Late、OutOfWindow、Invalid、Oversize、SlotConflict。`pull(expected)` 非阻塞返回 Packet/TimelineMarker/Missing，真实 packet 复制为独立 owned value；不等待、不 PLC、不做播放调度。
- SPSC deadline 竞态的静态修正已纳入：命中路径先 CAS Ready→Reading，复制 packet 并在仍持有 Reading 时发布 next floor，最后释放 slot；Miss/Empty/Writing/future 路径推进 floor，future 槽若因此落到窗口外会清理。push 在复制前、发布前和 Ready 发布后复查 floor；首个 pull 建立 floor 时，发布后的包若变成 late 或超前窗口外，会尝试安全撤回仍为 Ready 的槽。撤回 CAS 失败表示 consumer 已认领，push 返回 Accepted 以避免把可能已交付的包报为拒绝，consumer 按 ext sequence 决定交付或清理。Accepted 表示 store 已接收/所有权已交给 consumer，不保证该包最终被播放。Windows Debug 构建后未做并发测试，竞态修复尚未动态验收。
- 复用 `extend_rtp_sequence()` 原 helper，保持已文档化的首周期半窗保守歧义；valid packet arrival 会更新 max-seen，即使后来因窗口/槽策略未存储，语义与当前 UDP 接收端一致。pull 前初始窗口按已存 min/max span 严格小于 capacity，支持首包周围有界乱序；首次 pull 后以单调 `expected+1` floor 判 late/out-of-window。Store 不自行 reanchor；调用方需在新 epoch/reanchor 时显式 `reset()`。
- 并发契约：一个 producer `push` 与一个 consumer `pull` 可并行；slot state 为 Empty/Writing/Ready/Reading，消费者复制完成后释放 slot。多 producer/多 consumer 需要外部串行化；`reset()` 仅在两侧 quiescent 时调用。该组件仍未经历 trace replay、payload overwrite/并发验收或集成验收，不能视作运行路径已迁移。

#### P1.2a 状态：TCP seq16 wrap 过渡修复

- `TcpMediaClient::read_loop` 在线程局部维护 max-seen extended sequence，并复用 `net::extend_rtp_sequence()`；乱序/重复包不会回退 max 基准。每次新 reader thread（即 stop/join 后重新 start 的媒体 session）从无 max 基准重新开始。
- `FrameInfo.raw_sequence` 保留 wire seq16 给 `JitterEstimator`；`FrameInfo.extended_sequence` 给 `ClientRuntime`/JitterBuffer。示例：raw `65535 → 0` 映射为 ext `65535 → 65536`。UDP 与 wire 格式未改，Opus 仍按到达顺序解码；PacketStore 未接线。
- 这是临时 client-local 修复。最终序号扩展所有权仍计划收敛到统一 ingress/PacketStore。Windows Debug client target 已构建；本切片未跑测试。

**P1.2 首个切片：PacketStore 影子对账（`00d9f64` 之后，未接线）**

`--packet-store-audit` 把每个收到的包再交给一个独立的 `net::PacketStore`，并把取回的
payload 与到达时的原始字节逐字节比较；它**不参与任何播放决定**，关闭时零开销。诊断行新增
`psa{push ok mis hole extmis late oow mk kind}`，只在开启时出现。

本机环回实测（各 18s，Debug）：

| 组合 | push | ok | mis | hole | extmis |
|---|---|---|---|---|---|
| PCM / UDP | 341 | 341 | 0 | 0 | 0 |
| PCM / TCP | 342 | 342 | 0 | 0 | 0 |
| Opus / UDP | 125 | 125 | 0 | 0 | 0 |

这给出 P1 Exit 要的两条确定性证据：store 自己算出的扩展序号与传输层扩展**逐包一致**
（`extmis=0`），且交付的 payload 与到达字节**完全相同**（`mis=0`）。
尚未覆盖：marker（需要源静默才会出现，`mk=0`）、真实丢包/乱序下的空洞与 Late 分布、
以及把 store 变成存储权威（那是下一个切片，必须重新对账）。

**补充：采集侧静音↔有声切换的实测（人工点击音量滑块，78s）**

配置：采集=系统默认 loopback；回放钉到另一个端点（Realtek USB Audio）。**回放必须与被采集
的设备分开**——否则客户端自己的回放（哪怕内容是静音）会把被采集端点一直维持在有流状态，
`scb` 就不再交替。这一点是实测踩出来的。

结果：

- 采集侧完全干净：`cf` 47,640–48,345 帧/s，`disc_ev=0`、`capgen` 恒 1、`posepoch` 恒 2；
  约 60 次静音↔有声切换没有引起一次流重启或时间线跳变。
- 播放侧：78s 内 4 次欠载（`und_ev`），伴随 `fill_ep`/`drop_ep` 的槽级修正；未出现重锚。
- 存储影子对账：21,389 个包 `mis=0 hole=0 extmis=0`，在缓冲区实际移动期间仍然字节级一致。

**同时澄清一个容易混的量**：GUI 里的"静音/采集中"对应的是 `scb`（静音回调率），不是 `qe`
（quiescent）。本次 `scb` 在 0↔100 间反复跳而 `qe`/`qst` 恒为 0、`sil_mk` 恒为 0 —— 也就是说
静音期间发的是**静音 PCM**，不是 PT=98 marker。marker 需要 `GetBuffer` 返回空（真正的
quiescent），该状态在所有试过的配置里都没有出现，因此 marker 路径仍只由单元测试覆盖
（`capture_timeline` 的 `push_tick` 与审计的 marker 用例）。

### P2 — PCM playout 与播放格式适配

- 在新 PacketStore/PlayoutEngine 下先跑 PCM identity path，维持现有 codec 和线上 profile；播放 callback 仍是唯一节拍。
- 增加独立 PlaybackFormatStage：WASAPI 按已查询的 endpoint mix format 打开后端，再从会话 PCM 映射到 endpoint PCM。先只覆盖同 rate/encoding 的 identity 与 mono session → stereo endpoint，不加 ring、SRC 或 sample-format conversion；其它几何清楚报 FormatUnsupported。候选设备的完整 endpoint profile 必须与 stage profile 一致，不兼容路由在停止现有流前拒绝；AAudio 暂保留 session-format identity。
- 确定性覆盖 sequence/timestamp wrap、source marker/gap、out-of-order、duplicate、late packet、variable callback sizes。
- 当前本机验证：WASAPI 1ch/48k/F32 session → lifeme Hi-Fi Audio 3 的 2ch/48k/F32 endpoint，启动成功并持续 pull，`fmt_ovf=0`。这是格式适配/运行路径检查，不是跨机 E2E 延迟验收。
**P2 的格式适配已在真机验证（麦克风 → 立体声端点）**

此前该组合会在启动时失败（`AUDCLNT_E_UNSUPPORTED_FORMAT`，0x88890008），因为会话 profile 跟着
采集设备变成单声道，而共享模式回放端点要立体声。现在 `PlaybackFormatStage` 在解码之后做
mono→stereo 映射，回放按端点真实格式打开。

实测（本机，麦克风 1ch/48k → 默认立体声端点，15s，PCM over UDP）：

- `playback format stage session=1ch/48000Hz endpoint=2ch/48000Hz mode=mono_to_stereo`
- 回放正常：`running=true err=none`，交付 47,865 帧/s，`fmt_ovf=0`（在设备 336 帧周期下
  预分配 scratch 足够），`stale=0`、`cb_over=0`；无格式相关告警。
- 采集侧 48,084 帧/s；客户端 `play_age=25.0ms`、`arr2spk=40.4ms`、`und_ev=1`、`skip=0`、
  `drop_ep=0`、`reanc=0`。

这条把 P2 Exit 里的"mono→stereo 回放可启动且格式边界无额外缓冲"落实了；跨机 E2E 延迟仍是
独立测量项。

- Exit: 与 P0 基线比较目标延迟、欠载、包 age 和输出；mono→stereo 回放可启动且格式边界无额外缓冲；跨机 E2E 延迟仍需独立测量；达到预先约定误差范围后才迁移默认路径。

### P3 — Opus 有序解码与 PLC

- packet store 保存 Opus payload；playout consumer/decoder 单线程按序处理。到 deadline 无包则调用 PLC，真实包到达后继续解码。重复包在 decoder 前丢弃。
- P0 CPU 数据决定 decoder placement：只有 callback 的 worst-case/p99 在预算内才在 callback 解码；否则建立预分配的 1–2 burst decoder→playback SPSC handoff。该 handoff 只跨线程，不承担 jitter absorption。
- 校验 Opus channels、合法 ptime、最大时长/MTU、lookahead、错误恢复和 decoder reset/reanchor 语义。
- PT=98 marker 必须作为源静默而不是丢包推进时间；确定 decoder state 推进/reset 策略并验证不会触发网络 penalty。
- Exit: 丢包 1/2/连续 burst 的 PLC 用例；乱序/重复不破坏 decoder state；callback 解码预算达标或 handoff 延迟已计入预算。

### P4 — ptime、capture period 与低延迟 preset

- 低延迟 preset 明确 PCM F=120 (2.5ms @ 48k)、Opus F=240 (5ms @ 48k)；保留 balanced preset 的较大 packetization。先与当前 HEAD 复测数据核对，再落为产品默认。
- 用真实 capture block-size/相位 trace 测 F=120/240 下 packet formation age、CPU/包率、欠载/late；仅在数据支持时调整采集周期或对齐，不把 F 整除名义 block 当硬要求。
- 根据 clean LAN/Wi-Fi、端点 buffer、underrun 与 PLC 听感选目标 delay；arrival jitter 和 capture batching 分开诊断。
- Exit: 有清晰 preset 延迟/稳定性目标，不存在未说明的固定额外一包等待。

### P5 — RTP wire interoperability

- 性能重构稳定后，再迁移标准 RTP header/parser、Opus RFC 7587 mapping、TCP RFC 4571 framing 与 versioned signaling；内部 profile 与 interoperability profile 可分版本。
- 标准 PCM interoperability profile 用 L16 network byte order；Aqua 私有 F32/其他表示需独立 PT/signaling。L16 上线前测量转换 CPU、音质和带宽取舍。
- Aqua PT=98 源时间线 marker 留在私有 profile；第三方 profile 不使用它。补 golden vectors、独立 RTP parser/receiver 互通和旧客户端拒绝/升级策略。
- P5 的完整 RTP session profile 包含 RTCP SR/RR、SDES CNAME、BYE 最小子集；它不在音频 callback/packet deadline 关键路径，也不要求首版实现复杂拥塞控制。内部性能重构阶段可以继续用现有控制面统计。
- Exit: 新旧 wire version 可识别且明确拒绝不兼容 profile；独立 RTP 实现可接收标准 profile；保有与 P0 可比的延迟数据。

### P6 — Drift、可选弱网能力与平台收尾

- 用 10 分钟以上、双设备、双机数据判断漂移；分离 arrival jitter 与采样时钟 skew。使用简单、低带宽、有限输出的 actuator；hard correction 只用于断流/设备切换/极端缺口。
- FEC 默认关闭，作为显式弱网 profile 测丢包、jitter、额外 playout delay 和音质。DTX 延后，需先定义时间线和 marker/PLC 状态机。
- Windows/Android 根据真实 callback period 和 buffer size 调到能稳定工作的最小值；贯通 codec/transport/latency preset 到 CLI、GUI、C API/JNI/Android。
- Exit: 长跑 lead 不持续爬升；underrun/late/skip/PLC 预算达标且无极限环；全平台 build/CTest、ABI/package、手工设备和 CI 磁盘峰值通过。

## 10. 验收矩阵

| 维度 | 必测组合 |
|---|---|
| codec | PCM L16 / Opus mono / Opus stereo |
| interval | PCM 2.5ms、5ms；Opus 2.5/5/10ms（按支持情况逐步放开） |
| transport | UDP；TCP RFC4571（快接收端、慢接收端、突发 HOL） |
| network | clean LAN、受控 reorder、0.1/1/3% random loss、burst loss、jitter 5/20/50ms、短断流 |
| audio devices | WASAPI IAudioClient3 low period、fallback period；AAudio low latency、fallback mode；callback sizes variable |
| lifecycle | device unplug/replug、default change、sleep/resume、stream restart、SSRC/profile mismatch |
| time | 16/32-bit wrap extension、timestamp wrap、source gap、capture/render clock skew +/-100/500/1000ppm |
| measures | p50/p95/p99 arrival→play、actual output queue ms、callback cost p99/max、server queue age、late/loss/PLC/FEC counts、drift ppm、CPU、underrun/xrun |

每个结果报 latency 与 stability 双轴。降低 target 但使欠载/PLC burst 或音频断裂超预算，不算优化。TCP 指标须报告 overdue drop/queue age，不能只报告“零 UDP loss”。

## 11. 优先处理清单

**先做：**

1. 修订 V2 的 RTP/PT98/TCP framing/Opus packet semantics 与阶段状态；区分已测、已实现和待实现。
2. 定义完整 RTP StreamProfile 和 PCM wire representation（首选 L16），明确声道/ptime 范围。
3. 将 CaptureClock 收敛为 seq/timestamp 唯一 owner；Packetizer 不分配 identity。
4. 设计 PacketStore / PlayoutEngine / serial Decoder API；先验证 PCM identity path，再接 Opus PLC。
5. 收敛普通用户配置为 codec、transport、latency preset；低层控制器参数留作高级/诊断。

**后做：**

- DTX、FEC、跨 PT codec renegotiation、每客户端独立 codec、multistream Opus、AEC、跨机 NTP/PTP、per-client adaptive bitrate。
- 用“<10ms 端到端”作为产品承诺。设备端点、系统共享引擎周期、网络和跨机 clock offset 都在总预算里；先用已定义测量做现实目标。

## 12. 相关代码入口

- Capture/timeline：`aqua_core/include/aqua/audio/capture/capture_timeline.h`、`aqua_core/src/audio/capture/wasapi/wasapi_audio_capture.cpp`、`aqua_core/src/runtime/server_runtime.cpp`
- Packetize/queue/send：`aqua_core/include/aqua/audio/packetizer/audio_packetizer.h`、`aqua_core/include/aqua/audio/queue/audio_frame_queue.h`、`aqua_core/src/runtime/audio_network_dispatcher.cpp`
- RTP/transport/control：`aqua_core/include/aqua/net/udp/network_frame.h`、`aqua_core/src/net/udp/network_frame.cpp`、`aqua_core/src/net/control/tcp_media_client.cpp`、`aqua_core/src/net/control/control_server.cpp`
- Codec/client/JB：`aqua_core/src/audio/codec/media_codec.cpp`、`aqua_core/src/runtime/client_runtime.cpp`、`aqua_core/src/audio/buffer/jitter_buffer.cpp`
- Backends：`aqua_core/src/audio/playback/wasapi/wasapi_audio_playback.cpp`、`aqua_core/src/audio/playback/aaudio/aaudio_audio_playback.cpp`
- Public integrations：`aqua_core/src/c_api/aqua_capi.cpp`、`aqua_app/aqua_android/app/src/main`、`aqua_app/gui`、`aqua_app/cli`
- Evidence/tools：`aqua_core/doc/architecture_v2.md` §7、`aqua_core/tests/audio`、`aqua_core/tests/net`、`scripts/e2e_latency.ps1`、`scripts/analyze_long_run.ps1`

