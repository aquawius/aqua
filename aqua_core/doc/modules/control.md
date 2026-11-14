# 模块：控制面（control protocol / server / client）

## 职责

控制面只做四件事：**建立会话、下发会话参数、断开会话、判定会话存活**。它不承载音频，也不参与播放决策。

```text
客户端 ──TCP──► ControlServer ──► SessionManager（创建/删除/刷新）
                     │
                     └── ConnectAck：session_id / udp_port / format / frame_count
```

数据面（UDP）的连接性由 heartbeat 负责，二者分层：**控制面判死 = 会话没了；数据面判死 = 路径没了**。

## 为什么不是 gRPC

vcpkg 在 30GB 的 CI runner 上构建 grpc 会把磁盘打满；而控制面只有三个请求。自有协议的收益：
无代码生成、字段可用小端定宽直接断言、版本号自己管、Android 交叉编译不再拖入 grpc/abseil/protobuf。

## wire 格式（`control_protocol.h`）

```text
帧 = 头(8B) + body
  [0..1] magic 0x4151 ('A''Q')   [2] version=3
  [3]    type                    [4..7] body_len（≤ 4096）
字符串 = u16 长度 + UTF-8 字节
```

| type | 方向 | body |
|---|---|---|
| 1 Connect | C→S | client_name(str) + capabilities(u32) + desired(WireStreamKey) + acceptable(n × WireStreamKey) + max_datagram_bytes(u32) |
| 2 ConnectAck | S→C | status(u8) + session_id(u32) + udp_port(u16) + format + frame_count(u32) + codec + stream_id/ssrc/packet_us/opus_bitrate + detail(str) + reject_reason(u8) + server_can(n × str) |
| 3 Disconnect | C→S | session_id(u32) |
| 4 DisconnectAck | S→C | status(u8) |
| 5 Keepalive | C→S | session_id(u32) |
| 6 KeepaliveAck | S→C | status(u8) + session_valid(u8) |
| 7 Error | S→C | status(u8) + detail(str) |

**严格解码**：字段不足、长度越界、枚举未知、尾部多余字节一律拒绝——这是控制面唯一的输入边界。
能力位前向兼容：未知位原样传输，服务端只取 `kKnownMask`（当前只有 `kOpus`；TCP 媒体与零负载
标记的位号已退休，**不复用**）。8/9/10（MediaSubscribe / MediaReady / Media）永不重用：
收到 8 时回一条明确的拒绝（`MediaReady + InvalidArgument`），让旧对端能区分"功能退役"与"网络失败"。

协商语义：`desired` 是意图、`acceptable` 是候选；0 字段由服务端用会话配置补齐。拒绝时
`ConnectAck` 带 `reject_reason` 枚举与 `server_can`（实际可提供的配置），客户端直接把这三者展示给用户。

## 地址与族

- 逐族监听：`--ipv4` / `--ipv6` 各一条 acceptor，v6 侧 socket 强制 `v6_only=true`
  （`control_server.cpp`）。因此**连接来自哪条 acceptor，peer 的族就是确定的**，不需要解析对端地址，
  也不会出现 `::ffff:`。
- **`ConnectAck` 不下发数据面地址**：客户端用控制连接的 `remote_endpoint().address()` 作为 UDP
  目的地址（`control_client.cpp`）。服务端只下发它推不出来的 `udp_port`。
- 数据面在**启动期**绑定：任一族 receive 起不来即启动失败，因此不存在"能握手但没有数据面"
  的会话，Connect 期也就没有这类拒绝分支。

## 连接与线程

| 角色 | 线程 | 约束 |
|---|---|---|
| `ControlServer::run()` | 调用方给的一个线程（ServerRuntime 的 control 线程） | 所有连接状态只在该线程访问；`SessionManager` 自身线程安全 |
| `ControlServer::start()/shutdown()` | 任意线程 | `shutdown()` 只置停止位并 `io_context::stop()` |
| `ControlClient::connect_to_server/connect/disconnect` | 调用线程 | 同一把 `io_mutex_` 串行化 |
| `ControlClient` 探活 | 内部 jthread | 与主线程共享同一把锁；`stop_keepalive()` 幂等并 join |

**一请求一回复**：服务端在回复写完（`async_write` 完成回调）之后才重新挂读，所以同一连接上永远
只有一个在途写；客户端侧由锁保证。

同步 IO 没有 deadline 参数，客户端用 `SO_RCVTIMEO` / `SO_SNDTIMEO` 提供 2s 超时；探活连续 3 次
IO 失败才判 `TransportDead`，`session_valid=false` 立即判 `SessionGone`（重试没有意义）。

## 失败语义

| 情形 | 服务端 | 客户端 |
|---|---|---|
| 帧头非法（magic/version/长度） | 直接断连（流已不可恢复） | `MalformedReply` |
| 帧头合法、类型未知 | `Error(InvalidArgument)` | 视为错误 |
| body 解码失败 | `ConnectAck{InvalidArgument}` 等 | `MalformedReply` |
| 空 client_name | `InvalidArgument`，不建会话 | `Rejected` |
| session id 空间耗尽 | `Internal` | `Rejected` |
| Disconnect 指向不存在的会话 | `DisconnectAck{Ok}`（幂等）+ warning | true |
| Keepalive 指向不存在的会话 | `KeepaliveAck{Ok, valid=false}` | `SessionGone` |

## 测试

- `tests/net/control/control_protocol_test.cpp`：帧头布局、全部拒绝路径、各消息往返、能力位前向兼容。
- `tests/net/control/control_server_test.cpp`：用手写 asio socket 驱动，验证握手几何、探活/断开生命周期、
  空 client_name、未知类型、非法配置、v6-only 拒绝 v4。
- `tests/net/control/control_client_test.cpp`：真实环回往返，验证数据面地址由控制连接推导、关闭端口、
  DNS 名被拒、`SessionGone`。

## 迁移状态

控制面已完全替换 gRPC：`src/net/grpc/*`、`proto/`、`aqua_proto` target 与 vcpkg `grpc` 均已删除。
