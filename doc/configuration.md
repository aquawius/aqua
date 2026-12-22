# Aqua 配置

本文是 **默认值、上限与固定值的唯一速查表**。每一项都给出定义位置；其他文档只引用本表，不复制第二份数值。行为以当前代码为准，设计稿与旧文档只用于解释取舍。

约定：

- **默认值**指编译进二进制的值；CLI / C API 可以覆盖。
- `F` = 每个音频包承载的采样帧数（`frame_count`），也是播放窗口一槽的帧数。
- `packet_ms = 1000 × F / sample_rate`；同一个“槽”在不同 codec/ptime 下不是同一个毫秒数，所以容量/下限的权威输入是
  **毫秒**，槽只在构造期换算。
- 三层单位：控制/媒体精确量用 **帧**（u64），策略时间常数用 **毫秒**，存储/窗口索引用 **槽**。不要把毫秒存成控制状态，也不要把槽写进跨
  ptime 的策略公式。

## 1. 会话几何与音频格式

### 1.1 会话格式

一个会话只有一套 PCM 格式（编码/声道/采样率），在 `start()` 前解析一次，会话内不可变。服务端只维护一个 `effective_format_`
与一个 `AudioBlockRing`。

| 项                       | 默认 / 限制                                              | 定义位置                                                                           |
|--------------------------|----------------------------------------------------------|------------------------------------------------------------------------------------|
| 会话 codec               | `pcm`（server 默认；也是未表态客户端的默认）             | `aqua_app/cli/cli_parser/cli_parser_server.cpp`、`runtime/server_runtime_config.h` |
| PCM 编码                 | `s16` / `s24` / `s32` / `f32` / `u8`                     | `aqua_core/include/aqua/audio/audio_format.h`                                      |
| 最大声道                 | 64                                                       | `audio_format.h` `AUDIO_FORMAT_MAX_CHANNELS`                                       |
| 最大采样率               | 768000 Hz                                                | `audio_format.h` `AUDIO_FORMAT_MAX_SAMPLE_RATE`                                    |
| 最小显式 F               | 16 帧                                                    | `../aqua_core/include/aqua/config/network_config.h` `MIN_FRAMES_PER_SLOT`          |
| 单帧 payload 上限        | 8192 字节（分片前）                                      | `network_config.h` `UDP_AUDIO_MAX_FRAME_BYTES`                                     |
| 单 datagram payload 上限 | 1400 字节                                                | `network_config.h` `UDP_AUDIO_PAYLOAD_BYTES`                                       |
| 包时长下限               | 0.5 ms                                                   | `network_config.h` `UDP_AUDIO_MIN_PACKET_MS`                                       |
| CLI 包时长上限           | 100 ms（server 默认时长必须 >0；client 请求 0 = 不表态） | `cli_parser_server.cpp` / `cli_parser_client.cpp`                                  |

### 1.2 codec 与打包时长

F 的决策优先级： **显式 `--audio-packet-frames` > `--default-codec` 对应的
`--default-pcm-packet-duration-ms` / `--default-opus-packet-duration-ms` > codec 产品默认**。
`--audio-packet-frames` 只覆盖 **会话** F；只请求某 codec 而不指定时长的客户端按该 codec 的默认时长成流。 F 由
`sample_rate × duration` 向下取整，实际时长以握手回传的 `packet_us` 为准（例如 44.1kHz 的 2ms 落在 88 帧 = 1.995ms）。
`ServerRuntimeConfig.format` 是服务端唯一采集格式入口；
`capture.format` 必须保持 `nullopt`，重复配置会被明确拒绝。

| codec | 默认时长 | 允许的打包时长                                                 | 采样率/声道                         | 编码                  | 其他约束                           |
|-------|---------:|----------------------------------------------------------------|-------------------------------------|-----------------------|------------------------------------|
| PCM   |   2.0 ms | 请求 0.5..100ms，且取整后的实际包时长仍 ≥0.5ms、F≥16、帧≤8192B | 与会话一致；1..64 声道、1..768000Hz | s16/s24/s32/f32/u8    | 一帧可跨多个 datagram              |
| Opus  |   5.0 ms | **仅** 2.5 / 5 / 10 / 20 ms（48kHz 下 120/240/480/960 帧）     | **固定 48kHz**、1–2 声道            | 仅 s16 / f32 输入输出 | 40/60ms 是编码器能力，不在产品菜单 |

启动期会先构造每个 **被允许** codec 的默认流（codec + 会话采样率/声道/编码 + 该 codec 的默认打包时长），并用
`validate_stream_key` 统一校验其可表达性；默认流与逐流协商共用同一套包时长上下界，不再各自维护第二份规则。主 codec（
`--default-codec`）的默认流不可表达时拒绝启动（
`event=server.config_rejected reason=default_packet_duration_not_expressible`）；次级 codec 不可表达时只关闭该 codec
的连接能力并告警（`event=server.codec_connection_disabled`），服务仍用主 codec 启动。典型例子是 44.1kHz 会话上的 Opus：Opus
固定 48kHz，默认流无法表达，因此 `allow_opus` 会被置 false；48kHz s24 等编码同理（Opus 只吃 s16/f32 输入）。

Opus 会话的采样率固定 48kHz；采集设备不是 48kHz 时，采集线程用预分配 scratch 做一次流式 SRC；若原生采集编码不是
s16/f32（如 S32/S24/U8），采集线程先做一次位深归一化到 F32 再进入 SRC（`event=server.format_convert`）。PCM
会话不做任何格式或采样率转换：采集后端必须原生支持会话格式，启动后回读不一致会拒绝启动。客户端播放也不做会话格式转换
（WASAPI 允许端点混音由系统转换； PipeWire 播放由 graph 转换； AAudio 要求 encoding/channels 完全一致，
sample_rate 允许系统 SRC；硬约束不符返回 `FormatUnsupported`）。

Opus 编码器固定参数（`aqua_core/src/audio/codec/media_codec.cpp`）：

| 项                    | 值                                                                       |
|-----------------------|--------------------------------------------------------------------------|
| 默认码率              | 160 kbps（`config::DEFAULT_OPUS_BITRATE_KBPS`）                          |
| 服务端接受码率        | 6..512 kbps（`config::OPUS_MIN_BITRATE_KBPS` / `OPUS_MAX_BITRATE_KBPS`） |
| complexity            | 5（`config::DEFAULT_OPUS_COMPLEXITY`）                                   |
| DTX / INBAND_FEC      | 0 / 0                                                                    |
| signal                | music                                                                    |
| 编码 payload 缓冲上限 | 4096 字节（内部，`kMaxOpusPayloadBytes`）                                |

跨模块产品默认值统一在 `aqua_core/include/aqua/config/`（`aqua::config`）：

| 文件                   | 内容                                                                                |
|------------------------|-------------------------------------------------------------------------------------|
| `audio_config.h`       | 声道/采样率/编码、Opus 码率与上下界、complexity、DTX/FEC、SRC quality、后端 padding |
| `capture_config.h`     | 采集 restart 预算、QPC 缺口/跳变上限                                                |
| `playback_config.h`    | 回放 restart/跟随/settle 预算                                                       |
| `network_config.h`     | UDP 端口/包长/传输调优/wire 常量                                                    |
| `control_config.h`     | TCP 端口、client 名、keepalive、流表/allow                                          |
| `playout_config.h`     | 容量/起步、评估节奏、PLC/断流/重锚/速率控制、estimator 调优                         |
| `runtime_config.h`     | 绑定地址、dispatcher 环/队列/节拍、control poll                                     |
| `diagnostics_config.h` | 诊断快照、日志节流                                                                  |

协议常量（RTP 头长度、payload type、协议版本）仍留在 `network_frame.h` /
`control_protocol.h`。`aqua/config` **只放常量**；结构/工具在模块头：
`audio/capture/audio_capture_config.h`、`audio/playback/audio_playback_config.h`、
`audio/playback/playout/playout_config.h`、`runtime/client_runtime_config.h`。

### 1.3 会话内多流

一条流 = 一组 `(codec, packet_us, sample_rate, channels, encoding, opus_bitrate)`。配置完全相同的客户端共享一条流（一个编码器、一份
datagram、一个 SSRC）。

- 会话的 **采样率/声道/位深**是所有流的上限；第二条流不能改这三项。
- 第二条流 **可以**改 codec 与打包时长：块环按流自己的 `StreamPacketizer` 切帧，所以 PCM 2ms 会话可以同时开 Opus 5ms
  流（显式档位；Opus 默认是 5ms），反之亦然；前提是 Opus 菜单合法。
- 不做“已切好帧的二次重打包”；这是“一个采集帧不能按客户端重新分帧”的结构边界。
- 流表上限默认 8 条（`ServerCapabilities::max_streams`）；达到上限返回
  `stream_limit_reached`。

