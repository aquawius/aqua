# Aqua 测试

本文说明当前测试矩阵、怎么运行、每个测试目标在证明什么，以及哪些东西 **没有**被自动化覆盖。测试代码本身是权威：用例名、断言与
fixture 以 `aqua_core/tests/`、`aqua_app/tests/`、
`aqua_app/tools/udp_impair/tests/` 为准；本文只解释结构与口径。

当前基线（Windows x64，Debug 与 Release 都开 `AQUA_BUILD_C_API`）：

| 项       | 值                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           |
|----------|--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| 用例数   | **Debug 1321 / Release 1303（未复跑）**                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| 结果     | Debug 全绿、0 失败；**0 disabled**（没有 `DISABLED_` 用例）；Release 本轮未复跑                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| 运行方式 | 串行运行与 `-j4` 并行运行均通过                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |
| 并发回归 | Keepalive/ACK/PacketStore/CaptureManager 等 9 个定向用例在 Debug/Release 各 `--repeat until-fail:10` 通过；Connect/reaper 两条竞态用例各重复 20 次、UDP 停止生命周期新增用例重复 5 次、热路径与 NetworkFrame 定向用例各重复 3 轮通过；CLI SignalGuard 子进程用例 Debug 20 轮、Release 10 轮通过                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |
| 测试隔离 | `ClientSettingsPersistenceTest` / `ServerSettingsPersistenceTest` 通过 CTest `RESOURCE_LOCK` 串行访问固定回归目录，避免 `-j4` 下 `remove_all` 与原子写竞态                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   |
| 记录时点 | 生命周期与工具边界加固（+36 = 1258；冷启动 marker、重预缓冲 target、Keepalive 外部停止与 JNI 数值边界 +4 = 1262）；clean-refactor 新增 RTP counter、WASAPI 生命周期、GUI appendf、UI 字符串与 Core include 边界契约（+10 = 1272）；CR-7 Playout 拆分新增 trace golden 与 marker 丢失后 HoldTimeout 回归（+2 = 1274）；CR-9 共享 SignalGuard 新增首次/第二次信号子进程回归（+2 = 1276）；CR-10 GUI 外观公共件新增默认值/归一化、序列化、主题度量、headless 控件与两端 round-trip（+7 = 1283）；CR-11 Runtime 公共 TEST ONLY 访问器迁移并新增编译期公共 API 契约（+1 = 1284）；CR-12 模块头目标 DAG、include boundary 契约强化与旧诊断头转发兼容回归（+1 = 1285）；CR-13 服务端直接切换成功/Fatal 与双族 UDP 健康 degraded/recovered 回归（+3 = 1288），2026-11-30；SDL 日志桥（SDL_Log → 调试器输出字符串 + aqua logger 早环/drain）新增早环顺序与级别映射回归（+1 = 1289）；日志面板行级选择状态机与复制格式契约（+6 = 1295）；i18n 预处理：导航/状态层扫剿入目录 + UI 字符串棘轮契约（+1 = 1296），2026-12-01；收口后审查修复批：退化几何 hold 钉界 + clean-disconnect 回归 + observe_bl 门控（+3 = 1302）、GUI 日志级别夹制纯函数（+1 = 1303），2026-12-02；连接空闲看门狗、GUI 重连策略与过期会话字段完整性回归（+18 = 1321），2026-12-13（**仅 Debug 实测**，Release 未复跑） |
| 历史基线 | 整理收尾 964；加入仅测试用的稳定性实验（8 个仿真用例）后 972；stall 事件触发评估生产测试 +9（8 个事件评估语义 + 1 个 CLI 契约）后 981；stall cap 120ms 仿真实验 +6 = 987；评估门回归 +3 = 990；手工 floor target +8 = 998；u16 floor 冻结回归 +1 = 999；server CLI/codec 能力扩展 +11 = 1010；默认流可表达性/协商回退修复 +11 = 1021；P0 毫秒→微秒共享换算 +4、slots NaN/Inf 守卫 +2、Core playout finite 校验 +4、服务端能力共享换算 +1、CLI 取整/非有限契约 +2 = 1034；ms-unit 清理 P2 +4 = 1038；ms-unit 清理 P3 +7 = 1045；ms-unit 清理 P4（固定 target 毫秒权威口径）+17 = 1062；C API 旧代际（`create_ex` / present 位图 / 毫秒映射）+7 = 1069；Android JNI 旧毫秒负载映射 +4 = 1073；PCM 掩盖质量基线（P0）+6 = 1079；时间域 PCM 掩盖（P1）+4 = 1083；PCM 历史环按采样率换算（40ms）+3 = 1086；PCM 模板收口 +1 = 1087；PCM 亚槽洞模板顺序修复 +4 = 1091；Android/C API 旧代际用例 19→11 = 1083；音频默认值来源测试 +1 = 1084；focused audit fixes +2 = 1086；audit hardening（块环 2、漂移阶跃 1、控制面 2）+5 = 1091；min-envelope/±300ppm 速率权限表征 +5 = 1096；源时间线跳变回归 +1 = 1097。均仅作历史记录，**不是当前契约**                      |

1321 是 Windows/当前选项下 **Debug** 的基线，不是跨平台常量：Linux/macOS 没有 WASAPI 测试（Linux 另有
`aqua_pipewire_tests`，依赖真实 PipeWire 会话，无会话时 `GTEST_SKIP`），C API 默认关闭时也没有 `aqua_capi_test`
；Android 完全没有 ctest 入口。设备相关用例在机器没有默认 WASAPI 端点时会 `GTEST_SKIP`（跳过不是 disabled，也不是失败）。纯文档变更不要求重跑
ctest；代码/测试/CMake 变更必须重跑并更新本表。

