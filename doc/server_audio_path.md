# Aqua 服务端音频路径

本文件描述 Server 从采集回调到 UDP 发包的当前实现：采集后端 → 采集时间线 → 共享 PCM 块环 → 每流切分/编码 → 编码帧队列 →
pacing/分片/扇出。系统级的线程、所有权与失败模型见
[architecture.md](architecture.md)；设备生命周期与切换事务见
[devices_and_switching.md](devices_and_switching.md)；线格式与会话协议见 [network.md](network.md)。行为以本文件列出的源码入口为准。

> **状态口径**：控制/播放验收已 CLOSED；产品 miss 预算仍 OPEN，是用户接受的残余
> （代表性实网约 26/min，其中采集侧约 54%、网络侧约 46%）。网络侧、采集侧、输出侧的稳定化
> 均未启动；采集侧断档属于已接受残余，不是本路径通过“再加大一点缓冲”就能解决的问题：
> 加大缓冲只增加延迟，不恢复丢失的样本。完整口径、证据与残余归属见 [status.md](status.md)。

## 1. 端到端形状

```text
WASAPI Capture RT（MMCSS，事件驱动）
  → on_capture_block
      → [仅 Opus 会话且原生编码非 s16/f32] 采集线程位深归一化（→F32，预分配 scratch）
      → [仅 Opus 会话且设备采样率 ≠ 48k] 采集线程内流式 SRC（预分配 scratch）
      → CaptureTimeline::push
          ├─ 块级 QPC 缺口 ≥ 1ms → sink.skip(帧)（单次上限 1s）
          └─ 真实 PCM 原样写入 sink.write（不打包、不合成静音）
  → AudioBlockRing（会话唯一媒体分发路径，9600 帧 ≈ 200ms@48k）
  → Dispatcher encode worker（数据驱动 jthread）
      → 每流 StreamPacketizer（按该流自己的 F 从环切帧）
      → PCM 直通 / Opus 编码
      → EncodedFrameQueue（每流 32 槽 SPSC；满则丢最新帧）
  → Dispatcher send worker（pacing 驱动 jthread）
      → 分片（每 datagram ≤1400B；一帧 ≤8192B）
      → RTP 头（12B，大端）+ 分片头（2B）；wire seq 每个内容 datagram 严格 +1
      → UdpServer::broadcast_to(stream_id)
          → SessionManager 的不可变会话快照
          → 按会话地址族选择 IPv4/IPv6 transport
          → 每个目标 endpoint 一条 TxLane（64 datagram SPSC → strand 发送泵）
```

这条路径里 **没有**“先把 PCM 打成一个全局包队列再交给网络”的集中式中间层：采集只生产一条连续 PCM 流 +
一个源媒体时钟；打包时长是每条流自己的属性，由 dispatcher 内的切分器按流完成。这样 PCM 2ms 流与 Opus 5ms
流可以同时存在，而不需要复制采集数据或改变会话格式。

## 2. 采集入口

### 2.1 平台与采集源

- Windows 使用 WASAPI；`AudioCaptureSource::OUTPUT_LOOPBACK` 表示输出设备的系统混音，
  `INPUT_DEVICE` 表示麦克风/输入端点。loopback 不是一种独立设备，而是同一输出端点上带
  `AUDCLNT_STREAMFLAGS_LOOPBACK` 的采集流。
- Linux 使用 PipeWire（输入 / loopback 采集与播放），设备/格式与缓冲细节见 [linux.md](linux.md)。
- Android 当前 **没有采集后端**（`create_capture()` 在该平台返回 `nullptr`，Server 启动会以“capture backend is
  unavailable”失败）；AAudio 只用于客户端播放。macOS 同样暂无音频后端。
- 采集方向由 `AudioCaptureConfig::source` 决定，运行期不可改；`AudioRoute` 只决定“跟随系统默认端点”还是“钉住某个端点”，以及该端点解析到
  INPUT 还是 OUTPUT 方向。

### 2.2 WASAPI 采集循环

