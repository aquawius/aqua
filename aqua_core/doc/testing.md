# 测试与回归

## 1. 测试原则

测试目标不是只验证“能播”，而是验证边界契约：序号、容量、并发发布、停止顺序、格式拒绝、网络异常、回调生命周期。

## 2. Audio model

覆盖：

- `AudioFormat` 合法性与 overflow
- frame/byte 对齐
- `AudioFrame` well-formed

## 3. Packetizer / Queue

必须验证：

- 变长 block 跨多个 slot；
- pending 半帧保留到下一次 push；
- unaligned block 被拒绝；
- sequence 连续；
- queue 满时 drop newest；
- consumer callback 返回后才 release slot；
- wake hint 不是队列状态本身。

## 4. 播放窗口（PacketStore + PlayoutController）

重点回归（`aqua_playout_tests`；PacketStore 套件在 `aqua_net_tests`）：

- 存储语义：按序接受、重复、乱序、迟到、窗外拒绝、重锚后的清洁（`PacketStoreTest`）；
- 并发：单生产者/单消费者的发布可见性与回收（`PacketStoreConcurrencyTest`）；
- 起步深度：prefill 恰好 target 边界、起始 lead / skip 的记录（`PlayoutStartDepthTest`）；
- target 策略：`jitter=max(tail, stall)` + 采集块 + 包周期、几何地板、2/3 上限、涨跌节奏
  （`PlayoutTargetTest`、`PlayoutPolicyTest`）；
- 时钟与重锚：锚定、冷却、越窗计数、时间戳跳变（`PlayoutClockTest`、`PlayoutCooldownTest`、
  `PlayoutReanchorDeterminismTest`）；
- 掩盖：PCM 重复+衰减+接缝、PLC 连续上限、静音回退（`PlayoutPcmFillTest`、`PlayoutPlcLimitTest`、
  `PlayoutDecoderTest`）；
- 速率执行：±1% 重采样、身份路径、欠载恢复（`RateActuatorTest`、`StreamResamplerTest`、
  `PlayoutLeadUnderflowTest`）；
- 重启/切换：lead 超过阈值时前推、stop/start 顺序、回调唯一性（`PlayoutRestartTest`、
  `PlayoutThreadOwnershipTest`）；
- 端点格式映射：identity / mono→stereo（`PlaybackFormatStageTest`）。

### 4.1 合成链路基准（确定性，无 sleep）

`PlayoutBenchTest` / `PlayoutOpusBenchTest` 把合成包列喂进**真实的** `PlayoutController`
（固定 seed、虚拟时钟），输出 target、lead、掩盖与速率占比；`PlayoutPtimeCompareTest`
对同一到达节奏比较不同 ptime。改 target 公式或速率执行器前先跑它们，不要直接上现场。

现场语料由 `--jb-trace`（trace 级、逐包 JBT 行）采集并配合 `--log-file` 留存，
供离线对齐；仓库不再包含 JBT 回放测试。

## 5. UDP / Session

覆盖 malformed datagram、wrong type、payload size mismatch、wrong session、unexpected sender、heartbeat
establish/refresh、timeout reap、disconnect idempotence。

### 5.1 地址族覆盖矩阵

控制面是自有 TCP 协议，数据面逐族（v4/v6 socket 共用同一数字端口）；服务端只对**实际绑定成功**的族开监听，
"能连上控制面 ⟹ 该族数据面在服务"由构造成立，不再有独立的族准入分支。要锁定的是：

