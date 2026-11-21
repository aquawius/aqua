# aqua_server

## 最简启动

无需参数即可启动：

```text
./aqua_server_cli
```

默认配置为：

```text
绑定地址：0.0.0.0（IPv4）/ ::（IPv6）—— **控制面与数据面共用**
TCP：50051（控制面）
UDP：50051（数据面）
捕获方式：loopback
捕获设备：系统默认 OUTPUT 设备
音频格式：由捕获后端提供的默认格式
codec：pcm
打包时长：0 = codec 产品默认（PCM 2 ms / Opus 5 ms）
packet-frames：由打包时长派生
媒体分发：9600 帧共享 PCM 环（200 ms @48 kHz）+ 每流 32 槽编码帧队列
```

地址只有一个：每个族一个绑定地址，控制面（TCP）与数据面（UDP）**都绑它**，只是端口不同。

```text
--ipv4 / --ipv6      两条面共用的绑定地址；取值 `none` = 关闭该族（两条面一起关）
                     v6 socket 保持 v6_only，::ffff: 永不进入系统
```

由此默认启动即"两族都能用"，而 `--ipv4 192.168.1.5 --ipv6 fdfd::1` 可以让两族各绑一个具体地址
（多网卡场景：只在某个局域网内提供服务）。

**没有数据面地址通告**：握手只下发 `udp-port`，客户端用自己连控制面时的对端地址作为 UDP 目标。
所以不存在 sentinel、也不存在"槽"：某族被 `none` 关掉或绑定失败，该族客户端根本连不上控制面。

## 参数

```text
--ipv4                控制面 + 数据面共用的 IPv4 绑定地址（或 none 关闭），默认 0.0.0.0
--ipv6                控制面 + 数据面共用的 IPv6 绑定地址（或 none 关闭），默认 ::
--tcp-port              控制面 TCP 端口，默认 50051
--udp-port              两族共用的数据面 UDP 端口，默认 50051
--codec                 pcm|opus，决定服务端自己的流与"未表态客户端"的默认；客户端可在
                        同一采样率/声道下协商另一种 codec 或不同打包时长（ring 路径），默认 pcm
--audio-encoding              s16|s24|s32|f32|u8；需与 channels/sample-rate 一起指定
--audio-channels              声道数；需与 encoding/sample-rate 一起指定
--audio-sample-rate           采样率 Hz；需与 encoding/channels 一起指定
--packet-duration-ms    打包时长 ms：F = floor(ms × 采样率 / 1000)，实际时长在握手回传；
                        0 = codec 产品默认（PCM 2 ms / Opus 5 ms），Opus 只接受 2.5/5/10/20 ms。
                        与 --audio-packet-frames 互斥
--audio-packet-frames       显式 F（开发/对照用）；0 = 由打包时长派生。PCM 要求 >= 16 且
                        一帧不超过 8 KiB 帧上限；Opus 只接受 120/240/480/960 帧
                        （48 kHz 的 2.5/5/10/20 ms）。一帧可跨多个 datagram，分片是
                        transport 的职责
--capture               捕获方式：loopback|input，默认 loopback
--capture-device-id             捕获设备 ID；loopback 使用 OUTPUT，input 使用 INPUT
--session-timeout-ms    Session 超时，默认 5000
--session-reap-interval-ms      Session 清理周期，默认 200
--log-level             trace|debug|info|warn|error|fatal
--log-file <path>       日志同时写入文件（启动即截断，一次运行一个文件；与控制台同
                        一条流，每条即刻落盘）。
--list-devices          列出 INPUT/OUTPUT 设备后退出
--version               打印版本与 git 短哈希后退出
--help                  显示帮助（usage 行取 argv[0] 的 basename）
```

## 捕获设备语义

Server 的捕获源只有两种：

- `--capture=input`：从 INPUT endpoint 捕获，例如麦克风。
- `--capture=loopback`：从 OUTPUT endpoint 做 WASAPI loopback 捕获，例如扬声器、耳机、数字输出的系统混音。

因此 OUTPUT 设备不能与 `--capture=input` 搭配，INPUT 设备也不能用于 `--capture=loopback`。显式 `--capture-device-id` 会在
CLI 阶段尽早检查设备是否能够解析为所需方向；省略时使用该方向的系统默认设备。

例如捕获数字输出设备：

```text
--capture loopback --capture-device-id "{0.0.0.00000000}.{...}"
```

与 client 不同，server 的 pinned capture 是严格的：运行中设备消失会进入候选链/重启预算，不会静默改用别的设备。

## 格式

`--audio-encoding`、`--audio-channels`、`--audio-sample-rate` 要么全部指定，要么全部省略。

全部省略时，由 capture backend 获取目标设备的默认共享模式格式。显式指定时，必须满足 `AudioFormat::is_valid()`。
Opus 会话固定 48 kHz；设备采样率不同时由采集线程上的流式重采样器转换（PCM 会话不转换）。

## 帧几何（packet-duration-ms / audio-packet-frames）

F 的决策优先级是 **显式 `--audio-packet-frames` > 显式 `--packet-duration-ms` > codec 产品默认**；
两个显式参数互斥，同时给出会在解析期失败。

```text
packet-duration-ms = 0  ->  PCM 2 ms / Opus 5 ms
packet-duration-ms > 0  ->  F = floor(ms × sample_rate / 1000)
audio-packet-frames > 0 ->  F = 该值（PCM：开发/对照用；Opus 仅 120/240/480/960）
```

约束：

- PCM：`F >= 16`，`F × frame_bytes <= 8192`（一帧可跨多个 datagram），
  且 `F / sample_rate >= 0.5 ms`（包率上限约 2000 包/s）。
- Opus：只开放产品档位 2.5/5/10/20 ms（48 kHz 下 120/240/480/960 帧）；40/60 ms 是编码器
  能力但不在产品菜单里。Opus 的 F 不参与帧上限/包时长下限检查（产品档位本身已经覆盖）。

打包时长是主旋钮：它在启动日志与握手里同时报告**请求值**和**实际值**——44.1 kHz 上 2 ms
落在 88 帧 = 1.995 ms，服务端不假装它是精确的 2 ms。

## 发送路径

采集 RT 线程只做 `memcpy` / 时间线推进 / 写共享 PCM 块环 / 唤醒编码线程；打包与网络发送在
`AudioNetworkDispatcher` 的两条专用线程上：

```text
采集 RT -> AudioBlockRing -> [编码线程] 每流 StreamPacketizer + 编码器 -> [发送线程]
        -> 每流 EncodedFrameQueue -> 分片（<= 1400 B/datagram）-> UDP fanout
```

因此一条慢 Opus 流不会阻塞 PCM 流；发送时刻由发送线程按各流周期 pacing，队列深度不引入稳态延迟。
不再有 `--dispatch-source` / `--audio-queue-capacity`：块环是唯一媒体分发路径。

## 启动流程

```text
解析 CLI
→ 创建 ServerRuntime（解析捕获设备/默认格式，定稿会话格式与 F，随机 SSRC）
→ 创建 CaptureManager
→ 绑定 UDP 并启动接收
→ 构建共享 PCM 块环 + 流表
→ 启动 dispatcher（编码线程 + 发送线程）
→ 启动采集（WASAPI loopback/input）
→ 构建并启动控制面（独立 worker 线程）
→ Running（随后挂 session reaper）
```

## 版本与帮助

`--version` 打印 `aqua_server <版本> (<git 短哈希>)`；`--help` 的 usage 行使用 argv[0] 的
basename（server CLI 与 server GUI 复用同一 parser，因此 GUI 会显示自己的可执行名）。
