# Aqua 文档

Aqua 是局域网实时音频共享系统。Server 采集本机的声音（系统混音 loopback，或麦克风输入），通过 UDP 把音频发给同一局域网内的一个或多个
Client 实时播放。控制面是自有 TCP 二进制协议（当前 v1），音频面是 RTP 风格 UDP（12 字节 RTP 头 + 2 字节分片头，单 datagram
payload 上限 1400 字节，一帧可跨多个 datagram）。Windows 用 WASAPI 采集/播放，Linux 用 PipeWire 采集/播放，Android 用 AAudio 播放；各平台共用同一套
core 代码。

> **状态速览（0.5.0）**：控制/播放链路已收口（P2 控制/播放 CLOSED）；代表性 Wi-Fi 实测的
> 产品 miss 预算仍 OPEN，作为用户接受的残余保留（271 miss、约 26/min，其中采集侧 54%、
> 网络侧 46%）；P3/P4/P5 均未启动。完整口径、证据与剩余工作见 [status.md](status.md)。

本目录是正式文档的唯一归宿。它按“一个领域一份真相”组织，不按开发阶段或任务编号组织；旧文档树与设计草稿已删除，不再维护第二套文档。

## 1. 文档规则

1. **源码与测试是唯一的行为真相。** 文档与代码冲突时，以当前代码为准并修文档；不要为了
   迎合旧文档去改代码。设计意图只在能解释“为什么这样做”时保留，不能用它推翻已实现行为。
2. **一个数值只有一个权威来源。** 默认值、上限、常量集中记录在 [configuration.md](configuration.md)，
   并与定义它们的头文件一一对应；其他文档只引用，不复制第二份数值表。
3. **状态必须诚实。** `CLOSED` / `OPEN` 分开写；没测过的能力不写成“达标”；掩盖（conceal）不等于恢复丢失的音频；不把“听感接住了”写成“miss
   被修好了”。
4. **单位只有三层**：控制/媒体精确量用帧（frames，u64），策略时间常数用毫秒（ms），存储/窗口索引用槽（slots）。同一份文档内不得混用，也不得引入第四种口径。
5. **不写开发过程。** 除 [status.md](status.md) 与本文档顶部状态速览中标识产品路线图位置的
   阶段号外，不出现缺陷代号、内部任务编号、评审轮次、commit 史或“某次实验”的逐段叙述；
   需要保留的历史结论压缩进 [status.md](status.md) 与 [decisions.md](decisions.md)。
6. **不引用设计草稿目录。** 设计草稿已删除，其结论已直接写进本目录；本目录不出现对草稿路径的引用。
7. **不写私有环境信息。** 不写实验机 IP、SSH 密钥、个人目录、临时日志路径。
8. **内部链接必须可解析。** 新增/改名文档时同步更新引用；不得留下死链，也不得指向已删除的旧文档路径。

## 2. 阅读路径

按角色选择入口；每条路径都只依赖已写明的内容。

| 角色                | 建议顺序                                                                                                                                                                                   |
|---------------------|--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| 第一次使用 / 集成方 | 根 [README](../README.md) → [configuration.md](configuration.md) → [cli.md](cli.md) → [operations.md](operations.md)                                                                       |
| Core 维护者         | [architecture.md](architecture.md) → [server_audio_path.md](server_audio_path.md) / [client_playback.md](client_playback.md) → [network.md](network.md) → [diagnostics.md](diagnostics.md) |
| 排障 / 运维         | [operations.md](operations.md) → [diagnostics.md](diagnostics.md) → [known_issues.md](known_issues.md)                                                                                     |
| 音质与延迟调优      | [status.md](status.md) → [client_playback.md](client_playback.md) → [playback_tuning.md](playback_tuning.md) → [testing.md](testing.md) → [configuration.md](configuration.md)             |
| 平台 / 打包         | [android.md](android.md) → [devices_and_switching.md](devices_and_switching.md) → [build_and_release.md](build_and_release.md)                                                             |
| 了解“为什么这样定”  | [decisions.md](decisions.md) → [known_issues.md](known_issues.md)                                                                                                                          |

## 3. 文档索引

本索引列出维护中的文档。

