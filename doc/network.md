# Aqua 网络

本文件是网络域的唯一说明：控制面（TCP，自有二进制协议 v1）、UDP 数据面的 wire 格式与
分片/重组、会话与流表、地址族、存活判定、传输队列与安全边界。系统级线程/所有权见
[architecture.md](architecture.md)；服务端采集、切帧、编码与 pacing 见
[server_audio_path.md](server_audio_path.md)；客户端收包后的窗口、控制与掩盖见
[client_playback.md](client_playback.md)；设备切换见 [devices_and_switching.md](devices_and_switching.md)。

行为以本文件列出的源码入口为准。可调的默认值/上限统一记录在 [configuration.md](configuration.md)，
并在对应头文件中定义；本文件为解释协议与判定语义引用其中关键值，不另立一套数值表。

## 1. 两个平面与地址模型

| 平面   | 传输                  | 职责                                                     | 不承载               |
|--------|-----------------------|----------------------------------------------------------|----------------------|
| 控制面 | TCP，每客户端一条连接 | 建立/断开会话、协商流、下发会话参数、Keepalive 存活判定  | 音频、服务端主动推送 |
| 数据面 | UDP，每族一条 socket  | 音频 datagram（RTP 风格 + 分片）、Heartbeat/HeartbeatAck | 会话状态、路由表     |

- **音频恒走 UDP，TCP 只承载信令。** 协议不定义 TCP 媒体通道；未知消息类型统一按
  `Error(InvalidArgument)` 拒绝。
- 服务端按 **地址族**分别绑定：每个启用的族一条 TCP acceptor、一条 UDP socket，同一族的两条面共用同一个绑定地址；TCP 与 UDP
  的端口分别配置（默认同号，因为两者属于不同的协议空间）。
- 数据面地址 **不由服务端下发**：客户端把控制连接对端的地址作为 UDP 目标，只使用 `ConnectAck`
  里的 `udp_port` 覆盖端口。`--udp-port-override` 也只覆盖端口，不覆盖地址；地址族因此在客户端配置期就唯一确定。
- 客户端只接受 IP 字面量，不解析 DNS。`--server-ip` 同时是控制面目标和（取控制连接远端地址的）
  数据面目标来源，所以必须是具体、可路由、与自身族一致的字面量。
- IPv6 link-local 的 zone（`%<ifIndex>`）是逐主机本地的接口索引， **不上 wire**：服务端绑定 link-local 时必须自带 zone；客户端的
  `--server-ip` 必须自带自己的 zone，数据面目标沿用同一个 scope。两端都缺 zone 时在配置期明确失败，不把包发向内核无法路由的目标。
- 通配绑定（`0.0.0.0` / `::`）会把该族的控制面与数据面一起开到本机所有接口（包括 VPN/TUN）。只允许某网段访问时必须显式 pin
  具体地址。

地址族的完整规则见 §7。

## 2. 控制面 wire（v1）

### 2.1 帧格式

控制面是 **自有二进制协议**，不是 gRPC；当前唯一线上版本是 **v1**。

```text
帧 = 8 字节帧头 + body
  [0..1] magic      0x4152（'A''R'，小端）
  [2]    version    1
  [3]    type       MessageType
  [4..7] body_len   小端 u32，不含 8 字节帧头，上限 4096
  [8..]  body
```

- 全部多字节整数为 **小端定宽**；字符串编码为 `u16 长度 + UTF-8 字节`（长度不含长度字段本身）。
- 帧头校验 magic / version / body_len 三者任一不符即拒绝。服务端直接关闭连接（此时它连对端在说什么都无法可靠判断），客户端得到
  `MalformedReply` 或 `IoFailed`；版本不匹配没有协商，也没有 “请升级”错误帧。
- 帧头合法但 `type` 未知时，服务端回 `Error(InvalidArgument)`；body 解码失败则按具体请求返回
  `InvalidArgument`（Connect 是 `ConnectAck`，其余见 §2.2）。
- 严格解码：字段不足、长度越界、枚举未知、 **尾部有多余字节**一律拒绝。控制面是唯一的输入边界，不做宽松解析。
- 一条 TCP 连接 = 一个客户端。请求/响应 **严格交替**：服务端在 `async_write` 完成后才重新挂读，因此同一连接上不会出现两个在途写；协议不需要消息
  id，也不支持服务端主动推送。

### 2.2 消息/操作码清单

| type | 名称          | 方向 | body（按线上顺序）                                                                                                                                                                                                                                                 | 状态             |
|-----:|---------------|------|--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|------------------|
|    1 | Connect       | C→S  | `client_name(str)` + `capabilities(u32)` + `desired(WireStreamKey)` + `acceptable_count(u8)` + `acceptable[WireStreamKey]` + `max_datagram_bytes(u32)`                                                                                                             | 当前             |
|    2 | ConnectAck    | S→C  | `status(u8)` + `session_id(u32)` + `udp_port(u16)` + `format` + `frame_count(u32)` + `codec(u8)` + `detail(str)` + `stream_id(u32)` + `ssrc(u32)` + `packet_us(u32)` + `opus_bitrate_kbps(u32)` + `reject_reason(u8)` + `server_can_count(u8)` + `server_can[str]` | 当前             |
|    3 | Disconnect    | C→S  | `session_id(u32)`                                                                                                                                                                                                                                                  | 当前             |
|    4 | DisconnectAck | S→C  | `status(u8)`                                                                                                                                                                                                                                                       | 当前             |
|    5 | Keepalive     | C→S  | `session_id(u32)`                                                                                                                                                                                                                                                  | 当前             |
|    6 | KeepaliveAck  | S→C  | `status(u8)` + `session_valid(u8)`                                                                                                                                                                                                                                 | 当前             |
|    7 | Error         | S→C  | `status(u8)` + `detail(str)`                                                                                                                                                                                                                                       | 当前（通用拒绝） |

`session_valid` 是规范布尔值，只接受 0/1；其它取值按畸形 KeepaliveAck 拒绝。

- `format` 的线上布局 = `encoding(u8)` + `channels(u16)` + `sample_rate(u32)`，共 7 字节。
- `WireStreamKey` 共 18 字节：`codec(u8，枚举值 +1，0 = 不指定)` + `encoding(u8)` +
  `sample_rate(u32)` + `channels(u32)` + `packet_us(u32)` + `opus_bitrate_kbps(u32)`。
- 字符串上限：`client_name` 128 字节，`detail` 256 字节，`server_can` 每条 96 字节且最多 4 条；
  `acceptable` 最多 4 条。超限在编码端失败或在解码端拒绝，不静默截断。
- `ConnectAck` 同时用于成功和失败：失败时 `status != Ok`，用 `reject_reason`、`detail`、
  `server_can` 说明原因；失败响应不构成可用的数据面参数。
