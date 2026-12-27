# Aqua Android

本文件描述 Android 端的 **当前**支持面：能力、AAudio 播放后端、C API/JNI 边界、 App 行为与构建/打包。Android 端是
**纯播放客户端**：不采集、不运行 server；GUI 是 Kotlin/Compose App。行为以 `aqua_app/aqua_android/`、`aqua_core/src/c_api/`（含
JNI）与 `aqua_core/src/audio/playback/aaudio/` 为准。

> **状态（0.5.0）**：Android 接收端可用（连接、流协商、播放、设备切换、后台前台
> 服务、诊断）； **AAudio 采集未实现**，Android 不能当 Server；Android 上不运行本
> 仓库的 ctest。产品整体状态见 [status.md](status.md)。

## 1. 支持矩阵

| 能力                | 现状           | 说明                                                                                                                                                                                           |
|---------------------|----------------|------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| 播放（AAudio）      | 支持           | `AAUDIO_DIRECTION_OUTPUT` + `SHARED`；PCM 与 Opus 由服务端决定。                                                                                                                               |
| 采集（麦克风/内录） | **不支持**     | 没有 AAudio capture backend；manifest 没有 `RECORD_AUDIO`。                                                                                                                                    |
| Server              | **不支持**     | 不能作为发送端。                                                                                                                                                                               |
| 流协商              | 支持           | 连接前可选 codec（自动/PCM/Opus）、打包时长（自动/2/2.5/5/10/20 ms；仅显式 PCM 可选 2 ms，自动/Opus 从 2.5 ms 起）、Opus 码率（32–320 kbps，含自动共 10 档）；实际生效值以服务端协商结果为准。 |
| 播放窗口            | 支持           | 容量 / target下限 / 起步 target / stall 峰值上限与衰减 / stall 门 / 事件评估阈值与间隔，全部毫秒。固定 target 不在 App 暴露（C API 仍支持）。                                                  |
| 播放开关            | 支持           | 掩盖、接缝 crossfade、u64 ±300ppm 速率执行器；均为正向布尔，默认开。u16 ±1% 仅为 core 内部冻结兼容路径。                                                                                       |
| 播放设备选择        | 支持           | 跟随系统或指定设备；列表由 Kotlin `AudioManager` 提供，路由决策在 core。                                                                                                                       |
| 设备变化/回退       | 支持           | 系统路由变化、设备消失、钉住设备回归自动切回；由 core 的 `PlaybackManager` 执行。                                                                                                              |
| 后台播放            | 支持           | 前台服务（`mediaPlayback`）+ MediaStyle 通知 + MediaSession。                                                                                                                                  |
| 音频焦点            | 支持           | 播放时请求 `AUDIOFOCUS_GAIN`；永久丢失断开，瞬时丢失不打断；可关闭（允许同时播放）。                                                                                                           |
| 自动重连            | 支持（App 层） | core 终态即停；Kotlin Controller 在停止后延迟重建会话。                                                                                                                                        |
| 诊断                | 支持           | 主页按 7 类展示全部有来源的诊断（毫秒口径）；native 日志走 logcat（tag `aqua`）。                                                                                                              |
| 格式转换            | 不主动做       | 编码/声道必须与 Server 契约一致；采样率允许系统 SRC。                                                                                                                                          |
| Exclusive 模式      | **不支持**     | 恒 `SHARED`；低延迟只切 `PERFORMANCE_MODE`。                                                                                                                                                   |
| 测试                | 部分           | C API host 测试 + `app/src/test` 的可执行纯 Kotlin 边界检查；没有 Android 仪器测试。                                                                                                           |
| 分发                | 侧载 APK       | 不上架 Google Play；本地 release 可能是 debug 签名，正式 Release 强制证书校验（见 §6）。                                                                                                       |

## 2. 分层与运行形态

```text
Jetpack Compose（连接 / 高级 / 设置 / 关于）
    │  主线程状态 + 500ms 轮询
Kotlin Controller（配置、会话编排、自动重连、设备事件转发）
    │  JNI（动态注册，单线程 executor 串行）
C ABI v1（aqua_capi.h：一个 config 结构 + 5 组快照 + opaque handle）
    │
ClientRuntime
    ├─ ControlClient（TCP v1 控制面）
    ├─ UdpClient（UDP 音频 + heartbeat）
    ├─ PacketStore + PlayoutController（唯一播放路径）
    └─ AAudioAudioPlayback（AAudio）
```

