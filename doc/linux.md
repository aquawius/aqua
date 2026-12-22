# Linux 与 PipeWire

Linux 的 Server 和 Client 使用 PipeWire。输入采集连接音源，loopback 采集连接输出设备的监听端。默认路由由
PipeWire 会话管理器决定，建议使用 WirePlumber。指定设备时使用 `--list-devices` 输出的 ID，ID 对应 PipeWire
节点名。设备重建后节点名可能变化。固定采集设备不可用时服务端报错，播放端可按现有策略回退默认设备。

## 设备、格式与缓冲

- 设备 ID 是 PipeWire 的 `node.name`，显示名来自 `node.description`。默认设备读取 WirePlumber 的 `default`
  metadata（`default.audio.sink` / `default.audio.source`）；metadata 完全不可用时才按 `priority.session`
  回退。若 metadata 明确指定了默认但对应节点不存在，不会把优先级最高的其他节点伪装成默认设备。
- 钉住的采集设备是严格语义：启动期解析失败直接拒绝，运行期节点消失上报 `DeviceDisconnected`，采集管理器候选链
  耗尽后进入 Fatal，绝不改采默认或其他设备。播放端的钉住设备不可用时由 PlaybackManager 按既有候选链回退到系统
  默认，并在设备回归后按 sticky 意图自动切回。
- 每个流启动时都会解析出一个具体端点并用 `target.object + node.dont-fallback + node.dont-reconnect` 绑定；
  跟随系统默认时的后续默认变化由 CaptureManager / PlaybackManager 的轮询与重启事务处理，不依赖流自动换端。
- 默认采集格式来自目标设备节点的 `SPA_PARAM_EnumFormat` 默认值（本机硬件设备默认是 `S32LE/2ch/48000`），
  `--list-devices` 显示该格式；节点全部 `EnumFormat` 对象合并为独立能力组合参与校验。节点未暴露可解析能力时
  回退 `F32/2ch/48k` 并告警。
- 采集按设备原生格式严格打开：请求格式（encoding / channels / sample_rate）必须落在目标节点 `EnumFormat`
  支持集合内，否则返回 `FormatUnsupported`；流设置 `stream.dont-remix = true` 禁止通道重混，并在交给
  PipeWire 前先做能力校验。设备切换同样要求新候选支持钉死的会话格式，不支持按既有候选链失败。
- 播放继续按会话格式打开，由 PipeWire graph 做必要的格式/采样率/声道转换；这是客户端侧唯一可能的转换。
- `--request-audio-*` 是高级的显式会话格式覆盖，保留成组校验语义；设备不支持时直接 `FormatUnsupported`。
  绝大部分场景应省略，使用设备默认格式。
- Opus 会话保持原生采集：采集线程先把非 s16/f32 的原生编码（S32/S24/U8）归一化为 `F32`，采样率不是 48k 时
  再经服务端 Speex SRC 转成 48k；PCM 会话不做任何格式或采样率转换。
- PipeWire 流/设备节点都经 `audioconvert` adapter，格式与目标节点匹配时依赖 WirePlumber passthrough 避免
  额外转换；严格格式的实际转换/延迟表现需在目标设备上实测确认。
- 采集与播放通过 `node.latency` 请求设备 I/O 粒度。`--device-buffer-frames 0`（默认）请求约 5ms 并向上取整到
  2 的幂（48 kHz 为 256 帧），非 0 时透传请求值；WirePlumber 会按图量子取整，实际回调帧数以诊断的
  `packet_frames` / `callback_frames` 为准。
- 采集空闲检测运行在流的数据循环上（定时器通过 data loop invoke 创建/销毁）：从启动基线起连续 40ms 没有真实
  buffer 后上报 Quiescent 并按 20ms 节奏发出 `TimelineTick`，恢复时携带按墙钟折算的 `gap_frames`。
  流进入 ERROR / 非主动 UNCONNECTED，或收到 core error，都会走既有设备丢失事件路径。

## 当前可用状态

- **CLI / GUI 均可端到端使用**：服务端支持输入采集与输出 loopback 采集，客户端支持播放；Windows 同款 PCM/Opus
  会话、流协商、播放窗口、掩盖、速率控制（含 S16/S24/S32/F32/U8 PCM 会话）与设备切换逻辑全部复用 core。
- **格式与编码**：严格原生采集（默认取设备节点 `EnumFormat` 默认格式）、Opus 原生采集位深归一化与服务端 SRC、
  播放侧由 PipeWire graph 做必要转换；显式 `--request-audio-*` 在设备不支持时返回 `FormatUnsupported`。
  默认编码为 PCM 且设备默认编码不是 s16/f32（如 S32）时，会话按原生 PCM 运行，次级 Opus 会被自动禁用并打
  `server.codec_connection_disabled`；需要 Opus 会话时请设 `--default-codec opus`（采集端会归一化为 F32）或显式选择
  s16/f32 会话格式。
- **设备生命周期**：pinned 采集设备消失严格进入 Fatal（server 退出）；pinned 播放设备消失由 PlaybackManager
  候选链回退系统默认，设备以同名节点回归后按 sticky 意图自动切回；跟随系统默认的输出/loopback 设备变化会触发
  重启跟随（候选格式不兼容时按既有策略回落 previous）。
