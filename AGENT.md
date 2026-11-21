# Aqua — Agent 工作指南

Aqua 是一个低延迟局域网网络音频共享系统。当前可用的音频实现是 Windows/WASAPI（采集 + 播放）与 Android/AAudio（仅播放）：
Server 负责采集与 UDP 广播，Client 负责 UDP 接收、PacketStore/PlayoutController 与播放。两端的音频端点由 `CaptureManager` /
`PlaybackManager` 托管，设备故障时在会话内切换而不是终止进程。项目使用 C++23、CMake、vcpkg、Asio、spdlog 和 GoogleTest。控制面是自有 TCP 二进制协议（不再依赖 gRPC/protobuf）。

本文件定义维护者、自动化 Agent 和后续开发者必须遵守的工作边界。详细设计以 `aqua_core/doc/` 为准。

> **分支说明**：`master` 是已发布版本（gRPC + PCM + JitterBuffer）；`reflect` 是下一个大版本
> （自研 TCP 控制面 + PCM/Opus + PacketStore/Playout）。`aqua_core/doc/architecture.md` 是
> reflect 的权威架构记录。master 时代的专题文档（`buffer_design.md`、
> `jitter_buffer_control_design.md` 等）**不要用来判断 reflect 的代码**。
> `architecture_v4_proposal.md` 是提案，结论已并入 `architecture.md`。


## 1. 第一原则：源码、测试、Core 文档是唯一真相

- 先看当前源码和测试，再修改文档或实现。
- 如果旧 README、issue、旧分支或历史设计与当前源码冲突，以当前实现为准。
- 不要为了兼容旧设计主动恢复已经删除的 playback RingBuffer、旧 CLI 参数或旧 C API/Android 工程。
- 新行为必须有明确的实现位置、测试边界和文档语义。

## 2. 项目结构

```text
aqua/
├── CMakeLists.txt
├── CMakePresets.json
├── aqua_core/
│   ├── include/aqua/          # Core 公共头（compat/ 为跨 STL 兼容层）
│   ├── src/                   # Core 实现（c_api/ 为 C API 共享库实现）
│   ├── tests/                 # GoogleTest
│   └── doc/                   # Core 技术文档
└── aqua_app/
    ├── aqua_android/            # Android Gradle 工程（JNI 走 core 的 aqua_capi）
    │   ├── app/                 # Compose UI / AquaService / jniLibs 产物
    │   └── build_android.ps1    # native 交叉编译 + strip + jniLibs 同步
    └── cli/
        ├── cli_parser/          # Server / Client 参数解析
        └── doc/                 # CLI 文档
```

## 3. CMake targets

```text
aqua_core_base
    logger / diagnostics / session / address / UDP transport / device manager

aqua_server_core
    control server / UDP server / capture / CaptureManager / packetizer / queue / dispatcher / ServerRuntime

aqua_client_core
    control client / UDP client / PacketStore + PlayoutController / playback / PlaybackManager / ClientRuntime

aqua_capi (AQUA_BUILD_C_API, 默认 OFF)
    ClientRuntime 的 C API 共享库（<build>/bin 下 libaqua.so / aqua.dll），
    含内部 IO/监督线程；Android 交叉编译供 app jniLibs 打包，Windows host
    仅用于 aqua_capi_test 冒烟。CLI 不使用它（直链静态 core 库）

aqua_server_cli
    Server 应用入口

aqua_client_cli
    Client 应用入口

aqua_client_gui / aqua_server_gui (AQUA_BUILD_GUI，默认 ON)
    桌面图形前端（aqua_app/gui，Dear ImGui + SDL3；直链 aqua_client_core / aqua_server_core）。
    目录分层：gui/common（窗口、主题、日志面板、格式化、设置 IO）、gui/client、gui/server。
    服务端 GUI 复用 CLI 的参数解析（cli_parser_server.cpp）；主页面只有「服务 + 运行日志」两页，
    统计与高级参数在「设置」窗口的 外观 / 统计 / 高级 三个 tab 里（与 client 同构）。
    imgui / sdl3 由 vcpkg manifest feature "gui" 提供；-DAQUA_BUILD_GUI=OFF 时
    不构建 target、不 find_package（同时关掉 preset 的 feature 则连依赖都不下载）
    两个 GUI 按**窗口子系统**链接（WIN32_EXECUTABLE + /ENTRY:mainCRTStartup），
    启动时没有控制台：调试输出请走日志（运行日志页 / --log-file），不要加 std::cout；
    启动阶段的致命错误统一用 common/app_window.cpp 的 report_fatal()（日志 + 弹框）。
```