- `libaqua.so` 是 `aqua_capi` 目标交叉编译产物， **同时包含 C API 与 JNI 动态注册**
  （`JNI_OnLoad` → `RegisterNatives`）；Kotlin 通过 `System.loadLibrary("aqua")` 加载。
- runtime 的 io 线程与 500ms 监督线程都在 native 库内；Kotlin 不驱动 core 的收包/播放。
- 日志：core 的 spdlog 在 Android 上使用 logcat sink（tag `aqua`），默认 Info。
- **库与 APK 一起重建**：C ABI 没有跨版本兼容承诺，也没有旧 `.so` 回退路径（见 §4.1）。

## 3. AAudio 播放后端

实现：`aqua_core/src/audio/playback/aaudio/aaudio_audio_playback.{h,cpp}`；设备管理：
`aqua_core/src/audio/devices/aaudio/aaudio_device_manager.{h,cpp}`。

### 3.1 格式协商：编码/声道硬校验，采样率可放宽

```text
Server 契约（ConnectAck：encoding + channels + sample_rate）
    → 全量下发给 AAudioStreamBuilder
    → openStream
    → 回读实际 stream 配置
        encoding 必须一致        （字节布局错 = 噪音）
        channels 必须一致        （声道 remix 语义不可控）
        sample_rate 允许系统 SRC （AAudio/MixerBox 内部重采样）
    → 任一硬约束不满足 = FormatUnsupported，拒绝启动播放
```

- `AudioEncoding` 到 AAudio format 的映射是类型化的；没有对应项（如 U8）直接
  `FormatUnsupported`，不做静默转换。
- 采样率不一致只记录并继续：播放窗口按契约采样率供数，系统 SRC 不改变窗口时钟基准；缓慢漂移由 u64 ±300ppm 速率执行器吸收；u16
  冻结路径仍为 ±1%。
- PCM 会话不做重采样；Opus 会话由 Server 侧归一化到 48 kHz（Android 只负责播放）。

### 3.2 性能模式与缓冲

| 项                | 当前行为                                                                                                                                                    |
|-------------------|-------------------------------------------------------------------------------------------------------------------------------------------------------------|
| PerformanceMode   | `low_latency` 为真 → `LOW_LATENCY`，否则 `NONE`；**始终 `SHARED`**。                                                                                        |
| 低延迟降级        | 请求低延迟时若 `openStream` 返回 `AAUDIO_ERROR_UNAVAILABLE`，用**全新 builder** 以 `NONE` 重开一次；只重试一次、只对这个错误码。                            |
| 回读              | `AAudioStream_getPerformanceMode` 的实际值进入启动日志与诊断；降级不会被隐藏。                                                                              |
| framesPerCallback | 不设置固定值（0 = 设备原生 burst），播放窗口的几何地板用实际 callback 帧数校正。                                                                            |
| buffer 容量       | `device_buffer_frames` 非 0 时只设 `setBufferCapacityInFrames`（上限）；实际 buffer size 由 AAudio 决定。App 固定传 0。                                     |
| 低延迟 buffer     | `low_latency` 为真时，start 后尝试把实际 buffer size 收到 **2 × framesPerBurst**（再由 capacity 钳制）；失败、没有变低或返回值异常时显式恢复系统默认 size。 |
| Usage             | `AAUDIO_USAGE_MEDIA`。                                                                                                                                      |
| xrun/回调开销     | 回调计数、xrun 采样、callback cost/overrun 进诊断。                                                                                                         |

延迟由两层组成：播放窗口是网络抖动吸收垫（默认容量 110 ms，实际 target 自适应）； AAudio 端点是设备
buffer。低延迟开关现在同时收紧流性能模式和实际 buffer size，但不会改变播放窗口容量。

### 3.3 回调与错误契约

- **data callback（RT）**：不加锁、不分配、不做 I/O、不调用 stop/close；必须填满 output 并返回实际写入帧数。运行时错误只返回
  `AAUDIO_CALLBACK_RESULT_STOP`，由控制线程执行真正的 close/restart。
- **error callback**：发布 pending error 并 **即时投递事件**，事件携带 **stream generation**；`PlaybackManager` 按
  generation 过滤旧流的迟到事件。data callback 的 RT 兜底只锁存错误，控制线程每拍通过 `dispatch_pending_error()`
  领取，不依赖平台保证再发 error callback。
- **流身份**：`user_data` 指向 per-stream `StreamSlot`（含 generation），不把
  `AAudioStream*` 指针当身份令牌。