## 1. 运行方式

标准入口是 CMake preset：

```powershell
cmake --preset windows-x64-debug
cmake --build --preset windows-x64-debug --parallel
ctest --preset windows-x64-debug
```

Release 把 `debug` 换成 `release`。常用变体：

```powershell
# 全量并行（基线同时要求串行与 4 路并行通过）
ctest --preset windows-x64-debug -j4

# 按套件/用例名过滤（正则）
ctest --preset windows-x64-debug -R PlayoutStopgapTest --output-on-failure

# 只重跑上一轮失败项
ctest --preset windows-x64-debug --rerun-failed --output-on-failure

# 不用 test preset 时显式给目录与配置
ctest --test-dir cmake_build/windows-x64-debug -C Debug --output-on-failure
```

要点：

- 用例在 **build 时**由 `gtest_discover_tests()` 注册到 CTest；新增/改名测试后必须重新 configure + build，`ctest -N`
  才会看到变化。
- `ctest --preset` 已带 configuration；用 `--test-dir` 的写法要自己加 `-C`/`--build-config`。
- 所有 GoogleTest 用例经 `aqua_discover_tests()` 设单用例 180s 超时；阻塞型测试自身仍必须用 RAII 释放等待条件，超时只是兜底。
- 过滤是 CTest 正则；按 gtest 名字精确跑时用 `-R '^Suite\.Case$'` 更稳。
- 想直接跑可执行文件时，Windows Debug/Release preset 的测试 exe 在 `<build>/bin/`
  （例如 `cmake_build/windows-x64-debug/bin/aqua_playout_tests.exe`）；其他构建的路径由生成器决定。
  直接跑时可加
  `--gtest_filter='Suite.Case'`；`--gtest_list_tests` 列出用例。
- **Android 没有 test preset，也不构建测试**：两个 Android preset 都设置
  `AQUA_BUILD_TEST=OFF`、`AQUA_BUILD_APPS=OFF`，只构建 `aqua_capi`。
- 若把 `AQUA_BUILD_SERVER_CORE` 或 `AQUA_BUILD_CLIENT_CORE` 关掉，`AQUA_BUILD_TEST=ON`
  只会 configure 成“跳过测试”并打 warning；这不是测试通过。

## 2. 测试分层

分层按“测试宿主与要证明的契约”划分，不按文件名/开发阶段划分：

| 层              | 主要目标                                                                                                                                                                                                | 证明什么                                                                                                            | 边界                              |
|-----------------|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|---------------------------------------------------------------------------------------------------------------------|-----------------------------------|
| 单元/领域       | `aqua_tests`、`aqua_diagnostics_tests`、`aqua_audio_tests` 的领域部分、`aqua_net_tests` 的协议/地址/帧部分                                                                                              | 纯函数/对象契约：格式校验、字节/帧对齐、队列语义、snapshot 渲染、线格式编解码                                       | 不碰真实 socket/设备              |
| 组件/进程内集成 | `aqua_net_tests` 的 loopback、`aqua_runtime_tests`、`aqua_playout_tests`、`aqua_playback_manager_tests`、`aqua_capture_manager_tests`、`aqua_capture_timeline_tests`、`aqua_audio_tests` 的设备管理部分 | 真实组件在环回/受控时间下的组合：UDP 环回、控制面握手、PacketStore + controller、设备事务、时间线                   | 仍在单进程、合成/环回环境         |
| 契约/冻结       | `aqua_playout_tests` 中的冻结与回归、`aqua_cli_contract_tests`、`aqua_capi_test`                                                                                                                        | 不允许被重构改变的边界：u16 冻结路径、CLI↔Core 校验一致性、C API v1 单一 config 与 5 组快照契约、JNI 编译期字段条数 | 不证明平台运行期行为              |
| 确定性仿真      | `aqua_playout_tests` 中的 sim/golden/acceptance 用例                                                                                                                                                    | 闭环控制轨迹、到达噪声口径、乱序回填与丢失分账、阶跃/回落/突发/乱序的可重复轨迹                                     | 模型是虚拟时钟/合成网络，不是实网 |
| 平台后端        | `aqua_wasapi_*_tests`（仅 Windows）                                                                                                                                                                     | WASAPI COM/事件/缓冲/格式/MMCSS 与真实回调生命周期                                                                  | 依赖真实端点；无设备时 SKIP       |
| 工具            | `aqua_udp_impair_test`                                                                                                                                                                                  | 损伤引擎、控制行协议、relay 集成                                                                                    | 只测工具，不进产品路径            |
| 端到端          | **无自动化 ctest**                                                                                                                                                                                      | 真实二进制、真实设备、真实链路                                                                                      | 只能按 §8 手工复跑                |

不要从“某层绿了”推断另一层也覆盖：例如 `aqua_capi_test` 通过不代表 Android JNI 运行时正确；仿真轨迹通过不代表实网无线链路达标。

## 3. 测试目标清单