## 2. 网络、会话与协议默认值

### 2.1 TCP/UDP 与绑定

| 常量 / 项                       | 值                    | 定义位置                                                                   |
|---------------------------------|-----------------------|----------------------------------------------------------------------------|
| 控制面 TCP 端口                 | 50051                 | `../aqua_core/include/aqua/config/control_config.h` `DEFAULT_TCP_PORT`     |
| 数据面 UDP 端口                 | 50051                 | `network_config.h` `DEFAULT_UDP_PORT`                                      |
| 默认 client 控制面地址          | `127.0.0.1`           | `control_config.h` `DEFAULT_SERVER_IP`（CLI 仍要求显式 `--server-ip`）     |
| 默认 IPv4 绑定                  | `0.0.0.0`             | `runtime_config.h` `DEFAULT_UDP_IPV4`                                      |
| 默认 IPv6 绑定                  | `::`                  | `runtime_config.h` `DEFAULT_UDP_IPV6`                                      |
| 默认 client 名                  | `aqua-client`         | `control_config.h` `DEFAULT_CLIENT_NAME`                                   |
| 最大 client 名                  | 128 字节              | `control_config.h` `CONTROL_MAX_CLIENT_NAME_BYTES`                         |
| UDP 接收缓冲                    | 64 KiB（SO_RCVBUF）   | `network_config.h` `UDP_RECV_BUFFER_BYTES`                                 |
| UDP 发送缓冲                    | 64 KiB（SO_SNDBUF）   | `network_config.h` `UDP_SEND_BUFFER_BYTES`                                 |
| 每目标发送 lane 队列上限        | 64 datagram（2 的幂） | `network_config.h` `UDP_MAX_QUEUED_DATAGRAMS`                              |
| 发送 lane 注册表上限 / 闲置 TTL | 64 / 30s              | `network_config.h` `UDP_MAX_TX_LANES` / `UDP_TX_LANE_IDLE_TIMEOUT`         |
| 控制握手超时 / 空闲超时 / 连接上限 | 2s / 5s / 64          | `control_config.h` `CONTROL_HANDSHAKE_TIMEOUT` / `CONTROL_IDLE_TIMEOUT` / `CONTROL_MAX_CONNECTIONS` |
| 收包错误退避阈值                | 连续 8 次             | `network_config.h` `UDP_RX_BACKOFF_THRESHOLD`                              |
| 收包退避起步 / 上限             | 5ms / 250ms           | `UDP_RX_BACKOFF_BASE_MS` / `UDP_RX_BACKOFF_MAX_MS`                         |

两族各一条 socket，共用同一端口；v6 socket 保持 `v6_only`，永不出现 `::ffff:`。
`--bind-ipv4 none` / `--bind-ipv6 none` 关闭该族（控制面与数据面一起关），至少保留一族。数据面没有地址通告：客户端用控制连接的对端地址作为
UDP 目标，端口由 `ConnectAck`
下发；`--udp-port-override` 只覆盖端口。

### 2.2 会话存活

| 常量                                     |      值 | 定义位置 / 说明                                                                          |
|------------------------------------------|--------:|------------------------------------------------------------------------------------------|
| `SESSION_TIMEOUT`                        | 5000 ms | `network_config.h`；reaper 判定门限，只看控制面 Keepalive 刷新的 `last_seen`             |
| `SESSION_REAP_INTERVAL`                  |  200 ms | `network_config.h`；扫描周期                                                             |
| `HEARTBEAT_HANDSHAKE_INTERVAL`           | 1000 ms | `network_config.h`；association 建立前                                                   |
| `HEARTBEAT_HANDSHAKE_ACK_MISS_THRESHOLD` |       3 | `network_config.h`；握手期连续 3 周期无 ACK 判失败                                       |
| `HEARTBEAT_INTERVAL`                     | 1000 ms | `network_config.h`；association 建立后                                                   |
| `HEARTBEAT_ACK_MISS_THRESHOLD`           |       5 | `network_config.h`；稳态连续 5 周期无 ACK 判路径死亡                                     |
| `CONTROL_IO_TIMEOUT`                     | 2000 ms | `control_config.h`；connect/disconnect/keepalive 同步 IO 超时，`control_client.cpp` 使用 |
| `CONTROL_KEEPALIVE_INTERVAL`             | 1000 ms | `control_config.h`；控制面探活节奏                                                       |
| `CONTROL_KEEPALIVE_MISS_THRESHOLD`       |       3 | `control_config.h`；transport 级连续 IO 失败判 TransportDead，`control_client.cpp` 使用  |

存活分层：TCP Keepalive 管 session/控制面存活；UDP heartbeat 管 association 建立与 NAT/endpoint 续命。两者独立，互不替代。

### 2.3 控制协议固定值

| 项                    | 值                                                                                           | 定义位置                                                |
|-----------------------|----------------------------------------------------------------------------------------------|---------------------------------------------------------|
| magic                 | `0x4152`（`'A''R'`）                                                                         | `aqua_core/include/aqua/net/control/control_protocol.h` |
| 版本                  | 1                                                                                            | `control_protocol.h` `kProtocolVersion`                 |
| 帧头                  | 8 字节（magic u16 + version u8 + type u8 + body_len u32）                                    | 同上                                                    |
| body 上限             | 4096 字节                                                                                    | `kMaxBodyBytes`                                         |
| client 名上限         | 128 字节                                                                                     | `kMaxClientNameBytes`                                   |
| 地址字符串上限        | 64 字节                                                                                      | `kMaxAddressBytes`                                      |
| 错误 detail 上限      | 256 字节                                                                                     | `kMaxDetailBytes`                                       |
| 候选流上限            | 4                                                                                            | `kMaxStreamCandidates`                                  |
| `server_can` 条目上限 | 4 × 96 字节                                                                                  | `kMaxServerCanEntries` / `kMaxCapabilityEntryBytes`     |
| 消息类型              | Connect 1、ConnectAck 2、Disconnect 3、DisconnectAck 4、Keepalive 5、KeepaliveAck 6、Error 7 | `MessageType`                                           |
| 连接模型              | 一 TCP 连接一客户端；请求/响应严格交替；不支持服务端主动推送                                 | 同上                                                    |

### 2.4 UDP 音频 wire 固定值

| 项                       | 值                                                           | 定义位置                                         |
|--------------------------|--------------------------------------------------------------|--------------------------------------------------|
| RTP 头                   | 12 字节，大端                                                | `aqua_core/include/aqua/net/udp/network_frame.h` |
| 分片头                   | 2 字节（frag_index + frag_count），恒存在                    | `network_frame.h`                                |
| Audio header 合计        | 14 字节                                                      | `kAudioHeaderBytes`                              |
| PT                       | 96 = PCM-LE、97 = Opus、98 = 时钟 marker（零负载）           | `network_frame.h`                                |
| marker 语义              | 不占内容 seq、不进 PacketStore、不喂内容缺口统计             | 同上                                             |
| sequence                 | u16，接收端按 RFC 3550 展开成 u64；每个内容 datagram 严格 +1 | 同上                                             |
| timestamp                | u32，媒体时钟；同一帧的各分片共享                            | 同上                                             |
| SSRC                     | u32，每 run/每流随机，非零                                   | 同上                                             |
| M 位                     | 恒 0；置位即非法                                             | 同上                                             |
| Heartbeat / HeartbeatAck | 5 字节，小端（type u8 + session_id u32）                     | 同上                                             |
| 单 datagram 协议上界     | 12 + 2 + 1400 = 1414 字节                                    | `network_config.h` `UDP_MAX_DATAGRAM_BYTES`      |
| 路径 MTU 不变量          | audio header + 1400 + UDP 8 + IPv6 40 ≤ 1500                 | `network_frame.h` static_assert                  |

## 3. 发送路径、队列与节奏

| 常量 / 项         |                        值 | 定义位置 / 说明                                         |
|-------------------|--------------------------:|---------------------------------------------------------|
| 共享 PCM 块环容量 |     9600 帧（≈200ms@48k） | `runtime_config.h` `BLOCK_RING_CAPACITY_FRAMES`         |
| 每流编码帧队列    |                     32 槽 | `runtime_config.h` `ENCODED_FRAME_QUEUE_CAPACITY_SLOTS` |
| 发送追赶上限      |         一次唤醒最多 5 帧 | `runtime_config.h` `DISPATCH_MAX_CATCHUP_BURST`         |
| 发送空转睡眠      |                      1 ms | `runtime_config.h` `DISPATCH_IDLE_SLEEP`                |
| 时钟 marker 节流  |                    100 ms | `runtime_config.h` `CLOCK_MARKER_THROTTLE`              |
| 块环跳变历史      | 存储 16384 槽；实留约 PCM 窗口（9600 条） | `audio/buffer/audio_block_ring.cpp` `history_capacity_`；早于 `readable_floor` 的事件折叠进 `base_cum` |