| 文档                                                 | 内容                                                                                      | 状态   |
|------------------------------------------------------|-------------------------------------------------------------------------------------------|--------|
| [linux.md](linux.md)                                 | PipeWire 使用、构建与发布兼容性                                                             | 已就位 |
| [README.md](README.md)                               | 本索引：文档规则、阅读路径、源码映射、术语约定                                            | 已就位 |
| [status.md](status.md)                               | 产品状态、阶段表、测试基线、P2 双结论、残余与开放工作                                     | 已就位 |
| [architecture.md](architecture.md)                   | 平面/分层、端到端数据流、线程与 strand、所有权/生命周期、背压、错误模型、关键不变量       | 已就位 |
| [server_audio_path.md](server_audio_path.md)         | 采集后端 → 时间线 → 块环 → 每流切分/编码 → 队列 → pacing/分片/扇出，含 SRC 与 codec 约束  | 已就位 |
| [client_playback.md](client_playback.md)             | 收包/重组 → PacketStore → 目标水位/估计/时钟跟踪 → 解码/掩盖/速率 → 设备；含 u16 冻结路径 | 已就位 |
| [playback_tuning.md](playback_tuning.md)             | 调参顺序、profile 梯度（容量/起步 target/stall cap/事件触发）、参数取舍与日志判读         | 已就位 |
| [network.md](network.md)                             | 控制面 v1、UDP wire/分片/marker、会话、存活、地址族、安全边界                             | 已就位 |
| [devices_and_switching.md](devices_and_switching.md) | 设备模型、路由轴、切换事务、重试/结算预算、轮询、WASAPI/AAudio 契约                       | 已就位 |
| [diagnostics.md](diagnostics.md)                     | 快照分组/字段、渲染键、决策输入、日志点位与调试宏                                         | 已就位 |
| [configuration.md](configuration.md)                 | 全部默认值/上限及其定义位置、codec/ptime 矩阵、CLI 参数、C API 默认值、协议固定值         | 已就位 |
| [cli.md](cli.md)                                     | CLI 架构、解析契约、主循环、诊断/控制节奏、退出码与帮助语义                               | 已就位 |
| [build_and_release.md](build_and_release.md)         | 依赖、preset、target、版本来源、Android 构建、发布检查                                    | 已就位 |
| [testing.md](testing.md)                             | 测试分层、契约测试、确定性仿真 harness、端到端与损伤代理用法                              | 已就位 |
| [operations.md](operations.md)                       | 症状→检查→动作手册、延迟/抖动归因、设备与终态区分、部署限制                               | 已就位 |
| [known_issues.md](known_issues.md)                   | 当前接受的取舍/残余，含状态、证据与重开条件；已关闭项集中附录                             | 已就位 |
| [decisions.md](decisions.md)                         | 已冻结的决策与“不要再引入”的说明（含被否决的方案）                                        | 已就位 |
| [android.md](android.md)                             | Android 当前状态与缺口、AAudio 后端、C API/JNI 边界                                       | 已就位 |

## 4. 源码 → 文档映射

行只指向当前仓库中真实存在的入口； **行为以这些文件为准**，文档是它们的解释。路径相对于仓库根。

| 领域                        | 文档                                   | 权威源码入口                                                                                                                                                                                                                                                                                                                                                                                                                                      |
|-----------------------------|----------------------------------------|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| 运行时总装（server/client） | architecture.md、status.md             | `aqua_core/include/aqua/runtime/`（`server_runtime.h`、`client_runtime.h`、`audio_network_dispatcher.h`、`runtime_state.h`、`packet_geometry.h`）、`aqua_core/src/runtime/`；runtime 配置在 `aqua/config/runtime_config.h`                                                                                                                                                                                                                        |
| 服务端采集与发送            | server_audio_path.md                   | `aqua_core/src/runtime/server_runtime.cpp`、`aqua_core/src/runtime/server_runtime_capture.cpp`、`aqua_core/src/runtime/server_runtime_switching.cpp`、`aqua_core/src/runtime/server_runtime_reap.cpp`、`aqua_core/src/runtime/server_runtime_diagnostics.cpp`、`aqua_core/src/runtime/audio_network_dispatcher.cpp`、`aqua_core/include/aqua/audio/capture/`、`aqua_core/include/aqua/audio/buffer/`、`aqua_core/src/audio/codec/media_codec.cpp` |
| 客户端播放与自适应          | client_playback.md、playback_tuning.md | `aqua_core/include/aqua/audio/playback/`、`aqua_core/src/audio/playback/`、`aqua_core/include/aqua/audio/format/`、`aqua_core/include/aqua/audio/playback/playout/packet_store.h`、`aqua_core/src/audio/playback/playout/packet_store.cpp`                                                                                                                                                                                                        |
| 控制面与 UDP 数据面         | network.md                             | `aqua_core/include/aqua/net/control/`、`aqua_core/src/net/control/`、`aqua_core/include/aqua/net/udp/`、`aqua_core/src/net/udp/`、`aqua_core/include/aqua/session/`                                                                                                                                                                                                                                                                               |
| 设备与切换                  | devices_and_switching.md               | `aqua_core/include/aqua/audio/devices/`、`aqua_core/src/audio/devices/`、`aqua_core/src/audio/capture/capture_manager.cpp`、`aqua_core/src/audio/playback/playback_manager.cpp`、各平台后端目录                                                                                                                                                                                                                                                   |
| 诊断                        | diagnostics.md                         | `aqua_core/include/aqua/diagnostics/`、`aqua_core/src/diagnostics/`、`aqua_core/include/aqua/logger/`                                                                                                                                                                                                                                                                                                                                             |
| 配置                        | configuration.md                       | `../aqua_core/include/aqua/config/runtime_config.h`、`../aqua_core/include/aqua/config/network_config.h`、`../aqua_core/include/aqua/config/control_config.h`、`../aqua_core/include/aqua/config/playout_config.h`、`aqua_core/include/aqua/audio/playback/playout/playout_policy.h`、`aqua_app/cli/cli_parser/`                                                                                                                                  |
| CLI                         | cli.md                                 | `aqua_app/cli/`（`client_main.cpp`、`server_main.cpp`、`cli_parser/`）                                                                                                                                                                                                                                                                                                                                                                            |
| 构建与发布                  | build_and_release.md                   | `CMakeLists.txt`、`CMakePresets.json`、`vcpkg.json`、`aqua_core/CMakeLists.txt`、`aqua_app/aqua_android/build_android.ps1` / `build_android.sh`、`.github/workflows/`                                                                                                                                                                                                                                                                                                  |
| 测试                        | testing.md                             | `aqua_core/tests/`、`aqua_app/tests/`、`aqua_app/tools/udp_impair/`、`aqua_core/tests/audio/playout/playout_sim_harness.h`                                                                                                                                                                                                                                                                                                                        |
| 运维/排障                   | operations.md                          | 上述运行时代码 + 诊断代码；不引入第二套实现                                                                                                                                                                                                                                                                                                                                                                                                       |
| 已知问题/决策               | known_issues.md、decisions.md          | 每条结论必须能回指到现有代码/配置或测试                                                                                                                                                                                                                                                                                                                                                                                                           |
| Android / C API             | android.md                             | `aqua_app/aqua_android/`、`aqua_core/include/aqua/c_api/`、`aqua_core/src/c_api/`                                                                                                                                                                                                                                                                                                                                                                 |

