# 协议：控制面、数据面与存活

Aqua 有两个协议空间，共用**每个族同一个绑定地址**：TCP 控制面与 UDP 数据面。
端口分别是 `--tcp-port` / `--udp-port`（默认同号，TCP/UDP 互不冲突）。

```text
Control plane = 自有 TCP 二进制协议（net/control/control_protocol.h）
Data plane    = UDP：RTP 风格音频（可跨 datagram 分片）+ Heartbeat/HeartbeatAck
```

控制面只做会话生命周期与参数下发，不承载音频；数据面不携带会话身份
（SSRC 钉住流，endpoint 由 heartbeat 学习）。

## 1. 控制面 wire

```text
帧 = 头(8B) + body
  [0..1] magic 0x4151 ('A''Q')   [2] version=3
  [3]    type                    [4..7] body_len（≤ 4096）
字符串 = u16 长度 + UTF-8 字节；多字节整数一律小端定宽
```

| type | 方向 | body |
|---|---|---|
| 1 Connect | C→S | client_name(str) + capabilities(u32) + desired(键) + acceptable_count(u8) + acceptable[](键) + max_datagram_bytes(u32) |
| 2 ConnectAck | S→C | status + session_id + udp_port + format + frame_count + codec + timeline_filler + detail + stream_id + ssrc + packet_us + opus_kbps + reject_reason + server_can[] |
| 3 Disconnect | C→S | session_id(u32) |
| 4 DisconnectAck | S→C | status(u8) |
| 5 Keepalive | C→S | session_id(u32) |
| 6 KeepaliveAck | S→C | status(u8) + session_valid(u8) |
| 7 Error | S→C | status(u8) + detail(str) |
| 8/9/10 MediaSubscribe/MediaReady/Media | —— | **已退休**：音频恒走 UDP。编号保留不复用；服务端对 8 明确回 `MediaReady(InvalidArgument)`，让对端能区分"功能退役"与"网络失败"。 |

- **严格解码**：字段不足、长度越界、枚举未知、尾部多余字节一律拒绝。
- **一请求一回复**：服务端在回复写完（`async_write` 完成）之后才重新挂读；
  客户端用一把锁串行化所有请求（探活线程与主线程共用）。
- **能力位**前向兼容：未知位原样传输，服务端只取 `kKnownMask`（当前仅 Opus）。
  时间线标记位（`1<<2`）已退休：源静默改为静音样本，位号不再复用。
- `timeline_filler` 是历史字段，恒 false；保留在 v3 的 body 里，不新增版本。

键（`WireStreamKey`，18B）= codec(u8，枚举+1，0=不指定) + encoding(u8) +
sample_rate(u32) + channels(u32) + packet_us(u32) + opus_bitrate_kbps(u32)。

状态码：`Ok / InvalidArgument / PreconditionFailed / SessionNotFound / Internal /
UnsupportedVersion`（后者仍是保留值：帧头版本不符时直接断连）。

## 2. 握手与协商

```text
Connect = name + capabilities + desired + acceptable[]
ConnectAck = session_id + udp_port + format + frame_count + codec + ...
```

- **不包含数据面地址**：客户端用控制连接的 `remote_endpoint().address()` 作为
  UDP 目的地址；服务端只下发推不出来的 `udp_port`。
- **请求是意图，回复是事实**：`desired` 最想要，`acceptable` 有序次选；服务端
  校验能力后选一条流（同配置复用），回传**实际** profile（stream_id、ssrc、
  frame_count、packet_us、实际 opus 码率）。客户端只按应答建链路。
- **未指定字段由服务端补齐**（客户端握手前不知道服务端采样率/声道）。
- **能力与偏好分开**；capabilities 表示"能解什么"，键表示"想要什么"。
- **拒绝必须结构化**：`status + reject_reason + detail + server_can[]`。
- 当前服务端一次运行只有**一种会话格式**（设备原生或 Opus 的 48k 归一）；
  第二流允许换 codec，但不允许换帧几何（采样率/声道/打包时长）。
- **产品 Opus 档位只有 2.5/5/10/20 ms**（40/60 是 codec 能力，不开放）；
  PCM 的打包时长由帧上限（8 KiB）与 MTU 分片共同约束。
- `client_name` 必须 1..128 字节；session id 非零；`Disconnect` 幂等。
- 数据面不可用（UDP 绑定失败）⇒ Connect 失败，不下发用不了的端点。

## 3. 数据面 wire（RTP 风格）