- **close 同步性**：error callback 不与 `AAudioStream_close()` 同步，但其 `user_data` 只是 generation 令牌；回调通过
  `(stream, generation)` 注册表取得 `shared_ptr<StreamState>`，不访问 `StreamSlot` 或裸 `self`。stop 先 retire/注销再
  close，迟到回调查不到状态或被 active 门控静默丢弃；data callback 内绝不 close。

### 3.4 设备路由

Android 的音频路由由 AudioPolicy 集中决策，AAudio 没有设备枚举 API。当前实现：

- native `AudioDeviceManager` 只产生一条合成的“System Default Output”（空 id = 跟随系统）；
- Kotlin 用 `AudioManager.getDevices(GET_DEVICES_OUTPUTS)` 取 sink 全集，经
  `nativeNotifyDevicesChanged` 推给 core； **路由决策全部在 core**；
- 用户显式选择时，JNI 把 `AudioDeviceInfo.id` 编码成 `"android:N"`，native 放行该 id 并传给
  `AAudioStreamBuilder_setDeviceId`；`-1` = 跟随系统；
- 弹层只展示用户可感知的输出类型；推给 core 的快照是 **未过滤 sink 全集**；
- `resolve(INPUT, …)` 恒 `NotSupported`：采集未实现。

### 3.5 路由变化与 settle

AAudio 在路由切换/设备转换期间可能向 **当前、活着**的流投递
`AAUDIO_ERROR_DISCONNECTED`。因此 Android 侧的恢复不是“立刻重开”：

- error callback 即时事件 → `PlaybackManager` 按 generation 过滤 → 控制线程分类：流“起来就死”（settle 窗口内）走 settle
  预算（5s/8 次、200ms 节流）；其余设备丢失走设备丢失预算（10s/3 次）；显式切换返回 `AQUA_ERR_SWITCH_PENDING` 时 App 不报失败，
  继续轮询最终 `switch_seq` / `switch_outcome`；
- 候选链耗尽才 `Fatal`，由监督 tick 停 runtime。预算语义见
  [devices_and_switching.md](devices_and_switching.md) §6/§7；App 层不复制。

## 4. C API 与 JNI 边界

### 4.1 定位与代际

`aqua_capi` 是 **Android/JNI 专用的 client 播放侧 ABI**，不是通用 SDK，也不是第二个 runtime（[decisions.md](decisions.md)
§14）。当前是 **单一代际 v1**：

- opaque `aqua_client_t` 句柄 + 纯 C 类型；不泄漏 C++ STL；
- **只有一个** `aqua_client_config_t` 与 `aqua_client_create()`；没有旧结构体、
  `present` 位图、`aqua_client_create_ex` 或旧 `.so` 回退；
- `struct_size` 必须等于 `sizeof(aqua_client_config_t)`；不匹配 = 构建产物错配，直接返回 NULL；
- 库内部有自己的 IO 线程与 500ms 监督线程（与 CLI 的 control jthread 对等）；
- 桌面 CLI/GUI 不经过它，直接链 `aqua_client_core` / `aqua_server_core`。

### 4.2 生命周期与线程

```text
create → Created
start  → Starting → Running / Degraded   （阻塞到控制面连接完成）
stop   → Stopping → Stopped
destroy
```

- `create/start/stop/destroy` 必须由 **同一个控制线程按序调用**；生命周期是一次性的，
  `start()` 失败的句柄只能 destroy 后重建。
- 除 `last_error` 外的查询类 API（state / snapshot / connect result /
  `last_audio_error` / `audio_error_epoch`）线程安全，可任意线程轮询。
  `aqua_client_get_last_error()` **仅由上述同一控制线程轮询读取**，不承诺其它线程并发读取安全；Android App 用单线程
  executor 把生命周期操作与轮询读串行化。
- 运行期终态（网络 `Degraded` / 播放 `Fatal`）由内部监督线程 stop runtime；App 观察到
  `STOPPED` 后读取 `last_error` 获得短原因（服务器停止/连接断开/心跳失败/播放设备异常），再在 Kotlin 层新建句柄重连；core
  不重连。
- `stop()` 会显式关闭 TCP 控制连接，并在停止 `io_context` 前排空 UDP close 任务；失败启动也会在控制线程上有界排空已 post
  的关闭操作。
- `start()` 的每个失败出口（含 C++ 异常、IO/监督线程创建失败）都尽力 stop runtime、停止 io，并请求 stop / join
  已创建的线程。失败原因优先保留 Core 校验或
  `ClientRuntime::last_start_error()`；没有具体原因时填写固定兜底文本，再经
  `aqua_client_get_last_error()` 返回。音频/后端类细节同时保留在 logcat。

