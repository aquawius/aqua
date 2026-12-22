# Aqua CLI

本文件描述两个命令行前端 `aqua_server_cli` / `aqua_client_cli` 的当前实现：进程结构、
参数解析契约、主循环、控制/诊断节奏、参数语义、帮助/错误与退出码。CLI 是薄应用层：只做参数解析、进程生命周期与诊断呈现， **不复制
Core 业务逻辑**，也不是第二个 runtime。

行为以 `aqua_app/cli/` 的源码为准；默认值、范围与常量只引用
[configuration.md](configuration.md) §7，不在本文件复制第二份数值表。设备切换、播放窗口、
网络协议等语义分别见 [devices_and_switching.md](devices_and_switching.md)、
[client_playback.md](client_playback.md)、[network.md](network.md)。

## 1. 二进制、源码边界与依赖方向

| 可执行文件        | 解析器                                          | `main`                         | 运行时                                        |
|-------------------|-------------------------------------------------|--------------------------------|-----------------------------------------------|
| `aqua_server_cli` | `aqua_app/cli/cli_parser/cli_parser_server.cpp` | `aqua_app/cli/server_main.cpp` | 直链 `aqua_server_core`，构造 `ServerRuntime` |
| `aqua_client_cli` | `aqua_app/cli/cli_parser/cli_parser_client.cpp` | `aqua_app/cli/client_main.cpp` | 直链 `aqua_client_core`，构造 `ClientRuntime` |

两个前端共享 `cli_parser/cli_common.h`：`ParseOutcome`、退出码映射、argv[0] 取 basename、 Windows 控制台 UTF-8 设置、音频
encoding 解析、逐族绑定地址校验。C API / JNI **不在这条链上**：桌面 CLI 与 GUI 都用 C++ 头直接调用 core，`aqua_capi` 只服务
Android（见
[decisions.md](decisions.md) §14）。

桌面 GUI server（`aqua_server_gui`）复用同一个 `parse_server_cli`，所以命令行参数语义与上表完全一致；它在表单里只暴露
**毫秒**口径（默认编码、`--default-pcm/opus-packet-duration-ms`、默认 Opus 码率、会话超时/清理、音频格式、日志文件），帧数 F 由
core 在启动时派生， GUI 不显示也不接受 `--audio-packet-frames`（传入时启动日志会明确提示该参数不进入表单）。

桌面 GUI client（`aqua_client_gui`）不解析 CLI 参数；它把同一组连接/播放参数暴露在设置 GUI 里（服务器地址/端口、请求编码/打包时长/Opus
码率、9 个毫秒播放参数、固定目标/手工硬下限、事件评估、掩盖与拼接、速率控制、端点水位、回放缓冲、持续日志文件）。打包时长沿用
Android 的档位：2.5/5/10/20 ms，2 ms 仅在显式请求 PCM 时可选； Opus 码率也使用 Android 同款档位（自动 / 32 / 64 / 80 / 96 /
128 / 160 / 192 / 256 / 320 kbps）。 F 只在 core 内部可见，GUI 只显示打包时长（ms）。

解析器与 runtime 的职责边界：

- 解析器负责 **语法与可本地判断的约束**（必填、枚举、互斥、数值范围、地址族/通配规则）；
- 跨入口不变量由 Core 的校验函数承担，解析器只把 Core 给出的原因转成 CLI 失败：
    - 客户端端点：`runtime::validate_client_endpoint`；
    - 客户端身份：`runtime::validate_client_identity`；
    - 设备 ID 方向/存在性：`AudioDeviceManager::resolve`。
- 解析成功后只填 `ServerRuntimeConfig` / `ClientRuntimeConfig`，不启动线程、不打开设备。

## 2. 进程结构与启动顺序

两个 `main` 的顺序刻意保持同构，差异只在 runtime 和控制 tick 的内容：

```text
configure_console_utf8()        // Windows 控制台先切 UTF-8，--help/错误也受益
构造 cfg / log_level / log_file
parse_*_cli() ──Help/ListDevices/Version──> return 0
              └─Error────────────────────> return 1
              └─Run
init_logger(log_file); set_log_level(log_level)
构造 runtime（ServerRuntime / ClientRuntime）
runtime.start() 失败 ──> log_fatal + return 1
启动诊断 jthread（1s 一行 info）
启动控制 jthread（500ms tick；client 另有事件唤醒）
构造共享 `SignalGuard`（独立 signal_ioc + jthread，两段式 Ctrl+C）
ioc.run()
control jthread.request_stop()（先请求退出，再拆 runtime：设备事务可能正持 lifecycle 锁）
runtime.stop()
`SignalGuard.stop()`；diag/control 线程显式 `request_stop()` + `join()` 后再读终态标志
return 退出码（见 §6.1）
```