溢出策略（不是“调大就更稳”）：

- 块环写满覆盖最旧 PCM；落后超过容量的读者 `read()` 返回 0，由切分器重对齐并计 resync。环是“已写入但未被各流取走”的积压窗口，稳态近空。
- 编码帧队列满丢 **最新**帧；队列只装预编码帧，深度不引入稳态延迟。
- 每个目标 endpoint 一条发送 lane：外部生产者入队满时 drop-newest；strand 本地入队满时 drop-oldest；in-flight
  不受影响。慢客户端不影响其他客户端。
- 发送线程晚醒时最多补发 5 帧恢复相位；超过上限才钉回相位并计 `phase_resets`。

## 4. 播放窗口数值

### 4.1 容量、起步与结构边界

| 常量 / 项                   |                                                     值 | 定义位置 / 说明                                                                                             |
|-----------------------------|-------------------------------------------------------:|-------------------------------------------------------------------------------------------------------------|
| 容量默认                    |                                                 110 ms | `aqua/config/playout_config.h` `PLAYOUT_DEFAULT_CAPACITY_MS`                                                |
| 容量槽下限 / 上限           |                                               4 / 1024 | `playout_config.h` `PLAYOUT_MIN_CAPACITY_SLOTS` / `PLAYOUT_MAX_CAPACITY_SLOTS`                              |
| target 起步下限默认         |                                                  11 ms | `playout_config.h` `PLAYOUT_DEFAULT_STARTUP_TARGET_MS`                                                      |
| 手工 target 硬下限默认      |                                            0 ms（off） | `playout_policy.h` `target_floor_min_ms`；CLI `--floor-target-ms`；仅 u64 路径、仅自适应模式                |
| 固定 target 默认            |                                         0 ms（自适应） | `aqua_core/include/aqua/runtime/client_runtime_config.h` `playout_fixed_target_ms`；CLI `--fixed-target-ms` |
| 固定 target 起步            |                            由 `--fixed-target-ms` 换算 | `playout_config.h` / `client_runtime_config.cpp`                                                            |
| 起步 target 结构上限        | `capacity × 2/3`（手工 floor 更高时放宽到 floor 本身） | `playout_config.h` `PLAYOUT_TARGET_CAPACITY_RATIO`                                                          |
| target 评估周期             |                                                    5 s | `playout_config.h` `PLAYOUT_TARGET_EVAL_PERIOD_NS`                                                          |
| 事件评估 stall 阈值         |                                        30 ms（0 = 关） | `playout_config.h` `PLAYOUT_EVENT_EVAL_STALL_PEAK_MS`                                                       |
| 事件评估最小间隔            |                                                1000 ms | `playout_config.h` `PLAYOUT_EVENT_EVAL_MIN_INTERVAL_MS`                                                     |
| 策略初始 target（默认装配） |                                      30 ms，运行期覆盖 | `playout_policy.h` `initial_target_ms`                                                                      |

- 容量以毫秒传入，连接时按会话 F 四舍五入成槽；换算结果必须落在 4..1024 槽，否则连接失败。C API 只有毫秒容量，没有槽覆盖入口。
- 起步 target = `max(slots_for_ms_ceil(startup_target_ms), 几何地板 + 1)`，再钳到
  `[1, floor(capacity × 2/3)]`。
- `--fixed-target-ms`（默认 0 = 自适应）是 **毫秒权威**的固定 target：
  `>0` 时关闭全部自适应评估，起步/prefill/reset target = `slots_for_ms_ceil(fixed_ms)`， **只**受结构容量 `capacity−1`
  约束（不套 2/3 比例），低于几何地板只 warn 不抬升；必须 `< T_max`，负值/非有限值拒绝，且与 `--floor-target-ms` 互斥。
  它替换的是旧的布尔 `--playback-fixed-target`——旧拼写已硬切为未知选项。
- `--startup-target-ms` 只抬高 **起步** target，运行期地板由几何地板与漂移地板合成；毫秒→槽用 `slots_for_ms_ceil`
  （向上取整，保证不低于指定值）。不是持续生效的硬下限。固定 target 模式下本项不参与（显式传入时启动期 warn 一次）。
- `--floor-target-ms`（高级 opt-in，默认 0 = 关闭）是 **仅 u64 exact-media 生产路径**的持续硬下限：>0 时 u64 起步 target 也抬到
  `ceil(floor_ms / packet_ms)`；若该值超过起步结构比例 `capacity × 2/3`，上限只放宽到 floor 本身（连接期已保证 floor <
  T_max）。u64 每次 target 评估取 `floor_ms = max(几何, 漂移, 手工)`。 **u16 legacy 是冻结路径：完全忽略本项**，轨迹与
  floor=0 逐位相同（确认 u16 会话后打一次 `event=playout.floor_target_ignored`）。它不是自动 profile，也不替代 startup
  target；固定 target 模式下没有评估，所以 **与 fixed >0 互斥**（配置两者会被拒绝，不会静默忽略）。详见 §4.3。

### 4.2 几何地板、T_max、headroom

```text
geometric_slots = ceil((callback_frames + capture_block) / F)
                  + (packet_ms >= 9ms ? 1 : 0)
construct_floor = min(geometric_slots, capacity - 1)
T_max_slots     = max(1, capacity - ceil(20ms / packet_ms))   // u64
T_max_slots_u16 = capacity - 2                                // u16 冻结
```

| 项                | 值 / 口径                                                 | 定义位置                                                       |
|-------------------|-----------------------------------------------------------|----------------------------------------------------------------|
| headroom          | 20 ms（时间量）                                           | `audio/playback/playout/playout_policy.h` `target_headroom_ms` |
| T_max             | `capacity − headroom_slots`；2ms 槽下 55−10=45 槽（90ms） | `playout_controller.h` `max_target_slots()`                    |
| u16 headroom      | 恒 2 槽                                                   | `playout_controller.h` `target_headroom_slots()`               |
| callback 权威输入 | 实际 callback 帧数；未建立时用引擎周期/名义 10ms          | `runtime/client_runtime_control.cpp` `sync_geometric_floor()`  |
| capture_block     | 实测到达间隔 P99 折帧；未建立时 10ms                      | 同上、`playout_policy.h` `capture_block_ms`                    |
| 粗槽              | `packet_ms ≥ 9ms` 时 +1 槽                                | `playout_policy.h` `geometric_floor_slots()`                   |
| 构造期夹取        | `capacity − 1`                                            | `runtime/client_runtime_setup.cpp`                             |

T_max 是 **安全帽**，不是产品常数：它保证 target 不顶到窗口边缘。任何新公式都必须先被 T_max 夹住；地板若超过 T_max 也要先钳到
T_max，不能让 clamp 反转。
`--floor-target-ms` 是唯一例外：它不允许被钳制——`>= T_max` 在启动/连接期直接拒绝（见 §4.3）。该例外只作用于 **u64
exact-media 路径**；u16 legacy 是冻结路径，根本不读手工下限，轨迹与 floor=0 逐位相同。

### 4.3 target 公式与漂移地板

```text
jitter_ms = max(tail_p99_ms, min(stall_peak_ms, stall_cap_ms))
block_ms  = max(measured_arrival_gap_p99_ms 或 10ms, pull_interval_ewma_ms)
target_ms = clamp(jitter_ms + block_ms + packet_ms, floor_ms, T_max_ms)
desired   = max(1, ceil(target_ms / packet_ms))
floor_ms  = min(max(geometric_floor_ms, drift_floor_ms, floor_target_min_ms), T_max_ms)   // 仅 u64
floor_ms  = geometric_floor_ms                                                           // u16 冻结

drift_floor_ms = drift_used × drift_floor_tc_ms + packet_ms + measured_block_ms
                 + drift_floor_margin_ms
drift_used     = 收敛档（drift_valid + 30s 干净窗） ? drift_ff_error_bound
                 : drift_cold_bound
```

`floor_target_min_ms` = `--floor-target-ms`（默认 0 = 不加这一项）。它只作为 **u64** 合成地板的第三项， **不进入**
`drift_floor_ms` 诊断、不参与 drift 估计/FF、不新增评估节拍。u16 legacy 冻结路径不读它：`effective_floor` 只取几何地板，因此同一输入下
floor=20ms 与 floor=0 的 u16 轨迹逐位相同。连接期校验必须严格小于 T_max；越界拒绝启动，不静默钳制。

**固定 target（`--fixed-target-ms > 0`）不走上面的公式**：`update_target()` 完全不运行（5s
网格、事件触发、涨/跌票、reserve、漂移地板都停），因此也没有 `floor_ms` /
`desired` / 评估日志。它只有一条解析：