Server core 与 Client core 有意拆开：Server 只编译 capture 路径，Client 只编译 playback 路径；双方共享基础设施，但不把平台音频后端无意义地传播到另一端。

## 4. 绝对不能破坏的架构边界

### 4.1 控制面 / 数据面

```text
TCP control plane
    Connect / Disconnect / Keepalive

UDP
    Heartbeat / HeartbeatAck
    AudioFrame (RTP)
```

控制面不承载音频，也不是 UDP 的保活通道；heartbeat 保活属于 UDP/session 层。

### 4.2 Server 音频路径

```text
WASAPI Capture RT / MMCSS      ← CaptureManager 持有，故障时重建端点
    → [仅当会话是 Opus 且设备采样率 ≠ 48k] SampleRateConverter（采集线程内）
    → CaptureTimeline::push（timestamp + 连续 seq）
    → AudioBlockRing（共享 PCM 块环，唯一媒体分发路径）
    → [Dispatcher encode worker] 每流 StreamPacketizer + 编码器
    → 每流 EncodedFrameQueue（SPSC 交接）
    → [Dispatcher send worker] pacing + 分片（≤1400B/片，wire seq 逐 datagram 严格 +1）
    → UdpServer::broadcast_to(stream_id)
```

**v4 起的关键变化**（旧的"单一 F、单一编码、无重采样"假设全部作废）：

- **打包时长（ms）是对外真值**，`F` 由 `packet_ms × sample_rate` 派生。CLI 用 `--packet-duration-ms`；
  `--audio-packet-frames` 仍可用于开发/对照，但两者互斥。
- **PCM 永不重采样**；只有 Opus 需要 48k，此时才在采集线程上转换（`audio/format/sample_rate_converter`）。
- **每个客户端流可以有自己的编码、分片与帧长**（`StreamTable` 协商）：块环按各流帧长切帧，
  per-stream packetizer 在 encode worker 内运行。
- 旧的帧队列路径与 `--dispatch-source` / `--audio-queue-capacity` 已删除；块环是唯一发送源。

**Packetizer 没有独立线程。** `CaptureTimeline::push` / `AudioBlockRing::write` 在 Capture realtime
thread 中执行；per-stream 切分与编码在 dispatcher 的 encode worker 上，发送在 send worker 上。
不要为了局部功能再引入第二个 producer；如果需要补静音，应优先让 capture backend 生成与真实
`AudioBlock` 相同语义的输入（欠账驱动的时间轴补偿）。

切换事务（stop → join → start）由 `CaptureManager` 在控制线程执行：时间线、块环、stream table、
dispatcher、UDP 与 session 一律不重建。
**默认设备跟随限速（非缺陷）**：默认跟随使用独立 10s/3 额度，耗尽时**这次不跟了**，会话继续跑在
当前设备上（不置 Fatal，`capture_manager.cpp` tick）。只有音频故障候选链耗尽 / 错误驱动重启预算
耗尽才进 Fatal 终态（§5）。旧"插拔一次耳机带走健康会话"的致命停机已修复。

### 4.3 Client 播放路径

```text
UDP receive
    → FrameAssembler（重组分片）→ PacketStore（持时窗口）
    → PlayoutController::pull (playback RT)   ← 唯一播放路径（PacketStore 持时）
    → [PCM 缺槽：重复上一槽 + 逐次减半；Opus：解码器 PLC]
    → PlaybackFormatStage（会话→端点几何；PCM 直通，Opus 在引擎侧转换）
    → WASAPI / AAudio Playback
```

播放只有一条路径：**`PacketStore` + `PlayoutController`**（旧 JitterBuffer 已删除）。
诊断里的 `po`（playout window）组是真实读数；PCM 与 Opus 共用同一条路径。

store 路径的不变量：

- 播放头只在 `advance_play_floor_to()`（前进）与 `reanchor_play_floor_to()`（连续 Late 后退）上推进，
  不 reset 生产者侧；
- 槽缝/恢复点有 `pcm_fade_ms`（默认 1.33 ms）线性接入，按**声道**逐个淡化；
- PCM 缺槽的填充是"重复上一槽 + 整槽淡出到静音"；样本访问按会话编码（u8/s16/s24/s32/f32）解析，
  不能按 `frame_bytes` 猜；
- 解码（Opus）/几何校验（PCM）→ 缺帧处理（PLC/填充）→ 接缝淡化 → ±1% 速率重采样 → 端点格式映射，
  顺序是契约（architecture.md §8.2），不得重排。

### 4.4 实时路径

RT 路径禁止：

- mutex / blocking lock
- 动态内存分配
- 同步文件/网络 I/O
- 睡眠等待业务条件
- 依赖另一个 realtime producer 的共享可变状态