- `capabilities` 当前只定义 `kOpus = 1<<0`，服务端仅记录该字段，不用于裁剪或拒绝； codec 选择由 `WireStreamKey` 协商与双方
  profile 校验决定。
- `max_datagram_bytes` 线上存在，但当前服务端协商不使用该值；服务端按自己的 datagram/帧上限处理（见 §10.2）。

状态码：

| 值 | 名称            | 当前是否由服务端发出 | 语义                                                                                         |
|---:|-----------------|----------------------|----------------------------------------------------------------------------------------------|
|  0 | Ok              | 是                   | 成功                                                                                         |
|  1 | InvalidArgument | 是                   | 字段/请求非法、协商拒绝、空 `client_name`、连接已有会话、Disconnect/Keepalive 会话归属不符等 |
|  2 | Internal        | 是                   | 服务端内部错误（如 session id 空间耗尽）                                                     |

### 2.3 服务端解析与连接

- 每条连接只保存自己的 `session_id` / `stream_id`（诊断与 Disconnect / Keepalive 归属校验用）；连接状态只在
  `ControlServer::run()` 的线程访问。
- 读包路径：先读 8 字节头 → 校验/切分 → 按 `body_len` 读 body（固定 4 KiB 缓冲）→
  `handle_frame`；body_len 为 0 时直接处理空 body。
- 每条连接只对应一个会话槽：只允许一个 **存活**会话；重复 Connect 返回 `InvalidArgument`。上一会话已被 reaper 回收后，同一连接可以重新
  Connect。
- `ControlServer` 拥有自己的 `io_context`、acceptor；连接对象由 `shared_ptr` 自持（回调期间保活）。
  `run()` 只应在一个线程调用，所有连接状态只在该线程访问；`start()` / `shutdown()` 可从其它线程调用。
  `SessionManager` 自身线程安全（shared_mutex + 原子计数），`StreamTable` 的写侧只在控制线程（§4.3）。
- 会话/流表由 `ServerRuntime` 持有，控制面只持有引用/裸指针；数据面热路径读取不可变快照或
  `generation()`，跨线程写只经 `SessionManager` 的锁或各自的 strand 串行域，不共享裸可变普通成员。
- 服务端不主动发 Keepalive 或推送；客户端消失只能由 TCP 关闭或超时发现。

### 2.4 客户端解析

- `ControlClient` 用同步请求语义：写一整帧 → 读 8 字节头 → 读 body → `split_frame` 校验总长度。 socket 处于非阻塞模式，读写前用最多
  50ms 的 poll 切片检查 2 秒 deadline 与 stop/abort；对端不回复不会无限阻塞，`stop_keepalive()` 也不必等满 socket IO 超时。
- `connect_to_server` / `connect` / `disconnect` 用同一把 `io_mutex_` 串行化；Keepalive 线程与
  主线程共用这把锁，因此同一条连接上不会有两个并发请求。
- Connect 路径上，回复类型不符、body 解码失败、尾部多余字节都归为 `MalformedReply`；
  `ConnectAck.status != Ok` 归为 `Rejected`（带上 `reject_reason` / `detail` / `server_can`）。 Disconnect 的畸形回复只返回
  `false`，Keepalive 的畸形回复只跳过本周期，都不升级为致命错误。

## 3. 会话生命周期

### 3.1 状态

`SessionManager` 只保存当前仍存在的会话，不维护 Closed/Expired 历史。每个会话有两层状态：

| 状态        | 含义                                                    | endpoint                           | 能否收音频           |
|-------------|---------------------------------------------------------|------------------------------------|----------------------|
| `Created`   | Connect 已分配 `session_id`，还没收到合法 UDP heartbeat | 无                                 | 否                   |
| `Connected` | 已收到合法 heartbeat，endpoint 与族已钉住               | 有（最近一次 heartbeat 的 sender） | 是（仅对应流的扇出） |

会话记录包含：`session_id`、客户端自报的 `name`（仅展示）、`endpoint`、数据面 `family`、 Connect 期观测到的 `expected_family`
（仅供逐族健康记账）、绑定的 `stream_id`、`created_at`、
`last_seen`、`state`。`expected_family` 不参与路由；真正生效的族由首个 heartbeat 落在哪条 socket 上决定。

### 3.2 Connect / Disconnect / Keepalive

```text
Client                                      Server
  │── TCP connect ──────────────────────────►│
  │── Connect(name, caps, desired[]) ───────►│ 创建 session（Created）
  │                                          │ 可选：流表协商 + 绑定 stream_id
  │◄──────────── ConnectAck(session, stream) ─│
  │── UDP Heartbeat(session_id) ────────────►│ Created → Connected，钉住族/endpoint
  │◄──────────── UDP HeartbeatAck ────────────│
  │── TCP Keepalive ────────────────────────►│ 刷新 last_seen
  │◄──────────── KeepaliveAck(valid=true) ────│
  │◄══════════ UDP Audio（该 stream） ═════════│
  │── Disconnect ───────────────────────────►│ 删除 session + 释放流引用
  │◄──────────── DisconnectAck(Ok) ───────────│
```

- **Connect**：校验 `client_name` 非空；用控制连接的 acceptor 族创建会话；`session_id` 为非零 u32 随机值（不是认证 token，见
  §9）。若服务端配置了流表，随后按 §4 协商；协商失败会删除刚创建的会话，返回结构化拒绝，不留下半开会话。
- **Disconnect**：只接受 **本连接自己建立的会话**（`session_id` 必须与连接记录的相同且非 0）；请求别人的 `session_id` 回
  `DisconnectAck(InvalidArgument)`，不删会话、不动流引用——否则一条控制连接就能销毁任意会话并释放其流订阅。归属正确时幂等：会话已被
  reaper 回收也回
  `DisconnectAck(Ok)`（只记 warning）；流引用按 **被删除会话自身记录的 `stream_id`** 释放，而不是按连接上“最后记住的
  id”。删除后同时清空本地的 `session_id` / `stream_id`。
- **Keepalive**：只接受本连接自己的会话；请求别人的 `session_id` 回
  `KeepaliveAck(InvalidArgument)`，不刷新任何会话的 `last_seen`——否则同一条连接可探测任意
  `session_id` 是否存在（存活 oracle）。归属正确时只刷新 `last_seen`；不碰 endpoint、族、状态。会话已被 reaper 回收时回
  `KeepaliveAck(Ok, session_valid=false)`，客户端据此立即判死，不重试。
- 一个连接一个存活会话；客户端 runtime 一次运行只 Connect 一次。协议层允许上一会话被回收后在同一连接上重新
  Connect，但当前客户端不使用该路径（没有重连编排）。