关键点：

- **日志 sink 在解析之后才初始化**。`--help` / `--version` / `--list-devices` 直接写 stdout/stderr，不经过 logger；
  `--log-file` 打不开只 warn 并退回纯控制台，不阻断启动。
- **LogDrain 最先构造、最后析构**（`server_main.cpp` / `client_main.cpp` 的函数级 RAII），保证 worker join 之后同步排空日志。第二次信号走
  `_Exit`，不经过它（by design）。
- **诊断与控制在专用线程**：两者都可能做格式化写控制台或同步设备枚举/切换，不能占用网络 ioc；网络 ioc
  只留收包、发包、heartbeat/ACK、transport strand。
- **信号用共享 `SignalGuard`**（`aqua_app/cli/signal_guard.{h,cpp}`）：第一次信号由本地 callback 执行 `runtime.stop()` +
  `ioc.stop()`；第二次信号同步排空日志后
  `_Exit(128 + signal_number)`（SIGINT→130、SIGTERM→143、Windows SIGBREAK→149）。独立 `signal_ioc`
  保证第二次信号仍能派发；子进程回归覆盖优雅停止与强制退出。

## 3. 解析契约

### 3.1 ParseOutcome 与退出码映射

`cli_common.h` 的 `ParseOutcome` 是解析器唯一的结果类型：

| 结果          | 含义                           | `cli_exit_code`     |
|---------------|--------------------------------|---------------------|
| `Run`         | 配置已填充，继续启动 runtime   | 不退出（`nullopt`） |
| `Help`        | 已打印 usage，应退出           | `0`                 |
| `ListDevices` | 已列出设备，应退出             | `0`                 |
| `Version`     | 已打印版本，应退出             | `0`                 |
| `Error`       | 参数/校验错误，原因已写 stderr | `1`                 |

`main` 只调用一次 `cli_exit_code`，不再各自写 switch；两个前端的退出语义因此一致。

### 3.2 解析顺序与短路

1. cxxopts 先做 **语法解析**。未知选项、类型转换失败、缺值等由 cxxopts 抛异常，外层
   `catch (const std::exception&)` 把 `format_exception_message(e)` 写 stderr，返回 `Error`。这条路径 **不会自动打印完整
   help**。
2. `--help` / `-h`：打印 `options.help()` 后返回 `Help`。
3. `--version`：打印版本行后返回 `Version`。
4. `--list-devices`：枚举设备并打印后返回 `ListDevices`。
5. 其余语义校验（必填、互斥、范围、端点、设备解析）在这之后执行。

因此 `--help` / `--version` / `--list-devices` **绕过业务校验**：例如
`aqua_client_cli --list-devices` 不需要 `--server-ip`，`aqua_server_cli --version --default-codec bogus`
也会先打印版本。但 **语法错误仍然优先失败**：`--version --no-such-option` 退出 1。

### 3.3 argv[0]、help 与 version

- help 的 usage 行使用 **用户实际调用的入口名**：取 `argv[0]` 的 basename，POSIX `/` 与 Windows `\` 都识别；`argv[0]`
  缺失/为空/只有分隔符时回退到产品名
  `aqua_server` / `aqua_client`。
- `--version` **不受 argv[0] 影响**，固定打印短产品名：

  ```text
  aqua_server <AQUA_SERVER_CLI_VERSION> (<AQUA_GIT_HASH>)
  aqua_client <AQUA_CLIENT_CLI_VERSION> (<AQUA_GIT_HASH>)
  ```

  版本来自根 `CMakeLists.txt` 的 `AQUA_VERSION`；`AQUA_GIT_HASH` 在 configure 时探测，工作区有已跟踪文件改动时带 `-dirty`
  ，无 git 时为 `unknown`。详见
  [build_and_release.md](build_and_release.md) §5。
- help/version 都写 **stdout**，成功退出 0。

### 3.4 错误输出

| 通道         | 内容                                                                      |
|--------------|---------------------------------------------------------------------------|
| stdout       | help、version、`--list-devices` 列表、logger 的正常日志（含诊断行）       |
| stderr       | cxxopts 语法错误、解析器的语义校验错误、设备枚举不可用、Core 校验原因     |
| `--log-file` | logger 的同一份日志流（不是 stderr 的副本）；启动即截断，一次运行一个文件 |

**运行时错误（start 失败、Degraded、Fatal）走 logger（stdout/文件），不保证进 stderr。**
脚本不能只 grep stderr 判断运行结果，应使用退出码与日志。

### 3.5 设备列表输出

`--list-devices` 的格式由 `cli_common.h` 的 `print_device_list()` 统一决定（两端共用一个实现）：

```text
[INPUT] devices (<n>)
  * <default device name>
      id: <device id>
      default format: <ch>ch/<rate>Hz/<encoding>
  ...