| 目标                               | 主要内容                                                                                                                                                                                                                                                                                                                                                  | 平台/条件                                   |
|------------------------------------|-----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|---------------------------------------------|
| `aqua_tests`                       | logger                                                                                                                                                                                                                                                                                                                                                    | 全平台                                      |
| `aqua_diagnostics_tests`           | SnapshotLine / FieldBlock / SnapshotView / LeadTrend / LatencyLedger                                                                                                                                                                                                                                                                                      | 全平台                                      |
| `aqua_net_tests`                   | 地址/族、UDP loopback/edge/dual-stack/fragment、网络帧与重组、控制协议与 loopback server/client、stream table、stop 排空已过门 receive handler                                                                                                                                                                                                            | 全平台                                      |
| `aqua_runtime_tests`               | ServerRuntime / ClientRuntime 配置与诊断、AudioNetworkDispatcher 加权编码均值、packet geometry、runtime 状态机、timeline jump、PushGate/resync、控制面死亡与设备切换不重置时间轴、固定毫秒 target 的连接期解析/无评估回归、receive tap 停止排空、Runtime 公共 TEST ONLY API 编译期契约、直接 capture restart 成功/Fatal、双族 UDP 健康 degraded/recovered、Opus 会话原生非 s16/f32 采集的位深归一化、RT 零分配守卫（`on_capture_block` 与 `StorePlaybackStage::pull`，测量期间临时关闭默认 logger） | 全平台；链接 server + client 两个 core |
| `aqua_session_tests`               | SessionManager 状态机/收割/endpoint 漫游、StreamProfile 合法性                                                                                                                                                                                                                                                                                            | 全平台；链接 `aqua_core_base`               |
| `aqua_audio_tests`                 | AudioFormat、EncodedFrameQueue、packet sizing、MediaCodec、SRC、PcmFormatConverter 位深归一化、AudioBlockRing、路由策略、设备集合轮询、播放格式映射                                                                                                                                                                                                      | 全平台                                      |
| `aqua_playout_tests`               | PacketStore/StoreStage、PlayoutController、目标策略、重锚/停止、长洞跳转缺槽计数、PCM 填充与 PLC、解码、速率执行（全部 PCM 编码）、估计器、源时钟、u16 冻结、ptime/headroom、仿真 harness/golden/acceptance                                                                                                                                             | 全平台；链接 `aqua_client_core`             |
| `aqua_playback_manager_tests`      | PlaybackManager 切换事务、settle 预算、设备丢失/跟随预算、provenance 过滤                                                                                                                                                                                                                                                                                 | mock 后端，无真实设备                       |
| `aqua_capture_timeline_tests`      | CaptureTimeline 的墙钟/媒体帧对账、跳变、stop                                                                                                                                                                                                                                                                                                             | 全平台                                      |
| `aqua_capture_manager_tests`       | CaptureManager 切换事务、候选链、重试预算、generation 过滤                                                                                                                                                                                                                                                                                                | mock 后端，无真实设备                       |
| `aqua_wasapi_device_manager_tests` | WASAPI 设备枚举/默认设备/格式解析                                                                                                                                                                                                                                                                                                                         | 仅 Windows；无设备时 SKIP                   |
| `aqua_wasapi_capture_tests`        | WASAPI 采集 loopback/input、格式/生命周期                                                                                                                                                                                                                                                                                                                 | 仅 Windows；无设备时 SKIP                   |
| `aqua_wasapi_playback_tests`       | WASAPI 回放、引擎周期、端点水位、MMCSS、stop/start                                                                                                                                                                                                                                                                                                        | 仅 Windows；无设备时 SKIP                   |
| `aqua_pipewire_tests`              | PipeWire SPA 格式/延迟映射、多个 `EnumFormat` 独立能力组合与 Choice 解析、设备默认格式严格采集与不支持格式拒绝、播放绑定解析端点、钉住缺失目标快速失败、采集/播放 start/stop 回调栅栏                                                                                                                                 | 仅 Linux；无 PipeWire 会话时 SKIP            |
| `aqua_capi_header_c`               | 用 C11 编译并链接公共 C API 头，验证纯 C 调用方可访问版本、hash 与 ABI 查询                                                                                                                                                                                                                                                                               | `AQUA_BUILD_C_API=ON`（Windows 两配置）     |
| `aqua_capi_test`                   | C API 版本/枚举名、单一 config 的校验与字段装配、JNI 数值负载（长度/整数/范围/设备 id）与有界浮点转整数、生命周期与 last_error、5 组快照 field_count、null handle 防护                                                                                                                                                                                    | `AQUA_BUILD_C_API=ON`（Windows 两配置）     |
| `aqua_cli_contract_tests`          | CLI 解析器与 Core 的契约：端点校验、客户端/服务端选项                                                                                                                                                                                                                                                                                                     | `AQUA_BUILD_APPS=ON`                        |
| `aqua_cli_signal_tests`            | 子进程真实信号：首次优雅停止、第二次强制退出、退出码与超时回收                                                                                                                                                                                                                                                                                            | `AQUA_BUILD_APPS=ON`                        |
| `aqua_gui_appearance_tests`        | 外观默认值/归一化、稳定键序列化、主题密度圆角度量、headless ImGui 控件                                                                                                                                                                                                                                                                                    | `AQUA_BUILD_APPS=ON` 且 `AQUA_BUILD_GUI=ON` |
| `aqua_gui_settings_tests`          | GUI 设置目录自动创建、Unicode 环境根/文件读写、原子替换、替换失败保留旧文件与清理临时文件、内容未变时周期保存 no-op、主表单与外观 round-trip、设备枚举异常边界、capture 参数组覆盖、包长序列化往返、终态错误归因                                                                                                                                          | `AQUA_BUILD_APPS=ON` 且 `AQUA_BUILD_GUI=ON` |
| `aqua_playout_preset_contract`     | 比较桌面 C++ 与 Android Kotlin 的 10 档播放预设全部参数、两端 Opus 码率菜单，以及 C++/Kotlin JNI 负载索引与赋值，防止跨语言静默漂移                                                                                                                                                                                                                       | `AQUA_BUILD_APPS=ON`                        |
| `aqua_internal_version_contract`   | 锁定 TCP/C API/诊断/GUI/Android 内部 schema 均为 v1，并拒绝退休 TCP 媒体、旧播放配置字段与设置迁移残留                                                                                                                                                                                                                                                    | `AQUA_BUILD_APPS=ON`                        |
| `aqua_ui_strings_contract`         | 去注释后 CJK 字面量仅允许存在于 ui_strings 目录与棘轮白名单（只准减少），防 UI 硬编码文案回归；白名单/基线见脚本头                                                                                                                                                                                                                                        | `AQUA_BUILD_APPS=ON`                        |
| `aqua_include_boundary_contract`   | 禁止 audio/net/session 反向依赖 runtime/C API，禁止 runtime 依赖 C API；脚本化 include 边界门禁。**覆盖全部 core 源文件**：模块表未登记的目录/头文件直接失败（不再静默跳过），第三方与平台头不参与判定                                                                                                                                                                         | 全平台                                      |
| `aqua_udp_impair_test`             | 损伤引擎确定性、控制命令解析、relay 集成                                                                                                                                                                                                                                                                                                                  | host-only；需 `AQUA_BUILD_APPS=ON`          |