- 共享模式、事件驱动。 **loopback 只能使用引擎默认周期**：`IAudioClient3::InitializeSharedAudioStream`
  不接受 `LOOPBACK` 标志，因此 loopback 走旧式 `Initialize`，缓冲区由引擎调度周期决定（48k 下常见约 10ms / 480
  帧，不同设备/驱动会不同）。INPUT 端点可以走 `IAudioClient3`
  的最小周期；`frames_per_buffer == 0` 表示取设备最小周期。
- 采集线程注册 MMCSS（首选 Pro Audio，失败退 Capture，再失败保持默认优先级，并记一条无条件日志）。事件等待超时
  20ms；一次事件可能对应多个 packet，循环把 client 缓冲排空。
- `GetBuffer` 返回的 `qpc_position` 是 **该 packet 首样本**的墙钟（100ns 单位），是时间线识别真实断流的权威依据；
  `device_position` 只作为诊断/后续使用，时间线不依赖它。
- `AUDCLNT_BUFFERFLAGS_SILENT` 表示该 packet 的内容是数字静音；后端必须自己提供静音缓冲（payload 内容未定义）。这类 packet
  仍是 **真实 packet**，会得到真实静音样本并照常写入时间线/块环。
- `AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY` 只计数并打 RT 调试日志（宏默认关闭），不直接触发跳变；真正的跳变由块级 QPC 缺口或静默
  tick 表达。
- 停止：`AudioCapture::stop()` 同步 join 音频线程与事件线程，返回后旧回调不再运行。运行期错误只经 event 回调投递，绝不在采集/事件回调里执行
  stop/start。

### 2.3 采集状态：Silent、Quiescent 与 TimelineTick

后端的 `AudioCaptureState` 是时间线事实，不是错误：

| 状态        | 含义                                             | 对媒体路径的动作                        |
|-------------|--------------------------------------------------|-----------------------------------------|
| `Active`    | 最近一个真实 packet 非静音                       | 正常写 PCM                              |
| `Silent`    | 最近一个真实 packet 带 SILENT                    | 写数字静音样本；时钟按样本推进          |
| `Quiescent` | 连续两个 20ms 探测周期没有真实 packet（约 40ms） | 不写 PCM；每 20ms 发一个 `TimelineTick` |

- `Quiescent` 只说明“源没有产生样本”（loopback 无 render client、引擎停摆、切歌空档等），不是故障。进入/恢复各上报一次状态事件；恢复时携带按
  QPC 缺口折算的 `gap_frames`，作为后端侧的时间线佐证。
- `TimelineTick` 是 `data` 为空的 `AudioBlock`，只有 `qpc_ns` 有意义。它走同一个
  `on_capture_block` / `CaptureTimeline` 路径，由时间线把“这段墙钟没有内容”折算成媒体时钟跳变； **backend
  与时间线都不合成任何样本**。
- 采集状态回调只在 RT 线程写原子（quiescent 标志、最近恢复 gap）；进入/恢复的日志由控制线程在 500ms 采集服务 tick
  上做边沿触发，避免在 RT 线程写日志。

### 2.4 采集端点切换不重建音频路径

`CaptureManager` 只负责采集流的生命周期（候选解析、stop/start、回滚、重试预算）。切换事务期间：

- 时间线、块环、流表、dispatcher、UDP、会话都不重建；seq/媒体时钟不重置。
- 事务在旧流 stop、新流 start 之间调用一次 producer-gap hook，`ServerRuntime` 用它执行
  `CaptureTimeline::close_stream()`：丢弃旧流的墙钟锚点，新流首块重新锚定，避免把设备切换空档误算成源内容缺口。
- 切换候选必须原生支持会话格式；链耗尽时采集进入 `Fatal`，Server 停止会话（详见
  [devices_and_switching.md](devices_and_switching.md)）。

## 3. 时间线：源内容时钟与断档

### 3.1 两套坐标

`AudioBlockRing` 同时维护两套坐标，不能混用：