```text
fixed_slots = clamp(slots_for_ms_ceil(fixed_ms), 1, capacity - 1)
initial_target = prefill_target = reset_target = fixed_slots
```

固定值必须 `< T_max`（启动/连接期各验一次；越界拒绝而不是钳制），但 **不再**受
`capacity × 2/3` 起步比例约束；低于几何地板时只打一次
`event=client.fixed_target_below_floor`，不拒绝、也不抬升。固定模式与 `--floor-target-ms > 0` 互斥（floor
只在评估里生效，配置了也永远不会被评估）。 CLI、C API v1 与 GUI（`settings_version=1`）都只使用毫秒固定目标。

**raw `drift_ppm` 任何情况下都不进入地板**。`drift_valid` 只表示漂移窗口长度/样本数够了，不是网络干净判据；`udp_impair`
的随机延迟/乱序会污染 arrival-based 漂移估计，旧行为把
`max(|drift_ppm|, drift_cold_bound)` 放进地板，曾把 target 顶到 `T_max`。现在只有连续 6 次（30s）干净评估且 `drift_valid`
的收敛档才使用 FF 误差界；其余（短窗、源 gap、静默、切歌，以及 valid 但未收敛）一律用冷启界。两界当前同为 400ppm，但语义独立：收敛档是
FF 残差界，冷启档是“无收敛兜底”界；真实漂移由速率环的 FF/PI 吸收，不由地板兜底。这样 random delay/ reorder 不能经地板抬高
target。地板仍钳到 `T_max`：raw drift 不再产生大值，但 block 项用实测到达 P99（延迟阶跃/积压可达数百 ms）没有上界，防御性钳制仍必需。

| 常量                             |                                           值 | 定义位置                                                  |
|----------------------------------|---------------------------------------------:|-----------------------------------------------------------|
| `stall_cap_ms`                   |                                        44 ms | `playout_policy.h`                                        |
| `capture_block_ms`               |                                        10 ms | `playout_policy.h`                                        |
| `target_floor_ms` 初始种子       |                 0（= 公式下限 block+packet） | `playout_policy.h`                                        |
| `target_floor_min_ms` 手工硬下限 | 0 ms（off）；CLI `--floor-target-ms`；仅 u64 | `playout_policy.h`                                        |
| `drift_floor_tc_ms`              |                                     10000 ms | `playout_policy.h`                                        |
| `drift_ff_error_bound`           |                             0.0004（400ppm） | `playout_policy.h`                                        |
| `drift_cold_bound`               |                             0.0004（400ppm） | `playout_policy.h`                                        |
| `drift_floor_margin_ms`          |                                         2 ms | `playout_policy.h`                                        |
| `max_rise_rate_ms_per_s`         |                                       5 ms/s | `playout_policy.h`                                        |
| `max_fall_step_ms`               |                                   20 ms/评估 | `playout_policy.h`                                        |
| `target_reserve_decay_ms`        |                                     30000 ms | `playout_policy.h`                                        |
| `event_eval_stall_threshold_ms`  |                              30 ms（0 = 关） | `playout_policy.h`；CLI `--stall-event-eval-threshold-ms` |
| `event_eval_min_interval_ms`     |                                      1000 ms | `playout_policy.h`；CLI `--stall-event-eval-interval-ms`  |

- **stall 事件触发评估（默认开）**：5s 周期网格保持不变；单次 push 的
  `stall_peak_ms > event_eval_stall_threshold_ms` 时，不等下一拍网格，立即走 **同一条**
  评估体一次。条件还包括：仅 u64 生产路径（u16 冻结路径永不进入）、
  `event_eval_min_interval_ms > 0` 且 `now_ns` 严格晚于上次事件评估、距上次不少于该间隔。相等时间戳的重复 push
  合并为同一拍（不评估、不消耗限速窗口）；时钟回退按 reset 语义视为到期。一次触发一次评估；与周期评估同拍时合并为一次（只做一次评估）。事件评估只
  推进事件时间戳， **不推进也不重排** 5s 网格相位。25ms/eval 涨帽、clean 门控、reserve、
  `high_water` 与 clean 语义全部不变；也没有稳态 +4/+6ms 地板余量。 **stall 门 = 0（关检测）时 `stall_peak_ms` 恒为
  0，事件触发永远不会发生**，评估回到纯 5s 网格。
- 阈值 30ms 的依据：干净 5G 实测最大 stall 18.9ms（留约 11ms 余量），实测拥塞瞬态 stall ~45ms。2.4G PCM10 路径的 stall 门是
  50ms，正常不会产生 >30ms 的 `stall_peak`，预期不触发。真机 5G 已跑通事件触发路径，但没有做关闭/开启的收益 A/B；默认开是
  owner 的取舍（稳定性优先于低延迟招牌），不是“实网已验证”。`0` 关闭；启用事件触发时间隔必须 >0，否则 CLI
  拒绝。调参建议见 [playback_tuning.md](playback_tuning.md)。

- 快攻（rise）：每次评估步长 `min(gap, 5ms/s × 5s)`，即最多 25ms， **按帧精确累加**；上界钳到 `max_target_slots`。loss
  **绝不驱动** rise。
- 快降（fall）：只有 clean 窗才降。地板驱动时每评估最多 20ms（理论上限 4ms/s，不是实际回落率）；抖动驱动保留 6 票/30s、每次 −1
  槽的慢放。实际 clean 回落由 reserve 衰减限速，约 25s（从 clean 窗起点计）。
- reserve：rise 买到的、高于当时地板的 cushion（帧）。clean 窗内线性衰减到 0；
  `reserve_evals = round(30000 / 5000) = 6`。`reserve_frames = base × (6−clean_votes)/6`。
- clean 窗 = `loss_clean && stall_clean && state_clean`：无新 loss_gap、`stall_peak≤0`、上一拍不是 `Starved`。非 clean
  不降，票清零，reserve 保持。
- 漂移地板只在 u64 路径存在；u16 冻结路径 `drift_floor_ms ≡ 0`，也没有 reserve。

### 4.4 掩盖、重锚与速率

| 项                           |                                           值 | 定义位置 / 说明                                                                                                                                                                                                                                |
|------------------------------|---------------------------------------------:|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| Opus PLC 上限                |                                        50 ms | `playout_policy.h` `max_plc_ms`；超过转静音；长洞跳转/时间线几何也用它折槽                                                                                                                                                                     |
| PCM 掩盖上限                 |                                        50 ms | `playout_policy.h` `pcm_fill_ms`；**真实帧上限**（统一 `std::llround(ms×rate/1000)`，如 44.1k/15ms = 661.5 → 662；cap 处包络严格 0）；0/负/非有限/不足半帧 = 关闭 PCM 渲染器                                                                   |
| PCM 历史环                   |                                        40 ms | `PcmConcealer` 按 `ceil(40ms×rate/1000)` 帧预分配（48k=1920、96k=3840、192k=7680）；采样率上限 `AUDIO_FORMAT_MAX_SAMPLE_RATE`=768k（40ms=30720 帧/声道，8ch f32 ≈1MiB）；构造/会话采样率确定时分配、pull 零分配；只提供上下文/能量，不直接重播 |
| PCM 重播模板                 |                                        10 ms | `ceil(10ms×rate/1000)` 帧（48k=480、96k=960），且不超过真实历史帧数；缺口只从模板起点循环这 10ms，20ms 缺口 = 最近 10ms 播两遍                                                                                                                 |
| PCM 接缝/恢复淡化            |                                      1.33 ms | `playout_policy.h` `pcm_fade_ms`；掩盖起点、历史环回与恢复点共用                                                                                                                                                                               |
| 连续越窗判重锚               |                                         3 次 | `playout_policy.h` `reanchor_after_rejects`                                                                                                                                                                                                    |
| 重锚冷却                     |        56 ms，且 `max(56, 2×pull 间隔 EWMA)` | `playout_policy.h` `reanchor_cooldown_ms` / `effective_cooldown_ms`                                                                                                                                                                            |
| 连续 Late 判后退             |                                       100 ms | `playout_policy.h` `late_reanchor_ms`                                                                                                                                                                                                          |
| 渲染断流判据                 | 相邻 pull 间隔 > 100ms；运行期按端点几何覆盖 | `playout_policy.h` `restart_gap_ms`                                                                                                                                                                                                            |
| 恢复时 lead 超 target 才动手 |                                        15 ms | `playout_policy.h` `restart_lead_ms`                                                                                                                                                                                                           |
| 速率执行器死区               |                      3 ms（仅纯 P/u16 路径） | `audio/playback/playout/rate_actuator.h` `deadband_ms`                                                                                                                                                                                         |
| 速率上限（u16 legacy 纯 P）  |                                          ±1% | `rate_actuator.h` `max_ratio`                                                                                                                                                                                                                  |
| 速率上限（u64 生产）         |                         ±300ppm（≈0.5 音分） | `rate_actuator.h` `max_ratio_u64`                                                                                                                                                                                                              |
| 速率时间常数                 |                                      5000 ms | `rate_actuator.h` `time_constant_ms`                                                                                                                                                                                                           |
| 速率变化斜率                 |            1%/s（u64 输出仍受 ±300ppm 限幅） | `rate_actuator.h` `slew_per_second`                                                                                                                                                                                                            |
| BL EWMA 时间常数             |                                        75 ms | `rate_actuator.h` `bl_ewma_tau_ms`                                                                                                                                                                                                             |
| PI 积分增益                  |                                    1e-8 ms⁻² | `rate_actuator.h` `ki_per_ms2`                                                                                                                                                                                                                 |