GTest 目标经 `gtest_discover_tests` 注册，CMake 契约脚本经 `add_test` 注册。目标之间各自独立进程；除 logger tee
回归用的临时文件与显式 loopback socket 外，不依赖跨目标共享状态。

## 4. 关键契约

### 4.1 播放窗口、目标与掩盖

`aqua_playout_tests` 用真实 `PlayoutController` / `StorePlaybackStage` 锁住这些行为：

- **目标上界**：u64 的 `T_max = capacity − headroom`（headroom 是 20ms 时间量，折槽随 ptime 变），目标不得贴到窗口边缘；u16
  冻结分支保持旧的 `cap−2`。
- **loss 不驱动上涨**：`loss_events` 不抬 T；快攻只由 `desired` 的 gap 驱动，且受速率/上界约束。
- **前向重锚**：只在“前沿为空且到达头不可达”时触发，落点用到达头而非被冻结的 H，重锚后按当前动态 T 重新 prefill；高水位判据只认
  `bl_ewma` + 2 拍，不被单次突发误触发。
- **headroom 与 ptime 解耦**：`PlayoutHeadroomPtimeTest` 对 2ms/5ms/10ms 等 ptime 参数化，验证 20ms 前向余量与 `T_max` 不随
  ptime 改变语义；u16 冻结用例逐位锁定 `cap−2`。
- **手工 floor target 仅 u64**：u64 用例锁定 clean 保持、起步/prefill/reset 抬升、 drift/FF 隔离与 floor=0 基线；
  `U16FloorTargetIsIgnoredAndBitIdenticalToZeroFloor`
  锁定 floor=20ms 与 floor=0 的 u16 起步/评估/开播/reset 轨迹逐位相同。
- **PCM 时间域掩盖（P0/P1）**：`PlayoutPcmConcealQualityTest` 用立体声、持续和弦/整数 kHz 分音（1ms RMS 恒定）锁定五项指标：1/ptime
  及其谐波的 1ms RMS 包络调制（≤ -10dB）、首填电平（±3dB）、连续掩盖按时间包络而非 g^N、恢复点阶跃、以及 2/5/10ms
  同一媒体时间缺口的掩盖输出逐样本一致（P1 后收紧到 1e-6，实际为 0）。
  `PcmCapIsExactFramesNotABoolean` 锁定 `pcm_fill_ms` 的真实帧 cap（15ms→720 帧）与槽尾静音记账；
  `PcmCapFramePolicyRoundsToNearestFrame` 锁定毫秒→帧只有
  `std::llround` 一条策略（44.1k/15ms = 661.5 → 662、96k/15ms = 1440），以及 0/负/非有限/不足半帧仍是 0（关闭）。
  `ConcealStateIsFrameBasedAndPtimeInvariant` 锁定 `concealed_frames` 取代按槽计数；
  `SubSlotHoleUsesTheSamePcmConcealer` 用确定性噪声锁定亚槽洞的模板起点必须是 **洞前**最近 10ms（相关 >0.99），而不是提前
  push 未来包后的平移位置（相关 <0.3），并在 P==m 处锁定 episode 归零与真实样本逐位输出。
  `SubSlotHoleAt10And20msUsesPreHoleTemplateAndFreshEpisodes` 在 48k/10ms 与 20ms 复现实测几何（真实音频到 4800、未来包
  m=5040、5ms 洞）：洞填充与洞前模板起点 4320 的相关 >0.99、与未来起点 5040 的相关 <0.2；真实包到达后 episode 归零，紧随其后的槽级
  Missing 只计新 episode（10ms→480 帧 / 20ms→960 帧），不继承洞的 5ms。
  `StartOfStreamHistoryAndOverCapAccounting` 锁定开播历史 <10ms 时用已有真实历史作模板（相关 >0.99），以及 `pcm_fill_ms`
  cap 之后的 over-cap 样本数必须为 0。
  `HistoryWindowIs40msAtEverySampleRate` 锁定历史窗口 = 40ms@采样率（48k/96k/192k 分别为 1920/3840/7680 帧，不是固定
  2048）；`HistoryAt96kIs40msOfRealSamples` 把 **历史窗口（40ms）与重播模板（最近 10ms，48k=480、96k=960）分开断言**：用确定性
  噪声源从输出相关峰证明 48k/96k 缺口首填读的是最近 10ms（相关 >0.99），而不是 40ms 历史最老段或旧 2048 帧截断（相关 <0.3）。
  `P1OutputAt48kIsBitIdenticalGolden`
  在历史环容量改造时锁定 48k 逐位不变；模板改成最近 10ms 是有意语义变更，48k golden 随之重录（1ms 整数分音夹具对 10/40ms
  平移同相，窗口选择由上面的噪声相关用例证明，两者互补）。
  `GlobalSwitchGatesPcmRendererAndOpusPlc` 锁定 `--disable-concealment` 同时跳过 PCM 渲染器与 Opus `decode_plc`，且两路不叠加。
  `--disable-splice` 的硬接缝由
  `SpliceDisabledLeavesTheHardConcealSeam` 按精确公式锁定（hard 是未淡化的模板首样本；soft 首样本 = tail· (1−1/fade)
  +hard[0]/fade，fade 之后两者逐位相同）。
  `RecoveryRampsIn` 按公式逐帧锁定槽级恢复 crossfade；亚槽洞恢复由
  `SubSlotHoleRecoverySplicesFromTheHoleTailOnly` 锁定：槽级 Fill 后紧跟亚槽洞时，唯一一次 crossfade 必须从
  **洞的实际末样本**出发，不能叠加 Fill 槽尾淡入。
  `StereoConcealKeepsPerChannelContentAndSharedGain` 锁定 L≠R 内容在掩盖中仍按各自声道输出、每帧
  `outL/srcL == outR/srcR`（同一标量增益）且 `outL/outR` 比例保持，不做 mono downmix 或左右交换。
