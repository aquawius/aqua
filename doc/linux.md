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
- 流格式按请求格式与 PipeWire 图协商（PCM U8/S16/S24/S32/F32）；未显式指定时为 2ch/48000Hz/f32。PipeWire
  允许在节点间插入格式/采样率转换，因此图内的转换由 PipeWire 完成，Aqua 采集/播放路径自身不重采样；诊断里的
  流格式是 Aqua 请求并实际收发的格式。
- 采集与播放通过 `node.latency` 请求设备 I/O 粒度。`--device-buffer-frames 0`（默认）请求约 5ms 并向上取整到
  2 的幂（48 kHz 为 256 帧），非 0 时透传请求值；WirePlumber 会按图量子取整，实际回调帧数以诊断的
  `packet_frames` / `callback_frames` 为准。
- 采集空闲检测运行在流的数据循环上：连续 40ms 没有真实 buffer 后上报 Quiescent 并按 20ms 节奏发出
  `TimelineTick`，恢复时携带按墙钟折算的 `gap_frames`。流进入 ERROR / 非主动 UNCONNECTED，或收到 core error，
  都会走既有设备丢失事件路径。

## 构建

需要支持 C++23 的编译器、CMake 4.2+、Ninja、pkg-config、vcpkg 和系统 PipeWire 开发文件。
项目的音频编解码、网络、测试和 GUI 依赖由 vcpkg manifest 安装。PipeWire 的头文件和链接库来自系统的
`libpipewire-0.3`，可用 `pkg-config --modversion libpipewire-0.3` 检查。SDL 的图形后端还需要发行版对应的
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
`aqua_client_cli --list-devices`。启动服务端后，使用 `aqua_client_cli --server-ip <服务端地址>` 连接。
服务端可用 `--capture-source loopback` 或 `--capture-source input` 选择采集方向。

SSH 中找不到设备时，先检查是否为运行 PipeWire 的同一用户，以及 `XDG_RUNTIME_DIR` 和用户会话服务是否可用。
不要默认以 root 运行。可用 `systemctl --user status pipewire wireplumber` 和 `wpctl status` 检查会话。
GUI 还需要可用的桌面显示会话。设备权限由登录会话和发行版策略管理。

## 发布兼容性

Linux 可执行文件依赖构建时使用的 glibc 和 C++ 运行库。建议在计划支持的最旧发行版或容器中构建，
用 `ldd` 检查运行时依赖，用 `readelf --version-info` 检查所需的 GLIBC 和 GLIBCXX 版本，并在目标发行版实测。
不要把宿主机的 glibc 直接复制进发布包。PipeWire 服务和 `libpipewire-0.3.so.0` 由目标系统提供。
vcpkg 的静态依赖可以减少随包分发的库，但不会消除系统 ABI 要求。

Release 工作流配置为在 Ubuntu 24.04 上构建 x64 包，静态链接 C++ 运行库，随包提供四个程序、
许可证和 ABI 信息，并生成 SHA-256 校验文件。目标系统仍需提供 PipeWire 和 GUI 使用的图形库。
该云端发布流程尚待首次运行验证，实际兼容性需在目标发行版验证设备切换和跨机器音频传输。