### 4.3 配置语义

一个结构体装下全部连接属性：连接端点、身份、日志级别、流协商偏好、播放窗口（全毫秒）、输出设备、播放开关。字段默认值与语义见
[configuration.md](configuration.md) §8；不要在 Android 文档再维护第二张数值表。

三条与 App 有关的约定：

1. **数值合法性不在 C 边界重复**：finite/range、`fixed` 与 `floor` 互斥、容量 4..1024 槽换算等由 core 在 `start()` 前拒绝；App
   不再预校验，只显示返回的原因。
   `PlaybackSettings.sanitized()` 只整理容量/起步项，`floorTargetMs` 原样保留，非法值不会被静默夹成另一个值。控制端口是唯一例外：UI
   在连接前检查 1–65535，避免静默回落到默认端口。
2. **请求值不是生效值**：`request_codec` / `request_packet_ms` /
   `request_opus_kbps` 是握手偏好；实际 codec / 打包时长 / 码率从
   `aqua_connect_result_t` 读。
3. **播放窗口是连接属性**：运行期不可切换，改完要重连。

App 的预设直接给出显式毫秒值（见 §5.1），不依赖 core 的默认值；core 的默认值与语义见 [configuration.md](configuration.md)
§4 / §8。

### 4.4 诊断与查询通道

- 诊断是 **5 组模块化快照**：state / stream / net / playout / ledger。每组首字段
  `field_count`，JNI 返回 `LongArray(field_count)`、`[0] = field_count`；加字段只影响本组。
- **单位**：时间量在 C 结构里是毫秒；跨 JNI 用微秒（×1000）保小数；比值 ×1e6；槽计数（`*Slots` / `dropFrames`）是计数，App
  显示时按会话包长换算成 ms。
- 音频错误不在快照内：独立通道 `aqua_client_get_last_audio_error` +
  `aqua_client_get_audio_error_epoch`。epoch 变化 + 错误非 NONE = 新错误；epoch 变化 + NONE = 已恢复。
- 连接结果 (`aqua_connect_result_t`) 含会话格式、codec、stream_id、ssrc、
  `packet_ms`、`opus_bitrate_kbps`，以及通告/学到的 UDP 地址。
- 设备：`nativeSetPlaybackDevice(handle, int)`（-1 = 跟随系统，其他编码为
  `"android:N"`）、`nativeNotifyDevicesChanged(handle, IntArray)`、
  `nativeGetDeviceIds`（`[requested, stream]`）。
- JNI 输入字符串用 `GetStringChars` 取 UTF-16，再显式转标准 UTF-8；合法代理对编成 4 字节 UTF-8，孤立代理项替换为 U+FFFD，内嵌
  NUL 拒绝（C API 字符串无法无损表达）。输出也按标准 UTF-8 解码为 UTF-16 后交给 `NewString`，不把 Modified UTF-8 当标准
  UTF-8。
- JNI 返回的字符串在 OOM 时可能为 null，Kotlin 侧按可空处理。
- 句柄来自 Java `jlong`，可能被伪造/已 destroy；JNI 入口用 magic 做浅校验。

### 4.5 JNI 注册与 R8

- `JNI_OnLoad` 动态注册 `com.aquawius.aqua.native.AquaNative` 的全部 native 方法； Kotlin 对象只声明 `external fun`，没有
  native 回调（轮询模型）。
- 创建入口只有 `nativeCreate(serverIp, clientName, DoubleArray)`；数值负载是 22 个 double，布局与
  `aqua_core/src/c_api/aqua_capi_jni_config.h` 的
  `ConfigPayloadIndex` 一致。host `aqua_capi_test` 覆盖同一份装配实现。
- 快照入口：`nativeGetStateDiag` / `nativeGetStreamDiag` / `nativeGetNetDiag` /
  `nativeGetPlayoutDiag` / `nativeGetLedgerDiag`，返回值首元素是字段数。
- release 开启 R8；`proguard-rules.pro` 保留 `AquaNative` 全名查找。JNI 方法签名或类名改动必须同时改 C++ 注册表、Kotlin
  声明与 keep 规则。
- 改过 C++/JNI 后必须重跑 `build_android.ps1`（Windows）或 `build_android.sh`（Linux/macOS）再打包；Gradle 不会自动重建 native 库。两个 flavor 都要重建（各自带自己的
  `.so`）。

## 5. App 行为

### 5.1 轮询、自动重连与配置