| 用例 | 锁定什么 |
|---|---|
| `UdpDualStackTest.BindsBothFamiliesOnOnePortAndRoutesByFamily` | 同端口两族共存；两族各建 association；一份 datagram 按族路由到对应客户端 |
| `UdpDualStackTest.OptionalFamilyBindFailureDegradesToSingleFamily` | 单族绑定失败 ⇒ 降级为单族且仍能启动 |
| `UdpDualStackTest.StartRejectsWhenNoFamilyIsBound` | 无族可服务时 `start()` 必须拒绝（不允许"绑定成功却收不到"） |
| `UdpDualStackTest.CrossFamilyHeartbeatIsRejectedOnceFamilyIsPinned` | 族粘性：首包钉族，跨族 heartbeat 被拒且不改动 endpoint，`heartbeat_rejected` 增长 |
| `UdpDualStackTest.HeartbeatCountersAreSplitByFamily` | 心跳计数逐族可读（合计口径看不出单族静默） |
| `SessionManagerTest.PinnedFamilyRejectsCrossFamilyHeartbeat` / `HeartbeatWithUndeterminedFamilyIsRejected` / `PendingFamilyCountsTrackTheConnectTimeFamily` | manager 层的族粘性、未观测族不得写入、建连前按期望族计数 |
| `IpFamilyTest.*` | `::ffff:` 归一化、`is_native_family` 与 `effective_family` 的差别、FamilySet 语义 |
| `ServerRuntimeConfigTest.RejectsStartWhenPinnedIpv4BindFails` / `…BothPinnedBindsFail` | pin 的族绑定失败 ⇒ 启动失败（且另一族确实绑过，避免假绿） |
| `ServerRuntimeConfigTest.RejectsZoneLessLinkLocalIpv6` / `RejectsInvalidListenAddresses` / `RejectsBothFamiliesDisabled` / `RejectsZeroPorts` | 配置期校验：link-local 必须带 zone、通配/跨族地址、双关、端口 0 |
| `ClientRuntimeConfigTest.EndpointValidator*` / `StartRejectsWildcardServerAddress` | 客户端端点校验：通配、v4-mapped、非字面量、`rpc_port=0`、link-local 缺 zone 一律拒绝；直接测 `validate_client_endpoint()`，不靠"没有 server 时 start 失败"假绿 |
| `UdpLoopbackTest.TransportRejectsV4MappedLiteralOnBind` / `…AsRemote` | 最底层加固：transport 自己拒绝 `::ffff:a.b.c.d`（判定用 `is_native_family`） |

未覆盖（已知缺口，**自动化**层面）：link-local（`fe80::…%<ifIndex>`）只有地址解析与借用逻辑测试，
缺真实链路端到端（需要一块 link-local 网卡与对端）；C API / JNI 只覆盖"参数落到 `ClientRuntimeConfig`"。

### 5.2 CLI 端到端探针（手动、可复跑）

单测到 `UdpServer` / `ControlServer` 为止；"真实二进制能否收发"用真实设备跑。reflect 验证过的组：

| 组 | 场景 | 期望 |
|---|---|---|
| 基线 | 默认 PCM 服务端 + 客户端（loopback） | `F=96`（2 ms）、`po.lead`/`tgt` 稳定、`miss=0` |
| Opus | `--codec opus`（默认 5 ms）与显式 2.5/10/20 ms | `F=120/240/480/960`，`rmt_kbps` 与协商值一致 |
| 跨 codec | Opus 会话请求 `--request-codec pcm [--request-packet-ms 2]` | 建流成功，`dec_us=0`（直通），F 为请求值 |
| 分发路径 | `--dispatch-source ring` / `queue` | 两者均 0 miss；queue 模式下不接受异于会话的 F |
| 分片 | `--audio-packet-frames 200`（stereo f32 = 1600B） | 一帧跨两个 datagram，客户端重组零丢失 |
| 族 | `--ipv4 127.0.0.1 --ipv6 none`、IPv6-only、双族 | 对应族可连；关闭的族连不上（控制面即数据面族） |
| force-port | 客户端 `--udp-force-port <错误端口>` | 无音频、心跳 ACK 停止、Degraded、**退出码 1** |
| 拒绝 | Opus 3 ms、9000 kbps、错误方向 device id | 解析期或握手期拒绝，exit=1，消息含原因与"服务端可提供" |
| 捕获 | `--capture input|loopback`、错误方向的 `--capture-device-id` | input 用 INPUT 端点；方向不符启动期拒绝 |
| 发送节拍 | `--session-timeout-ms` 到期（客户端被杀） | 服务端回收 session 与流，诊断 `rem/exp` 增长 |

⚠️ 探针的停止动作用 `taskkill //F` 兜底：Git Bash 的 `kill` 对 Windows 原生进程**不可靠**，
会留下残留进程锁住 exe（诊断特征：被"kill"的进程日志里连 shutdown 行都没有 = 信号没送达）。
硬杀时日志尾部完整依赖 `--log-file` 的逐条 flush（已验证）。

### 5.3 CLI 前端契约（`aqua_cli_contract_tests`）