- **固定毫秒 target**：CLI 契约锁定默认 0、2.5/5/10/20/40/80 原样保留、负值/非有限值/
  `>= T_max` 拒绝、旧布尔拼写按未知选项失败、与 floor 互斥；Core 校验覆盖解析期与会话精确几何两套 `T_max`；controller 用例锁定
  `policy.fixed_initial_target_slots` 的起步/prefill/reset 播种与 `capacity−1` 结构钳制；`aqua_runtime_tests` 的真实
  ClientRuntime 用例锁定连接期解析（`init_target_ms`/`target_ms` = 固定值）、
  `target_generation`/`target_changes`/`event_eval_count` 恒 0（自适应评估从未运行）、低于几何地板不拒绝/不抬升、强制槽钩子
  inert。
- **forced-T 测试钩子**：`--test-force-target-slots` 把 T 钉到“旧窗口几何”的
  `capacity−2`，只改设定值，不动播放头/窗口/掩盖；用于确定性地复现前向重锚几何。
- **stall 事件触发评估**：`stall_peak_ms > 30ms` 且 `now_ns` 严格晚于上次事件评估、距离 ≥1s 时提前走一次常规评估；相等时间戳的重复
  push 合并为同一拍，时钟回退按 reset 语义到期。与 5s 周期评估同拍合并、不重排网格；阈值 0 或间隔 0 关闭；u16 冻结路径事件计数恒
  0、轨迹与关闭时逐拍一致。25ms/eval 涨帽、clean 门控、reserve、high_water 由既有用例继续锁定。
- **掩盖上限**：PCM 填充与 Opus PLC 都按毫秒封顶，超限静音；缺失/迟到/重锚是不同路径。
- **速率执行**：u64 ±300ppm 权限、u16 ±1% 纯 P、身份路径、欠载恢复与漂移下包络分别有回归。

### 4.2 resync 与 PushGate

`aqua_runtime_tests` 的 PushGate/Resync 用例覆盖：

- 原子门语义：`Running` 放行，`Quiescing`/`Quiesced` 拦截；
- 完整编排：`begin → WaitDrain → drain 确认 → Execute → finish`，以及超时/stop 分支还原
  `Running`，不出现“半活”状态；
- 真实 recv strand 上的 drain 排序：drain 确认排在在途 push handler 之后，先发的包全部落 store；门在 resync 期间拦截瞬态包；
- 迟到 drain 的 CAS：超时/stop 后是 no-op，不会把新一轮 gate 住。

生产会话内没有 resync 触发器（格式/SSRC 在会话内不变），这条路径由合成回归保证；不要把它写成生产常态。

### 4.3 CLI 与 Core 的端点契约

`aqua_cli_contract_tests` 只测参数解析层，不碰设备/socket。核心不是“能解析”，而是 **CLI 拒绝 ⟺
`runtime::validate_client_endpoint` 拒绝**：客户端 parser 直接调用 Core 的同一份校验函数，两个方向都会红（parser
更严/更松都不行）。覆盖 v4-mapped、通配地址、端口 0、非字面量、无 zone 的 link-local、合法字面量落配置、缺 `--server-ip` 的独立消息。

### 4.4 C API / JNI 位置契约

`aqua_capi_test` 在 host 上验证：

- 版本 / ABI 版本与枚举名镜像；
- 单一 config：`struct_size` 不匹配、`server_ip` 为空、`request_codec` 越界被拒绝；每个字段都落到 `ClientRuntimeConfig`（含
  codec/ptime/Opus 码率偏好、floor、 event eval、三个播放开关、初始设备）；
- JNI 数值负载：长度、整数精度、区间、布尔位、设备 id 编码；未给设备 = 跟随系统；时间/比值/drift 的浮点转整数统一拒绝 NaN、Inf
  与 int64 越界；
- 数值的 finite/range 与 fixed+floor 互斥由 Core 的
  `validate_client_playout_config` 拒绝（C API 不复制规则）；capacity=0 的 create 成功 + start 失败 + last_error
  非空，验证了这条分工；
- Created → FailedStart → Stopped 生命周期、失败启动不可重试、重复 create/destroy；
- 五组快照的 `field_count` 契约与 null handle 防护。