- 主界面 `LaunchedEffect` 每 **500ms** 调一次 `controller.poll()`；诊断/连接结果每 **2 个 tick（约 1s）** 刷新，音频错误
  epoch 每 tick 都读。
- `AquaService` 另有 500ms 循环刷新音频焦点、MediaSession、通知内容与电源锁（不变则跳过）。
- core 的终态是 `STOPPED`。若用户没主动断开且"自动重连"开启，Controller 在停止检出后按 **3s → 6s → 12s → 15s 封顶**
  的指数退避重建会话（最多 20 次，超上限停止自动重连并提示
  "自动重连已停止"）；重连 = destroy 后重新 create。初次 `start()` 失败且 native 已给出可读原因时保守
  fail-fast，不对确定性拒绝按退避重试；已经建立会话后的重连仍保留退避重试；稳定会话（有播放时长）会把重试计数清零。只有
  `willAutoReconnect`（开关开 + 非主动断开 + 本次失败允许重试）才继续轮询；退避期间可取消重连，取消会清除
  `willAutoReconnect`。放弃后重新打开开关会重置计数与允许位（与桌面"手动重试"入口对齐）。
- 偏好是 **单一 schema v1**（`SettingsStore`，SharedPreferences 名 `aqua`，
  `config_version=1`）：连接参数、流协商、播放窗口、开关、日志级别、主题。版本缺失或不等于 1 的旧配置不迁移，按默认值启动；旧槽/包周期键（
  `jb_*`）与旧应用设置键都不再读取。
- 主页的连接表单把服务器地址、控制端口、音频编码、打包时长、Opus 码率放在同一个卡片里：
  地址/端口是输入框，后三项是设置页样式的无边框选择行（标题+说明在左、当前值在右、无下三角）；控制端口与音频编码之间有分割线。连接后整体锁定。Opus
  码率在选择 PCM 时禁用；打包时长菜单在非 PCM 下隐藏 2 ms 档（自动可能协商到 Opus）。
- 播放参数是连接属性：界面上改动只影响下一次连接；连接中/播放中输入被锁定。
- 服务器地址的默认值是 `SettingsStore.DEFAULT_SERVER_IP`（`192.168.1.100`，Android 侧独有；core 默认是 `127.0.0.1`，CLI
  要求显式 `--server-ip`）。**空输入不静默回退**到该默认值：与控制端口同口径，直接报"服务器地址为空（需要填写 IP）"并拒绝
  连接——否则用户清空输入框后会在毫不知情的情况下连到那台机器，而且空串会被存回 SharedPreferences，下次启动输入框还是空的。
  "恢复默认值"按钮仍然把地址重置为 `DEFAULT_SERVER_IP`。
- 预设（极低延迟 / LAN / WiFi 5GHz 延迟优先 / WiFi 5GHz 稳定优先 / WiFi 2.4GHz 稳定优先 / 公网 / 弱网 / 200ms / 恶劣 /
  300ms）整组覆盖容量、起步、断流上限与衰减；从“弱网”起同时写入 target 下限（150/200/250/300ms），避免好网络下自适应 target
  掉回低延迟。 “自定义配置”打开后才逐项微调，关闭时回到预设值。三个播放开关独立于预设，始终保留用户选择。

### 5.2 前台服务、通知与音频焦点

- `AquaService` 是 `mediaPlayback` 类型前台服务；MediaStyle 通知提供“播放/停止”单一动作，系统媒体面板/锁屏/蓝牙按键经
  MediaSession 回调走同一 Controller。
- 停止且不会再自动重连（`willAutoReconnect == false`）时，服务自行 `stopSelf` 并移除通知，避免断开后常驻前台；下次连接再由
  Controller 拉起服务。
- 播放时持有 `AUDIOFOCUS_GAIN`；`AUDIOFOCUS_LOSS` 断开本端，`LOSS_TRANSIENT` /
  `LOSS_TRANSIENT_CAN_DUCK` 不打断播放。开启“允许同时播放”时不申请焦点。
- 播放时持有 `PARTIAL_WAKE_LOCK`（10 分钟租约，500ms 循环续租），`activeNetwork` 为 Wi-Fi 时再持有
  `WIFI_MODE_FULL_LOW_LATENCY`（API 29+；旧版 high-perf）。非空
  `activeNetwork` 是权威：蜂窝或 VPN active 时，即使旁路仍有已连接 Wi-Fi 也释放 WifiLock；只有 `activeNetwork == null`
  才回退扫描已连接 Wi-Fi。停止/断开/`onDestroy`
  统一释放，重连不叠加。