CLI parser 的实现不是库（只被两个 CLI 可执行目标编译），所以它的测试挂在 `aqua_app/tests/`
（`AQUA_BUILD_TEST` 打开时由 `aqua_app/CMakeLists.txt` 引入 `add_subdirectory(tests)`）。
它只跑**参数解析**这一层：不碰音频设备、不绑 socket，因此与机器环境无关。
§5.2 的手工探针验证的是"真实进程跑起来对不对"，这里验证的是"参数进来第一步有没有拦住"。

| 用例 | 锁定什么 |
|---|---|
| `CliEndpointContractTest.RejectsV4MappedRpcIp` | `--rpc-ip ::ffff:127.0.0.1` 必须在**解析期**被拒。此前客户端的 parser 手抄了一份端点规则却漏了 v4-mapped，这个字面量能通过 CLI 的全部检查、直到 `ClientRuntime::start()` 才被拒 |
| `CliEndpointContractTest.RejectsWildcardRpcIp` | 通配 `0.0.0.0` / `::`（INV-8：同一参数既是控制面目标、又是 sentinel 回落时的数据面拨号目标） |
| `CliEndpointContractTest.RejectsZeroRpcPort` | `--rpc-port 0` |
| `CliEndpointContractTest.RejectsNonLiteralRpcIp` | DNS 名与空串都不是 IP 字面量（CLI 不做名字解析） |
| `CliEndpointContractTest.RejectsZoneLessLinkLocalRpcIp` | 无 zone 的 link-local 在解析期被拒，消息要给出 `%<ifIndex>` 写法 |
| `CliEndpointContractTest.AcceptsConcreteLiteralsAndFillsConfig` | 合法字面量必须落进 `config.rpc_ip`，且 Core 的校验也认可 |
| `CliEndpointContractTest.MissingRpcIpIsReportedAsMissing` | 缺 `--rpc-ip` 有独立消息，不落到"空串"那条规则上 |

每条拒绝用例除了断言"解析期报错 + 消息命中关键词"，还断言
**CLI 拒绝 ⟺ `runtime::validate_client_endpoint` 拒绝**。端点规则只有一份实现
（客户端 parser 直接调用 Core 的那个函数），这条断言是防止有人再私自加一份副本 ——
两个方向都会红：副本更严时 Core 不拒绝，更松时解析期不报错。

## 6. Runtime

覆盖：

- 非法配置拒绝；
- backend 缺失；
- Connect 无效 response；
- stream geometry overflow；
- payload 超 MTU；
- UDP 启动失败；
- heartbeat 启动失败；
- playback start 失败；
- stop 幂等；
- async callback 晚到时 CallbackGate 不 use-after-free；
- Server reaper stop 不留下 timer work。

## 7. 设备切换测试

切换事务用 mock 后端 + mock 设备管理器覆盖（`tests/audio/*_manager_test.cpp`），不依赖真实音频设备：

- 候选链：一次成功（`Switched`）、回滚（`RolledBack`）、落系统默认（`FellBackToSystem`）、链耗尽（`Fatal`）；
- `Fatal` 是终态：后续 restart 被拒且不触碰后端；
- 重试预算：窗口内前 3 次成功，第 4 次直接 `Fatal`（`start_attempts` 不增长）；
- 格式钉死：候选收到的请求格式等于会话格式；backend 违约（info 不符）时候选按 `FormatUnsupported` 处理；
- 回调活跃期 restart：无死锁、无双重生产/消费（`max_concurrent_callbacks == 1`）；
- 共享预算：错误驱动与默认跟随的 restart 合并计数；
- **路由未稳定预算**（`PlaybackManagerSettleTest`）：`ImmediateStreamDeathUsesSettleBudgetNotDeviceLossBudget`
  钉住"流刚起来就死走 settle 预算、重试期间**不**消耗设备丢失预算"；`SettleRestartIsThrottledWithoutEscalatingToFatal`
  钉住"节流命中时不改任何状态、不升级成 Fatal"（由 supervision tick 稍后再驱动）；
  `SettleExhaustionDegradesToSystemDefaultNotFatal` 钉住"预算耗尽 = 降级到系统默认而非 Fatal，且 sticky 意图保留"；
  `SettleDegradeIsBoundedByDeviceLossBudget` 钉住"降级借用设备丢失预算封顶，三级都耗尽才 Fatal（正好 3 次降级）"；