**它不验证 JNI 函数体**：JNI 各分组的写入条数由 `aqua_jni.cpp` 的 `static_assert`
在 **Android 编译期**锁定（条数与 C 头常量一致）；配置负载的装配抽到 host 可编译的
`aqua_capi_jni_config.h`，由本测试覆盖。字段数变化时仍要同时改 C 头、capi 搬运、 JNI 写入与 Kotlin
解码（见 [diagnostics.md](diagnostics.md) §7）。

### 4.5 网络边界与 UDP TxLane

`aqua_net_tests` 覆盖 malformed datagram、错误类型、payload 尺寸、错误 session、异常 sender、 heartbeat
建连/刷新/超时、断连幂等、双族绑定/族粘性、分片重组与 loopback 全链路。

`udp_edge_cases_test.cpp` 的溢出/隔离用例使用一个 **测试专用闸门**：先向 io_context post 一个阻塞在 `std::promise` 上的
handler，把 transport strand（发送泵）冻住，再让生产者把每条 TxLane 灌到容量上限，从而确定性地断言 `tx_dropped`、保留项数量与慢客户端隔离；
`release`
之后泵才排空并发送保留的 datagram。这个闸门只用于调度确定性， **不代表生产 TxLane 需要 “drain gate”**，也不是生产缺陷的证据。生产
TxLane 的无丢唤醒/空退复查由另一个用例（`SteadyStatePumpDoesNotStrandDatagrams`）覆盖：不阻塞 strand，真实生产者逐包入队并在
包间让泵空退，要求每轮全部 datagram 到达。不要把这个测试闸门复制进产品代码，也不要把 “测试里需要先冻住再放行”解读成“lane
会滞留”。

### 4.6 设备切换

`aqua_playback_manager_tests` / `aqua_capture_manager_tests` 用 mock 后端 + mock 设备管理器，不依赖真实音频设备，覆盖：

- 候选链四种结果：`Switched` / `RolledBack` / `FellBackToSystem` / `Fatal`；`Fatal` 是终态；
- 10s/3 的预算、settle 的 5s/8 + 200ms 节流、跟随预算与设备丢失预算分离；settle 耗尽先降级、两级都耗尽才 Fatal；
- 格式钉死、回调活跃期 restart 无死锁、generation 过滤旧流事件、stale 事件的可观测计数；
- poller 的空集/无信息/去抖语义。

这些测试证明管理器决策，不证明真实 WASAPI/AAudio 驱动行为；后者由平台测试或真机手动覆盖。

## 5. 确定性播放仿真 harness

位置：`aqua_core/tests/audio/playout/playout_sim_harness.h`，由 `aqua_playout_tests` 使用。它是 **TEST-ONLY**
：不参与产品构建，也不把控制律复制一份。

### 5.1 结构

```text
发送模型：包 i 的 media_sequence=i、media_frame=i×F、wire ts=ts_base+i×F，均匀 pacing 发出
网络模型：按 phase 施加 delay jitter / burst loss / reorder；按投递时间稳定排序
到达戳：delivery + arrival_noise，按投递顺序单调化（模拟 transport strand 的当前戳）
push 模拟：estimator.observe → tracker.observe/publish → controller.push(u64)
          → controller.update_target(TargetInput, arrival_ns)
播放线程：每 pull_period 调 stage.pull(...)，把 bl_ewma / rate_saturated 回喂 controller
控制线程：每 500ms 按实测到达间隔 P99 重算几何地板并 set_target_floor_ms
```

一切都跑在 **虚拟 ns 时钟**上，没有 wall clock、没有 sleep。随机源是固定种子的
`std::mt19937_64`；同一配置两次运行轨迹逐位一致。可用输入：

- `HarnessConfig`：采样率、F、声道、容量、pull 帧数、基础单向延迟、impairment seed、phase 列表；
- `ImpairmentKind::{None, DelayJitter, BurstLoss, Reorder}`；
- `arrival_noise`：默认关闭；打开后是标定过的对数正态主体 + 稀有均匀长尾（p50≈10µs、p99≈20µs、保守最大值≈298µs、尾部概率
  0.05%），用于验证“到达戳底噪不改变干净链路控制轨迹”；
- loss 记账延迟钩子：默认 0（生产时钟）；非 0 只用于模拟旧的“外部延迟记账”，不延迟播放；
- `loss_events_from_loss_gap`：默认 false 保持旧参考 golden 逐位不变；true 是生产接线（
  `TargetInput.loss_events = loss_gap_events`，回填感知）。生产配置 = true + delay 0。

### 5.2 它锁住什么

| 用例组                                                      | 断言                                                                                                                                            |
|-------------------------------------------------------------|-------------------------------------------------------------------------------------------------------------------------------------------------|
| `PlayoutSimHarness.*`                                       | 干净链路收敛到地板且无掩盖；虚拟时钟/全窗口语义；同一配置多次运行逐位一致；到达噪声分布标定、固定种子、开关确定性；干净链路控制轨迹不受噪声影响 |
| `PlayoutSimControlGolden.*`                                 | 阶跃快爬 10s 内收敛；快攻逐帧节奏；lead/bl 跟随；噪声不改变快爬；干净回落 30s 内到地板；突发丢包只掩盖不抬 T；乱序回填只影响记账不延迟播放      |
| `PlayoutSimAcceptance.*`                                    | 目标轨迹验收；最坏合成刺激下的 miss/min 特征值（作为失败证据保留，不是通过证据）                                                                |
| `PlayoutSimLossAccountingHook.*` / `PlayoutSimLossWiring.*` | 记账延迟只影响一个评估窗；播放时间不受影响；旧/生产 loss 接线的轨迹关系                                                                         |

仿真只证明“控制律在给定模型下可重复、边界正确”。它不证明真实无线链路、真实设备 callback
或感知质量；最坏刺激的失败证据不要用“平均一下”消掉，完整口径见 [known_issues.md](known_issues.md)。

