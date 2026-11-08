# 协议：控制面、数据面与存活

Aqua 有两个逻辑通道，各自独立绑定端口：

```text
Control plane = 自有 TCP 二进制协议（net/control/control_protocol.h）
Data plane    = UDP：RTP 音频 + Heartbeat/HeartbeatAck
```

控制面只做会话生命周期与参数下发，不传输音频；数据面不携带会话身份（SSRC 钉住流，endpoint 由 heartbeat
学习）。两者共用**每个族同一个绑定地址**，端口分别是 `--tcp-port` / `--udp-port`。

## 1. 控制面 wire

```text
帧 = 头(8B) + body
  [0..1] magic 0x4151 ('A''Q')   [2] version=1
  [3]    type                    [4..7] body_len（≤ 4096）
字符串 = u16 长度 + UTF-8 字节；多字节整数一律小端定宽
```

| type | 方向 | body |
|---|---|---|
| 1 Connect | C→S | client_name(str) + capabilities(u32) |
| 2 ConnectAck | S→C | status(u8) + session_id(u32) + udp_port(u16) + format(enc u8/ch u16/rate u32) + frame_count(u32) + codec(u8) + timeline_filler(u8) + detail(str) |
| 3 Disconnect | C→S | session_id(u32) |
| 4 DisconnectAck | S→C | status(u8) |
| 5 Keepalive | C→S | session_id(u32) |
| 6 KeepaliveAck | S→C | status(u8) + session_valid(u8) |
| 7 Error | S→C | status(u8) + detail(str) |
| 8 MediaSubscribe | C→S | session_id(u32)，媒体连接首帧（见 §3.2） |
| 9 MediaReady | S→C | status(u8) + max_frame_bytes(u16) + detail(str) |
| 10 Media | S→C | 完整 RTP 帧字节（与 UDP datagram 逐字节相同） |

- **严格解码**：字段不足、长度越界、枚举未知、尾部多余字节一律拒绝。这是控制面唯一的输入边界。
- **一请求一回复**：服务端在回复写完（`async_write` 完成）之后才重新挂读，同一连接上永远只有一个在途写；
  客户端侧用一把锁串行化所有请求（探活线程与主线程共用）。
- **能力位**前向兼容：未知位原样传输，服务端只取 `kKnownMask`（Opus / TCP media / timeline markers）。

状态码：`Ok / InvalidArgument / PreconditionFailed / SessionNotFound / Internal / UnsupportedVersion`。

## 2. 握手

```text
ConnectRequest  = client_name + capabilities
ConnectAck      = session_id + udp_port + format + frame_count + codec + timeline_filler
```

- **不包含数据面地址**：客户端用控制连接的 `remote_endpoint().address()` 作为 UDP 目的地址。
  服务端只下发它推不出来的 `udp_port`。
- 数据面不可用（UDP 端口被占 / 该族绑定失败）⇒ **Connect 直接失败**，不下发一个用不了的端点。
- `client_name` 必须 1..128 字节；空名返回 `InvalidArgument` 且不建会话。
- session id 是服务端分配的非零 u32；`Disconnect` 幂等（session 不存在仍返回 Ok + warning）。

## 3. 数据面 wire（RTP）

```text
[0]     V=2, P/X/CC=0          (0x80)
[1]     M=0 | PT
[2..3]  sequence  (u16 BE)     包排序/乱序/丢包检测
[4..7]  timestamp (u32 BE)     媒体时钟，单位 = 会话采样率，起始随机
[8..11] SSRC      (u32 BE)     每 run 随机，client 首包钉住
[12..]  payload                完整 AudioFrame 的 PCM（F × frame_bytes）
```

- PT=96 是 PCM-LE 裸流；97 是 Opus 编码包；98 是**源静默时间线标记**（零负载，见 §3.1）；
  M 恒 0（不断流语义，不用带外标记）。
- 一个 datagram 恰好承载一个完整 `AudioFrame`，**不在 Aqua 协议层分片**。
- payload 预算 1400 bytes（IPv6 1440 再让 40B 隧道余量）；`F × frame_bytes <= 1400` 由启动期校验保证。
- wire sequence 16-bit，接收端按 RFC 3550 附录 A 展开成 u64；timestamp 是媒体时间，**只解析不判定**
  （estimator 阶段才用）。二者职责分离，禁止用 `seq × F` 推导 timestamp。

## 3.1 源静默时间线标记（PT=98）

源没有产生样本时（采集 quiescent），服务端**不伪造 PCM**，而是按包节奏发一个零负载标记：

```text
seq        仍然 +1（时间线连续，不制造空洞）
timestamp  仍然按 F 前进（媒体时间跟着墙钟走）
payload    空（12 字节头）
```

- 语义是"这个 slot 源没有产生样本"，不是"这里有一段静音音频"。
- 接收端把它写成静音槽并推进播放头：**不计 underrun、不触发 concealment、不抬 target**。
- 于是 `underrun` 从此只代表"线上丢了包"，诊断口径第一次干净。
- 静默开始的那 40ms（quiescent 判据）收不到标记，接收端会自己输出静音；恢复时用一次
  时间戳跳变表达这段，不补发（否则会在客户端多压一段静音 lead）。