- **样本下标**（`written_frames()`）：环里 PCM 的物理写入位置，连续递增。
- **媒体帧**（`media_frame_at(sample_index)`）：源内容位置 = 样本下标 + 该点之前的累计跳变。切歌/停采丢失的内容由 `skip()`
  计入媒体时钟，不写字节。

线上 `timestamp` 由 `media_frame_at(first_frame)` 截断为 u32，再加一次随机 RTP 偏移（`rtp_timestamp_offset_`，RFC 3550
风格，仅用于避免初值污染接收端估计）。媒体帧身份与 wire seq 无关：wire seq 只是发送排序游标。

### 3.2 CaptureTimeline 的输入与时间戳有效性

`CaptureTimeline::push` 只做三件事：用块级 QPC 与墙钟对账、把真实 PCM 原样写入块环、把缺口以帧为单位报告给块环。具体规则：

1. **未对齐块**：`data.size()` 不是整帧倍数时丢弃并计数（`rejected_unaligned_blocks`），不做猜测性截断。
2. **QPC 缺口**：`gap = block.qpc_ns − (上一块 qpc + 上一块帧数折 ns)`。`gap ≥ 1ms` 视为源丢了内容：按会话采样率把 gap
   折成帧，调用 `sink.skip(frames)`，再写当前块。单次 skip 上限 1s，更长的停采由 tick 逐拍表达，避免病态 QPC 造成巨跳。
   `DataDiscontinuity` 标志单独计数，不代替缺口判定。
3. **真实 PCM**：`sink.write(block.data)`，不打包、不重采样、不合成。成功写完后更新墙钟锚点。若块带 `TimestampError`
   ，样本仍照常写入，但 QPC 不参与缺口判定；已有锚点按该块帧数的 nominal 时长推进，避免下一有效块把这段已交付样本误算成源缺口。真实断档若同时发生，
   时间线选择不猜、不跳。
4. **源静默 tick**：`TimelineTick` 且已有墙钟锚点时，按 `qpc_ns − last_end_qpc_ns` 折算帧并
   `sink.skip(frames)`；锚点只推进“已表达的整帧时间”，亚帧余数留到下一 tick。tick 不写 PCM。
5. **设备切换**：`close_stream()` 清墙钟锚点；下一块重新锚定，不算源缺口。

源媒体时钟公式：

```text
源媒体时钟(样本帧) = 已写入的样本帧数 + 累计跳过的内容帧数
```

这个量锚在采集墙钟上。时间线 **不关心包边界**；每条流之后按自己的 F 把媒体帧量化成 seq/ts。

### 3.3 诊断计数

`CaptureTimeline` 为诊断保留累计值：`input_blocks`、`input_frames`、`discontinuities`、
`discontinuity_flags`、`last_gap_ns`、`skipped_gaps`、`skip_ticks`、`skipped_frames`、
`rejected_unaligned_blocks`。计数都是 relaxed 原子：RT 写、诊断线程逐字段近似读。
`ServerDiagnosticsSnapshot::capture` 里的 `last_timeline_gap_ms` 与
`timeline_skipped_frames` 已渲染在 1s 诊断行（`capture{tgap_ms=… tskip_fr=…}`）；它们是 CaptureTimeline 按 QPC
补进时间戳的空洞，与采集后端自报的 `resume_gap_fr`
不同源，不能相加。块环另记 `total_skipped_frames()` 与每条流切分器的 `resyncs()`/`skipped_frames()`；
两者语义不同：前者是“源丢了多少内容”，后者是“这条流的读者掉队被环覆盖了多少”。

## 4. 一个会话只有一套格式和一个块环

### 4.1 会话格式与采集格式

- `effective_format_`（采样率/声道/编码）在构造期解析一次，会话内不可变。`ServerRuntime`
  只维护一个块环，不存在按采样率分族的第二套缓冲或第二个生产者。