- Android 13+ 需要 `POST_NOTIFICATIONS` 才能显示通知；没有通知权限时 MediaSession 仍工作。
- Android 12+ 后台启动前台服务可能被系统拒绝（`ForegroundServiceStartNotAllowedException`）。代码捕获后只记日志：native
  会话不依赖服务，播放可继续，但通知栏可能缺失。

### 5.3 权限

| 权限                                                       | 用途                                                         |
|------------------------------------------------------------|--------------------------------------------------------------|
| `INTERNET`                                                 | TCP 控制面 + UDP 数据面。                                    |
| `WAKE_LOCK`                                                | 播放期间持有 `PARTIAL_WAKE_LOCK`，熄屏后 CPU 继续收包/回调。 |
| `ACCESS_WIFI_STATE`                                        | 查询 Wi-Fi 状态并创建低延迟 `WifiLock`。                     |
| `ACCESS_NETWORK_STATE`                                     | 判断当前网络是否 Wi-Fi；移动网络下不持有 WifiLock。          |
| `POST_NOTIFICATIONS`                                       | 通知栏播放控制（Android 13+ 运行时权限）。                   |
| `FOREGROUND_SERVICE` / `FOREGROUND_SERVICE_MEDIA_PLAYBACK` | 后台播放保活。                                               |
| `REQUEST_IGNORE_BATTERY_OPTIMIZATIONS`                     | 设置页跳系统授权，避免长时后台被限制。                       |

没有 `RECORD_AUDIO`：采集未实现。

### 5.4 诊断 UI

主页按 7 类展示 **全部有真实来源**的诊断：

| 卡片       | 数据来源                 | 内容                                                                                                                            |
|------------|--------------------------|---------------------------------------------------------------------------------------------------------------------------------|
| 音频格式   | `aqua_connect_result_t`  | 协商后的编码 / PCM 格式 / 采样率 / 声道 / 码率 / 打包时长 / 流与 SSRC                                                           |
| 会话       | `state` + connect result | 运行与播放状态、路由与最近切换、会话 ID/时长、请求/输出设备、生效开关、服务端通告/实际对端                                      |
| 音频输出   | `stream`                 | 后端与性能模式、输出格式、回调粒度/次数/耗时/超时、设备缓冲、输出积压、端点延迟、XRun、格式溢出；按后端追加 SRC 或端点/补帧字段 |
| 网络       | `net` + `playout`        | 心跳与 ACK、收发包/流量/错误、缺口与异常包、Jitter 估计、尾部 P99、到达间隔、断流峰值与次数                                     |
| 缓冲       | `playout`                | 缓冲占用 / 容量 / target / lead / T_max 与余量 / 几何与漂移地板 / 模式与代次 / 起始深度 / 速率比 / 漂移 / 播放头与前沿          |
| 音质与恢复 | `playout`                | 输出与静音帧、缺帧/掩盖（ms）、源断档与网络丢包归因、Fill/Drop、重锚、迟到/越窗、解码耗时/失败、epoch、播放状态机               |
| 延迟       | `ledger`                 | 总延迟 / 分段之和 / 未归因 / 解码 / 存储 / 端点 / 播放年龄 / e2e                                                                |

- **缓冲占用表示 lead / capacity**（限制在 0–100%）；`lead / target` 是控制倍数，可以大于 1，两者不再混用同一个“占用”百分比。
- 未拿到连接结果时不渲染任何指标卡，只显示原来的占位卡（图标 + “连接后此处显示实时指标”）。
- 每组快照自带 `field_count`；App 用 `AquaDiagnostics.isUsable` 统一校验，字段数不匹配时回落到“正在收集数据”，不展示半套 0。
- 时间一律毫秒；槽计数在展示时按会话包长折算成 ms。
- 后端专属字段按实际后端显示：AAudio 显示系统重采样；WASAPI 显示端点填充、空事件跳过与补帧量。没有数据源的字段不再展示。
- 计数器速率是 App 层对相邻两次快照差分（`RateSampler`），core 只给累计计数。

- 旧版主页里无来源的显示项（Fill/Drop 次数、掩盖 run、目标期望值/上下限、拼接次数、连续静音等）已删除：C API 不再输出无来源字段。
- 高级页有预设、播放窗口 8 个毫秒滑块（容量 / target下限 / 起步 / 断流峰值上限与衰减 / 判定门槛 /
  事件阈值与间隔）、三个播放开关、连接身份与应用日志；固定 target 不在 App 暴露。设置页有自动重连、屏幕常亮、同时播放、低延迟、通知/电池、日志级别、
  外观与关于。