- **诊断**：`stream{backend=pipewire ...}` 会上报 graph quantum、`pw_time` 的端点延迟/时钟位置/排队帧、
  回调耗时与 overrun、设备 ID；服务端 capture 上报 packet 形状、Quiescent 与设备位置/QPC 遥测。GUI 统计页
  后端显示为 `PipeWire`。
- **已知平台差异**：PipeWire 不提供 WASAPI 式 mix format 与端点缓冲容量，`mix_sample_rate_hz`/`mix_channels`/
  `buffer_capacity_frames`/`buffer_size_frames` 及 `engine_period_min/max/default/fundamental` 保持 0，
  `engine_resampling` 不置位；SPA 原始采集没有 WASAPI 的 SILENT/DATA_DISCONTINUITY 标志，
  `silent_callbacks`/`discontinuity_events` 保持 0，无 buffer 的静默由 Quiescent + `TimelineTick` 表达。
  `--endpoint-padding-periods` 仅 WASAPI 生效，PipeWire 忽略；`--device-buffer-frames 0` 请求约 5ms 粒度。
  设备查询为每次轮询创建短连接，节点 ID（`node.name`）在设备重建后可能变化。

## 构建

需要支持 C++23 的编译器、CMake 4.2+、Ninja、pkg-config、vcpkg 和系统 PipeWire 开发文件。
项目的音频编解码、网络、测试和 GUI 依赖由 vcpkg manifest 安装。PipeWire 的头文件和链接库来自系统的
`libpipewire-0.3`，可用 `pkg-config --modversion libpipewire-0.3` 检查；代码使用 PipeWire 1.0.x 可用的 API，
兼容 Ubuntu 24.04 的 1.0.x 与较新的 1.6.x。SDL 的图形后端还需要发行版对应的
X11、Wayland 和图形开发库。Arch 上可通过 pacman 安装系统开发工具和 PipeWire，保留 vcpkg 管理项目依赖。

在运行 CMake 的 shell 中设置 `VCPKG_ROOT`。Fish 可用 `set -gx VCPKG_ROOT /实际路径/vcpkg`，Bash 可用
`export VCPKG_ROOT=/实际路径/vcpkg`。要跨终端保留设置，分别写入 Fish 的 `~/.config/fish/config.fish` 或
对应 Bash 启动文件。环境变量由启动 shell 传给 CMake 和 vcpkg。

```sh
cmake --preset linux-x64-release
cmake --preset linux-x64-debug
cmake --build --preset linux-x64-release
cmake --build --preset linux-x64-debug
ctest --preset linux-x64-release
ctest --preset linux-x64-debug
```

当前 Linux preset 使用 Ninja Multi-Config，产品位于各构建树的 `aqua_app/Release/` 或 `aqua_app/Debug/`。
例如 Release 服务端为 `cmake_build/linux-x64-release/aqua_app/Release/aqua_server_cli`。

## 运行与排障

在登录桌面的用户会话中运行。先确认 `wpctl status` 能看到设备，再运行 `aqua_server_cli --list-devices` 或
`aqua_client_cli --list-devices`；PipeWire 会话不可用时设备枚举会写 stderr 并以退出码 1 失败。启动服务端后，使用
`aqua_client_cli --server-ip <服务端地址>` 连接。服务端可用 `--capture-source loopback` 或 `--capture-source input`
选择采集方向。

SSH 中找不到设备时，先检查是否为运行 PipeWire 的同一用户，以及 `XDG_RUNTIME_DIR` 和用户会话服务是否可用。
不要默认以 root 运行。可用 `systemctl --user status pipewire wireplumber` 和 `wpctl status` 检查会话。
GUI 还需要可用的桌面显示会话（Wayland 或 X11）。中文界面需要系统安装 Noto CJK、Source Han Sans 或文泉驿
字体；候选路径全部缺失时 GUI 会退回内置 ASCII 字体（日志有 `font: no candidate font found` 提示）。
设备权限由登录会话和发行版策略管理。

## 发布兼容性

Linux 可执行文件依赖构建时使用的 glibc 和 C++ 运行库。建议在计划支持的最旧发行版或容器中构建，
用 `ldd` 检查运行时依赖，用 `readelf --version-info` 检查所需的 GLIBC 和 GLIBCXX 版本，并在目标发行版实测。
不要把宿主机的 glibc 直接复制进发布包。PipeWire 服务和 `libpipewire-0.3.so.0` 由目标系统提供。
vcpkg 的静态依赖可以减少随包分发的库，但不会消除系统 ABI 要求。

Release 工作流配置为在 Ubuntu 24.04 上构建 x64 包，静态链接 C++ 运行库，随包提供四个程序、
许可证和 ABI 信息，并生成 SHA-256 校验文件。目标系统仍需提供 PipeWire 和 GUI 使用的图形库。
该云端发布流程尚待首次运行验证，实际兼容性需在目标发行版验证设备切换和跨机器音频传输。