- `capture_format_` 是采集设备原生格式，`effective_format_` 是会话/编码格式：
    - PCM 会话：两者相等，PCM 直通，不做格式/采样率转换。
    - Opus 会话：会话采样率固定 48 kHz，编码固定为 s16 或 f32；设备采样率不同时，在 **采集线程**上用预分配的
      流式 SRC 转成会话率。原生采集编码不是 s16/f32（如 S32/S24/U8）时，先在采集线程用 `PcmFormatConverter`
      做位深归一化到 F32，再进入 SRC。SRC 的 group delay 只在启动日志中给出；它不属于块龄/环积压/编码这三段
      服务端延迟账本，不能把它当成已计量的端到端延迟。
- 设备采样率与会话采样率相同时不创建 SRC；PCM 会话永远不创建 SRC。位深转换只在
  `capture_format_.encoding != effective_format_.encoding`（Opus 会话的原生非 s16/f32 采集）时创建。
- SRC/位深转换 scratch 均按约 100ms（至少 4096 帧）输入/输出预留。`process()` 必须整块消费输入；输出空间不足时
  只消费部分输入并计数/告警（正常配置不会发生）。这是配置/几何错误信号，不是正常路径。
- 采集启动后还会校验后端实际选择的格式；与钉住的 `capture_format_` 不一致则 Server 启动失败，绝不静默改变流几何。

### 4.2 块环与跳变历史

`AudioBlockRing` 是 **单写者/多读者**：

- 写者：采集 RT 线程（`write`/`skip`）。
- 读者：每条流的切分器在 dispatcher 的 encode worker 上读取；`total_skipped_frames()` 另有 send/诊断读者。
- 容量 9600 帧（约 200ms@48k）。写满覆盖最旧；落后超过容量的读者 `read()` 返回 0，由切分器跳到最旧可读帧并记一次 `resync`。
- 跳变历史 = 定长环（1024 条）+ seqlock。事件记录“跳变发生时的样本下标 + 截至该点的累计跳变帧”。RT 写侧无 mutex、无堆分配、O
  (1)；读侧在环上二分并复查序列号，冲突重试。
- `cumulative_skip_` 每次 `skip()` 都增长（不合并 tick）。这是 marker 能探测“静默期同一样本下标连续 tick”的关键：静默期只
  skip 不 write，按样本下标增量会漏，按累计计数不会。
- 块环写入后，采集侧调用一次 `publish_from_realtime(true)` 唤醒编码线程；这是采集 RT 路径上唯一的跨线程动作之一。

### 4.3 每条流可以有不同 codec 与打包时长

- 会话采样率与声道固定；每条客户端流可以选择 PCM/Opus、自己的打包时长（capability
  `per_stream_packet_duration` 为 true）与 Opus 码率。采样率/声道不匹配的请求直接结构化拒绝。
- Opus 流要求会话为 48 kHz、编码为 s16/f32、帧长属于 2.5/5/10/20ms 产品档位。 PCM 流要求与会话同编码（不做位深转换）。
  PCM 会话可以同时服务 PCM 直通流与 Opus 重编码流（会话编码须为 s16/f32）； Opus 会话也可以给客户端一条 PCM
  直通流（同一份 48k 会话 PCM，编码为 s16/f32）。
- 流表按 `StreamKey`（codec/采样率/声道/编码/打包微秒/码率）复用：配置完全相同的客户端共享一个编码器、一个 SSRC、一份
  datagram 扇出。最多 8 条不同配置的流，超出返回
  `stream_limit_reached`。
- 首条流的 SSRC 与本次 run 的数据面 SSRC 一致；后续流由流表分配。 **SSRC 是流身份，不是会话身份**；客户端首包钉住后，换 SSRC
  只能通过新会话。

## 5. dispatcher：编码线程

### 5.1 每流上下文

`AudioNetworkDispatcher` 为每条流维护一个 `StreamContext`：

- `stream_id`、`ssrc`、`packet_frames`（该流自己的 F）、`codec`；
- 切分器 `StreamPacketizer`、该流自己的帧缓冲、编码器（Opus 有状态，绝不跨流共享）；
- 交接队列 `EncodedFrameQueue`（32 槽）；
- 发送侧 pacing 状态与 wire seq 游标。