### 3.3 控制面断开不等于会话立刻消失

`ControlServer::Connection::close()` 只关闭 TCP socket 并记录日志， **不会同步删除 SessionManager 里的会话**。因此：

- 客户端正常 `Disconnect` → 会话立即删除、流引用立即释放；
- 客户端 TCP 异常断开（崩溃、拔网线、被 kill）→ 会话保留到 `last_seen` 超时，由 reaper 删除；在删除前，数据面仍可能按旧
  endpoint 发包；
- 服务端优雅停止 → 关闭监听与连接、停止 UDP、清空会话；不会向客户端发送 Disconnect 通知，客户端靠自己的控制面/UDP 存活判定进入终态。

超时与判死的完整数值见 §8。

## 4. 流表与协商

### 4.1 流的身份与复用

一条流 = 一套 codec 配置 + 一个编码器 + 一个 SSRC + 一套 wire 序号。`StreamKey` 的字段：

```text
codec（PCM/Opus）
encoding（PCM_S16LE / F32LE / S24LE / S32LE / U8）
sample_rate
channels
packet_us（打包时长，微秒）
opus_bitrate_kbps（仅 Opus 有意义）
```

- `StreamKey` 完全相同 → 复用同一条流：不新建编码器、不换 SSRC，只是订阅者 +1；一份 datagram 扇出给多个会话。
- 不同配置各建一条流；一个服务端最多 **8 条不同配置的流**（`ServerCapabilities::max_streams`），超出返回
  `stream_limit_reached`。
- `stream_id` 从 1 起分配，0 表示无效/未绑定；SSRC 非零、本 run 内每流不同，首个流的 SSRC 与本次 run 的随机数据面种子一致。
- 最后一个订阅者离开即删除流条目；容量随即释放，但 `stream_id` 不复用（客户端应按应答值而不是推导值使用）。
- 一个会话只绑定一条流：`stream_id` 在 Connect 协商时确定，协议没有会话内切流/重新协商的消息。
- 流表只在 **控制线程**做 join/leave；dispatcher 的编码/发送线程只读 `generation()` 并在变化时取 `snapshot()`
  。这是控制面与数据面之间唯一的状态同步方式（见 §4.3）。

### 4.2 握手协商

`Connect` 的 `desired` 是首选，`acceptable[]` 是有序次选（最多 4 个）。字段值为 0 表示“不指定”，服务端用会话 profile
补齐；因此客户端在握手前不知道服务端采样率/声道也能表达“我要 Opus”这类意图。

服务端实际使用的协商函数是 `ControlServer` 内部的 `negotiate_session_stream()`（不是
`stream_table.h` 里那个通用协商 helper `negotiate()`，后者当前只有测试调用）。请求只给 codec、不给 `packet_us` 时，生产协商按该
codec 的 per-codec 默认时长补齐；请求与会话同 codec 时沿用会话实际时长。生产约束：

- **采样率与声道必须与会话一致**；第二流不能换采样率/声道，也不能触发重采样。
- **codec 可以不同**：PCM 会话可以同时提供 PCM 直通流与 Opus 重编码流，Opus 会话也可以提供 PCM 直通流；PCM 流要求 encoding
  与会话一致（不做位深转换）。
- **打包时长可以逐流不同**：服务端能力 `per_stream_packet_duration = true`，块环按流切帧； PCM 请求必须在
  0.5..100ms，取整后的实际包时长也必须 ≥0.5ms、每帧字节数 ≤8192、帧数 ≥16；Opus 必须落在 2.5/5/10/20ms 产品档位且
  `frame_count` 是合法 Opus 帧数（48kHz、1–2 声道、s16/f32 输入）。
- Opus 码率必须在服务端能力范围内（默认 6–512 kbps）；码率为 0 时服务端补默认值，不当作非法。桌面/Android 客户端的产品档位是
  32–320 kbps。
- 键值会先 **归一化**为实际打包时长再查重/建流：例如 44.1 kHz 请求 5 ms 与 4989 µs 折算后都是 220 帧，视为同一条流；
  `ConnectAck.packet_us` 回传实际值，客户端以它为准。

拒绝原因是结构化的：

```text
ConnectAck.status = InvalidArgument
  + reject_reason ∈ {codec_unsupported, rate_unsupported, channels_unsupported,
                     packet_duration_unsupported, bitrate_unsupported,
                     frame_too_large, stream_limit_reached}
  + detail（一句人话）
  + server_can[]（服务端实际能提供的配置，供 GUI/用户改参数）
```

`ConnectAck` 里的 `codec`、`frame_count`、`packet_us`、`opus_bitrate_kbps`、`stream_id`、`ssrc`
都是 **这条流**的实际值，不是会话值。客户端必须按应答构建解码器/播放窗口，不能按请求或会话 profile 猜。非零 `packet_us` 必须与
`frame_count / sample_rate` 重新推导值一致，否则握手按
`MalformedReply` 拒绝；旧的非协商路径允许 `packet_us=0`。

### 4.3 所有权与流表生命周期

- `ServerRuntime` 持有 `StreamTable`、`SessionManager`、`UdpServer`、`ControlServer` 与
  `AudioNetworkDispatcher`；声明顺序保证流表/块环比持有裸指针的 dispatcher、control 活得更久。
- `ControlServer` 不拥有流表，只持有一个裸指针（`ControlServerConfig::streams`）；未配置流表的旧/测试路径不协商，
  `ConnectAck.stream_id = 0`，数据面走全广播。
- `SessionManager` 持有会话到 `stream_id` 的绑定；绑定变化会重建“已连接会话”的不可变快照，下一次发包生效。
- dispatcher 按 `generation()` 做增量重建：`stream_id` + `packet_frames` + `codec` 都匹配的幸存流原样复用（保留队列、编码器、wire
  seq、pacing 相位）；只有新流才构造新编码器/SSRC 上下文。这样流表增删不会重置幸存流的时间线。
- 流表不感知采集设备切换：设备切换不改变流、SSRC、会话或块环；只影响采集端点本身。

### 4.4 设备切换与 resync 的边界

| 事件                                                         | 会话/流              | SSRC / wire seq / 媒体时间戳 | 客户端本地状态                                          | 控制面消息   |
|--------------------------------------------------------------|----------------------|------------------------------|---------------------------------------------------------|--------------|
| 采集设备切换（服务端）                                       | 不变                 | 不变                         | 不变                                                    | 无           |
| 播放设备切换（客户端）                                       | 不变                 | 不变                         | 不变                                                    | 无           |
| 客户端播放侧 resync（合成/测试路径，由 generation 变化触发） | 不变                 | 不变（新流才会换 SSRC）      | 重置 store/estimator/播放；不改 UDP SSRC 钉住与组装基准 | 无           |
| 新会话（进程重启、App 重新连接）                             | 新 `session_id`/新流 | 新 SSRC、新时间戳基准        | 重新学习                                                | 重新 Connect |