## 5. 术语与状态词

| 词              | 含义                                                                                    |
|-----------------|-----------------------------------------------------------------------------------------|
| 会话（session） | 一次 Connect 到 Disconnect 之间的生命周期；格式与块环在会话内固定，流表按客户端协商增删 |
| 流（stream）    | 一套 codec 配置 + 一个编码器 + 一个 SSRC + 一套序号；多个客户端可订阅同一条流           |
| 帧（frame）     | 一个采样点 × 全部声道；媒体时间的原子单位                                               |
| 槽（slot）      | PacketStore 的存储索引与持时窗口单位；一槽 = 一个包的帧数（F 帧）                       |
| 目标水位 T      | 播放端在开播/稳态时维持的缓冲深度（帧/毫秒/槽三种视图，同一量）                         |
| miss            | 播放窗口在应出声的位置没有可用音频、必须掩盖或静音的计数（按槽计）                      |
| conceal         | 用 PLC/填充顶替缺失音频；**不是**把丢失的样本恢复回来                                   |
| 源断档          | 采集侧没有内容（静音/停采/切歌缺口），以媒体时钟跳变 + 零负载 marker 表达               |
| 网络晚到/丢失   | 包在途中丢失或超过播放窗口才到；只能被掩盖，不可恢复                                    |
| CLOSED          | 该阶段声明的验收项全部有证据通过                                                        |
| OPEN            | 仍有未达成的验收项；写明是“未测”“未达标”还是“用户接受的残余”                            |
| 未启动          | 设计/实现/验收都还没开始，不得写成“待优化”“进行中”                                      |

## 6. 与根文档的关系

- 根 [README.md](../README.md) / [README_zh.md](../README_zh.md)：面向使用者的薄落地页，只保留
  产品定位、平台矩阵、快速开始和一张指向本目录的导航；不复制默认值与架构细节。
- 根 [AGENT.md](../AGENT.md)：面向维护者与自动化 Agent 的工作契约（RT 规则、提交规则、不变量）；它指向本目录取细节，不再自带一套架构描述。
- 根构建指南：已删除，其独有内容已并入 [build_and_release.md](build_and_release.md)；构建与发布只保留这一份说明。
- 旧文档树与设计草稿：已整体删除，内容已按本索引并入；不要在两处同时改同一事实。

## 7. 收口与维护

迁移已完成，当前只有这一套正式文档：

1. 本目录 18 份文档全部“已就位”，内部链接全部可解析。
2. 旧文档树、根构建指南与设计草稿已删除；正式文档与根文档不再引用这些路径。
3. 根 [README.md](../README.md) / [README_zh.md](../README_zh.md) / [AGENT.md](../AGENT.md)
   已收薄为入口页，细节统一指向本目录。
4. 历史结论只保留在 [status.md](status.md) 与 [decisions.md](decisions.md)，不保留阶段日记。