- 零负载是关键：PCM 模式下用静音 PCM 占位，静默期要持续烧 1.4KB/包。

## 3.2 TCP 媒体通道（可选，S8）

默认数据面是 UDP。NAT/防火墙不放行 UDP 时，客户端可以改用 TCP 媒体通道：

```text
客户端                                   服务端
  │ TCP connect (addr, tcp_port)            │  同一端口上的第二条连接
  ├── MediaSubscribe{session_id} ─────────▶│  绑定到握手拿到的会话
  │◀── MediaReady{Ok, max_frame_bytes} ────┤
  │◀──────────── Media{RTP 帧} ────────────┤  持续推送，无逐帧应答
```

- **帧格式完全相同**：`Media` 的 body 就是 UDP datagram 的字节（12 字节 RTP 头 + payload，
  含 PT 96/97/98）。因此 `NetworkFrame::decode()` 与全部时序语义在两种传输上一致，
  只有"送信方式"不同。
- **为什么用第二条连接**：控制面是严格的一请求一应答；把持续推送混进去会让 keepalive
  排在音频后面（头阻塞），把"网络慢"误判成"对端失联"。
- **背压**：每会话一个 8 帧的有界发送队列，满了丢最旧并计 `media_frames_dropped`。
  客户端看到 seq 缺口即按丢包处理（concealment）——语义是"传输跟不上"，
  与 PT=98 的"源没有数据"互补。
- **没有额外握手字段**：仍然是"一个地址、两个端口"，`ConnectAck` 不需要增加 transport。
- **头阻塞**：TCP 不丢包但会在丢段时卡住后续所有帧，所以延迟上界不如 UDP。
  UDP 仍是默认；TCP 是"UDP 不通时的可用性选项"，不是低延迟选项。
## 4. Heartbeat

```text
[0]     type (1B)          1 = Heartbeat, 2 = HeartbeatAck
[1..4]  session_id (u32 LE)
```

- 同一包型完成两件事：**建连**（server 的 Created→Connected 跃迁）与**续命**（NAT 映射 / endpoint 漂移）。
- 建连前按 `HEARTBEAT_HANDSHAKE_INTERVAL`(1s) 发，首个有效 ACK 后转 `HEARTBEAT_INTERVAL`(1s)。
- 每次合法 heartbeat 都回 ACK；客户端连续 3 拍（握手期）/ 5 拍（稳态）无 ACK ⇒ 路径判死。
- 每次合法包都更新 endpoint（漫游/NAT-rebind 续命），但 **不刷新 last_seen**：存活是控制面的事。

## 5. 存活分层

```text
Control Keepalive (1s)   会话是否还在 —— server 明确回答 session_valid
Heartbeat (1s)           NAT 映射/endpoint 续命 + 该族收包路径是否还活
SESSION_TIMEOUT (5s)     只看控制面 Keepalive 刷新的 last_seen
```

- 控制面断开 / Keepalive 连续失败达阈值（5）⇒ `TransportDead`；`session_valid=false` ⇒ `SessionGone`
  （确定性结论，立即判死，不重试）。
- UDP 路径连续 miss 达阈值 ⇒ 同样的 liveness failure。
- 两者都进入 `Degraded` 并停止，不在本层重连。

## 6. 两个 endpoint：derived vs learned

```text
derived_udp_address/port   ConnectAck 的 udp_port + 控制连接的 server 地址（握手时写入一次）
learned_udp_endpoint       heartbeat ACK 学到的实际对端（运行期可能变化：NAT/路由/IPv6 临时地址）
```

- 发送方向恒用 `derived_udp_*`（没有服务端通告地址，也就没有 sentinel 回落）。
- 展示「数据源」时优先 `learned_*`，握手前回退 `derived_*`。
- 接收侧不要求 heartbeat ACK 的源地址与 derived 地址一致（IPv6 隐私扩展 / 多地址场景），
  否则会误杀移动端。

## 7. 失败语义

| 情形 | 控制面 | 数据面 |
|---|---|---|
| 帧头/正文非法 | 断连（流已不可恢复） | 计 malformed 并丢弃 |
| 消息类型未知 | `Error(InvalidArgument)` | —— |
| 空 client_name | `InvalidArgument`，不建会话 | —— |
| 数据面不可用 | Connect 失败 | —— |
| session 不存在 | Disconnect 幂等；Keepalive 返回 valid=false | 包的 session 不匹配即丢 |
| SSRC 不匹配 | —— | 丢包并计 malformed |
| payload 尺寸不符 | —— | 计 `audio_payload_mismatches` 并丢 |

## 8. 安全边界

控制面明文 TCP、无鉴权；UDP heartbeat 无认证；音频 datagram 无身份校验，只有 SSRC 与 endpoint 两道
粗粒度门禁。Aqua 是可信局域网协议，不要直接暴露到公网。将来加鉴权时，握手响应里加随机 token 是
最小改动的入口。