速率执行器只修播放时钟与媒体时钟的缓慢漂移，不修缺口/丢包；缺口交给掩盖，迟到/越窗交给重锚/DropToTarget。u64 生产路径的连续权限独立压到
±300ppm， target 阶跃瞬态也在听阈下；u16 冻结路径仍为 ±1%。速率控制要求会话编码为 `f32` 或 `s16`
（其它位深会禁用并打 warn）。

### 4.5 估计器与源时钟观测常量

| 常量                                                            |                                     值 | 定义位置                                                               |
|-----------------------------------------------------------------|---------------------------------------:|------------------------------------------------------------------------|
| `ESTIMATOR_REORDER_WINDOW_PACKETS`                              |                                     64 | `playout_config.h`                                                     |
| `ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS`                     |                             5.0 包周期 | `playout_config.h`；仅作为 auto 公式乘数（CLI/C API 均不暴露包周期）   |
| `ESTIMATOR_STALL_FLOOR_MS`                                      |                                  15 ms | `playout_config.h`；auto 口径的物理下限，显式毫秒门不套                |
| `ESTIMATOR_STALL_THRESHOLD_AUTO_MS`                             |                                     -1 | `playout_config.h`；配置/CLI 的 auto 哨兵                              |
| `ESTIMATOR_COMPONENT_DEFAULT_STALL_THRESHOLD_MS`                |                                  50 ms | `playout_config.h`；组件单独使用且不传门时的默认值（生产总是传解析值） |
| stall 门解析                                                    |       `max(5×packet_ms, 15ms)`（auto） | `runtime::resolve_estimator_stall_threshold_ms`                        |
| `ESTIMATOR_TIMELINE_GAP_TOLERANCE_PACKETS`                      |                             2.0 包周期 | `playout_config.h`                                                     |
| `ESTIMATOR_LOSS_TOL_MS`                                         |                                   2 ms | `playout_config.h`                                                     |
| `ESTIMATOR_REORDER_BACKFILL_MS`                                 | 50 ms；有效窗 `max(50ms, 3×packet_ms)` | `playout_config.h`                                                     |
| `ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC`                         |                                20 ms/s | `playout_config.h`                                                     |
| `ESTIMATOR_TRANSIT_STEP_PACKETS` / `MIN_MS` / `LEVEL_GAIN`      |                      2.5 / 10ms / 1/64 | `playout_config.h`                                                     |
| `ESTIMATOR_TAIL_WINDOW_PACKETS`                                 |                                   2048 | `playout_config.h`                                                     |
| `ESTIMATOR_TAIL_HISTOGRAM_BUCKETS` / `QUANTILE` / `MIN_SAMPLES` |                        64 / 0.99 / 128 | `playout_config.h`                                                     |
| `SOURCE_CLOCK_DRIFT_TAU_MS`                                     |                               60000 ms | `playout_config.h`；包络斜率 EWMA                                      |
| `SOURCE_CLOCK_DRIFT_BUCKET_NS` / `_BUCKETS`                     |                   2 s / 32（64s 滑窗） | `playout_config.h`                                                     |
| `SOURCE_CLOCK_DRIFT_MIN_BUCKET_SAMPLES`                         |                                      8 | `playout_config.h`                                                     |
| `SOURCE_CLOCK_DRIFT_MIN_VALID_BUCKETS` / `_VALID_SPAN_NS`       |                              24 / 50 s | `playout_config.h`                                                     |
| `SOURCE_CLOCK_DRIFT_SANITY_PPM`                                 |                                500 ppm | `playout_config.h`；超出拒收                                           |
| `SOURCE_CLOCK_DRIFT_SLEW_PPM_PER_S`                             |                               20 ppm/s | `playout_config.h`；发布值斜率                                         |

### 4.6 u16 冻结路径

u16 是旧数据通路的遗留，只由冻结回归覆盖， **不是产品行为**。它的数值契约与 u64 生产路径不同：

| 项                 | u16 冻结值                              |
|--------------------|-----------------------------------------|
| 控制状态           | 槽（`current_target_slots_`）           |
| 速率环             | 纯 P，无积分/前馈                       |
| 上界               | `capacity − 2` 槽（T_max）              |
| 涨 / 跌            | 2 票上涨 / 6 票下降，每次 1 槽          |
| 控制态帧           | 无                                      |
| 漂移地板 / reserve | 无（`drift_floor_ms ≡ 0`、reserve ≡ 0） |
| headroom           | 恒 2 槽                                 |

生产代码在首个 u64 包到达后由 `has_u64_media()` 门控到 u64 分支；u16 分支逐位冻结。

## 5. 诊断、控制与设备节奏

| 常量 / 项         |      值 | 定义位置                                                                                |
|-------------------|--------:|-----------------------------------------------------------------------------------------|
| 诊断快照间隔      | 1000 ms | `../aqua_core/include/aqua/config/diagnostics_config.h` `DIAGNOSTICS_SNAPSHOT_INTERVAL` |
| 热路径日志节流    |     1 s | 同上 `LOG_THROTTLE_INTERVAL_NS`                                                         |
| control poll      |  500 ms | `../aqua_core/include/aqua/config/runtime_config.h` `RUNTIME_CONTROL_POLL_INTERVAL`（`runtime/runtime_state.h` 仅 `using` 转发） |
| 设备事件合并窗口  | 1000 ms | `runtime/gating/device_event_window.h` `DeviceEventMergeWindow`                         |
| push 拒绝汇总节流 | 1000 ms | `../aqua_core/include/aqua/config/diagnostics_config.h` `LOG_REJECT_INTERVAL_MS`        |

## 6. 设备切换预算

| 项                            | 值                                           | 定义位置                                                                                                                |
|-------------------------------|----------------------------------------------|-------------------------------------------------------------------------------------------------------------------------|
| 候选链                        | `[目标设备, 先前的实际设备, 系统默认]`，去重 | `PlaybackManager` / `CaptureManager`                                                                                    |
| 候选链内瞬时错误重试          | 4 次，退避 200ms × n                         | `config/playback_config.h` `PLAYBACK_SWITCH_RETRY_ATTEMPTS` / `PLAYBACK_SWITCH_RETRY_BACKOFF`                           |
| 设备丢失 restart 预算         | 10s 窗口 3 次，耗尽 Fatal                    | `config/playback_config.h` `PLAYBACK_RETRY_WINDOW` / `PLAYBACK_MAX_ERROR_RESTARTS`                                      |
| 默认跟随预算                  | 10s 窗口 3 次，耗尽只暂停跟随、不 Fatal      | `config/playback_config.h` `PLAYBACK_FOLLOW_WINDOW` / `PLAYBACK_MAX_FOLLOWS`                                            |
| 跟随合并                      | 200 ms                                       | `config/playback_config.h` `PLAYBACK_FOLLOW_COALESCE`                                                                   |
| 路由未稳定窗口                | 400 ms                                       | `config/playback_config.h` `PLAYBACK_ROUTE_SETTLE_WINDOW`                                                               |
| settle 重试间隔 / 窗口 / 次数 | 200ms / 5s / 8                               | `config/playback_config.h` `PLAYBACK_SETTLE_RETRY_INTERVAL` / `PLAYBACK_SETTLE_WINDOW` / `PLAYBACK_MAX_SETTLE_RESTARTS` |
| 回滚重试                      | 4 次，退避 200ms × n，由 500ms tick 驱动     | `config/playback_config.h` `PLAYBACK_SWITCH_RETRY_*`；`playback_manager.cpp` `drive_pending_rollback()`                 |
| capture 错误 restart          | 10s 窗口 3 次，耗尽 Fatal                    | `config/capture_config.h` `CAPTURE_RETRY_WINDOW` / `CAPTURE_MAX_ERROR_RESTARTS`                                         |
| capture 默认跟随预算          | 10s 窗口 3 次，耗尽只暂停跟随、不 Fatal      | `config/capture_config.h` `CAPTURE_FOLLOW_WINDOW` / `CAPTURE_MAX_FOLLOWS`                                               |
| 设备事件合并                  | 1s                                           | `config/runtime_config.h` `DEVICE_EVENT_MERGE_WINDOW`                                                                   |
| 源时钟漂移合理性门            | 500ppm                                       | `playout_config.h` `SOURCE_CLOCK_DRIFT_SANITY_PPM`                                                                      |
| resync 静止超时               | 2s                                           | `config/runtime_config.h` `RESYNC_QUIESCE_TIMEOUT`                                                                      |
| UDP 静默告警 / 重复           | 3s / 5s                                      | `config/runtime_config.h` `SERVER_SILENT_WARN_DURATION` / `SERVER_SILENT_WARN_REPEAT_INTERVAL`                          |

