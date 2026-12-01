# Aqua

[English](README.md) | [中文](README_zh.md)

> 把一台设备正在播放的声音，实时、低延迟地串流到局域网里的另一台设备。

![C++23](https://img.shields.io/badge/C%2B%2B-23-blue)
![CMake](https://img.shields.io/badge/CMake-4.2-064F8C)
![version](https://img.shields.io/badge/version-0.5.0-lightgrey)
![License](https://img.shields.io/badge/license-MIT-green)
![Platform](https://img.shields.io/badge/platform-Windows%20%C2%B7%20Android-0078D4)
[![GitHub stars](https://img.shields.io/github/stars/aquawius/aqua?style=social)](https://github.com/aquawius/aqua)

Aqua 是一个低延迟的局域网音频串流系统。 **Server** 采集一路声音（系统输出混音 loopback， 或麦克风），通过 UDP 发给同一局域网内的一台或多台
**Client**，由它们实时播放。控制面是 自有的轻量二进制 TCP 协议；音频面是 RTP 风格的 UDP datagram。PCM 原样传输，不做隐式转码；
Opus 可以按会话/流协商。

## 平台支持

| 平台    | 采集                    | 播放   | 当前状态                                            |
|---------|-------------------------|--------|-----------------------------------------------------|
| Windows | WASAPI input / loopback | WASAPI | CLI server/client 与桌面 GUI；可实际使用            |
| Android | —                       | AAudio | 接收端 App（arm64-v8a，Android 9+）；**采集未实现** |
| Linux   | —                       | —      | 仅构建骨架，无音频后端                              |
| macOS   | —                       | —      | 仅构建骨架，无音频后端                              |

Android 目前只有播放：不能当 Server，也不能采集。Linux/macOS 的 preset 可以配置和编译，
但打不开音频设备。完整的产品状态、已接受的残余与开放工作见 [doc/status.md](doc/status.md)。

## 快速开始

### 环境要求

- CMake ≥ 4.2，vcpkg manifest 模式（`VCPKG_ROOT`）
- Windows：Visual Studio 2026
- Android（可选）：Android NDK（`ANDROID_NDK_HOME`）、JDK / Android SDK

### 构建与测试（Windows）

```powershell
cmake --preset windows-x64-debug
cmake --build --preset windows-x64-debug --parallel
ctest --preset windows-x64-debug
```

Release 构建：

```powershell
cmake --preset windows-x64-release
cmake --build --preset windows-x64-release --parallel
```

构建产物在 `cmake_build/` 下。`--help` 列出全部参数；`--list-devices` 枚举每个程序能看到的 音频设备。

### 运行

启动 Server（默认采集系统默认输出设备的混音），再把 Client 指向 Server 的局域网地址：

```powershell
.\cmake_build\windows-x64-debug\aqua_app\Debug\aqua_server_cli.exe
.\cmake_build\windows-x64-debug\aqua_app\Debug\aqua_client_cli.exe --server-ip <server-lan-ip>
```

常见变体：

```powershell
.\cmake_build\windows-x64-debug\aqua_app\Debug\aqua_server_cli.exe --capture-source input          # 采集麦克风而不是系统混音
.\cmake_build\windows-x64-debug\aqua_app\Debug\aqua_server_cli.exe --capture-device "{...}"
.\cmake_build\windows-x64-debug\aqua_app\Debug\aqua_client_cli.exe --server-ip <server-lan-ip> --output-device "{...}"
```

钉住的采集设备是严格语义：设备消失时 Server 停止，不会悄悄换源；钉住的播放设备消失时 Client 回退系统默认输出。

### 桌面 GUI

`aqua_client_gui` / `aqua_server_gui`（Dear ImGui + SDL3）与 CLI 用同一组桌面 preset 构建。 客户端提供连接、播放设备选择、流请求（编码/打包时长/Opus
码率）、9 个毫秒播放参数、 设备/端点调节、诊断与实时日志；服务端提供服务参数（端口 / 绑定 / 采集设备 / 默认编码 /
毫秒打包时长 / 会话）、会话列表与全量诊断。Linux/macOS 可以构建，但没有音频 后端时无法建立会话。

### Android App

```powershell
# 1. 交叉编译 libaqua.so 并同步到 per-buildType jniLibs
powershell -ExecutionPolicy Bypass -File aqua_app/aqua_android/build_android.ps1

# 2. 打包 APK
cd aqua_app/aqua_android
.\gradlew.bat assembleDebug    # 或 assembleRelease
```

APK 产物在 `aqua_app/aqua_android/app/build/outputs/apk/`。本地 Release 签名从
`keystore.properties` 读取（不入 git）；没有该文件时，本地 `assembleRelease` 明确回退为 debug 签名，不能作为正式发布资产。tag
触发的 Release workflow 要求完整 Android 签名 secrets，不发布 debug 签名回退产物。Android 当前功能集、构建细节与缺口见
[doc/android.md](doc/android.md)。

## 文档

正式文档在 [doc/README.md](doc/README.md)，完整的索引与阅读路径从那里开始。

| 文档                                                         | 内容                                                                                      |
|--------------------------------------------------------------|-------------------------------------------------------------------------------------------|
| [doc/README.md](doc/README.md)                               | 文档索引、规则与源码映射                                                                  |
| [doc/architecture.md](doc/architecture.md)                   | 系统结构、线程、生命周期与不变量                                                          |
| [doc/cli.md](doc/cli.md)                                     | CLI 解析契约、主循环、参数与退出码                                                        |
| [doc/configuration.md](doc/configuration.md)                 | 默认值、上限与 CLI/C API 数值的唯一权威                                                   |
| [doc/status.md](doc/status.md)                               | 当前产品状态与已接受的残余                                                                |
| [doc/android.md](doc/android.md)                             | Android 状态、AAudio 后端与 C API/JNI 边界                                                |
| [doc/build_and_release.md](doc/build_and_release.md)         | preset、依赖、Android 打包与发布                                                          |
| [doc/testing.md](doc/testing.md)                             | 测试分层、契约测试、确定性仿真 harness、端到端与损伤代理用法                              |
| [doc/server_audio_path.md](doc/server_audio_path.md)         | 采集后端 → 时间线 → 块环 → 每流切分/编码 → 队列 → pacing/分片/扇出，含 SRC 与 codec 约束  |
| [doc/client_playback.md](doc/client_playback.md)             | 收包/重组 → PacketStore → 目标水位/估计/时钟跟踪 → 解码/掩盖/速率 → 设备；含 u16 冻结路径 |
| [doc/playback_tuning.md](doc/playback_tuning.md)             | 调参顺序、profile 梯度（容量/起步 target/stall cap/事件触发）、参数取舍与日志判读         |
| [doc/network.md](doc/network.md)                             | 控制面 v1、UDP wire/分片/marker、会话、存活、地址族、安全边界                             |
| [doc/devices_and_switching.md](doc/devices_and_switching.md) | 设备模型、路由轴、切换事务、重试/结算预算、轮询、WASAPI/AAudio 契约                       |
| [doc/diagnostics.md](doc/diagnostics.md)                     | 快照分组/字段、渲染键、决策输入、日志点位与调试宏                                         |
| [doc/operations.md](doc/operations.md)                       | 症状→检查→动作手册、延迟/抖动归因、设备与终态区分、部署限制                               |
| [doc/known_issues.md](doc/known_issues.md)                   | 当前接受的取舍/残余，含状态、证据与重开条件；已关闭项集中附录                             |
| [doc/decisions.md](doc/decisions.md)                         | 已冻结的决策与“不要再引入”的说明（含被否决的方案）                                        |

文档与源码冲突时，以源码和测试为准。

## 许可证

依据 [MIT 许可证](LICENSE) 分发。
