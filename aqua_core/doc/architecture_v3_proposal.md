# Aqua 低延迟音频架构提案（V3，供实施规划）

> 本文是对 master 原始架构、当前 reflect 分支实现及 `architecture_v2.md` 的评审结果，不代表已实施行为。
> master 上的设计文档是原设计基线；reflect 上的代码和测量是试验现状。实施时应明确记录取舍，不要把两者混为一套已完成事实。

## 1. 决策摘要

1. 保留自有 TCP 控制面，继续解决 gRPC/protobuf 在 GitHub Actions 上的构建磁盘成本问题。控制面不承载音频。
2. 把媒体面升级为**真正按标准映射的 RTP**：RFC 3550 RTP 头与解析、RFC 7587 Opus、RFC 3551 标准 PCM payload、明确的流描述；TCP 媒体用 RFC 4571 分帧。RTP 本身不规定连接协商，Aqua 的控制面仍需传递标准 RTP session description。
3. 保留 PCM / Opus 两种用户选择，但一次媒体会话只用一个 codec/profile。广播场景继续编码一次、多个接收端共享；按客户端各自选 codec 会要求多路编码/分发，属于另一种成本模型。
4. 将当前 `JitterBuffer` 拆成**包重排存储、播放时钟/决策、解码/PLC、样点修正**四个职责。不要复制一套带独立水位目标的第二个 jitter buffer。
5. Opus decoder 必须按播放顺序、由单一线程访问。缺包在播放 deadline 到达时调用 PLC。FEC 是可选的延迟换抗丢包策略；DTX 需要明确的信令和时间线行为，第一版不启用。
6. 首轮低延迟配置以当前测量支持的 PCM 2.5ms / Opus 5ms 为候选起点；继续用端到端、欠载、CPU、设备周期数据验证，不把这些写成所有网络和设备上的保证。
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
9. **测量名称容易被理解成完整跨机 E2E**：客户端 `age/e2e` 是到达后等待和端点延迟；服务端 `swait` 是本机入队到发送。两机时钟未同步，所以不能把二者直接相加并称为真实采集到扬声器延迟。当前有单机/环回上界与路径指标，缺真实跨机传输段。
10. **Opus Profile 验证仍不完整**：普通 Opus encoder/decoder 只支持 mono/stereo，但当前 StreamProfile 的 Opus 合法性主要校验 48k、编码类型和帧长，没有把 channel count 限制为单/双声道。多声道需明确拒绝或实现 Opus multistream。
11. **RT callback 仍有可能分配**：`ClientRuntime::pull_playback` 在 rate-control 路径保留 `rate_scratch_.resize()`；虽已按常规 callback 预分配，但如果实际 callback/source demand 超出预估，就会在音频线程扩容。应改成明确最大帧契约和溢出计数/静音兜底，RT 路径不能动态扩容。
12. **TCP media 队列满时可能多丢一帧且少计数**：`push_media()` 满队列时可弹出当前在途 write 的 front；write completion 随后又无条件弹一次 front，导致额外跳过一帧。将“in-flight frame”从尚未发送 deque 中分开，只允许从 pending queue 丢旧，并让 dropped 计数与实际丢弃一致。

## 3. 对 Architecture V2 的修改建议

### 3.1 保留的决策

- D1：自有 TCP 控制面，保持小协议、严格解码、硬上限和明确版本兼容策略。
- D2：Opus RTP 时钟 48k；如果 capture/playback 设备不是 48k，由显式 FormatStage 做 SRC，而不是 WASAPI 隐式转换。
- D5：用户配置按毫秒表达 packetization / playout 目标；存储内部允许用固定容量槽，但不要把 slot 当物理时间。
- D7–D9：清晰的 IP family / endpoint 推导，避免两套地址权威。应重新确认控制 TCP 与 RTP UDP 的端口/地址要求是否还适合目标部署。
- D12：一次运行/会话固定 codec，协商明确拒绝不支持的 profile，不静默降级。
- SPSC 和 CaptureTimeline 的设备时间戳、源状态与会话时间线分离。

### 3.2 建议重写或撤销的决策