上下文按流表 `generation` 做增量重建：只有 `stream_id` + F + codec 都匹配的幸存流才原样复用（保留队列、游标、wire
seq、pacing 相位）；新流才构造。新流从块环当前写入位置起步，不回头播历史；建流之前的源跳变不补
marker。全量重建会让幸存流丢掉已编码未发送的帧并重置编码器/ pacing，产生可闻空档，因此不使用。

### 5.2 编码循环

编码线程是数据驱动的：只要某条流在环里还有 ≥F 帧就继续切；所有流都没有整帧时，在
`wake_generation_` 上等待采集唤醒。

`encode_one` 的步骤：

1. `StreamPacketizer::next(ring, frame_buffer)` 按该流 F 切一帧。若读者游标已被环覆盖，切分器跳到最旧可读帧并记 `resync`/
   `skipped_frames`，不永久卡住。
2. `media = ring.media_frame_at(first_frame)`；`frame.sequence = media / F`；
   `frame.timestamp = u32(media)`。媒体帧包含源跳变，因此 ts 可以向前跳，而内容 wire seq 仍由发送侧连续分配。
3. PCM：编码器是直通，payload 就是该帧 PCM。Opus：用该流自己的编码器重新编码。
4. 编码失败（空 payload）计数后 **继续前进**，不重试同一帧，避免卡死。
5. 入 `EncodedFrameQueue`；队列满丢最新帧并计数。

### 5.3 源跳变 marker（PT=98）

源跳变必须让接收端知道“这是源时钟前进，不是丢包”，否则客户端会把切歌/停采误判为网络缺口。当前实现：

- 编码线程为每条流比较块环的 `total_skipped_frames()` 与上次值。累计值增长即表示源发生过跳变（切歌缺口或静默 tick），设置
  `marker_pending` 并记录当前媒体时钟前沿
  `media_frame_at(written_frames())`。
- 静默期按墙钟节流：约 100ms 最多一条 marker，携带最新媒体位置。
- 内容恢复时，在编码后的第一帧入队 **之前**立即 flush 待决 marker（不受节流限制），并让它携带该帧的媒体位置，保证客户端先收到“源时钟跳到这里”，再收到音频。
- marker 与音频共用同一条 `EncodedFrameQueue`，因此顺序由队列保证；marker 是零负载单分片 PT=98， **不占内容 wire seq 空间**
  ，也不计入 `frames_broadcast_`（那是音频帧计数）。

## 6. dispatcher：发送线程

### 6.1 pacing

- 发送线程注册 MMCSS Pro Audio。Windows 上优先用
  `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` 的 waitable timer；老系统退化为
  `timeBeginPeriod(1)` + `sleep_until`；Linux/Android 直接用 `sleep_until`。
- 每条流的周期 = `F × 1e9 / sample_rate` ns。发送线程取所有流中最早的 `next_send` 作为下一次唤醒时刻；没有流或全部未到期时短睡
  1ms。
- 每流每次醒来按 `next_send` 追赶：一次最多补发 `DISPATCH_MAX_CATCHUP_BURST = 5` 帧恢复相位；晚醒超过上限且队列里仍有帧未发时，把
  `next_send` 钉到 `now + period` 并记
  `phase_resets`（正常应为 0）。队列空只是编码侧还没产出，不算丢拍。
- 编码与发送解耦的意义：Opus 编码慢只阻塞编码线程，不会拖住 PCM 1/2ms 流的发送节拍。队列深度不引入稳态延迟——发送时刻由
  pacing 决定，队列只是预编码帧候车。

### 6.2 分片与 wire 头

- 每个 datagram 的 payload 上限 1400 字节（IPv6 路径 MTU 预算再留隧道余量）。
- 一帧的 payload 上限 8192 字节；超过 1400 字节的帧拆成多个 datagram， **同帧所有分片共享 timestamp**，分片头给出
  `frag_index`/`frag_count`；接收端按 `(ssrc, timestamp)` 重组。