开发诊断日志可以临时打开，但同步 RT log 不能作为生产性能基线；Release preset 默认关闭客户端 RT debug logging。

## 5. 播放窗口不变量

- 容量单位是 slot；byte 只用于存储几何与统计。
- `lead` 是"最高已收帧 + 1 − 播放头媒体位置"（以帧为单位），slot 值与毫秒都由它派生。
- 起步预填充、高/低水位兜底、掩盖上限是**唯一**的三条播放侧策略；不再有第三套自适应状态机。
- 慢漂移交给 ±1% 速率执行器；缺数据交给掩盖；窗口外迟到交给重锚。三者各修各的误差。
- 掩盖上限按毫秒定义（连续掩盖超限后直接静音，不制造"像音频"的假信号）。
- 重锚只动消费者自己的 floor 与播放头，不 reset 存储，不触碰生产者状态。
- 缺帧不得阻塞 playback RT；输出静音/掩盖并继续推进时间轴。
- 时间戳跳变只应来自流身份变化；源静默与采集断档都以静音样本/冻结媒体时钟表达。

详见 `aqua_core/doc/architecture.md` §8 / §10。

## 6. 网络与地址语义

控制面（TCP）与数据面（UDP）**共用每个族的绑定地址**，只有端口分开：

```text
ipv4 / ipv6      两条面共用的绑定地址；`none` = 关闭该族（控制面与数据面一起关）
                 v6 socket 保持 AF_INET6 + v6_only=true
tcp-port         控制面（自有二进制协议；只承载信令与媒体无关）
udp-port         数据面（RTP 音频 + Heartbeat），两族共用
```

由此得到两条不变量：

```text
INV-A  一个 socket 一族：v6 socket 保持 v6_only=true ⇒ ::ffff: 永不进入系统
INV-B  能连上控制面 ⟹ 该族数据面在服务（两条面同开同关，由构造成立）
```

**Client 不再收到数据面地址**：它用控制连接的 `remote_endpoint().address()` 作为 UDP
目的地址；握手只下发它推不出来的 `udp_port`。地址族在 accept 时由监听器决定（来自哪条
监听器就是哪族），不做地址解析、也没有"族未定"这回事。

Client 的 `--rpc-ip` 必须是具体 IP 字面量（不解析 DNS），因此它的族在配置期就唯一确定。
`--udp-force-port` 只覆盖端口，不覆盖地址。

## 7. 音频格式与 MTU

- **会话格式由服务端在握手时决定**（`AudioFormat` + `frame_count`），客户端从 ConnectAck 获取，不自行猜测。
- **打包时长（ms）是对外真值**，`frame_count = packet_ms × sample_rate / 1000` 派生；
  合法时长按 codec 不同（PCM 任意 >0 ms，但受 F>=16 / 8 KiB 帧上限 / 0.5 ms 包时长下限约束；
  Opus 产品档位 2.5/5/10/20 ms）。
- **音频帧在协议层可以分片**（v4 起）：单帧 payload > 1400 bytes 时切成多片，
  同帧共享 timestamp；接收侧 `FrameAssembler` 按 (ssrc, timestamp) 重组。
  **wire seq 是纯游标**：每内容 datagram 严格 +1，跨分片、跨帧、跨拓扑重建
  都不重锚（首帧锚定只定起点）；媒体跳变只在 timestamp 表达，帧身份与 seq 无关。
  时钟 marker（PT=98）不占内容 seq 空间，客户端在 ext 展开前按 PT 分流。
  1400 的来源：IPv6 1500 MTU 推 1440，再让 40B 隧道余量。
- **PCM 零转换**；只有 Opus 会话在设备采样率 ≠ 48k 时于采集线程上做一次 SRC。
- 设备可切换，**会话格式不可变**：切换后端点格式可以不同（客户端在会话格式上开会话，
  由 OS 混音器转换）；服务端若不支持则让该候选失败，不重协商。

设备切换的四条不变式（两侧通用）：

```text
Session alive        restart 不触碰控制面 / UDP / session
Format immutable     restart 后格式必须一致
Endpoint replaceable 音频流生命周期独立于会话生命周期
Timeline continuous  允许 packet gap，禁止 seq 重置 / 时间轴重置 / 会话重建
```

## 8. CLI 语义

### Server

无需参数即可启动：

```text
ipv4                0.0.0.0
ipv6                    ::
tcp-port              50051
udp-port              50051
capture               loopback
capture device         system default OUTPUT endpoint
```

默认即"两族数据面都能用"；要只服务一族就把另一族设为 `none`。