- **notify 消费诚实性**（`PlaybackManagerDevicePollTest.ThrottledEagerRestartReportsNoTransaction`）：节流空操作报
  `false`（`switch_seq` 未变），service 不清错误；预算耗尽 `Fatal` 报消费（`AutoFollowConsumesSharedBudget` 第 4 次仍为 `true`）。
  `AdoptUserIntentPreservesStickyAfterFallback` 钉住起步回退补装后 `User` 归属与 sticky 意图；
- **poller 空集**（`DeviceSetPollerTest`）：`EmptyEnumerationIsValidEmptySet`（原始空 = 有效空集基线）与
  `RemovalToEmptyIsReported`（`[a]`→`[]` 报 `removed=[a]`）；合成空 id 条目仍是无信息（`SyntheticEmptyIdIsNotInformation`、
  `NoInformationDoesNotErasePendingDebounce` 不变）；
- **事件归属**（`PlaybackManagerProvenanceTest`）：`StaleGenerationEventIsDropped` 与
  `EventDuringTeardownIsDroppedByUnclaimedGeneration`——两者都同时断言**结果**（事件不到应用回调、不触发第二次
  restart）与**机制**（`stale_events_dropped() == 1`）。

mock 后端为此提供两个钩子：`simulate_stream_death(AudioError)`（把流标死 **并**用当前 generation 打戳投递事件——
两半都必要，因为 settle 分类的判据之一是 `!is_running()`）与 `fire_event_with_generation(AudioError, StreamGeneration)`。

capture 侧的同一回归由
`CaptureManagerTickTest.StaleErrorDuringFollowTransactionDroppedByGeneration` 守着（原名
`...ObservesSwitching`）：守的东西没变，**拦截点**从 runtime 的 Switching 时间窗换成了 manager 的 generation 过滤。

时间线连续性（restart 前后 seq 单调、session 不重建）由实现结构保证：切换事务只调用管理器自身方法，packetizer / network /
session 不在其可达范围——属于代码评审项而非断言项。

## 8. 平台测试

WASAPI 测试要与 domain test 分开看：domain tests 验证纯 Core 语义，WASAPI tests 验证 COM、event、buffer/padding、设备错误和真实
callback 生命周期。

新增 AAudio 时，优先复用 domain test 集，不要把协议/缓冲测试复制成 Android 专用版本；Android 专用测试只覆盖 AAudio adapter
和 JNI ABI。

## 9. 测试目标与运行

测试不是单一可执行，而是按模块拆成的多个 gtest 目标：

| 目标                               | 内容                              | 平台       |
|------------------------------------|-----------------------------------|------------|
| `aqua_tests`                       | logger                            | 全         |
| `aqua_diagnostics_tests`           | diagnostics / snapshot view       | 全         |
| `aqua_net_tests`                   | 控制协议 / session / UDP / 重组 / PacketStore / 流表 | 全         |
| `aqua_audio_tests`                 | AudioFormat / queue / codec / SRC / block ring / 路由 | 全         |
| `aqua_audio_packetizer_tests`      | packetizer / capture timeline     | 全         |
| `aqua_playout_tests`               | 播放窗口：store stage / controller / estimator / 速率执行 | 全         |
| `aqua_playback_manager_tests`      | PlaybackManager 切换事务          | 全         |
| `aqua_cli_contract_tests`          | CLI 参数解析契约                  | 全         |
| `aqua_capture_manager_tests`       | CaptureManager 切换事务           | 全         |
| `aqua_capi_test`                   | C API（需 `AQUA_BUILD_C_API=ON`） | 全         |
| `aqua_wasapi_device_manager_tests` | WASAPI 设备解析                   | 仅 Windows |
| `aqua_wasapi_capture_tests`        | WASAPI 采集                       | 仅 Windows |
| `aqua_wasapi_playback_tests`       | WASAPI 回放                       | 仅 Windows |

全部经 `gtest_discover_tests` 注册，因此按用例粒度跑：

```bash
ctest --preset windows-x64-debug          # 全量
ctest --preset windows-x64-debug -R CaptureManager   # 按名字过滤
ctest --test-dir cmake_build/windows-x64-debug -C Debug --output-on-failure
```

test preset 只有 Windows / Linux / macOS 六份，Android 没有（Android 只构建 `aqua_capi`，测试跑在主机侧）。 完整构建与 preset
说明见 `build_and_release.md` 与仓库根 `BUILD.md`。