- 线上头 = 12 字节 RTP 风格头（大端：V=2、PT、seq u16、timestamp u32、SSRC u32）+ 2 字节分片头 = 14 字节。
- PT：96 = PCM-LE 裸流，97 = Opus 编码包，98 = 时钟 marker。M 位恒 0，协议不用它做断流信令。
- **wire seq 是纯游标**：每个内容 datagram 严格 +1，跨分片、跨帧都不重锚；媒体跳变只在 timestamp 表达。首帧只负责锚定起点（RTP
  允许任意初始 seq），此后永不重锚。接收端不靠 wire seq 做帧身份，帧身份 = 以首帧为基准的 `(timestamp − base) / F`。
- 每帧 payload 的长度预算由该流 codec 的编码结果决定；分片数 = `ceil(payload/1400)`，单分片帧写 `(0,1)`，解析路径唯一。

### 6.3 扇出

- 同一条 datagram 只发给订阅了该 `stream_id` 的会话；`stream_id == 0` 的旧式会话走全广播。
- 目标集合来自 `SessionManager` 的不可变快照，按会话地址族选择对应 `UdpTransport`。
- 每个目标 endpoint 一条 TxLane（64 datagram SPSC）。外部生产者入队满时 drop-newest；strand 本地入队满时
  drop-oldest；in-flight datagram 由完成回调独立持有，不被溢出策略移除。慢客户端只影响自己的 lane。
- `frames_without_clients` 计数“这一帧广播时一个接收者都没有”，用于区分“编码在跑”与“没人要”。

## 7. 控制/会话所有权

- `ServerRuntime` 拥有会话格式、F、采集管理器、时间线、块环、流表、dispatcher、UDP 与控制面。这些对象的构造/启动顺序由
  `start()` 固定（见 §9）。
- `ControlServer` 在自己的线程上处理连接与握手；`StreamTable` 的 join/leave 只在控制线程执行。它只决定“有哪些流、谁订阅谁”，不碰
  PCM、编码器或网络 IO。
- 流表变更通过原子 `generation` 通知 dispatcher；编码/发送线程各自在需要时取快照并增量重建上下文。控制线程与两个 worker
  之间不共享可变普通成员。
- 会话格式、采样率、声道在建流后不可变；第二条流可以换 codec（以及在本能力下换打包时长；只给 codec 不给时长时使用该 codec 的
  per-codec 默认），但 **不能**换采样率/声道。拒绝是结构化的（codec/采样率/声道/打包时长/码率/帧过大/流数上限），不做静默降级。
- 采集设备的运行期错误与切换由 `CaptureManager` 管理；ServerRuntime 只在控制 tick 上驱动
  `service_capture_switching()`，采集 RT/事件线程只置原子标志/状态。设备错误不再直接把 Server 判成 `Degraded`：
  `DeviceDisconnected` 走切换事务，其余后端错误才保持 `Degraded` 语义。
- 音频只走 UDP；TCP 控制面只承载信令，不承载任何音频帧。

## 8. 背压、队列与溢出策略

所有跨线程缓冲都是固定容量 + 明确溢出策略；没有无界队列，也没有“队列满了就阻塞采集 RT”。