结论： **设备切换不重置 seq/时间轴，也不触发 resync**；resync 是客户端播放域的本地编排，生产环境没有会话内换 SSRC
的触发器（重发起 = 新会话 = 新 runtime）。播放侧细节见
[client_playback.md](client_playback.md)，设备侧预算见 [devices_and_switching.md](devices_and_switching.md)。

## 5. UDP 数据面 wire

### 5.1 音频头（14 字节）

```text
[0]      V=2, P/X/CC=0              0x80
[1]      M=0 | PT                   PT=96/97/98；M 恒 0
[2..3]   sequence                   u16 大端，每内容 datagram +1
[4..7]   timestamp                  u32 大端，媒体时钟（会话采样率）
[8..11]  SSRC                       u32 大端，每流一个
[12]     fragment_index             u8，本 datagram 在该帧内的下标（0 起）
[13]     fragment_count             u8，该帧拆成几个 datagram（≥1）
[14..]   payload                    媒体单元的一个分片（≤ 1400 字节）
```

- 音频头按 RTP 风格使用 **大端**；UDP 数据面里只有 Heartbeat/HeartbeatAck 是 5 字节小端（§5.6）。两者是两套独立编码，不要混用字节序。
- `V=2`、`P/X/CC=0`、`M=0` 是硬约束；不满足的 datagram 整包拒绝。协议用 PT 和 timestamp 表达媒体身份，不用 M 位做带外信令。
- 单分片帧也带 `(fragment_index=0, fragment_count=1)`，解析路径唯一。
- 每帧样本数 `F` 由控制面协商下发， **不在这 14 字节头里**；接收端用控制面给出的 F 和 timestamp 派生帧号（§5.4）。
- 音频 datagram 用首字节 `0x80` 识别；Heartbeat/HeartbeatAck 用首字节 1/2 识别。内部
  `PacketType::Audio = 3` 不是线上首字节，`PacketType::Invalid = 0` 也不出现在合法包中。

### 5.2 Payload Type

| PT | 含义        | payload                                                    |
|---:|-------------|------------------------------------------------------------|
| 96 | PCM 直通    | 会话编码的原始 PCM 字节（s16/f32/s24/s32/u8）              |
| 97 | Opus        | 变长 Opus 编码包，媒体时长恒为该流的 F，字节数由编码器决定 |
| 98 | 时钟 marker | **零负载、单分片**，只携带媒体时钟位置（timestamp）        |

除 96/97/98 外的 PT 一律拒绝；marker 带非零 payload、或多分片、或非 `(0,1)` 分片头也拒绝。 PT=98 的语义见 §5.7。

### 5.3 分片与重组

一帧可以跨多个 datagram，规则照 RTP payload 的常见做法：

- 发送端按 `payload ≤ 1400` 切片，`fragment_count = ceil(payload/1400)`；同帧所有分片共享
  `timestamp`，`sequence` 逐 datagram +1；除最后一片外每片都发满 1400 字节。
- 接收端以 `(ssrc, timestamp)` 为键重组；第 `i` 片的偏移固定为 `i × 1400`，分片头不携带偏移。非末片长度不是 1400
  的包被拒绝（否则缓冲空洞里的旧字节会被当成样本）。
- 未完成帧最多同时保留 8 个；超时时间由客户端按 `max(20ms, 2 × ptime)` 配置。缺片/超时的整帧丢弃，由播放侧掩盖，不做部分交付。
- 重复分片忽略；分片头自相矛盾（`fragment_count` 不一致、`index >= count`、`count == 0`）整帧作废。
- 一帧的 payload 上限 8192 字节（`UDP_AUDIO_MAX_FRAME_BYTES`），即最多 6 个 1400 字节分片。

### 5.4 序号与时间戳

- `sequence` 是 **纯游标**：每个内容 datagram 严格 +1，跨分片、跨帧都不重锚。首帧只负责锚定初始值（RTP 允许任意初始
  seq），此后不回拨。16 位回绕由客户端按 RFC 3550 附录 A 的半窗规则展开成 u64 扩展序号，内部一律用 u64。
- `sequence` 只做排序/丢包检测； **帧身份由 timestamp 派生**：以本流首个重组帧为基准，
  `frame_index = (ext_timestamp − base_timestamp) / F`，余数是采样级 sub-slot（细节见
  [client_playback.md](client_playback.md)）。用首分片 seq 当帧号会把一个整帧缺口数成 N 个，所以不用它做身份。
- `timestamp` 是媒体时钟：`已写入样本帧 + 累计跳过的内容帧`，再加一次本 run 的随机 RTP 偏移。同帧所有分片共享同一个
  timestamp；源内容缺口（切歌/停采）表现为 timestamp 向前跳，而不是伪造样本。设备切换不重置时间轴。
- `timestamp` 回绕按 32 位半窗展开；早于本流首个重组帧的包视为陈旧并丢弃，避免把负方向映射成巨大前跳。
- marker 的 `sequence` 只按媒体帧量化（`media / F` 的低 16 位）作注解， **不占内容 seq 空间**；接收端在展开内容序号之前按
  PT 分流，不把它写进内容序号基准。

### 5.5 SSRC 与流身份

- SSRC 由服务端按流分配：非零、每流不同。`ConnectAck.ssrc` 非零时客户端在**收包开始之前**就钉住 SSRC（错误首包
  不能抢先成为流身份）；只有 `ConnectAck.ssrc == 0`（旧服务端回退）才退化为"首个通过校验的音频包上钉住"。此后
  SSRC 不等的包丢弃（计入 `unexpected_sender_datagrams`）。SSRC=0 一律丢弃。
- 客户端用 HeartbeatAck 的 **实际 sender endpoint** 学习对端（不要求它等于控制连接推导出的地址，以兼容 IPv6
  隐私地址/多地址/NAT）；音频来源必须是已学习 endpoint，或 SSRC 命中已钉住的流（命中时重新学习 endpoint，用于服务端上游地址变化的场景）。
- 端口/地址变化（漫游、NAT 重绑）由 heartbeat 刷新；SSRC 变化表示 **新流**，不是同一流的漂移。生产环境没有会话内换 SSRC
  的触发器；重发起 = 新会话。

### 5.6 Heartbeat / HeartbeatAck

```text
[0]     type          1 = Heartbeat（C→S），2 = HeartbeatAck（S→C）
[1..4]  session_id    u32 小端
```