捕获源只有：

```text
--capture input
--capture loopback
```

其中 `loopback` 使用 OUTPUT endpoint；`input` 使用 INPUT endpoint。

`--capture-device-id` 可选：给出时按指定设备采集（路由 = PreferredDevice），省略时跟随该系统方向的系统默认（FollowSystem）。
运行期不提供修改采集目标的接口。

### Client

唯一必需参数：

```text
--rpc-ip
```

默认：

```text
rpc-port             50051
UDP                     从握手 ConnectAck 获取
playback device          system default OUTPUT
播放窗口容量             110 ms（connect 时按会话 F 换算成槽）
target 起步下限          11 ms
速率执行器               开（±1%）
端点缓冲水位             1.5 个引擎周期（仅 WASAPI）
name                     aqua-client
```

`--udp-force-port` 只覆盖 Server 下发的 UDP port，不覆盖数据面地址（地址恒为控制连接的对端地址）。

`--playback-device-id` 指定播放设备（省略 = 跟随系统默认输出）。启动阶段若指定设备打不开，会沿降级链回退（且在诊断里留痕）；pin（钉住设备）与"设备回归自动切回"语义独立于本次降级，见 `aqua_core/doc/playback_switching_design.md` 第9节。

## 9. 修改代码时的工作顺序

1. 先查 `aqua_core/doc/` 对当前模块的设计约束。
2. 查对应 `.h/.cpp` 的真实调用关系。
3. 先补/更新领域或边界测试，再修改实现。
4. 修改后检查线程所有权、异常路径、stop/start 生命周期以及 RT 契约。
5. 再更新顶层 README / CLI 文档；顶层文档不应定义与 parser/Core 不同的第二套配置语义。

## 10. 构建与验证

标准 Windows Debug：

```powershell
cmake --preset windows-x64-debug
cmake --build cmake_build/windows-x64-debug --config Debug
ctest --test-dir cmake_build/windows-x64-debug --build-config Debug --output-on-failure
```

Release：

```powershell
cmake --preset windows-x64-release
cmake --build cmake_build/windows-x64-release --config Release
```

发布/冻结前至少验证：

- build 无 error；
- CTest 全绿；
- `--help` / `--list-devices` 与 parser 一致；
- Server/Client 默认值一致且与 `configuration_reference.md` 一致；
- IPv4/IPv6 地址语义未回归；
- Release 默认关闭 RT debug logging；
- 实机验证 loopback、input、playback 设备方向；
- 播放窗口的掩盖/速率/重锚路径没有新增 RT 竞争。

## 11. 推荐阅读顺序

```text
aqua_core/doc/README.md
aqua_core/doc/architecture.md
aqua_core/doc/flow_model.md
aqua_core/doc/audio_design.md
aqua_core/doc/protocol.md
aqua_core/doc/threading_and_lifecycle.md
aqua_core/doc/configuration_reference.md
```

模块级问题再进入：

```text
aqua_core/doc/modules/source_map.md
```

## 12. 当前明确非目标

- ~~codec / compression~~ → **Opus 已实现**（`--codec opus`，48k 会话，需 speexdsp 归一采样率）
- ~~automatic resampling / transcoding~~ → **仅 Opus 路径**在采集线程上做 44.1k/96k/192k → 48k；
  PCM 仍然零转换，客户端也不做 SRC（端点混音转换由 OS 完成，不计入账本）
- WASAPI Exclusive（仍未做；客户端 SRC 是它的前置，已明确推迟）
- runtime **format** hot switching（设备可切换，一次 Server 运行的格式与 F 固定）
- Server 侧运行期修改采集目标的接口
- STUN/TURN/ICE
- public-internet authentication/security protocol
- 第二个 playback RingBuffer
- 为一个局部问题创建第二套 runtime 或第二个 realtime producer
- 用静音 / 低能量等音频特征推断设备故障（只允许设备事件驱动切换）

## 13. 协作约定

- Agent **可以**执行 `git add` / `git commit`（一个主题一次提交），但**绝不 push**；推送由用户执行。
  不要 tag、不要建分支或改写历史；只读命令（`status` / `log` / `diff`）不受限制。
- 提交前跑 `git diff --check`，并在 `git status` 里确认没有把 `.workbuddy/`、`temp/`、`.idea/`
  或构建产物带进 index。这三类目录**永不提交**。
- 没有用户明确授权时，不要修改 `design/**` 或 `aqua_core/doc/**` 等文档；行为变更的文档同步
  属于授权范围。文档与代码冲突时以代码为准，并在文档中写清偏离原因。
- 不要一次改多个不相关模块；一个主题一次提交。