| 缓冲/约束        | 容量或阈值            | 满/溢出策略                                   | 说明                                         |
|------------------|-----------------------|-----------------------------------------------|----------------------------------------------|
| 块环             | 9600 帧（≈200ms@48k） | 覆盖最旧；落后读者由切分器 resync             | 环是“已写入未被各流取走”的积压窗口，稳态近空 |
| 每流编码帧队列   | 32 槽                 | drop-newest                                   | 只装预编码帧；深度不引入稳态延迟             |
| 发送追赶         | 每次唤醒最多 5 帧     | 超过则钉回相位，`phase_resets++`              | 晚醒小突发由接收端抖动缓冲吸收               |
| 每目标 TxLane    | 64 datagram           | 外部入队 drop-newest；strand 本地 drop-oldest | 每目标独立，慢客户端不影响别人               |
| UDP 内核收发缓冲 | 各 64 KiB             | 内核丢包                                      | 吸收调度/网络突发，不是协议缓冲              |
| 采集 SRC scratch | 约 100ms 输出         | 输入未整块消费时计数/告警                     | 正常应吃得下；不吃满是配置/几何问题          |
| 流表             | 最多 8 条不同配置的流 | 结构化拒绝 `stream_limit_reached`             | 客户端数量少，流数必须有界                   |
| 采集块 QPC 缺口  | 单次 skip ≤ 1s        | 超出部分由后续 tick 逐拍表达                  | 防病态 QPC 巨跳                              |
| marker 节流      | 约 100ms 一条         | 内容恢复前待决 marker 立即 flush              | 保证“跳变注解先于其后音频”                   |

共同规则： **容量只覆盖抖动/突发，不用队列深度换稳定性**。任何“等更多数据再说”的缓冲都会把延迟加到端到端链路上，文档不得把它描述成“更稳”。

## 9. 启动与停止

### 9.1 启动顺序（摘要）

1. 解析会话格式、F、采集格式与流 profile；逐项校验（格式、F 下限、profile、端口、超时）。
2. 创建 reaper 状态；逐族绑定 UDP（控制面与数据面共用族绑定地址）。钉住具体地址的族绑定失败 ⇒ 启动失败；通配默认的族失败 ⇒
   该族降级不可用并告警，另一族继续。
3. 启动 UDP 接收循环。
4. **先**创建块环并接给 dispatcher，再创建流表并设置 dispatcher 的流上下文。块环/流表必须在采集 RT 与 dispatcher
   线程启动之前就绪，避免 RT 解引用空 optional 或 worker 读旧环。
5. 启动 dispatcher 的 encode/send 线程。
6. 创建 SRC（如需要）并预分配 scratch，然后启动采集；采集启动后再校验实际格式。
7. 构建并启动控制面，起 control worker 线程；最后把 runtime 置为 `Running`，调度 session reaper。

启动失败走统一 `stop_locked()`，已创建的资源按停止顺序回收；runtime 对象不可再次 `start()`。

### 9.2 停止顺序

```text
Stopping
  → control.shutdown()（停止接受连接与信令）
  → control thread request_stop + join
  → cancel reaper timer
  → dispatcher.stop()（encode/send 两个 worker request_stop + join）
  → udp.stop()
  → capture.stop()（最后切断生产者）
  → sessions.clear()
  → Stopped
```

先停发送侧再停采集：teardown 窗口里不再有新客户端拿到“永远不会出声”的会话，也不会让数据面比会话活得更久。采集最后停，保证停止过程中块环不再有新写入。

## 10. 已知限制

以下都是当前实现的真实边界，不是待办清单；不要把它们写成“已解决”。

1. **采集引擎周期是 loopback 的硬地板**：loopback 拿不到 `IAudioClient3` 的最小周期，约 10ms 的引擎周期决定了采集侧延迟下限；这不是靠调
   target 能消掉的。
2. **采集 RT 上仍有非严格实时操作**：`publish_from_realtime()` 的 `notify_one()` 在部分标准库实现上不是 lock-free；WASAPI
   采集的 `DATA_DISCONTINUITY` 日志只在
   `AQUA_SERVER_RT_DEBUG_LOG` 打开时存在，打开后是同步写日志，不能作为性能基线。
   `notify_one` 在故障/切歌时成簇触发，是 xrun 的潜在来源，未移除。
3. **源断档是采集侧残余**：服务端只推进媒体时钟，不补样本；客户端只能掩盖/静音。代表性实网中采集侧占产品 miss 约
   54%，是用户接受的残余（见 [status.md](status.md)）。加大块环或加重试不恢复已丢失的内容。