- client→server 只有一种包：Heartbeat。它同时完成两件事：首包建立 association （`Created → Connected`，记录 endpoint/族），之后刷新
  endpoint（NAT/漫游），但 **不刷新
  `last_seen`**。
- 服务端对每个合法 heartbeat 都尝试回 HeartbeatAck：首包是建连确认，之后是路径探活回执。未知 session、非法
  endpoint、族粘性冲突等拒绝路径 **不回 ACK**。
- ACK 是应用层、不可靠的（和音频共用发送队列；队列满时可能被丢）。客户端按“连续未收到 ACK 的周期数”判死，而不是等某一包重传。
- 音频、HeartbeatAck 等 client→server 的非 heartbeat datagram 服务端一律计入
  `non_heartbeat_datagrams` 并丢弃；服务端不接收音频。

### 5.7 时钟 marker（PT=98）

marker 是源时钟的 **零负载注解**，不是内容，也不是断流信令：

- 服务端编码侧比较块环的累计跳过帧数；增长即表示源发生过跳变（切歌缺口或静默 tick）。静默期按墙钟节流到约 100 ms
  一条，携带最新媒体位置；内容恢复前，待决 marker 在恢复后的第一帧入队 **之前**立即 flush，保证“先注解跳变，再发音频”。marker
  的 timestamp 与音频一样加本次 run 的 RTP 偏移，处在同一媒体坐标系。
- marker 与音频共用同一条 `EncodedFrameQueue`，顺序由队列保证；它是单分片、零 payload 的 PT=98 包，不推进内容 wire
  seq，也不计入音频帧计数。
- 客户端通过 endpoint/SSRC 校验后按 PT 分流：不展开内容序号、不进 FrameAssembler、不进 PacketStore、不喂内容缺口统计；只上报
  marker 观测 tap，供源时钟跟踪与“源断档 vs 网络丢包” 判别。播放侧如何使用 marker
  见 [client_playback.md](client_playback.md)。
- marker 没有重传/冗余通道：丢失超过一定周期后，源跳变可能被误判为网络缺口（见
  [known_issues.md](known_issues.md) 与 client_playback 的限制说明）。

### 5.8 datagram 上限与解码边界

- 单 datagram 的音频协议上界 = `12(RTP) + 2(分片头) + 1400(payload) = 1414` 字节；超过即判 malformed。一帧的 payload 上限
  8192 字节，由多个 datagram 承载。
- 1400 的来历：不让单个 datagram 触发 IP 分片。IPv6 路径 MTU 1500 − 40 (IPv6 头) − 8 (UDP 头) − 14 (RTP+分片头) = 1438，再留
  38 字节给 GRE/IPIP/PPPoE/VPN 等封装余量。发送端不做路径 MTU 探测；解码上界 1414 使发送侧不会产生需要 IP 分片的
  datagram，接收侧对超过 1414 的包判 malformed。
- 分片重组后的 payload 仍受协商上限约束：PCM 必须精确等于期望字节数，Opus 必须非空且不超过 1400 字节；不能利用“多分片”绕过单帧尺寸门。
- 接收缓冲是 64 KiB，必须覆盖 UDP 理论最大 payload（65507），否则 Windows 的 `WSARecvFrom`
  会返回 `WSAEMSGSIZE`，被当成收包错误并驱动整族退避；协议上界 1414 只用于解码校验，不能拿它缩缓冲。
- 解码严格拒绝：空 datagram、首字节不是 0x80 且不是 Heartbeat/HeartbeatAck、M=1、未知 PT、
  `fragment_count=0`/`index>=count`、音频零 payload、marker 非零 payload 或多分片、超长 payload、 Heartbeat 长度不是 5。

## 6. 传输、背压与扇出

### 6.1 每目标 TxLane

数据面发送不经过全局锁队列，而是 **每个目标 endpoint 一条独立 lane**：

```text
外部发送线程（server = dispatcher send worker；client = ioc 线程）
  → SPSC 环（64 datagram，容量为 2 的幂）→ strand 发送泵 → async_send_to
strand 上的调用方（如 heartbeat ACK）
  → strand 本地 deque → 同一个发送泵
```

- 外部生产者入队：环满 `drop-newest`（无锁 SPSC 下生产者不能动消费者持有的头槽）；strand 本地入队：`drop-oldest`。in-flight
  datagram 由完成回调持有，永不被溢出策略移除。
- 溢出只影响该目标：慢客户端只拖延自己的 lane，不头端阻塞其它客户端/其它族。
- 队列只持有 `shared_ptr<const vector<byte>>`；同一份编码后的 datagram 可以零拷贝扇出给多个 lane，不逐包复制 payload。
- 发送路径不做流控/背压：队列满就丢弃并计数（`tx_dropped`），不会让编码线程等待队列空间，也不会把队列深度变成稳态延迟。
- lane 注册表锁只在查找/建 lane/统计/关闭时短暂持有；发送泵与完成回调直接捕获 lane，不取该锁。
- 每条 transport 同一时刻至多一个外部生产者线程（server 是 dispatcher 的发送 worker，client 是 ioc 线程）；这是 SPSC
  契约成立的前提。

### 6.2 pacing 与扇出

- 服务端发送由 `AudioNetworkDispatcher` 的 send worker 按每条流自己的周期 pacing：周期 =
  `F / sample_rate`，晚醒时最多补发若干帧，超过上限则钉回相位。编码、切帧、编码队列细节见
  [server_audio_path.md](server_audio_path.md)；本节不重复。
- 扇出目标是 `SessionManager` 的不可变已连接会话快照（`shared_ptr<const vector>`，允许短暂陈旧）；按会话记录的数据面
  `family` 选择对应族的 transport。
- 生产中每条流只发给会话 `stream_id` **精确相等**的会话；未绑定的 `stream_id=0` 会话不接收该流的音频。只有未配置流表的旧/测试路径才走全广播。（
  `UdpServer::broadcast_to` 的头注释与实现有出入，见 §10.2。）
- 计数 `frames_without_clients` 表示“这一帧广播时一个接收者都没有”，用于区分“编码在跑”与 “没人订阅”。

### 6.3 收包路径与错误退避

- 每个 `UdpTransport` 的 socket、接收 handler、发送泵、完成回调都只在自己的 **strand** 上执行； server 启用两族时有两条独立
  transport/strand，client 只有一条。
- 接收缓冲预分配；`async_receive_from` 成功收包后在同一 strand 调用上层 handler，handler 抛出的异常被捕获，不终止接收循环。
- 连续收包错误达到 8 次后延迟重新武装接收：5 ms 起步、指数退避（当前实现最高约 160 ms；配置里的 250 ms
  上限受位移封顶限制）；成功收包即清零。偶发的 ICMP unreachable 被单独计为
  `rx_unreachable`，不计入 `rx_errors`；只有持续错误才退避。