[OUTPUT] devices (<n>)
  ...
```

- server 先 INPUT、后 OUTPUT；client 只列 OUTPUT。
- `*` 标记该方向的系统默认设备；`default format` 取不到时打印
  `unavailable (<audio_error_name>)`。
- 设备管理器不可用（例如无音频后端的平台）时写 stderr 并返回 `Error`（退出 1），不是空列表成功。

## 4. 主循环

### 4.1 Server

```text
main ioc（单线程）
  ├─ UDP 收包：每族一条 transport strand（v4/v6）
  ├─ 发送泵 / heartbeat ACK / reaper strand
  └─ TCP 控制面在 ControlServer 自己的 io_context + control thread 上

控制 jthread（500ms）
  ├─ state == Degraded → stop() + ioc.stop()（终态）
  ├─ service_capture_switching()
  │    └─ Fatal（候选链耗尽）→ log_error + stop() + ioc.stop()
  └─ 其余 tick 只做采集切换/默认设备跟随

诊断 jthread（1000ms）
  └─ take_diagnostics_snapshot() → 一行紧凑 Server 诊断（9 个块）

SignalGuard 信号线程（独立 signal_ioc）
  └─ 第一次优雅停止；第二次 _Exit
```

- server **没有** client 那种“事件唤醒控制线程”的路径；控制 tick 固定 500ms 轮询。
- 采集设备的切换事务在控制线程上执行，不在网络 ioc / 采集 RT 上；切换失败是否
  `Fatal` 由 `CaptureServiceAction` 决定（见 [devices_and_switching.md](devices_and_switching.md)）。
- 诊断行是长跑的主要观测面（info 级）；逐包 trace 不属于 server CLI。

### 4.2 Client

```text
main ioc（单线程）
  ├─ UDP 收包 strand：重组 / arrival / marker / PacketStore push
  ├─ heartbeat 定时器 / transport 发送泵
  └─ 推送门 drain（resync 编排用）

控制 jthread
  ├─ 周期 500ms：poll_control()
  └─ 事件唤醒：设备错误 / 设备快照 → wait_control_wake 立即返回 → 立即 poll
       （不重置 500ms 周期锚点；事件风暴不会改变 tick 节奏）

诊断 jthread（1000ms）
  └─ take_diagnostics_snapshot() → 一行紧凑 Client 诊断（state/net/po/pb/stream/led）

SignalGuard 信号线程（独立 signal_ioc）
  └─ 第一次优雅停止；第二次 _Exit