capture 侧没有 settle 预算；capture 的 pinned 源丢失是严格 Fatal，不做静默换源。 client 侧设备丢失/跟随/显式选择是三条独立预算；显式
`set_playback_device` 只重置 error/settle 两套窗口，不动跟随额度。

## 7. CLI

两个 CLI 都先解析参数，再构造 runtime。`--help`/`--version`/`--list-devices` 是提前退出路径；其余错误退出码 1。数值旋钮的
0/负值语义在各表后单独说明。

### 7.1 aqua_server

| 参数                                                 | 默认                | 说明                                                                                    |
|------------------------------------------------------|---------------------|-----------------------------------------------------------------------------------------|
| `--bind-ipv4`                                        | `0.0.0.0`           | 控制面 + 数据面共用的 IPv4 绑定；`none` 关闭该族                                        |
| `--bind-ipv6`                                        | `::`                | 同上，IPv6；v6_only                                                                     |
| `--tcp-port`                                         | 50051               | 控制面 TCP 端口，1..65535                                                               |
| `--udp-port`                                         | 50051               | 数据面 UDP 端口，两族共用，1..65535                                                     |
| `--default-codec`                                    | `pcm`               | `pcm` / `opus`；服务端自己的流、未表态客户端默认，并决定会话格式与会话默认时长          |
| `--request-audio-encoding`                           | 后端默认格式        | `s16`/`s24`/`s32`/`f32`/`u8`；必须与 channels/sample-rate 同时给（三项 = 精确会话格式；高级覆盖，设备原生不支持时由严格采集后端返回 `FormatUnsupported`） |
| `--request-audio-channels`                           | 后端默认格式        | 1..64                                                                                   |
| `--request-audio-sample-rate`                        | 后端默认格式        | 1..768000                                                                               |
| `--default-pcm-packet-duration-ms`                   | 2                   | (0,100]；非有限值/0/负值拒绝；PCM 会话与只请求 PCM 的客户端使用                         |
| `--default-opus-packet-duration-ms`                  | 5                   | 仅 2.5/5/10/20；Opus 会话与只请求 Opus 的客户端使用                                     |
| `--default-opus-bitrate-kbps`                        | 160                 | 32/64/80/96/128/160/192/256/320；客户端请求 Opus 但未指定码率时下发                     |
| `--allow-pcm-connection` / `--allow-opus-connection` | true                | 允许协商对应 codec；至少一个 true，且默认 codec 必须被允许                              |
| `--audio-packet-frames`                              | 0（由默认时长派生） | 仅覆盖会话 F；不得 <16；PCM 帧 ≤8192B；Opus 仅 120/240/480/960                          |
| `--capture-source`                                   | `loopback`          | `loopback` / `input`                                                                    |
| `--capture-device`                                   | 跟随系统            | 必须匹配 capture-source 方向；解析失败拒绝启动                                          |
| `--session-timeout-ms`                               | 5000                | 1..4294967295（uint32）                                                                 |
| `--session-reap-interval-ms`                         | 200                 | 1..4294967295（uint32）                                                                 |
| `--log-level`                                        | Info                | trace/debug/info/warn/error/fatal                                                       |
| `--log-file`                                         | 无                  | 同时写文件；启动截断、逐条 flush                                                        |
| `--list-devices`                                     | —                   | 列出 INPUT/OUTPUT 后退出                                                                |
| `--version` / `--help`                               | —                   | 打印后退出                                                                              |

已移除、不要再写进新文档的 server 参数：`--dispatch-source`、`--audio-queue-capacity`
（块环是唯一媒体分发路径）。

### 7.2 aqua_client

| 参数                         | 默认                | 说明                                                                                                                                                                                                                                                                                                                                                        |
|------------------------------|---------------------|-------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `--server-ip`                | 必填                | 具体 IPv4/IPv6 字面量；不解析 DNS，不接受通配地址/ v4-mapped                                                                                                                                                                                                                                                                                                |
| `--server-port`              | 50051               | 控制面 TCP 端口，1..65535                                                                                                                                                                                                                                                                                                                                   |
| `--udp-port-override`        | 服务端通告          | 只覆盖端口，不覆盖地址；0 拒绝                                                                                                                                                                                                                                                                                                                              |
| `--client-name`              | `aqua-client`       | 1..128 字节                                                                                                                                                                                                                                                                                                                                                 |
| `--request-codec`            | 空（不表态）        | `pcm` / `opus`；握手偏好，服务端可拒绝或协商不同打包时长，实际值见 `event=client.stream_negotiated`                                                                                                                                                                                                                                                         |
| `--request-packet-ms`        | 0（不表态）         | 0 或 (0,100]；服务端按能力裁决                                                                                                                                                                                                                                                                                                                              |
| `--request-opus-kbps`        | 0（服务端默认 160） | 仅 Opus 有意义；0 或 6..512，越界由 Core 拒绝，不静默钳制                                                                                                                                                                                                                                                                                                   |
| `--capacity-ms`              | 110                 | >0；连接时换算为 4..1024 槽，否则连接失败                                                                                                                                                                                                                                                                                                                   |
| `--startup-target-ms`        | 11                  | ≥0；0 = 只用几何地板；只影响**起步** target；毫秒→槽向上取整（不低于指定值）                                                                                                                                                                                                                                                                                |
| `--floor-target-ms`          | 0（off）            | **高级 opt-in 手工硬下限（仅 u64）**；>0 = u64 每次评估 `floor=max(几何,漂移,本值)` 且抬到起步 target；必须 `< T_max`（默认 90ms），否则启动/连接拒绝；u16 冻结路径忽略（一次性 `event=playout.floor_target_ignored`）；不改 drift/FF/速率/评估节拍                                                                                                         |
| `--stall-peak-cap-ms`        | -1                  | **毫秒口径**；>0 = 覆盖；0 = 关闭 stall 项；<0 = 策略默认 44ms；与 ptime 解耦                                                                                                                                                                                                                                                                               |
| `--stall-decay-ms-per-s`     | 20                  | ms/s；0 = 峰值永久保持；<0 = 默认                                                                                                                                                                                                                                                                                                                           |
| `--stall-threshold-ms`       | -1（auto）          | **毫秒权威口径**；`>0` = 精确物理门（不套 15ms 下限）；`0` = 关检测；`<0` = auto = `max(5 × packet_ms, 15ms)`；非有限值拒绝；显式 `<15ms` 接受但启动期 warn                                                                                                                                                                                                 |
| `--fixed-target-ms`          | 0（自适应）         | **毫秒权威的固定 target**；`>0` = 关闭全部自适应评估、起步/prefill/reset = `slots_for_ms_ceil(fixed_ms)` 槽；只受 `capacity−1` 约束（不套 2/3）；必须 `< T_max`（默认 90ms），否则启动/连接拒绝；负值/非有限值拒绝；与 `--floor-target-ms` 互斥；`--startup-target-ms` 被忽略并 warn 一次；低于几何地板只 warn。旧布尔 `--playback-fixed-target` 已硬切移除 |
| `--disable-concealment`      | off                 | **全局掩盖开关**：关闭后 PCM 渲染器与 Opus `decode_plc` 都不执行（缺口直接静音）；默认开，PCM/Opus 两路不叠加                                                                                                                                                                                                                                               |
| `--disable-splice`           | off                 | 关闭接缝 crossfade                                                                                                                                                                                                                                                                                                                                          |
| `--disable-rate-control`     | off                 | 关闭连续速率执行器；唯一开关，没有正向形式；省略 = 开启                                                                                                                                                                                                                                                                                                     |
| `--packet-trace`             | off                 | 每包一行 `event=playout.pot`（trace 级；需 `--log-level trace`）                                                                                                                                                                                                                                                                                            |
| `--test-drop-audio-percent`  | 0                   | **仅测试**：0..100，按序号哈希丢弃已收包                                                                                                                                                                                                                                                                                                                    |
| `--test-force-target-slots`  | 0                   | **仅测试**：强制 T 槽数，0=off；controller 钳到 `capacity−2`                                                                                                                                                                                                                                                                                                |
| `--device-buffer-frames`     | 0                   | 设备 I/O 粒度；0 = 后端默认低延迟（WASAPI 最小周期；PipeWire 约 5ms 向上取整到 2 的幂）；不是网络 F                                                                                                                                                                                       |
| `--endpoint-padding-periods` | 1.5                 | WASAPI 端点水位；≤0 = 灌满；>0 钳到 [1 周期, buffer]                                                                                                                                                                                                                                                                                                        |
| `--output-device`            | 跟随系统            | OUTPUT endpoint id；启动期解析失败拒绝启动                                                                                                                                                                                                                                                                                                                  |
| `--log-level`                | Info                | 同上                                                                                                                                                                                                                                                                                                                                                        |
| `--log-file`                 | 无                  | 同上                                                                                                                                                                                                                                                                                                                                                        |
| `--list-devices`             | —                   | 列出 OUTPUT 后退出                                                                                                                                                                                                                                                                                                                                          |
| `--version` / `--help`       | —                   | 打印后退出                                                                                                                                                                                                                                                                                                                                                  |