4. **Opus 不做丢包恢复**：编码器 DTX=0、INBAND_FEC=0，复杂度 5；没有 FEC/NACK/RTX。Opus 流丢包由客户端 PLC 掩盖，不恢复原始样本。
5. **编码帧队列满丢最新帧**：编码线程短暂落后于发送 pacing 时，后到的预编码帧被丢弃；诊断看
   `dropped_frames`。这不等于网络丢包，但同样会造成缺口。
6. **块环覆盖是静默丢数据**：某条流的切分器被调度延迟超过环容量时，旧帧被覆盖，切分器 resync 并跳过；正常稳态环近空，不应发生。
7. **没有自适应码率/动态 codec 切换**：codec 与码率是用户/会话选择，运行期不因网络状况改变。
8. **Android/macOS 没有采集**：AAudio 只用于播放；Android/macOS Server 启动会在采集后端不可用时失败；Linux 使用 PipeWire。
9. **采集切换有生产者空档**：切换事务是 break-before-make，旧流 stop、新流 start 之间没有采集生产者；客户端靠抖动缓冲吸收这段空档，服务端不补样本、不重置
   seq。
10. **到达时间戳的用户态底噪不在服务端**：服务端只提供 QPC 锚点；客户端到达时间戳包含 transport strand
    排队延迟，属于客户端观测口径（见 [client_playback.md](client_playback.md)）。

## 11. 源码入口

| 职责                                               | 入口                                                                                                              |
|----------------------------------------------------|-------------------------------------------------------------------------------------------------------------------|
| Server 总装、启动/停止                             | `aqua_core/src/runtime/server_runtime.cpp`、`aqua_core/include/aqua/runtime/server_runtime.h`                     |
| Server 采集回调、SRC 与块龄记账                    | `aqua_core/src/runtime/server_runtime_capture.cpp`                                                                |
| Server 采集错误与设备切换服务                      | `aqua_core/src/runtime/server_runtime_switching.cpp`                                                              |
| Server reaper、逐族 UDP 健康与 stream 释放         | `aqua_core/src/runtime/server_runtime_reap.cpp`                                                                   |
| Server 诊断快照                                    | `aqua_core/src/runtime/server_runtime_diagnostics.cpp`                                                            |
| 编码/发送两个 worker、流上下文、marker、分片、扇出 | `aqua_core/src/runtime/audio_network_dispatcher.cpp`、`aqua_core/include/aqua/runtime/audio_network_dispatcher.h` |
| 采集时间线、QPC 缺口、静默 tick                    | `aqua_core/include/aqua/audio/capture/capture_timeline.h`                                                         |
| 块环、跳变历史、媒体时钟                           | `aqua_core/include/aqua/audio/buffer/audio_block_ring.h`、`aqua_core/src/audio/buffer/audio_block_ring.cpp`       |
| 每流切分器                                         | `aqua_core/include/aqua/audio/buffer/stream_packetizer.h`、`aqua_core/src/audio/buffer/stream_packetizer.cpp`     |
| 编码帧队列                                         | `aqua_core/include/aqua/audio/buffer/encoded_frame_queue.h`                                                       |
| PCM/Opus 编解码边界、帧长白名单                    | `aqua_core/include/aqua/audio/codec/media_codec.h`、`aqua_core/src/audio/codec/media_codec.cpp`                   |
| WASAPI 采集后端                                    | `aqua_core/src/audio/capture/wasapi/wasapi_audio_capture.cpp`                                                     |
| 采集管理器与切换事务                               | `aqua_core/src/audio/capture/capture_manager.cpp`                                                                 |
| 流表与流键校验                                     | `aqua_core/include/aqua/net/control/stream_table.h`、`aqua_core/src/net/control/stream_table.cpp`                 |
| 控制面握手/会话                                    | `aqua_core/src/net/control/control_server.cpp`                                                                    |
| 队列容量、marker 节流、追赶上限                    | `../aqua_core/include/aqua/config/runtime_config.h`                                                               |
| UDP payload/帧上限、端口、心跳                     | `../aqua_core/include/aqua/config/network_config.h`、`aqua_core/include/aqua/net/udp/network_frame.h`             |