- **D3 / PT=98 timeline marker**：PT=98 属 dynamic range，但“空 payload = 源静默”是 Aqua 自定义语义，需要自有 signaling，且不再是通用 Opus/PCM payload。默认路径应将数字静音作为正常媒体编码发送。若启用 DTX/抑制传输，则由约定的 RTP session 参数说明；接收端把时间戳/序号缺口作为缺包或 DTX 区间处理，并明确这两者在数据面无法仅凭一个空包区分。不要保留私有空 RTP payload marker 冒充标准语义。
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
                         small output handoff only if thread split requires it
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
- PCM 先限制到互通明确的格式：建议首版 RTP L16 signed PCM，payload 按 network byte order。若保留当前 F32LE / 任意 PCM encoding passthrough，必须明示这是 Aqua 私有 RTP payload mapping，不应宣称与标准 PCM RTP 兼容。U8/L8 可按 RFC 3551 另行支持。
- Opus 先限定一/二声道、固定 ptime（首选 5ms=240 samples，10ms=480 作为稳定 preset）；要支持超过两声道就实现 Opus multistream 和明确 channel mapping。固定 ptime 是产品限制，不代表 RTP 格式本身只能固定时长。
- SSRC 每个发送 stream 随机且稳定到 stream 结束。RTP sequence 每发一个 RTP packet 加一；timestamp 表示该 packet 第一个 sample 的 RTP clock 时刻，二者绝不互相推导。
- 不再把 PT=98 空 payload marker 当作标准源状态表示。常规静音是正常 PCM 静音或有效 Opus silence。DTX 若以后开启，必须协商并接受“没发包不能区分 DTX 与丢包”的事实；诊断可用 RTCP/控制面状态，不能假装 RTP packet 有独立来源 kind。

### 5.2 RTCP 与 session signaling

- 定义 RTCP SR/RR、SDES CNAME、BYE 的最小子集，逐步获得 packet loss/jitter/RTT、SSRC 生命周期和 RTP/NTP 对应关系。单向局域网第一阶段可以先不做复杂拥塞控制，但不要把自有 heartbeat 误称 RTCP。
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

现有 `architecture_v2.md` 的新测量比早期段落更有用：

- Opus F=480/10ms 改为 F=240/5ms，记录的 target 从约 40ms 降至 25ms，客户端 `e2e` 从约 55.4ms 降至 42.6ms；
- PCM F=120/2.5ms 的客户端 `e2e` 记录约 36.5ms，较 F=175/3.65ms 约 43.4ms 更低；
- UDP Opus 10 分钟欠载率低，但 lead/age 有约 7ms 的缓慢上爬；PCM 长跑近零斜率；
- 发送端 pacing 曾从 Opus 40ms 入队等待降到约 4.6ms，说明 server backlog 是一度的主因。

这里的客户端 `e2e` 是**客户端到达→端点出声估算**，不含跨机网络时间；数据来自本机环回/测试设备，不是 Wi-Fi/跨机保证。Packet interval 是已验证的重要旋钮，但需要与设备 callback 和平均 CPU 一起比较。

### 7.2 Capture 和发送

- 保留 WASAPI IAudioClient3 共享模式最小合法周期、MMCSS 和 callback cost 观测；设备/驱动支持范围不同，启动日志应报告请求周期与实际周期。
- capture 回调保持有界：时间戳读取、FormatStage（如必须）、预分配 packetization copy、SPSC enqueue。编码与 socket 写在 worker，不在 capture RT 线程执行。
- Packetizer 的形成延迟以 packet 的最后样本到齐为下界；不要因为等“完整 10ms capture block”额外再等一次完整 packet。比较“当前 packet 完成即发”与“按媒体时间 pacing”两种策略，测定 block burst 对接收目标的实际影响。pacing 不得把已完整可发的包人为留在队列一个 packet interval。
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

每阶段单独完成实现、边界测试、Debug build/CTest、Release build、文档更新；阶段之间保持可回滚。不要并行改 UI、协议和 JB 的公开行为。

### P0 — 固定设计基线和指标

- 确认 master 作为旧设计参照，标记 reflect 已做实验；从 V2 中把实测结果与尚未实现的目标拆开。
- 收集当前 PCM/Opus、UDP/TCP、packet interval、device period 的原始 CSV/log；统一 `arrival→playout`、server enqueue→send、endpoint buffering 的定义。
- 先修复或加确定性回归用例覆盖两个现有边界：RT callback scratch 超界不分配；TCP 队列在途帧与 pending 队列分离，满队列时丢帧可对账。
- 增加或明确一个真实单机 acoustic/electrical loopback 延迟测量；跨机 E2E 需要同步时钟或 ping/RTCP 估算，不直接相加两台 steady_clock 指标。
- Exit: 有当前 mainline 的可复现 baseline + profile 矩阵 + 每段 latency 预算。