- 固定 UDP listener 不启用 `SO_REUSEADDR`，采用单一 owner 模型；内核收发缓冲各 64 KiB，用于吸收调度/网络突发，不是协议缓冲。
- IPv6 socket 强制 `v6_only=true`；`::ffff:` 表示法不会进入系统（见 §7）。

### 6.4 ACK、丢包与健康信号

- 数据面 **没有音频 ACK/NACK/RTX/FEC**。唯一的应用层 ACK 是 HeartbeatAck，它只说明“该 session 的 heartbeat
  到达并被接受”，不确认任何音频包。
- 丢包/晚到只能由客户端根据帧序号/到达时间推断；服务端没有逐包反馈通道。客户端的分类、
  掩盖与重锚见 [client_playback.md](client_playback.md)，诊断字段见 [diagnostics.md](diagnostics.md)。
- 服务端传输统计（`rx_packets`、`tx_packets`、`tx_dropped`、`tx_errors`、`rx_errors`、
  `rx_unreachable`、`rx_consecutive_errors` 等）是排障用的近似原子读数，不是协议反馈。
- reaper 周期上另做 **逐族收包健康观测**：某族仍在服务、有会话在等首包/已连接，但该族 heartbeat 计数连续约 3 秒不增长时打
  warning（之后约每 5 秒重复），恢复时打 info。它只告警，不改变会话状态。

## 7. 地址族

### 7.1 服务端

- 逐族监听，而不是单 socket 双栈：每个启用的族一条 acceptor、一条 UDP socket；v6 socket
  `v6_only=true`。后果是构造性的：
    - 连接来自哪条 acceptor，peer 的族就确定，不需要解析对端地址，也不会出现 `::ffff:`；
    - 控制面与数据面同开同关：某族 UDP 没绑上就不为该族开 TCP 监听，客户端根本连不上；
    - 数据面回包从收到该包的同一族 socket 发出，保持 NAT 映射。
    - 回包**源地址**用 `IPV6_PKTINFO` / `IP_PKTINFO` 钉成「该包的目的地址」（见 §7.4）。
- 只有 UDP 实际绑定成功的族才配置为控制面监听地址（`ControlServerConfig` 的 v4/v6）；不是 “先accept再在 Connect 期做族准入”。
- 绑定降级规则：
    - pin 了具体地址的族绑定失败 ⇒ 启动失败（不静默换地址）；
    - 通配默认的族绑定失败 ⇒ 该族不可用并告警，另一族继续（该族的控制面/数据面都不存在）；
    - 两族都不可用 ⇒ 启动失败。
- 绑定地址的族与槽位必须一致；v4 槽写 v6、v6 槽写 v4、`::ffff:` 字面量都在配置期拒绝。 link-local 绑定必须带 zone。

### 7.2 客户端

- `--server-ip` 必须是具体 IP 字面量：非 DNS、非通配、非 v4-mapped；客户端的族因此在配置期唯一确定。
- 数据面目标地址来自控制连接的 `remote_endpoint().address()`，端口来自 `ConnectAck.udp_port`；因此数据面族与控制面族一致。socket
  打开后不能切族；目标与 socket 族不一致时 `set_remote`
  返回错误。
- `--udp-port-override` 只改端口，不改地址；用于损伤代理/调试。
- link-local 的 zone 从 `--server-ip` 借用，数据面目标沿用同一 scope；zone 不上 wire。

### 7.3 族粘性与扇出

- 会话的 `family` 由 **收到首个合法 heartbeat 的那条 socket**决定，一旦 `Connected` 就粘住：同 id 从另一族来的 heartbeat
  被拒绝，换族必须重连（新 session）。否则 endpoint 会在两条 socket 之间横跳，而回包只能从其中一条发出。
- 会话的 `endpoint` 与 `family` 在同一把锁内一起写入，因此永不发散；扇出按 `family` 选 transport，按 `endpoint` 发送。跨族发送在
  `AF_INET6` socket 上用 `AF_INET` 目标会
  `EAFNOSUPPORT`，这是正确性约束，不是优化。
- `expected_family`（Connect 期 peer 族）只用于“这一族有人在等首包”的健康记账；未建连的会话在 `connected_family_counts()`
  里不属于任何族，靠它和 `pending_family_counts()` 覆盖。
- 逐族 heartbeat 计数与健康告警（§6.4）分开统计；合计口径下“v4 正常、v6 已死”会被掩盖，因此诊断/告警必须按族看。

### 7.4 回包源地址钉扎（PKTINFO）

多 IPv6 地址主机（永久 + 隐私临时）上，内核按 RFC 6724 为出站 UDP 选源，常选中临时地址；
客户端若把 UDP 发往永久地址，严格 SPI/有状态防火墙按「回包源 == 请求目的」放行，回程会被丢
（TCP 控制面仍成功，表现为「控制面通、数据面死」）。

- 收包：先用 `IPV6_RECVPKTINFO` / `IP_PKTINFO` 开启通告（IPv4 的开关与 cmsg 类型同名；Windows 为 `IPV6_PKTINFO` / `IP_PKTINFO`），再用 `recvmsg`/`WSARecvMsg` 取回**本包目的地址与入接口**。
- 回包（HeartbeatAck）与后续 audio：`sendmsg`/`WSASendMsg` 携带 `ReplySource`（目的地址 + ifindex），
  做到「从哪来的包就从哪个地址回」。会话在 `on_heartbeat` 记住该 `ReplySource`，扇出时带上。
- 绑定 `::` / `0.0.0.0` **不变**：仍监听全部地址；只是不再把源地址交给内核随缘选。
- 平台未启用 PKTINFO 时 `ReplySource` 为空，发送退回内核源地址选择（与旧行为一致）。
- 钉源发送失败（地址已删除等）时**退回无钉源再试一次**，保证包不丢；打 `udp.pinned_send_fallback`。

## 8. 存活、超时与重连

### 8.1 判定表

| 层                     | 机制                                                        | 实际判定                                             | 后果                                            |
|------------------------|-------------------------------------------------------------|------------------------------------------------------|-------------------------------------------------|
| 客户端控制面传输       | TCP Keepalive，1 s 一次；socket 同步 IO 超时 2 s            | 连续 **3** 次 Keepalive 请求失败（IO 失败/畸形帧头） | `TransportDead` → 客户端 `Degraded` 终态        |
| 客户端控制面会话       | KeepaliveAck                                                | `status=Ok && session_valid=false`                   | `SessionGone`，立即终态，不重试                 |
| 服务端会话             | `last_seen` 只由 Keepalive（及首次 heartbeat 建连跃迁）刷新 | 超过 5 s 未刷新                                      | reaper 删除会话 + 释放流引用（扫描周期 200 ms） |
| 客户端 UDP association | Heartbeat，握手期 1 s 一次                                  | 连续 **3** 个周期无 ACK                              | UDP 路径判死 → 客户端 `Degraded` 终态           |
| 客户端 UDP 稳态        | Heartbeat，1 s 一次                                         | 连续 **5** 个周期无 ACK                              | 同上                                            |
| 服务端 heartbeat       | 每个合法 heartbeat 都尝试回 ACK（可能因发送队列溢出被丢）   | 非法/未知/族冲突不回 ACK                             | 客户端按 miss 计数判死                          |