```

`poll_control()` 每拍依次执行：错误驱动恢复 → resync 检查 → 默认设备跟随 → 到期设备快照决策 → 几何地板校正，然后给出结论：

| 结论           | 含义            | CLI 动作                                                  |
|----------------|-----------------|-----------------------------------------------------------|
| `Continue`     | 正常            | 继续循环                                                  |
| `StopDegraded` | 网络/控制面死亡 | `terminal_failure = true`，`client.stop()` + `ioc.stop()` |
| `StopFatal`    | 播放候选链耗尽  | 同上                                                      |

- 控制线程等待用 `wait_control_wake(分片 ≤50ms)`：周期 tick、事件唤醒、stop 请求三者都能在 ≤50ms 内被观察到；设备错误恢复不必等满
  500ms。
- 控制线程里会打印耗时 ≥5ms 的 poll（debug），但设备枚举/切换本身已经不在网络 ioc 上。
- CLI 的 `--packet-trace` 打开而日志级别不到 trace 时，启动期发一条 warn（行被过滤掉）。
- CLI **不做自动重连**：`Degraded`/`Fatal` 是终态，重连属于 App/GUI 层的会话编排（Android App
  的做法见 [android.md](android.md)）。

### 4.3 控制/诊断节奏

| 动作                    | server                | client                   | 权威定义                        |
|-------------------------|-----------------------|--------------------------|---------------------------------|
| 控制 tick               | 500ms（专用 jthread） | 500ms + 事件唤醒         | `RUNTIME_CONTROL_POLL_INTERVAL` |
| 控制等待分片            | 50ms                  | 50ms                     | 两个 `main` 的循环              |
| 诊断快照 / 日志行       | 1000ms                | 1000ms                   | `DIAGNOSTICS_SNAPSHOT_INTERVAL` |
| 诊断线程停止延迟        | ≤50ms                 | ≤50ms                    | 分片 sleep                      |
| TCP 控制面 Keepalive    | 1s                    | 1s                       | `CONTROL_KEEPALIVE_INTERVAL`    |
| UDP 握手期 heartbeat    | 1s                    | 1s                       | `HEARTBEAT_HANDSHAKE_INTERVAL`  |
| UDP 稳态 heartbeat      | 1s                    | 1s                       | `HEARTBEAT_INTERVAL`            |
| `--packet-trace` 逐包行 | —                     | 跟随收包速率（trace 级） | `client_main` + push strand     |
| 第二次信号强制退出      | 立即                  | 立即                     | `_Exit(128+signo)`              |

数字的完整清单与判死阈值见 [configuration.md](configuration.md) §2.2 / §5；本表只说明 CLI 侧由谁、以什么节奏驱动。

## 5. 参数与语义

### 5.1 通用

| 参数                  | 语义                                                                                       |
|-----------------------|--------------------------------------------------------------------------------------------|
| `--log-level <level>` | `trace` / `debug` / `info` / `warn` / `error` / `fatal`；默认 Info。写 logger 的过滤级别。 |
| `--log-file <path>`   | 同时把日志 tee 到文件；启动时截断，一次运行一个文件。文件打不开只 warn。                   |
| `--list-devices`      | 枚举设备后退出 0；管理器不可用退出 1。                                                     |
| `-h, --help`          | 打印 usage 后退出 0；usage 名来自 argv[0] basename。                                       |
| `--version`           | 打印固定产品名 + 版本 + git 短哈希后退出 0。                                               |

### 5.2 Server

| 参数                                                                     | 语义与约束                                                                                                                                                                                                                |
|--------------------------------------------------------------------------|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `--bind-ipv4 <addr 或 none>`                                             | 控制面 + 数据面共用的 IPv4 绑定；`none` 关闭该族（两条面一起关）。必须是本族原生字面量；`::ffff:` 不算 v4。`--bind-ipv4 none --bind-ipv6 none` 被拒绝。                                                                   |
| `--bind-ipv6 <addr 或 none>`                                             | 同上，IPv6（`v6_only`）。link-local 绑定需要 zone id（如 `fe80::1%24`）；zone 只用于本地绑定。                                                                                                                            |
| `--tcp-port <port>`                                                      | 控制面 TCP 端口；两族共用；0 被拒绝。                                                                                                                                                                                     |
| `--udp-port <port>`                                                      | 数据面 UDP 端口；两族共用；0 被拒绝。可以与 `--tcp-port` 同号（不同协议空间）。                                                                                                                                           |
| `--default-codec <pcm 或 opus>`                                          | 会话/主 codec：服务端自己的流、未表态客户端的默认，并决定会话格式（Opus 固定 48kHz）与会话默认打包时长。客户端仍可按允许集合协商另一种 codec。                                                                            |
| `--request-audio-encoding <s16/s24/s32/f32/u8>`                          | **请求**精确的会话 PCM 编码；必须与 `--request-audio-channels` / `--request-audio-sample-rate` **三者同时给或同时省略**（三项合起来 = 精确的会话格式）。后端不支持该格式时启动失败，不静默转换；省略 = 采集设备默认格式（WASAPI `GetMixFormat` / PipeWire 节点 `EnumFormat` 默认值）。 |
| `--request-audio-channels <n>`                                           | **请求**精确的会话声道数；同上三者联动。                                                                                                                                                                                  |
| `--request-audio-sample-rate <hz>`                                       | **请求**精确的会话采样率；同上三者联动。                                                                                                                                                                                  |
| `--default-pcm-packet-duration-ms <ms>`                                  | PCM 默认打包时长，默认 2ms；用于默认 codec 为 PCM 的会话，以及只请求 PCM、不指定时长的客户端。合法区间 `(0,100]`，非有限值/0/负值拒绝。                                                                                   |
| `--default-opus-packet-duration-ms <ms>`                                 | Opus 默认打包时长，默认 5ms；用于默认 codec 为 Opus 的会话，以及只请求 Opus、不指定时长的客户端。只接受 2.5/5/10/20ms 产品档位。                                                                                          |
| `--default-opus-bitrate-kbps <kbps>`                                     | 服务端默认 Opus 码率，默认 160 kbps；用于请求 Opus 但未指定码率的客户端。产品档位 32/64/80/96/128/160/192/256/320 kbps；客户端显式请求仍优先。                                                                            |
| `--allow-pcm-connection` / `--allow-opus-connection`                     | 是否允许客户端协商对应 codec，默认 true；至少一个为 true，且 `--default-codec` 本身必须被允许。布尔值用 `--flag=false` 形式。                                                                                             |
| `--audio-packet-frames <F>`                                              | 显式会话 F，供开发/AB；0 = 由默认 codec 的默认时长派生。它只覆盖**会话** F；其他流的 codec/duration 仍按协商。有最小 F 与帧字节上限；格式显式时解析期快错，格式走后端默认时启动期校验。F 在 server 生命周期内固定。       |
| `--capture-source <loopback 或 input>`                                   | 采集方向：`loopback` 采集 OUTPUT 系统混音，`input` 采集 INPUT 端点；也决定 `--capture-device` 的解析方向。                                                                                                                |
| `--capture-device <id>`                                                  | 钉住采集设备。必须匹配 `--capture-source` 方向；解析失败拒绝启动；运行期该设备不可用是**严格 Fatal**，不静默换源。                                                                                                        |
| `--session-timeout-ms <ms>`                                              | 客户端多久没有控制面 Keepalive 即视为会话消失；>0。                                                                                                                                                                       |
| `--session-reap-interval-ms <ms>`                                        | reaper 扫描周期；>0。                                                                                                                                                                                                     |
| `--log-level` / `--log-file` / `--list-devices` / `--version` / `--help` | 见 §5.1。                                                                                                                                                                                                                 |

### 5.3 Client

| 参数                                                                     | 语义与约束                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             |
|--------------------------------------------------------------------------|--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `--server-ip <literal>`                                                  | **必填**。服务端控制面地址；具体 IPv4/IPv6 字面量，不解析 DNS，不接受通配或 v4-mapped。经 Core `validate_client_endpoint` 校验。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       |
| `--server-port <port>`                                                   | 控制面 TCP 端口；0 被拒绝。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| `--udp-port-override <port>`                                             | 覆盖服务端通告的 UDP **端口**，不覆盖地址（地址恒为控制连接对端）。0 被拒绝。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| `--client-name <name>`                                                   | 协议身份；长度不变量由 Core `validate_client_identity` 守。解析器只转译失败原因。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                      |
| `--disable-rate-control`                                                 | 关闭连续速率执行器（默认开启）。这是唯一开关，没有正向形式；省略即保持开启。见 [configuration.md](configuration.md) §7.3。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             |
| `--request-codec <pcm 或 opus>`                                          | 握手偏好；空 = 不表态，跟随服务端。服务端可拒绝并给结构化原因；`per_stream_packet_duration=true` 时也可按能力服务与请求不同的打包时长。实际生效的 codec / frame_count / 打包时长 / Opus 码率一律以 `event=client.stream_negotiated` 为准，不要假设请求值被接受。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       |
| `--request-packet-ms <ms>`                                               | 握手偏好；0 = 不表态。毫秒原样进入 `ClientRuntimeConfig::request_packet_ms`，由控制客户端在发 Connect 时投影成 wire 微秒。服务端按 `per_stream_packet_duration` 能力裁决：能力允许时**可以服务与请求不同的打包时长**，实际生效值见 `event=client.stream_negotiated`；实际时长决定 F 与播放槽宽。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       |
| `--request-opus-kbps <kbps>`                                             | 握手偏好；0 = 不表态；仅 Opus 有意义，服务端按能力钳制。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                               |
| `--capacity-ms <ms>`                                                     | 播放窗口容量，**毫秒是权威**；>0，连接时按会话 F 换算成槽，换算结果越界则连接失败。同一容量在 PCM/Opus 下是同一物理缓冲。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |
| `--startup-target-ms <ms>`                                               | 起步 target 的抬升项；≥0，0 = 只用几何地板。**只影响起步**，毫秒→槽向上取整（不低于指定值）；运行期地板由几何/漂移地板合成，本项不是持续硬下限。需要持续手工硬下限时用 `--floor-target-ms`（仅 u64）。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 |
| `--floor-target-ms <ms>`                                                 | **高级 opt-in 手工硬下限**：`0` = 关闭（默认，无行为变化）；`>0` = **仅 u64 exact-media 生产路径**每次 target 评估的硬下限 `effective_floor = max(几何地板, 漂移地板, 本值)`，并把该路径的起步/prefill/reset target 抬到本值（开播不低于它）。**u16 legacy 是冻结路径，完全忽略本项**（配置 >0 时在确认 u16 会话后打一次稳定诊断 `event=playout.floor_target_ignored reason=u16_legacy`，不拒绝该选项）。这是**手动延迟地板，不是自动 profile**：会持续抬高稳态延迟、不随链路自适应。与 `--startup-target-ms` 不同（后者只影响起步，不是运行期硬下限；本项是运行期硬下限）。不改 drift 估计/FF、速率执行器、5s 评估节拍、掩盖/重锚。必须**严格小于** `T_max = capacity − 20ms headroom`（默认 110ms 容量 ⇒ 90ms）；`>= T_max` 在启动/连接时明确报错拒绝，**绝不静默钳制**；负值/非有限值拒绝。                                                                                                         |
| `--stall-peak-cap-ms <ms>`                                               | stall 峰值项上限（**毫秒口径**）：`>0` 覆盖；`0` 关闭该机制；`<0` 用策略默认 44ms。与 ptime 解耦（12 在 2ms/5ms 包时长下都是 12ms）。仅自适应 target 开时生效。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        |
| `--stall-decay-ms-per-s <ms/s>`                                          | stall 峰值记忆衰减：`0` = 永久保持；负值 = 用内置默认。只影响自适应路径。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |
| `--stall-threshold-ms <ms>`                                              | stall 门阈值，**毫秒权威口径**（默认 `-1` = auto：`max(5 × packet_ms, 15ms)`）。`0` = 关检测（每个到达间隔都进 J，即裸 RFC 3550，这是“stall 剔除到底有没有用”的 A/B 开关）；`>0` = **精确物理门**，不套 15ms 下限（10 就是 10ms）；任意负值 = auto；非有限值拒绝。显式值 `<15ms` 与正常采集块成串间隔（约 7–11ms）重叠，稳态发送可能被判成 stall：值仍被接受，但启动期打一次 `event=client.stall_gate_below_floor`。只影响自适应 target 路径。                                                                                                                                                                                                                                                                                                                                                                                                                                                         |
| `--stall-event-eval-threshold-ms <ms>`                                   | stall 事件触发 target 评估的 `stall_peak_ms` 阈值（**毫秒口径**）：`>0` 超过即立即评估（不等 5s 网格）；`0` 关闭事件触发；负值/非有限值报错。默认 30ms，只作用于 u64 生产路径且仅在自适应 target 开时生效；u16 冻结路径永不触发。调参建议见 [playback_tuning.md](playback_tuning.md)。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 |
| `--stall-event-eval-interval-ms <ms>`                                    | 两次事件评估的最小真实间隔；默认 1000ms。阈值 >0 时必须 >0（否则报错）；阈值 = 0 时 `≤0` 表示事件触发彻底关闭。一次触发只做一次常规评估；重复触发按本间隔合并，相等时间戳的重复 push 合并为同一拍，时钟回退按重置处理；不重排 5s 周期网格。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| `--fixed-target-ms <ms>`                                                 | **固定 target，毫秒是权威口径**：`0` = 自适应（默认，行为与基线逐位一致）；`>0` = **关闭整个自适应评估**（5s 周期网格、stall 事件触发、涨/跌票、reserve、漂移地板都不运行），起步/prefill/reset target 固定为 `slots_for_ms_ceil(fixed_ms)` 槽，连接期不再跟随实测抖动。固定槽数**只受结构容量**（`capacity−1`）约束，不套自适应起步的 `capacity×2/3` 比例；低于几何地板只 warn 一次、不拒绝也不抬升（`event=client.fixed_target_below_floor`）。必须有限且**严格小于** `T_max = capacity − 20ms headroom`（默认 110ms 容量 ⇒ 90ms）；`>= T_max` 在启动/连接时明确报错拒绝，**绝不静默钳制**；负值/非有限值拒绝。与 `--floor-target-ms` **互斥**（固定模式不评估 floor，静默忽略显式下限不可接受）；`--startup-target-ms` 在固定模式下被忽略，显式传入时启动期 warn 一次（`event=client.fixed_target_startup_ignored`）。与 startup/floor 三者的区别见 [client_playback.md](client_playback.md) §5.5。 |
| `--disable-concealment`                                                  | **全局**关闭掩盖：PCM 时间域渲染器（真实历史 + 时间包络，最多 `pcm_fill_ms=50ms`）与 Opus `decode_plc`（最多 `max_plc_ms=50ms`）都不执行，缺口直接静音；默认开，两路不叠加。旧 `--disable-conceal` 已硬切移除（未知选项）。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| `--disable-splice`                                                       | 关闭接缝 crossfade，使用整包硬拼接（bit-exact A/B 用）。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                               |
| `--packet-trace`                                                         | 逐包一行 `event=playout.pot`（trace 级）；打开但级别不到 trace 时启动期 `event=cli.trace_filtered` warn。建议配 `--log-file`。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         |
| `--test-drop-audio-percent <0..100>`                                     | **仅测试**：按序号确定性哈希丢弃已收音频包；注入点在 arrival 观测之后，控制面不受影响。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| `--test-force-target-slots <slots>`                                      | **仅测试**：强制 target 设定值（0=off），controller 钳到 `capacity−2`；绕过 5s 评估/投票，只改 target，不动播放头/窗口/掩盖。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| `--device-buffer-frames <frames>`                                        | 播放设备 I/O 粒度（音频层缓冲），不是网络 F。0 = 后端默认低延迟（WASAPI 最小周期；PipeWire 约 5ms 向上取整到 2 的幂；AAudio 自选）；WASAPI 取最接近的引擎周期并钳到端点范围。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  |
| `--endpoint-padding-periods <n>`                                         | WASAPI 端点缓冲水位（引擎周期倍数）：必须有限；`≤0` = 灌满端点；正值钳到 `[1 周期, 端点 buffer]`。非 WASAPI 忽略。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     |
| `--output-device <id>`                                                   | 钉住 OUTPUT 播放设备；启动期解析失败拒绝启动；运行期设备消失则回退系统默认。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           |
| `--log-level` / `--log-file` / `--list-devices` / `--version` / `--help` | 见 §5.1。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |

播放/设备参数（`--capacity-ms`、`--packet-trace` 等）是 **连接属性**：播放窗口/设备在 connect/start 时构造，运行期
不可切换；改完要重新连接。`--test-drop-audio-percent` 与 `--test-force-target-slots` 是 test-only
钩子，不得写进产品默认（见 [decisions.md](decisions.md) §18）。

### 5.4 已移除 / 不要使用

| 旧参数                                                                                  | 现状                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         |
|-----------------------------------------------------------------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `--jb-capacity`、`--jb-min-target`                                                      | **已移除的历史名**。它们是槽值覆盖；CLI 现在只提供毫秒口径 `--capacity-ms` / `--startup-target-ms`。C API v1 也只有毫秒字段，没有槽覆盖入口。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| `--playback-stall-threshold`                                                            | **已移除**：包周期口径硬切为 `--stall-threshold-ms`（毫秒）。旧名按未知选项失败，没有别名；C API v1 只有 `stall_threshold_ms`（<0 = auto），见 [configuration.md](configuration.md) §8。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     |
| `--playback-fixed-target`                                                               | **已移除**：布尔口径（固定 4 槽）硬切为 `--fixed-target-ms`（毫秒权威）。旧名按未知选项失败，没有别名；C API v1 只有 `fixed_target_ms`（0 = 自适应）。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       |
| `--dispatch-source`、`--audio-queue-capacity`                                           | **已移除**。块环是唯一媒体分发路径；没有第二套队列源。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       |
| alpha5 server 重命名（无别名）                                                          | `--ipv4`→`--bind-ipv4`、`--ipv6`→`--bind-ipv6`、`--audio-encoding/--audio-channels/--audio-sample-rate`→`--request-audio-encoding/--request-audio-channels/--request-audio-sample-rate`、`--capture`→`--capture-source`、`--capture-device-id`→`--capture-device`。**旧名字已硬切移除**，传进来按未知选项失败。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |
| 客户端 CLI 命名整理（无别名）                                                           | 连接参数 `--rpc-ip`/`--rpc-port`/`--udp-force-port` → `--server-ip`/`--server-port`/`--udp-port-override`；播放/设备/测试参数去掉 `playback-` 前缀并写清单位：`--playback-capacity-ms`→`--capacity-ms`、`--playback-startup-target-ms`→`--startup-target-ms`、`--playback-floor-target-ms`→`--floor-target-ms`、`--playback-stall-*-ms`/`--playback-event-eval-*-ms`→`--stall-*-ms`/`--stall-event-eval-*-ms`、`--playback-stall-decay`→`--stall-decay-ms-per-s`、`--playback-fixed-target-ms`→`--fixed-target-ms`、`--playback-no-*`→`--disable-*`、`--playback-trace`→`--packet-trace`、`--playback-buffer-frames`/`--playback-endpoint-padding-periods`/`--playback-device-id`→`--device-buffer-frames`/`--endpoint-padding-periods`/`--output-device`、`--drop-audio-percent`/`--playback-test-force-target-slots`→`--test-drop-audio-percent`/`--test-force-target-slots`。**旧名字已硬切移除**，传进来按未知选项失败。 |
| server 的 `--rpc-ip` / `--rpc-port` / `--udp-ipv4` / `--udp-ipv6` / `--udp-advertise-*` | **已移除**。控制面与数据面共用逐族地址：`--bind-ipv4` / `--bind-ipv6` / `--tcp-port` / `--udp-port`；数据面地址不再通告，客户端用控制连接对端地址。                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |

## 6. 帮助、错误与退出码契约

### 6.1 退出码

| 场景                                                  |        server |        client | 说明                        |
|-------------------------------------------------------|--------------:|--------------:|-----------------------------|
| `--help` / `--version` / `--list-devices` 成功        |             0 |             0 | stdout                      |
| 语法/语义校验失败、设备枚举不可用                     |             1 |             1 | stderr；不启动 runtime      |
| `runtime.start()` 失败（含连接失败、格式/设备不可用） |             1 |             1 | logger 写原因               |
| 未捕获的 `std::exception` / 未知异常                  |             1 |             1 | `log_fatal`                 |
| 第一次信号优雅停止                                    |             0 |             0 | 正常退出                    |
| 运行期终态：Degraded / capture Fatal                  |             1 |             1 | 控制线程置失败，main 返回 1 |
| 第二次信号强制退出                                    | `128 + signo` | `128 + signo` | `_Exit`，不做清理           |
| 正常结束（server stop / client stop）                 |             0 |             0 | —                           |

**两端退出码已统一**：`server_main.cpp` 的控制线程在 `Degraded` /
`CaptureServiceAction::Fatal` 时置 `terminal_failure`，主线程正常 teardown 后返回 1；
`client_main.cpp` 的 `StopDegraded` / `StopFatal` 同样置 `terminal_failure`。脚本可以直接用
`aqua_server_cli && ...` 判断服务端是否健康。

### 6.2 帮助与错误语义

- `--help` 只打印 usage/选项，不启动 runtime、不初始化 logger、不打开设备。
- 语法错误只打印异常消息（cxxopts 文本），不自动附 usage；用户需要完整帮助时显式
  `--help`。
- 语义错误由 parser 用固定英文消息写 stderr（例如
  `invalid --default-codec: expected pcm|opus`）；Core 校验错误统一以
  `invalid --server-ip/--server-port: ...`、`invalid --client-name: ...` 转译。
- 运行时错误用 spdlog（默认 stdout，可 tee 到文件）； **不要假设它会出现在 stderr**。
- Windows 控制台在解析前调用 `configure_console_utf8()`，独立检查 stdout/stderr；只要其中一个接控制台就设置 UTF-8
  输出代码页，stdin 输入代码页单独处理。重定向到文件/管道时不影响 UTF-8 字节流。系统错误与异常文本先经
  `format_system_error_message()` /
  `format_exception_message()` 归一化，不直接记录 ACP 的 `.message()` / `.what()`。

## 7. 启动期日志（参数是否生效）

- client 在 `--log-level debug` 下打印一行 `event=cli.config ...`（server 侧对应
  `event=cli.config ...`）；client 的该行包含 server/client name/capacity/min target/ floor target/fixed
  target/heartbeat/UDP override/device/buffer，并另打印
  `event=cli.playback_options ...`，列出播放参数最终值、`startup_target_explicit`、
  `stall_gate_source` 与 `adaptive`。
- 后者是“参数到底生效没有”的启动期答案， **有意不受 JB 调试宏门控**；Release 现场也能用。
- 只有 `startup_target_explicit` 保留来源语义：显式传 `--startup-target-ms` 时为 true，用于 fixed-target 模式下警告
  startup target 会被忽略；其余旋钮不再记录 CLI/default 来源后缀。
- 固定 target 生效时连接期另打一行 `event=client.playout_fixed_target`
  （`source=ms`、`fixed_target_ms`、解析后的槽数、T_max/初始 target）。
- `--packet-trace` 的行是 trace 级；级别不够时只有启动 warn（`event=cli.trace_filtered`），不会静默“开了没输出”。

## 8. 已知偏差与文档口径

1. **（已修正）server 终态退出码**：Degraded / capture Fatal 现在与 client 一样返回 1；脚本可继续使用退出码判断（§6.1）。
2. **（已修正）`--startup-target-ms` help 文案**：已改为“只抬高起步 target、
   不是持续硬下限”，与行为一致（[configuration.md](configuration.md) §10.7）。
3. **（已修正）`event=cli.playback_options` 来源后缀**：parser 现在显式置位 capacity / startup_target，显式传参不再打印
   `default`。
4. **诊断行是 info 级、逐包 trace 是 trace 级**：如果日志级别设为 warn/error，长跑时看不到每秒指标；这不是故障。
5. **（已修正）`--request-codec` / `--request-packet-ms` help 文案**：原 `--request-codec`
   写“第二个 codec 只有在帧几何不变时才可能”，`--request-packet-ms` 写“必须与服务端打包时长一致”，都与当前服务端
   `per_stream_packet_duration = true`（可按流服务不同打包时长）矛盾。现已统一为“握手偏好/能力协商，服务端按能力裁决；能力允许时可服务不同
   时长”，实际值以 `event=client.stream_negotiated` 为准。

## 9. 关联文档

- 默认值、范围、协议固定值：[configuration.md](configuration.md)
- 构建、preset、版本来源、发布检查：[build_and_release.md](build_and_release.md)
- 诊断字段与日志点位：[diagnostics.md](diagnostics.md)
- 设备切换与预算：[devices_and_switching.md](devices_and_switching.md)
- 播放窗口、掩盖与速率：[client_playback.md](client_playback.md)
- 控制面 / UDP wire / 地址族：[network.md](network.md)
- 系统线程、生命周期与不变量：[architecture.md](architecture.md)
- Android App（不是 CLI）：[android.md](android.md)