## 6. 构建与打包

### 6.1 native 库

前置：`ANDROID_NDK_HOME` 已设置、`VCPKG_ROOT` 可用、`cmake` / `ninja` 在 PATH 中；在仓库根执行：

```powershell
# Windows
powershell -ExecutionPolicy Bypass -File aqua_app/aqua_android/build_android.ps1
```

```sh
# Linux / macOS
bash aqua_app/aqua_android/build_android.sh
```

| 参数                                             | 作用                                                             |
|--------------------------------------------------|------------------------------------------------------------------|
| `-SkipDebug` / `--skip-debug`                    | 只更新 release 库；debug jniLibs 保留旧文件（改过 JNI 后危险）。 |
| `-SkipRelease` / `--skip-release`                | 只更新 debug 库；release jniLibs 保留旧文件（同上）。            |
| `-CleanVcpkg` / `--clean-vcpkg`                  | 每个 port 装完即删 buildtrees（CI 冷编译省磁盘）。               |

脚本流程：`cmake --preset android-arm64-{debug,release}` → `cmake --build <build-dir>
--target aqua_capi` → `llvm-strip --strip-debug` → 拷贝 `libaqua.so` 到
`app/src/<debug|release>/jniLibs/arm64-v8a/` → 拷贝并 strip NDK sysroot 的
`libc++_shared.so` 到 `app/src/main/jniLibs/arm64-v8a/`。

- preset 关键值：`arm64-v8a`、`android-28`、`c++_shared`、Ninja、`arm64-android` triplet、
  `AQUA_BUILD_TEST=OFF`、`AQUA_BUILD_APPS=OFF`、`AQUA_BUILD_SERVER_CORE=OFF`、`AQUA_BUILD_C_API=ON`、
  `VCPKG_MANIFEST_FEATURES=""`（不安装服务端 `speexdsp`、GUI 与测试依赖）。
- NDK 版本不在脚本/preset 里硬编码；由 `ANDROID_NDK_HOME` 决定。PowerShell 脚本使用 Windows prebuilt
  `windows-x86_64`；shell 脚本自动探测 `linux-x86_64` / `darwin-x86_64` / `darwin-arm64`
  （可用 `ANDROID_NDK_HOST_TAG` 覆盖）。
- 只支持 arm64-v8a；没有 armeabi-v7a/x86_64 APK。

### 6.2 Gradle / APK

```powershell
cd aqua_app/aqua_android
.\gradlew.bat assembleDebug
.\gradlew.bat assembleRelease
```

```sh
# Linux/macOS（需要 JDK、Android SDK；ANDROID_HOME 或 local.properties 的 sdk.dir）
cd aqua_app/aqua_android
./gradlew testDebugUnitTest assembleDebug
./gradlew assembleRelease
```

- `minSdk = 28`，`compileSdk` 为 API 37.2（`minorApiLevel = 2`），`buildToolsVersion = "37.0.0"`，`targetSdk = 37`。
- `versionName` / `versionCode` 从根 `CMakeLists.txt` 的 `AQUA_VERSION` 派生；
  `versionCode = major×1_000_000 + minor×1_000 + patch`。Gradle 没有第二个版本源。
- 本地 release 从 `aqua_app/aqua_android/keystore.properties` 读取签名材料（文件与 keystore 均不入 git）；文件缺失时明确回退
  **debug 签名**，只适合内测，不是正式签名。正式 Release workflow 要求五个签名 secrets（含证书 SHA-256）齐全，并用
  `apksigner verify --print-certs` 强制校验证书；缺失、格式错误或不匹配即失败，不发布 debug 签名回退资产。
- release 开启 R8 + 资源裁剪；`proguard-rules.pro` 保留 JNI 类。
- AGP 按 buildType 合并 jniLibs：debug/release 各取自己的 `libaqua.so`，
  `libc++_shared.so` 在 `main` 共享。
- APK 产物：`aqua_app/aqua_android/app/build/outputs/apk/<debug|release>/app-*.apk`； R8 mapping：
  `app/build/outputs/mapping/release/mapping.txt`。mapping 与未 strip 的
  `cmake_build/android-arm64-release/bin/libaqua.so` 仅作为受限 Actions artifact 上传，不进入公开
  Release；完整发布规则见 [build_and_release.md](build_and_release.md) §7.2。
- CI 的 Android job（构建两种 native 配置 + 两个 APK）随 push/PR 自动运行，也可手动 dispatch；checkout 没有 keystore，release APK 是 debug-signed。

### 6.3 测试边界