要点：

- `last_seen` 与 UDP endpoint 是两层：Keepalive 决定“会话是否还在”，Heartbeat 只决定 “这个 endpoint/路径是否还活”。UDP
  heartbeat 续命不会延长已死的控制面会话；反过来，控制面断开也不会立即清掉 UDP 侧学到的 endpoint，直到 reaper 删除会话。
- 音频 datagram 不刷新 `last_seen`，也不刷新 endpoint。
- 客户端判死与服务端清理的 **检测时刻可以不同**（server 约 5 s，client 3 个 miss；具体
  取决于控制请求耗时/丢包），这不是单边误杀：双方各自依据自己的失败证据进入终态。

### 8.2 干净退出与异常消失

| 情形                                                               | 控制面                                                              | 数据面             | 谁清理                                            |
|--------------------------------------------------------------------|---------------------------------------------------------------------|--------------------|---------------------------------------------------|
| 客户端正常 stop                                                    | 若控制面未死、UDP 未判死且最近 ACK 不陈旧，best-effort `Disconnect` | 停止收发/heartbeat | 服务端立即删会话、释放流                          |
| 客户端 stop 但 Disconnect 被跳过（控制面已死/UDP 已判死/ACK 陈旧） | TCP 关闭或超时                                                      | 停止               | 服务端 reaper（约 5 s）                           |
| 客户端崩溃/被 kill                                                 | TCP 关闭或超时                                                      | 停止（进程没了）   | 服务端 reaper；删除前仍可能继续向旧 endpoint 发包 |
| 服务端优雅 stop                                                    | 关闭监听/连接、拒绝新连接                                           | 停止 UDP           | 服务端清空会话；客户端靠 Keepalive/UDP 判死       |
| 服务端崩溃/重启                                                    | TCP 断开/超时                                                       | heartbeat 无 ACK   | 客户端进入 `Degraded`；新会话需新 runtime         |

- 客户端 stop 时若 `session_id != 0`、控制面未死、UDP 未判死且最近 ACK 不陈旧（≤ 2 个稳态 heartbeat 周期；从未收到 ACK
  时仍尝试），才发 `Disconnect`。否则跳过，把清理交给 reaper，避免在退出路径上白等一个超时。
- 服务端不向客户端发送“我要关闭了”的协议消息；连接关闭本身是唯一的通知。

### 8.3 重连语义

- **core 不做重连、不做会话恢复、不做会话内重新协商。** 控制面/UDP 任一判死都是终态，客户端由上层 stop；重发起 = 新建
  `ClientRuntime` = 新 `session_id`、新流、新 SSRC、新时间戳基准。
- 协议层没有 resume token、消息序号或断点续传；新会话从零开始，旧会话由 reaper 清理。
- 可选的产品化会话韧性不在当前实现内（状态见 [status.md](status.md)）。

## 9. 安全边界

Aqua 的网络协议按 **可信局域网**设计，当前代码没有以下任何能力：

| 项目                | 现状                                                               |
|---------------------|--------------------------------------------------------------------|
| TCP 控制面加密/认证 | 明文、无 TLS、无客户端认证、无消息完整性保护                       |
| UDP 数据面认证      | Heartbeat 只携带 `session_id`，无认证/无重放保护；音频包无逐包身份 |
| session token       | 没有。`session_id` 是随机非零 u32 **标识符**，不是认证凭证         |
| 加密/密钥协商       | 没有                                                               |
| 限流/配额           | 没有（流数上限是资源约束，不是安全控制）                           |
| 对端身份验证        | 没有。客户端只按 learned endpoint + 钉住 SSRC 做粗粒度过滤         |

具体后果：

- 任何能到达 TCP 控制端口的主机都可以尝试 `Connect`；服务端不验证“你是谁”，只按协议校验字段、
  会话/流上限与协商能力决定是否服务。会话级操作（Disconnect / Keepalive）按 **连接归属**校验
  `session_id`，一条连接只能操作自己建立的会话；这是完整性约束，不是身份鉴权。
- 知道某个 `session_id` 的主机可以伪造 UDP heartbeat，改写该会话的 endpoint，把音频引向自己或第三方；`session_id` 不具备认证强度。
- 客户端接受音频的两个门是“来自已学习 endpoint”或“SSRC 命中已钉住的流”，二者都不是密码学身份；没有逐包 MAC/签名。
- 服务端 UDP 接收路径只处理 heartbeat；向服务端 UDP 端口注入 Audio 不会进入音频链路（计入
  `non_heartbeat_datagrams` 丢弃），但这不构成对客户端的保护。
- 通配绑定（默认两族通配）会把控制面与数据面暴露到本机所有接口，包括 VPN/TUN/虚拟网卡；需要限制网段时显式 pin 地址。
- 不要把控制端口或 UDP 端口直接暴露到公网，也不要把 `session_id` 当作访问控制。部署限制见
  [operations.md](operations.md)。

## 10. 当前限制与实现口径

### 10.1 采集块通告未上线

- 控制面当前是 **v1**；`ConnectAck` **没有** `capture_block_frames` 字段，服务端也不通告采集块大小。
- 客户端计算播放几何地板时，用观测到的到达间隔 P99 估计采集块上界；估计未建立时退回 10 ms
  名义值（服务端/客户端细节见 [architecture.md](architecture.md) 与
  [client_playback.md](client_playback.md)）。
- 该字段 **没有上线，也不在当前路线图**；不要编写依赖它的客户端或测试。当前代码/测试/文档都按 v1 工作。

### 10.2 注释/旧口径与实现不一致之处

以下是读代码时容易踩的口径差异；本文一律以 **当前实现**为准。