已移除的历史 client 槽覆盖参数： **`--jb-capacity`** 与 **`--jb-min-target`**（值为槽）。现在 CLI 与 C API 都只提供毫秒口径（C
API v1 没有槽覆盖字段）。

### 7.3 数值语义与优先级

- `--disable-rate-control`：cxxopts 布尔，默认 false；传 `--disable-rate-control` 即
  `config.playout_rate_control = false`。它是唯一开关，没有正向形式；省略即保持速率控制开启，显式
  `--disable-rate-control=false` 等价于省略。
- `--stall-peak-cap-ms`：`0` = 关闭 stall 峰值项；负值 = 用内置默认。
- `--stall-decay-ms-per-s`：`0` = 峰值永久保持（不是关闭衰减机制）；负值 = 用内置默认。
- `--stall-threshold-ms`： **毫秒是权威口径**。默认 `-1` = auto (`max(5 × packet_ms, 15ms)`)；`0` = 关检测（裸 RFC 3550，唯一
  A/B 开关）；
  `>0` = 精确物理门， **不套 15ms 下限**（显式就是显式，10 就是 10ms）；任意负值都是 auto 哨兵；`NaN`/`±Inf` 解析期拒绝。显式值
  `<15ms` 与正常采集块成串间隔（约 7–11ms）重叠，会按原值生效但启动期打一次
  `event=client.stall_gate_below_floor`。旧拼写 `--playback-stall-threshold`（包周期） **已硬切移除**，按未知选项失败。
- 所有浮点数值项（`--request-packet-ms`、播放参数的毫秒/百分比项、
  `--test-drop-audio-percent`、`--endpoint-padding-periods`）必须有限：
  `NaN` / `±Inf` 解析期显式报错，不会被落成默认值或未定义转换；负值/0 的哨兵语义按上面的逐项说明处理。Core 的
  `validate_client_playout_config` 对直接装配
  `ClientRuntimeConfig` 的入口（C API / GUI / embedder）做同一道拒绝，位置在
  `start()`/connect 碰设备与网络之前。
- `--capacity-ms`：必须 >0；换算后 4..1024 槽。0/负值解析期拒绝。
- `--startup-target-ms`：≥0；0 = 只用几何地板；负值解析期拒绝。
- `--floor-target-ms`：默认 0 = off。>0 时必须有限且 **严格小于**
  `T_max = capacity − 20ms headroom`（默认 110ms ⇒ 90ms）；解析期先按毫秒容量检查，连接期再按实际换算槽数/包时长精确检查，任一失败都拒绝启动。负值/非有限值
  解析期拒绝。不静默钳制；显式 `0` 在 `event=cli.playback_options` 里来源仍为 `cli`。仅作用于 u64 exact-media 生产路径；u16
  legacy 冻结路径忽略它（>0 时在确认 u16 会话后打一次 `event=playout.floor_target_ignored reason=u16_legacy`）， **不因 u16
  拒绝该选项**。
- `--fixed-target-ms`：默认 0 = 自适应。>0 时同一套有限/`< T_max` 校验（解析期按毫秒容量、连接期按实际槽几何各一次），另加两条交互规则：
    - 与 `--floor-target-ms > 0` **互斥**——固定模式不跑评估，floor 永远不会被评估；两者同时给会被拒绝（
      `validate_client_playout_config`），不静默忽略。
    - `--startup-target-ms` 在固定模式下不参与：显式传入时启动期 warn 一次（`event=client.fixed_target_startup_ignored`
      ）；test-only 强制槽钩子同理（`event=client.fixed_target_force_hook_ignored`，它只在评估里生效）。
    - 解析：`fixed_slots = clamp(slots_for_ms_ceil(fixed_ms), 1, capacity − 1)`；低于几何地板只打一次
      `event=client.fixed_target_below_floor`，不拒绝、不抬升。
    - 旧拼写 `--playback-fixed-target`（布尔、固定 4 槽） **已硬切移除**，按未知选项失败。
- `--endpoint-padding-periods`：必须有限；≤0 = 灌满端点；正值钳到
  `[1 个引擎周期, 端点缓冲]`，所以 (0,1) 实际是 1 个周期（零余量）。
- `--packet-trace` 打开但日志级别不到 trace 时，启动期会打一条 warn；建议同时用
  `--log-file`，否则控制台会被逐包行淹没。
- 这些播放/设备参数都是 **连接属性**：播放窗口构造时确定，运行期不可切换；改完要重连。

## 8. C API 默认值（Android）

`aqua_capi` 是 Android/JNI 专用的 client 播放侧 C 边界（[decisions.md](decisions.md) §14），当前是 **单一代际 v1**：只有一个
`aqua_client_config_t` + `aqua_client_create()`，没有旧结构体、`present` 位图或兼容入口。`libaqua.so` 与 APK 始终一起重建，
`struct_size` 必须等于本库 sizeof；不匹配直接拒绝（构建产物错配，不是可兼容场景）。

配置字段全部显式给定，与 `ClientRuntimeConfig` / CLI 同义；只有少数可选旋钮用负值表达“策略默认”（见下表的 stall 三项）。数值的
finite/range 校验仍由 Core 的 `validate_client_*` 在 `start()` 前统一完成，C API 不复制第二套规则；失败原因经
`aqua_client_get_last_error()` 读回。

| 字段                            | 语义                                                         | 默认 / 备注                               |
|---------------------------------|--------------------------------------------------------------|-------------------------------------------|
| `struct_size`                   | `sizeof(aqua_client_config_t)`                               | 不匹配 = NULL                             |
| `server_ip`                     | 控制面目标（IP 字面量，不解析 DNS）                          | 必填                                      |
| `server_port`                   | TCP 控制面端口                                               | 0 = 50051                                 |
| `udp_port_override`             | 覆盖通告的 UDP 端口                                          | 0 = 用通告值                              |
| `client_name`                   | 协议身份                                                     | NULL/空 = `aqua-client`                   |
| `log_level`                     | 日志级别                                                     | -1 = 保持当前                             |
| `request_codec`                 | 握手 codec 偏好                                              | -1=auto / 0=PCM / 1=Opus                  |
| `request_packet_ms`             | 打包时长偏好                                                 | 0 = 不表态                                |
| `request_opus_kbps`             | Opus 码率偏好                                                | 0 = 不表态                                |
| `capacity_ms`                   | 播放窗口容量                                                 | 必须 > 0（App 预设 110）                  |
| `startup_target_ms`             | 起步 target 抬升                                             | >= 0（App 预设按档位；0 = 只用几何地板）  |
| `fixed_target_ms`               | 固定 target                                                  | 0 = 自适应；>0 关闭自适应评估             |
| `floor_target_ms`               | 手工 target 硬下限                                           | 0 = off；仅 u64 精确媒体路径              |
| `stall_peak_cap_ms`             | stall 峰值项上限                                             | >=0 权威（0 = 关）；<0 = 策略默认 44      |
| `stall_peak_decay_ms_per_sec`   | 峰值衰减                                                     | >=0 权威（0 = 永久）；<0 = 默认 20        |
| `stall_threshold_ms`            | stall 门                                                     | >=0 权威（0 = 关）；<0 = auto             |
| `stall_event_eval_threshold_ms` | 事件评估阈值                                                 | >=0；0 = 关闭事件触发                     |
| `stall_event_eval_interval_ms`  | 事件评估最小间隔                                             | 阈值 >0 时必须 >0（默认 1000）            |
| `device_buffer_frames`          | 设备 I/O 粒度                                                | 0 = 后端自选（AAudio 容量上限）           |
| `device_id`                     | 起步目标播放设备                                             | NULL = 跟随系统                           |
| `prefer_current`                | 起步路由                                                     | 0 = FollowSystem，非 0 = PreferCurrent    |
| `low_latency`                   | AAudio 性能模式                                              | 0 = NONE，非 0 = LOW_LATENCY（都 SHARED） |
| `concealment`                   | 掩盖总开关                                                   | 1 = 开（默认）                            |
| `splice`                        | 接缝 crossfade                                               | 1 = 开（默认）                            |
| `rate_control`                  | u64 ±300ppm 速率执行器（u16 ±1% 仅为 core 内部冻结兼容路径） | 1 = 开（默认）                            |