```text
[0]     V=2, P/X/CC=0          (0x80)
[1]     M=0 | PT
[2..3]  sequence  (u16 BE)     每发一个 datagram +1
[4..7]  timestamp (u32 BE)     媒体时钟（会话采样率），该媒体单元首样本
[8..11] SSRC      (u32 BE)     每流一个；client 首包钉住
[12]    frag_index (u8)        本 datagram 在该帧内的下标（0 起）
[13]    frag_count (u8)        该帧被拆成几个 datagram（≥1）
[14..]  payload                媒体单元的一个分片
```

- PT=96 是 PCM 裸流；97 是 Opus 编码包。**只有这两种**；源静默不建第三类。
- 只接受 V=2 且 P/X/CC=0；其余组合整包拒绝，不猜测、不忽略。M 恒 0。
- 一帧可以跨多个 datagram：**seq 逐 datagram 递增**，同帧所有分片共享
  `timestamp`；接收端按 `(ssrc, timestamp)` 重组。单分片也带 `(0,1)`。
- 分片大小固定（payload ≤ 1400B），不做路径 MTU 探测。除最后一片外每片都
  发满预算；**接收端拒绝短的非末片**（否则缓冲空洞里的旧字节会被当样本）。
- **帧序号由 timestamp 派生**（接收端以首帧为基准做 `unwrap(ts)/F`），不用
  首分片 seq：丢整帧时 seq 会跳 N，会把 1 个缺口数成 N 个。
- `timestamp` 是该媒体单元首样本的媒体时刻；`sequence` 只做排序，二者不互相
  推导。正常路径**不产生时间戳跳变**：短停顿补静音样本，长停顿冻结媒体时钟。
- SSRC 由服务端分配，非零、每流不同；客户端首包钉住，不等即丢（计 malformed）。
- 分片超时后整帧作废，由播放侧掩盖；超时值随打包时长走，不是固定常数。

## 4. Heartbeat

```text
[0]     type (1B)          1 = Heartbeat, 2 = HeartbeatAck
[1..4]  session_id (u32 LE)
```

- 同一包型完成两件事：**建连**（Created→Connected）与**续命**（NAT 映射 /
  endpoint 漂移）。client→server 只有这一种包。
- 建连前按 `HEARTBEAT_HANDSHAKE_INTERVAL` 发，首个有效 ACK 后转
  `HEARTBEAT_INTERVAL`（当前都是 1s）；每个合法 heartbeat 都回 ACK。
- 连续 3 拍（握手期）/ 5 拍（稳态）无 ACK ⇒ 该族路径判死。
- 每次合法包更新 endpoint（漫游/NAT-rebind），但**不刷新 last_seen**：存活是
  控制面 Keepalive 的事。

## 5. 存活分层

```text
Control Keepalive (1s)   会话是否还在 —— server 明确回答 session_valid
Heartbeat (1s)           NAT 映射/endpoint 续命 + 该族收包路径是否还活
SESSION_TIMEOUT (5s)     只看控制面 Keepalive 刷新的 last_seen
```

控制面断开 / Keepalive 连续失败 ⇒ `TransportDead`；`session_valid=false` ⇒
`SessionGone`（确定性，立即判死）。UDP 路径连续 miss 达阈值 ⇒ 同样的 liveness
failure。两者都进入 `Degraded` 并停止，不在本层重连。

## 6. 两个 endpoint：derived vs learned

```text
derived_udp_address/port   ConnectAck 的 udp_port + 控制连接的 server 地址（一次写入）
learned_udp_endpoint       heartbeat ACK 学到的实际对端（运行期可能变化）
```

- 发送恒用 `derived_udp_*`；展示"数据源"优先 `learned_*`。
- 接收不要求 ACK 源地址等于 derived（IPv6 隐私扩展/多地址），否则会误杀移动端。

## 7. 失败语义

| 情形 | 控制面 | 数据面 |
|---|---|---|
| 帧头/正文非法 | 断连（流已不可恢复） | 计 malformed 并丢弃 |
| 消息类型未知 | `Error(InvalidArgument)` | —— |
| 空 client_name | `InvalidArgument`，不建会话 | —— |
| 数据面不可用 | Connect 失败 | —— |
| session 不存在 | Disconnect 幂等；Keepalive 返回 valid=false | 包被忽略 |
| SSRC 不匹配 | —— | 丢包并计 malformed |
| payload 尺寸不符 | —— | 计 `audio_payload_mismatches` 并丢 |
| 分片缺失/超时 | —— | 整帧丢弃，播放侧掩盖 |
| 结构上迟到的包（播放头已过） | —— | 播放侧连续 Late 达阈值后后退重锚 |

## 8. 安全边界

控制面明文 TCP、无鉴权；UDP heartbeat 无认证；音频 datagram 无身份校验，
只有 SSRC 与 endpoint 两道粗粒度门禁。Aqua 是可信局域网协议，不要直接暴露
到公网。将来加鉴权时，握手响应里加随机 token 是最小改动的入口。