| 项                        | 当前实现                                                                                                                                                       | 差异/说明                                                                                                                                                          |
|---------------------------|----------------------------------------------------------------------------------------------------------------------------------------------------------------|--------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| PT=98 时钟 marker         | UDP 侧确实存在：服务端在源跳变时发零负载 marker，客户端按 PT 分流并观测                                                                                        | marker 是独立的 UDP 注解，不依赖控制面能力位                                                                                                                       |
| 源内容缺口的时间语义      | 采集侧 `skip()` 让媒体时钟前跳；dispatcher 用 PT=98 marker 注解“源时钟到这里、此处无内容”                                                                      | 旧协议说明称“正常路径不产生时间戳跳变、短停顿补静音样本”；当前实现不补假样本，缺口就是 timestamp 跳变（§5.4 / §5.7）                                               |
| `capabilities` 的用途     | 服务端只记录 `ConnectRequest.capabilities`，不用于裁剪或拒绝；客户端 runtime 恒传 0                                                                            | codec 选择由 `WireStreamKey` 协商与双方 profile 校验决定                                                                                                           |
| 控制面 Keepalive 判死阈值 | 客户端连续 **3** 次 Keepalive 请求失败即 `TransportDead`；阈值来自 `control_config.h` 的 `CONTROL_KEEPALIVE_MISS_THRESHOLD = 3`，`control_client.cpp` 直接使用 | 旧口径是“常量 5 + 局部 3”两份数字；现已收编为单一定义（值 3），不再有差异                                                                                          |
| `max_datagram_bytes`      | 线上字段存在、严格编解码；服务端协商不使用它                                                                                                                   | 客户端 `ControlClient` 当前恒留 0；服务端按 1400/8192 自己的上限处理                                                                                               |
| `stream_id=0` 的扇出      | `broadcast_to` 精确匹配 `stream_id`，未绑定会话不接收该流；只有未配置流表的旧路径走全广播                                                                      | `UdpServer::broadcast_to` 头注释仍写“0 也参与发送”，与实现不符；生产始终有流表，会话在 Connect 时即绑定                                                            |
| 生产协商函数              | `ControlServer` 使用内部 `negotiate_session_stream()`                                                                                                          | `stream_table.h` 的通用 `negotiate()` 当前只有测试调用；生产协商在 `per_stream_packet_duration=true` 时允许逐流 codec/duration，只给 codec 时用该 codec 的默认时长 |
| 客户端 SSRC 钉扎时机      | `ConnectAck.ssrc` 非零时在收包开始前钉住（`udp_client.cpp` 的 `expected_ssrc`）；为 0 才在首个通过校验的音频包上钉住                                               | 生产 `ConnectAck.ssrc` 必非 0，§5.5 早先只写了"首个音频包上钉住"那条回退路径                                                                                    |

## 11. 源码入口

| 职责                                          | 入口                                                                                                                                                          |
|-----------------------------------------------|---------------------------------------------------------------------------------------------------------------------------------------------------------------|
| 控制面帧/消息编解码、版本/严格解码            | `aqua_core/include/aqua/net/control/control_protocol.h`、`aqua_core/src/net/control/control_protocol.cpp`                                                     |
| 控制面服务端（监听、连接、握手、会话/流接线） | `aqua_core/include/aqua/net/control/control_server.h`、`aqua_core/src/net/control/control_server.cpp`                                                         |
| 控制面客户端（同步请求、Keepalive 线程）      | `aqua_core/include/aqua/net/control/control_client.h`、`aqua_core/src/net/control/control_client.cpp`                                                         |
| 流表、流键校验、生产协商                      | `aqua_core/include/aqua/net/control/stream_table.h`、`aqua_core/src/net/control/stream_table.cpp`                                                             |
| 会话表、族粘性、endpoint、reaper 数据         | `aqua_core/include/aqua/session/session_manager.h`、`aqua_core/src/session/session_manager.cpp`                                                               |
| 会话 profile / Opus 帧长                      | `aqua_core/include/aqua/session/stream_profile.h`                                                                                                             |
| UDP wire 帧、14B 音频头、heartbeat、分片头    | `aqua_core/include/aqua/net/udp/network_frame.h`、`aqua_core/src/net/udp/network_frame.cpp`                                                                   |
| 分片重组、帧身份                              | `aqua_core/include/aqua/net/udp/frame_assembler.h`、`aqua_core/src/net/udp/frame_assembler.cpp`                                                               |
| UDP server（heartbeat、按流/族扇出）          | `aqua_core/include/aqua/net/udp/udp_server.h`、`aqua_core/src/net/udp/udp_server.cpp`                                                                         |
| UDP client（收包校验、ACK 跟踪、重组接线）    | `aqua_core/include/aqua/net/udp/udp_client.h`、`aqua_core/src/net/udp/udp_client.cpp`                                                                         |
| 传输层（bind/open、strand、TxLane、退避）     | `aqua_core/include/aqua/net/udp/udp_transport.h`、`aqua_core/src/net/udp/udp_transport.cpp`                                                                   |
| 端口/心跳/队列/MTU 常量                       | `../aqua_core/include/aqua/config/network_config.h`、`../aqua_core/include/aqua/config/control_config.h`、`../aqua_core/include/aqua/config/runtime_config.h` |
| 地址解析、族判定、link-local zone             | `aqua_core/include/aqua/net/address/address_utils.h`、`aqua_core/include/aqua/net/address/ip_family.h`、`aqua_core/src/net/address/ip_family.cpp`             |
| 服务端总装、启动/停止                         | `aqua_core/src/runtime/server_runtime.cpp`、`aqua_core/include/aqua/runtime/server_runtime.h`                                                                 |
| 服务端 reaper 与逐族 UDP 健康观测             | `aqua_core/src/runtime/server_runtime_reap.cpp`                                                                                                               |
| 客户端总装、UDP/控制面接线与停止              | `aqua_core/src/runtime/client_runtime.cpp`、`aqua_core/include/aqua/runtime/client_runtime.h`                                                                 |
| 客户端 arrival/marker tap 与播放管线装配      | `aqua_core/src/runtime/client_runtime_setup.cpp`                                                                                                              |
| 服务端分片、marker、扇出与 pacing             | `aqua_core/src/runtime/audio_network_dispatcher.cpp`、`aqua_core/include/aqua/runtime/audio_network_dispatcher.h`                                             |

## 12. 关联文档

- 平面/线程/所有权/生命周期：[architecture.md](architecture.md)
- 服务端采集、切帧、编码、pacing：[server_audio_path.md](server_audio_path.md)
- 客户端收包后的窗口/控制/掩盖：[client_playback.md](client_playback.md)
- 设备与切换事务：[devices_and_switching.md](devices_and_switching.md)
- 快照字段与日志点位：[diagnostics.md](diagnostics.md)
- 默认值/上限/CLI 参数：[configuration.md](configuration.md)
- 测试与损伤注入：[testing.md](testing.md)
- 当前残余与重开条件：[known_issues.md](known_issues.md)、[status.md](status.md)
- 已冻结的决策与“不要再引入”：[decisions.md](decisions.md)
- 部署与排障：[operations.md](operations.md)