### P1 — 完整媒体描述与 RTP 合规边界

- 定义 control protocol version/profile：codec、payload type、RTP clock rate、channel map、ptime、fmtp、transport/framing、最大 packet size、stream id/SSRC 关系。
- 实现 RTP parser/framer 支持合法可选 header fields；实现 L16 byte order 以及 Opus RFC7587 payload mapping；定义 RTCP 子集和 TCP RFC4571。
- 删除默认 PT98 私有静默标记方案，明确数字静音/DTX 规则和兼容性策略。协议升级须拒绝不匹配旧客户端，不做“看起来像能收”的静默 fallback。
- Exit: golden wire vectors 与独立 RTP 工具/开源解析器互通；IPv4/IPv6、sequence wrap、timestamp wrap、CSRC/ext/padding、malformed packet 测试齐全。

### P2 — 媒体时钟与 PacketStore

- 引入 CaptureClock/MediaClock 作为 sequence + timestamp 唯一分配者；让 Packetizer 变成只负责切片。
- 设计固定内存 packet store，支持 extended seq、duplicate/reorder/window/late 统计；从 UDP receive/TCP framing 复制入自有 payload storage。
- 先用 PCM identity decoder 迁移，保持当前 callback API 与音频输出行为。
- Exit: 序号/时间戳独立、source gap、wrap、out-of-order 的确定性 trace 全通过；RT receive 无分配/不阻塞。

### P3 — 新 PlayoutEngine 与 PCM

- 在 PCM 新路径下实现 prefill、packet deadline、播放 clock、missing packet silence/PLC adapter、reanchor；适配 variable playback callback frame counts。
- 先并行 shadow-observe 新老决策但只有一个路径写设备；比较目标、underrun、late、age；完成后移除旧 JitterBuffer 实例，不要两个 live jitter windows。
- 将 JitterEstimator 只作为网络观测器；PlayoutController 单独拥有 target policy；concealment 不更新网络统计或媒体时间。
- Exit: 当前 PCM/TCP/UDP trace 与实测基线达到预先约定的误差范围，无新增周期性振荡；RT callback allocations=0、lock waits=0。

### P4 — Opus serial playout + PLC

- packet store 保存 Opus payload；playout consumer/decoder 单线程按序处理。到 deadline 无包则调用 PLC，真实包到达后继续解码。重复包在 decoder 前丢弃。
- 选择 decode placement：优先 benchmark 在 audio callback 内的最坏执行时间；若超 callback budget，建立仅含 1–2 burst 的 decoder→playback SPSC handoff，而不扩大网络 jitter target。
- 校验 Opus channels、合法 ptime、最大时长/MTU、lookahead、错误恢复和 decoder reset/reanchor 语义。
- Exit: 人工丢包 1/2/连续 burst 的 PLC 用例；乱序/重复不破坏 decoder state；Opus callback p99 < callback budget 的约定比例。

### P5 — Drift controller 与失效恢复

- 用 10 分钟以上、双设备、双机数据判断漂移；分离 arrival jitter 与采样时钟 skew。
- 先使用简单、低带宽、有限输出的 actuator；保留 hard correction 只给断流/设备切换/极端缺口。
- FEC 独立 profile A/B：丢包比例、网络 jitter、额外 playout delay、音质一起测。FEC 不作为默认。
- Exit: 长跑 lead 不持续爬升；underrun/late/skip/PLC 预算符合产品设定；控制器无极限环。

### P6 — 硬件 buffer、GUI/C API 和发布

- Windows/Android 根据真实 callback period 和 buffer size 调到能稳定工作的最小值。
- 把 codec/transport/latency preset 贯穿 CLI、desktop GUI、C API/JNI/Android；高级实验参数降级到诊断构建或隐藏。
- 更新模块文档、README、`AGENT.md`、configuration reference 和 architecture roadmap；保留 master 设计与 v3 decision rationale 的历史。
- Exit: 全平台 build/CTest；C ABI/Android packaging；手工设备测试；标准 RTP interoperability；CI 磁盘峰值确认低于 runner 配额。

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