App 的预设是产品值（见 [android.md](android.md) §5.1），桌面 client 与 Android 使用同名同值的 10 档预设；不随 core
默认自动漂移。core 的播放窗口默认值见 §4。

不暴露的 CLI 能力：`--test-*` 测试钩子、`--packet-trace`、`--log-file`、WASAPI 专属的
`--endpoint-padding-periods`。三个播放开关（掩盖 / 拼接 / 速率控制）已作为正向布尔字段暴露。

请求值不是生效值：`request_codec` / `request_packet_ms` / `request_opus_kbps` 都只是握手偏好；实际 codec / 打包时长 / 码率以
`aqua_connect_result_t` 的 `codec` /
`packet_ms` / `opus_bitrate_kbps` 为准。

### 8.1 模块化快照

C API 只暴露 5 组有真实来源的字段：

| 分组                      | 内容                                                                          |
|---------------------------|-------------------------------------------------------------------------------|
| `aqua_state_snapshot_t`   | 生命周期、路由、切换事务、设备 id、三个播放开关                               |
| `aqua_stream_snapshot_t`  | 本地输出流几何 / 缓冲 / 回调开销 / 端点延迟                                   |
| `aqua_net_snapshot_t`     | transport、datagram 分类、heartbeat、JitterEstimator                          |
| `aqua_playout_snapshot_t` | 窗口几何、target/lead、缺帧/掩盖、恢复动作、速率/漂移、延迟账本之外的端到端量 |
| `aqua_ledger_snapshot_t`  | 延迟账本各段（total / sum / unaccounted / decode / store / endpoint）         |

每组首字段是 `field_count`；JNI 返回 `LongArray(field_count)`，`[0] = field_count`。时间量（`*_ms`）跨 JNI 用微秒（×1000），比值
×1e6；槽计数（`*Slots` /
`dropFrames`）是计数，不表示时间，App 显示时按会话包长换算成 ms。

## 9. 不能通过 CLI/C API 修改的协议固定项

- 控制面 v1、8 字节帧头、4096 字节 body 上限、当前消息类型编号。
- Audio wire：12B RTP + 2B 分片头、PT 96/97/98、u16 seq、u32 timestamp/SSRC、 Heartbeat 5 字节小端、单 datagram 1414B 协议上界。
- 一个会话一套采样率/声道/位深；协议 **不携带** `capture_block_frames`，该字段未上线。客户端几何地板用观测到的到达
  P99，未建立时用 10ms 名义值。
- 会话内 `AudioFormat` 与 `F` 固定；设备可运行期切换，格式不可热切换。
- 每个内容 datagram 的 wire seq 严格 +1；同一帧的各分片共享 timestamp；时钟 marker 不占内容 seq。
- 没有 TCP 媒体通道；音频恒走 UDP。

## 10. 已知的常量/注释冲突（按行为记录）

以下不是“代码 bug”，是文档/注释与当前行为不一致。 **文档以行为为准**，不要为了迎合旧常量去改代码。

1. **控制面 keepalive 判死阈值（已收编，不再冲突）**：`CONTROL_KEEPALIVE_MISS_THRESHOLD`
   与 `CONTROL_IO_TIMEOUT` 现在由 `control_config.h` 唯一定义、`control_client.cpp`
   直接使用（阈值 3）。此前“常量 5、局部 `constexpr int kKeepaliveMissThreshold = 3`” 的两份口径已消除；判死周期为
   `interval + 控制请求`，最坏受 `CONTROL_IO_TIMEOUT` 影响。
2. **`max_datagram_bytes` 被忽略**：`ConnectRequest.max_datagram_bytes` 能编码/ 解码，但服务端裁决不使用它；
   `ServerCapabilities::max_datagram_bytes` 虽然被赋成 1400，`validate_stream_key()` 也不读它。实际单 datagram 预算恒为
   `UDP_AUDIO_PAYLOAD_BYTES = 1400`。不要把它写成“客户端可协商的 MTU”。
3. **capabilities 只记录、不门控**：客户端当前以 `capabilities = 0` 连接；服务端把原始 bits 打进 debug 日志，但协商不看能力位。
   能力位不是当前的功能开关。
4. **零负载时钟 marker 的旧注释**：`control_protocol.h` 的能力位注释称“源静默改为静音样本、线上不再有零负载标记”，但当前代码仍发送
   PT=98 marker（零负载、不占内容 seq）。行为以 `network_frame.h` 与 dispatcher 为准。
5. **（已删除）扁平 JNI 诊断数组**：C API v1 只有 5 组模块化快照，不再有
   `aqua_client_diagnostics_t` / `AQUA_DIAGNOSTICS_FIELD_COUNT` 或扁平数组下标契约。
6. **（已删除）C API 槽/包周期字段**：`jb_*` 字段、旧结构体与 `present` 位图全部移除；配置与快照的时间量都是毫秒（见 §8）。
7. **（已修正）`--startup-target-ms` 的 help 文案**：已改为“只抬高起步 target、不是持续硬下限”，与行为一致。
8. **（已删除）`DEFAULT_BIND_IP`**：该常量已在整理中移除；server 绑定走
   `DEFAULT_UDP_IPV4` / `DEFAULT_UDP_IPV6` 与 CLI 的 `--bind-ipv4/--bind-ipv6`。
9. **（已修正）`StreamProfile::is_valid` 的注释**：已改为“帧上限（允许分片），单 datagram 预算由分片器负责”。
10. **（已修正）速率执行器头注释**：已改为 u64 路径使用 5 参 PI（`ki_per_ms2`）+ 漂移前馈，纯 P 只保留给 u16 冻结路径。
11. **（已修正）`event=cli.playback_options` 的来源后缀**：parser 现在为
    `prov.capacity` / `prov.startup_target` 显式赋值，显式传毫秒参数打印 `cli`。
12. **（已修正）reserve 衰减除数**：现在引用 `PLAYOUT_TARGET_EVAL_PERIOD_MS`
    （由 NS 常量派生），不再有 5000.0 字面量。
13. **（已删除）旧诊断组**：`aqua_client_jitter_buffer_stats_t` 与
    `aqua_client_jitter_control_stats_t` 的无来源字段（`desired_slots`、水位带、 episode、`push_*` 等）已删除；诊断只输出有真实来源的
    5 组，避免把 “没有数据”读成“闭环在工作”。
14. **（已删除）`jb_underrun_penalty_slots`**：该字段没有实现，已随 v1 一起删除；不要恢复成“可调旋钮”。

## 11. 验证入口

| 内容                              | 权威位置                                                                                                                                      |
|-----------------------------------|-----------------------------------------------------------------------------------------------------------------------------------------------|
| 会话格式/编码/上限                | `aqua_core/include/aqua/audio/audio_format.h`                                                                                                 |
| 几何决策（F、codec 默认、帧上限） | `aqua_core/include/aqua/runtime/packet_geometry.h`                                                                                            |
| 流合法性/协商                     | `aqua_core/include/aqua/net/control/stream_table.h`、`src/net/control/stream_table.cpp`                                                       |
| 控制协议固定值                    | `aqua_core/include/aqua/net/control/control_protocol.h`                                                                                       |
| UDP wire 固定值                   | `aqua_core/include/aqua/net/udp/network_frame.h`、`network_config.h`                                                                          |
| 控制/UDP 默认值                   | `control_config.h`、`network_config.h`                                                                                                        |
| server/client runtime 默认        | `runtime/runtime_config.h`、`runtime/server_runtime_config.h`、`runtime/client_runtime_config.h`                                              |
| 播放策略/控制律                   | `audio/playback/playout/playout_policy.h`、`src/audio/playback/playout/playout_target.cpp`、`src/audio/playback/playout/playout_recovery.cpp` |
| 估计器/源时钟常量                 | `aqua/config/playout_config.h`                                                                                                                |
| 速率执行器                        | `audio/playback/playout/rate_actuator.h`、`src/audio/playback/playout/rate_actuator.cpp`                                                      |
| 设备切换预算                      | `audio/playback/playback_manager.h`、`src/audio/playback/playback_manager.cpp`                                                                |
| CLI 解析                          | `aqua_app/cli/cli_parser/cli_parser_client.cpp`、`cli_parser_server.cpp`                                                                      |
| C API 默认/搬运                   | `aqua_core/include/aqua/c_api/aqua_capi.h`、`src/c_api/aqua_capi.cpp`、`src/c_api/aqua_capi_config.h`                                         |