## 6. UDP 损伤代理（`aqua_udp_impair`）

工具源码在 `aqua_app/tools/udp_impair/`，是 **host-only、非产品数据路径**；CMake 目标
`aqua_udp_impair`（可执行）与 `aqua_udp_impair_test`（gtest），只依赖 asio/spdlog，不链接 core。Android 不构建。

### 6.1 拓扑与接线

```text
client --UDP--> proxy:listen-port --UDP--> server:upstream-port   (up)
client <--UDP-- proxy:listen-port <--UDP-- server:upstream-port   (down)
```

代理跑在 **server 主机**上；客户端用 `--udp-port-override <listen-port>` 把服务端通告的 UDP 端口覆盖成代理端口。代理从第一个
up 包学习真实客户端 endpoint（单客户端）；`--upstream-host`
必须是 server UDP socket 的 **源/绑定地址**，down 包按 `sender == upstream endpoint` 分类。启动示例（占位值按现场替换）：

```powershell
.\aqua_udp_impair.exe --listen-port 52000 --upstream-port 50051 --upstream-host <server-bind-ip> --seed 42
.\aqua_client_cli.exe --server-ip <server-ip> --udp-port-override 52000
```

### 6.2 损伤模型与控制

每个方向独立配置：Bernoulli loss、GE burst（坏概率 + 平均坏时长）、`base + U[0,jitter]` 延迟、每 n 包 hold 的
reorder、dup、token bucket rate。命令行可直接给初始值，也可通过 localhost TCP 控制端口（默认 `listen-port+1`）逐行修改：

```text
set <down|up> loss <p>
set <down|up> burst <p> <mean_ms>
set <down|up> delay <base> [jitter]
set <down|up> reorder <nth> <hold_ms>
set <down|up> dup <p>
set <down|up> rate <bytes_per_sec>
ramp <down|up> delay <from_ms> <to_ms> <dur_s>
clear <down|up>
stats
reset
```

每条命令回 `OK` / `ERR <reason>`（连接保持）；`stats` 每个方向一行 JSON，另每 1s 自动打印。 seed 固定时损伤序列可复现；`reset`
清计数与队列。退出码：0 = 正常/help，1 = 启动/运行失败， 2 = 用法错误。非目标：多客户端、TCP 损伤、GUI、替代真实网络测试/产品路径。

控制面最多 16 个会话，单行正文 4096B；慢读者在 32KiB 输出高水位暂停读取，排空到 8KiB 恢复，单会话输出硬上限
64KiB。延迟/ramp/rate 与每方向延迟队列均有显式上界（60s、1 天、 1B/s..1GB/s、8192 包/8MiB）；超限命令拒绝，延迟队列溢出计入
`drop_rate`。即时发送的在途包数/字节也受同一上界约束；取消的 timer handler 只持弱引用，不再滞留已清队列的整包。

## 7. 平台与前端测试边界

- **WASAPI**：三个目标只在 Windows 构建；没有默认输入/输出端点时用例 `GTEST_SKIP`，所以一台无声卡 CI
  机器上“全绿”不等于采集/回放路径真的执行过。有设备时应串行跑一次，确认 skip 数为 0（或在预期内）。
- **Android**：没有 ctest 或 `app/src/androidTest`；`app/src/test` 的 JVM 边界检查由
  `testDebugUnitTest` 执行，CI 与 Release 打包前都会运行。C API/JNI 还有 host 冒烟 + 编译期 `static_assert`。配置负载的
  **装配逻辑**已抽到 host 可编译的
  `aqua_capi_jni_config.h`，由 `aqua_capi_test` 覆盖；C++/Kotlin 负载索引由
  `aqua_playout_preset_contract` 核对。`nativeCreate` 的 JNI 调用本身仍只在 Android 编译，真机
  smoke（流协商、PCM/Opus、重连、设备切换）仍是手动项。
- **GUI**：`aqua_gui_settings_tests` 覆盖两个 GUI 共用的设置 IO（目录创建、Unicode 路径、
  原子替换与失败保护）、服务端会话到实际协商流格式的纯转换，以及服务端日志容量的持久化/ 边界；
  `aqua_gui_client_settings_tests` 覆盖 Client 日志容量的缺省、读档与保存边界；
  `aqua_gui_log_encoding_tests` 覆盖 UTF-8 经 spdlog、GUI sink/buffer、导出文件与 JNI 字符串边界的字节保真；
  `aqua_gui_server_encoding_tests` 锁定服务端设备枚举异常先归一化再进入 UI。
  `aqua_server_gui` 复用 CLI parser（parser 契约由 `aqua_cli_contract_tests` 覆盖），
  `aqua_client_gui` 自维护表单与设置映射。GUI 的会话线程、控制 tick、渲染与设备交互仍没有
  自动化覆盖；服务端会话列表的“流格式”列与外观页“日志行数”需用截图/真机连接复核。两端的控制 tick 都已移到专用 jthread；客户端
  GUI 的设备切换请求也由该线程执行。客户端 GUI 的服务端/播放参数在 `settings_version=1` 中全部为显式毫秒值，10 档网络预设与
  Android 同名同值（F 不进入 GUI）；验证方式是 Debug/Release 构建 `aqua_client_gui`，用
  `AQUA_GUI_DEMO=1` + `AQUA_GUI_SCREENSHOT` 预览「连接 / 统计 / 高级」，再用真实
  `aqua_server_cli` + `AQUA_GUI_AUTOCONNECT=1` 验证连接/协商/播放。服务端 GUI 的毫秒口径迁移同样用
  `AQUA_GUI_AUTOSTART=1` + 截图验证。