- Android preset 关闭 tests/apps，也没有 Android instrumented-test preset；仓库不在 Android 上跑 ctest。
- `aqua_capi_test` 在 host 上覆盖：配置校验与装配、JNI 数值负载（长度/整数范围与转换前上限，含 `1e100` / `DBL_MAX` /
  `2^64` / 设备 id 编码）、标准 UTF-8 的 1/2/3/4 字节边界、生命周期与错误字符串、5 组快照的 `field_count` 契约。
  `aqua_gui_log_encoding_tests` 还在 host 上直接覆盖 JNI 返回边界使用的 UTF-16/标准 UTF-8 双向转换与非法字节替换；它不替代
  Android 上的 `nativeGetLastError`/Compose 真机验证。
- `app/src/test` 有不依赖第三方测试框架的 63 项纯 Kotlin 边界检查，覆盖标准 UTF-8 截断、播放窗口联动
  coerce、轮询观察状态机（切换结果/音频错误 epoch/横幅 TTL/日志环）等截断（NUL 1 字节、补充平面 4 字节、码点不拆分）、非法
  floor 原样保留、诊断数组长度/版本严格校验，以及 active 蜂窝/VPN + 旁路 Wi-Fi 不持锁。它不实例化 Android framework 对象；
  `AndroidBoundaryChecks` 提供 JUnit wrapper，可由
  `testDebugUnitTest` 发现并执行。
- 现有公开 C ABI 没有异常/资源耗尽可能靠注入的测试钩子，因此 host 测试不能稳定覆盖
  `aqua_client_start()` 的 C++ 异常与 IO/control 线程创建失败分支；这两条路径只能做代码审计，不能声称已由故障注入验证。JNI
  函数体本身只在 Android 交叉编译时编译， host 不执行。
- 设备/路由/前台服务/音频焦点只能真机手动验证。不要把“APK 构建成功”当成 “Android 行为已测试”。

## 7. 当前缺口与已知偏差

1. **采集/服务端未实现**：没有 AAudio capture、没有 loopback、没有 Android server； manifest 也没有录音权限。Android 只能作为接收端。
2. **自动化覆盖不完整**：见 §6.3；纯 Kotlin 边界逻辑与 C API host 路径有测试，JNI 运行期行为、异常/线程创建故障注入与真机行为无自动覆盖。
3. **真机验收未做**：本环境没有 Android 设备。两个 native flavor 与两个 APK 都能构建，但流协商是否被服务端接受、PCM/Opus
   实际播放、重连、设备切换、旧偏好文件的影响只能在真机确认。
4. **本地 release 签名可能是 debug 签名**：没有 `keystore.properties` 时仍能产出可安装 APK，但不是正式签名；正式 Release
   workflow 要求五个签名 secrets，并校验证书 SHA-256，缺失、格式错误或不匹配即失败。
5. **后台前台服务启动可能被拒**：Android 12+ 的限制由系统决定；代码捕获异常并继续 native 播放，通知栏可能缺失。重开条件是实机出现
   FC 或系统回收导致播放中断。
6. **设备跟随依赖 Kotlin 推送**：native 不做 Android 设备枚举，
   `PlaybackManager::tick` 在 Android 上是 no-op；Kotlin `AudioManager` 回调/SDK 行为变化会直接影响跟随与回退。
7. **毫秒容量的下限依赖会话 ptime**：`capacity_ms` 在连接时按会话 F 换算成槽并要求 4..1024 槽；很小的容量（例如 15 ms）在
   10/20 ms 包长的会话上仍可能被拒绝。失败原因经 `last_error` 返回，App 不做第二套硬校验。
8. **只支持 arm64-v8a**：没有 32 位或 x86_64 APK；模拟器需要 arm64 镜像或自行改 ABI。
9. **旧播放窗口偏好不迁移**：这是有意的硬切。旧版本留下的 `jb_*`、旧应用设置键或
   `config_version != 1` 的配置不会被读取，升级后按 App 默认值启动。

## 8. 关联文档

- 设备模型、路由与切换预算：[devices_and_switching.md](devices_and_switching.md)
- 客户端播放窗口/掩盖/速率：[client_playback.md](client_playback.md)
- C API 字段与默认值：[configuration.md](configuration.md) §8
- 诊断字段与日志：[diagnostics.md](diagnostics.md)
- 构建、preset、NDK、CI/Release：[build_and_release.md](build_and_release.md)
- C API 只服务 Android 的决策：[decisions.md](decisions.md) §14
- 当前残余与 Android 缺口：[known_issues.md](known_issues.md)
