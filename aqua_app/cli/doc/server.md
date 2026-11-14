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
packet-frames：自动 = min(MTU 预算帧数, 5ms 帧数)；包时长 <0.5ms 的格式启动期拒绝
网络队列：48 slots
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
--codec                 pcm|opus，决定服务端自己的流与"未表态客户端"的默认；客户端可在帧几何不变时协商另一种 codec，默认 pcm
--audio-encoding              s16|s24|s32|f32|u8；需与 channels/sample-rate 一起指定
--audio-channels              声道数；需与 encoding/sample-rate 一起指定
--audio-sample-rate           采样率 Hz；需与 encoding/channels 一起指定
--packet-duration-ms    打包时长 ms：F = floor(ms × 采样率 / 1000)，实际时长在握手回传；
                        0 = codec 产品默认（PCM 2 ms / Opus 5 ms），Opus 只接受 2.5/5/10/20 ms
--audio-packet-frames       显式 F（开发/对照用）；0 = 由打包时长派生，>=16 且不得超过 8 KiB 帧上限
                        （一帧可跨多个 datagram，分片是 transport 的职责）
--capture               捕获方式：loopback|input，默认 loopback
--capture-device-id             捕获设备 ID；loopback 使用 OUTPUT，input 使用 INPUT
--session-timeout-ms    Session 超时，默认 5000
--session-reap-interval-ms      Session 清理周期，默认 200
--audio-queue-capacity   捕获到网络的交接缓冲，默认 48，范围 9..4096（下限必须 > pacing 追赶深度 8，
                        否则队列先丢最新帧、追赶路径永远走不到）；仅吸收捕获/分发抖动，不增加稳态延迟
--log-level             trace|debug|info|warn|error|fatal
--log-file <path>       日志同时写入文件（启动即截断，一次运行一个文件；与控制台同
                        一条流，每条即刻落盘）。
--list-devices          列出 INPUT/OUTPUT 设备后退出
--version               打印版本后退出
--help                  显示帮助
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

## 格式

`--audio-encoding`、`--audio-channels`、`--audio-sample-rate` 要么全部指定，要么全部省略。

全部省略时，由 capture backend 获取目标设备的默认共享模式格式。显式指定时，必须满足 `AudioFormat::is_valid()`，并且
`F × frame_bytes` 不得超过 UDP 安全 payload 预算。

## packet-frames

`0` 表示自动：`F = min(floor(payload 预算 / frame_bytes), floor(sample_rate × 5ms))`—— MTU 预算与包时长上限取小，避免包时长随格式漂移（mono
S16 曾达 15ms/包）。 两种情形（auto 与显式）都再校验 `F / sample_rate >= 0.5ms`：包率过高的格式 （如 7.1ch F32 @96kHz）在 1400B
预算下无法可靠传输，启动期直接拒绝而不是静默丢帧。

显式指定时要求：

```text
F >= 16
F × frame_bytes <= UDP_AUDIO_PAYLOAD_BYTES
```

## 启动流程

```text
解析 CLI
→ 创建 ServerRuntime
→ 解析捕获设备与默认格式
→ 绑定 UDP
→ 启动捕获与网络分发
→ 启动控制面
→ Running
```