- **Linux/macOS**：Linux 使用 PipeWire，`aqua_pipewire_tests` 覆盖 helper 与真实 PipeWire 会话生命周期（无会话或
  无设备时 SKIP）；macOS 可以构建但没有音频后端。
- **C API/JNI**：host C API 测试覆盖版本/枚举、配置校验与装配、JNI 数值负载、生命周期、 null 防护与 5 组快照
  field_count；配置负载装配与 Android 共用同一头文件。诊断字段条数仍只有 Android 编译期 `static_assert`；两者都不执行
  Android 运行期，真机行为由手动验证。

## 8. 复现失败

1. **先确认失败面**：是单个用例、整个目标，还是只在并行时失败。记下 preset、配置（Debug/Release）、是否 C API、是否 Windows
   设备环境。
2. **单用例重跑**：

   ```powershell
   ctest --preset windows-x64-debug -R '^PlayoutStopgapTest\.TargetMaxClampsToCapacityMinusHeadroom$' --output-on-failure
   ```

   需要 gtest 级别的控制时，直接跑对应 exe：

   ```powershell
   .\cmake_build\windows-x64-debug\bin\aqua_playout_tests.exe --gtest_filter='PlayoutStopgapTest.*'
   ```

3. **串行/并行对照**：基线要求 `-j1` 与 `-j4` 都过。只在并行时失败，优先查端口复用、真实 socket 的时序假设、测试间共享临时资源；不要先改断言。
4. **重复运行**：并发/时间相关失败用同一命令重复多次，区分稳定失败与 flake；仿真用例的固定 seed/虚拟时钟应逐位稳定，若不稳定先查是否误用了
   wall clock/未固定 seed。
5. **看失败现场**：`--output-on-failure` 会打印 gtest failure 与用例 `printf` 的轨迹（仿真/bench 用例会打印 per-second
   摘要）；需要完整日志时加 `--log-file <path>` 跑真实二进制，再按 `event=<domain>.<action>` 与 `Client diag:` /
   `Server diag:` 行离线查看。
6. **真实链路复跑**：server/client 都用 Debug 构建，客户端加
   `--log-level debug --log-file <path>`；需要逐包语料再加
   `--packet-trace --log-level trace --log-file <path>`（trace 会改变 timing，不能作为性能基线）。损伤复现用
   `aqua_udp_impair` 固定 seed，并在每轮前 `reset`。
7. **设备相关失败**：先看是 `GTEST_SKIP` 还是断言失败；WASAPI 用例在没有端点时跳过是预期，断言失败要看具体
   endpoint/格式/错误码，不要用“换一台有声音的机器”掩盖配置错误。
8. **Android/GUI**：没有 ctest 入口；按 §7 的平台边界在真机上复跑（连接/断开、设备切换、前后台、音频焦点、logcat `aqua`
   ），保留构建日志，不要用 host C API 测试替代。

调试日志/宏的门控与 `--packet-trace` 的开关语义见 [diagnostics.md](diagnostics.md)；不要长期开着 RT 日志或逐包 trace
做性能/稳定性结论。

## 9. 未覆盖与明确不做

- **无自动化进程级 e2e**：真实 CLI 双进程、真实设备、真实链路的探针是手动流程；仓库没有把它们接进 ctest。
- **无真实无线/损伤网络自动化**：`aqua_udp_impair` 是可复现工具，但没有 CI 的实网/损伤矩阵。
- **无 Android 运行时测试**：没有 AAudio 自动化、JNI 真机测试、R8 回归或性能测试。
- **无 GUI 渲染/会话端到端自动化**：设置 IO 有 host 回归；渲染、表单交互、会话生命周期与设备交互仍靠构建和手动截图/探针。
- **无音频感知质量/声学延迟测试**：PLC/填充只验证计数与上限，不验证“听感达标”；延迟账本不包含系统端点 SRC。
- **无多客户端规模/长稳/内存浸泡**：环回用例覆盖正确性，不覆盖几十客户端或长时间运行。
- **无安全/认证测试**：协议按可信局域网设计，没有 TLS/认证/限流/重放保护，测试也不覆盖这些威胁。
- **无 link-local 端到端**：地址解析/族逻辑有用例，但没有真实 link-local 网卡 + 对端的端到端测试。
- **无重连/会话恢复测试**：core 不做重连；resync 是合成回归，生产没有触发器。
- **不测未实现能力**：FEC/NACK/RTX、自适应码率、100ms 级弹性容量、`capture_block_frames` 都没有实现，因此没有对应测试，也不应写成“待补测试”。
- **平台覆盖有条件**：WASAPI 依赖真实端点；PipeWire 测试依赖运行中的 PipeWire 会话与设备（缺失时 SKIP）；macOS
  无音频后端；Android 只构建 APK。

## 10. 关联文档

- 系统边界、线程与生命周期：[architecture.md](architecture.md)
- 服务端采集/编码/pacing：[server_audio_path.md](server_audio_path.md)
- 客户端窗口/目标/掩盖与仿真对象：[client_playback.md](client_playback.md)
- 调参顺序、profile 梯度与参数取舍：[playback_tuning.md](playback_tuning.md)
- 控制面、UDP wire、分片与族语义：[network.md](network.md)
- 快照字段、日志点位与测试钩子：[diagnostics.md](diagnostics.md)
- 数值/默认值与测试专用 CLI 参数：[configuration.md](configuration.md)
- 当前残余与失败证据口径：[known_issues.md](known_issues.md)、[status.md](status.md)
- 构建/preset/Android 打包：[build_and_release.md](build_and_release.md)
- 现场排障入口：[operations.md](operations.md)
