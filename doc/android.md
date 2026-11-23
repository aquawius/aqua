# Aqua Android

本文件描述 Android 端的**当前**支持面：能做什么、不能做什么、AAudio 播放后端、C API/JNI
边界，以及构建/打包/签名。Android 端是**纯播放客户端**：不采集、不运行 server；GUI 是
Kotlin/Compose App（不是桌面 GUI）。行为以 `aqua_app/aqua_android/`、
`aqua_core/src/c_api/`（含 JNI）、`aqua_core/src/audio/playback/aaudio/` 与
`aqua_core/src/audio/devices/aaudio/` 为准。

> **状态（0.5.0）**：Android 接收端可用（连接、播放、设备切换、后台前台服务、诊断）；
> **AAudio 采集未实现**，Android 不能当 Server；Android 上不运行本仓库的 ctest。
> 采集/服务端不是“进行中”，是当前不提供的能力。产品整体状态见 [status.md](status.md)。

## 1. 支持矩阵

| 能力 | 现状 | 说明 |
|---|---|---|
| 播放（AAudio） | 支持 | `AAUDIO_DIRECTION_OUTPUT` + `SHARED`；PCM 与 Opus 由 Server 决定。 |
| 采集（麦克风/内录） | **不支持** | 没有 AAudio capture backend；manifest 没有 `RECORD_AUDIO`；C API 只有 client 播放侧。 |
| Server | **不支持** | Android 上没有 `aqua_server_core` 的采集路径；不能作为发送端。 |
| 播放设备选择 | 支持 | 跟随系统或指定设备；设备列表由 Kotlin `AudioManager` 提供，路由决策在 core。 |
| 设备变化/回退 | 支持 | 系统路由变化、设备消失、钉住设备回归自动切回；由 core 的 `PlaybackManager` 执行。 |
| 后台播放 | 支持 | 前台服务（`mediaPlayback`）+ MediaStyle 通知 + MediaSession。 |
| 音频焦点 | 支持 | 播放时请求 `AUDIOFOCUS_GAIN`；永久丢失断开，瞬时丢失不打断；可关闭（允许同时播放）。 |
| 自动重连 | 支持（App 层） | core 终态即停；Kotlin Controller 在停止后延迟重建会话。 |
| 诊断 | 支持 | 主页指标卡 + 高级/设置页日志；native 日志走 logcat（tag `aqua`）。 |
| 参数调整 | 支持（部分） | JB 预设/自定义、握手间隔、UDP 端口覆盖、client 名、日志级别、低延迟开关。 |
| 请求 codec / ptime / 码率 | **不支持** | Android App 不发送 `request_codec` / `request_packet_ms` / `request_opus_kbps`；跟随 Server 选择。 |
| 格式转换 | 不主动做 | 编码/声道必须与 Server 契约一致；采样率允许系统 SRC。 |
| Exclusive 模式 | **不支持** | 恒 `SHARED`；低延迟只切 `PERFORMANCE_MODE`。 |
| GUI | 支持 | Compose App（主页 / 高级 / 设置 / 关于）；桌面 GUI 不在这个 APK 里。 |
| 自动化测试 | **没有** | 没有 `app/src/test` / `app/src/androidTest`；C API 只有 host 测试。 |
| 分发 | 侧载 APK | 不上架 Google Play；release 可能是 debug 签名（见 §6）。 |

## 2. 分层与运行形态

```text
Jetpack Compose（主页 / 高级 / 设置 / 关于）
    │  主线程状态 + 500ms 轮询
Kotlin Controller / AquaService（前台服务、MediaSession、音频焦点、自动重连）
    │  JNI（动态注册）
C ABI（aqua_capi.h：opaque handle + 纯 C 类型）
    │
ClientRuntime
    ├─ ControlClient（自有 TCP v3 控制面）
    ├─ UdpClient（UDP 音频 + heartbeat）
    ├─ PacketStore + PlayoutController（唯一播放路径）
    └─ AAudioAudioPlayback（AAudio）
```

- `libaqua.so` 是 `aqua_capi` 目标交叉编译产物，**同时包含 C API 与 JNI 动态注册**
  （`JNI_OnLoad` → `RegisterNatives`）；Kotlin 通过 `System.loadLibrary("aqua")` 加载。
- runtime 的 io 线程与 500ms 监督线程都在 native 库内；Kotlin 不驱动 core 的收包/播放。
- 日志：core 的 spdlog 在 Android 上使用 logcat sink（tag `aqua`），默认 Info；不经过
  App 的 stdout。App 自己的日志是 Kotlin 日志（`AquaService` 等）。

## 3. AAudio 播放后端

实现：`aqua_core/src/audio/playback/aaudio/aaudio_audio_playback.{h,cpp}`；
设备管理：`aqua_core/src/audio/devices/aaudio/aaudio_device_manager.{h,cpp}`。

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
- 采样率不一致只记录并继续：播放窗口按契约采样率供数，系统 SRC 不改变窗口时钟基准；
  缓慢漂移由 ±1% 速率执行器吸收。
- PCM 会话不做重采样；Opus 会话由 Server 侧归一化到 48 kHz（Android 只负责播放）。

### 3.2 性能模式与缓冲

| 项 | 当前行为 |
|---|---|
| PerformanceMode | `playback_low_latency` 为真 → `LOW_LATENCY`，否则 `NONE`；**始终 `SHARED`**，不请求 Exclusive。 |
| 低延迟降级 | 请求低延迟时若 `openStream` 返回 `AAUDIO_ERROR_UNAVAILABLE`，用**全新 builder** 以 `NONE` 重开一次；只重试一次、只对这个错误码。 |
| 回读 | `AAudioStream_getPerformanceMode` 的实际值进入启动日志与诊断；降级不会被隐藏。 |
| framesPerCallback | 不设置固定值（0 = 设备原生 burst），播放窗口的几何地板用实际 callback 帧数校正。 |
| buffer 容量 | C API `playback_frames_per_buffer` 非 0 时只设 `setBufferCapacityInFrames`（上限；CLI 侧同名语义是 `--device-buffer-frames`）；实际 buffer size 由 AAudio 决定，本后端不调用 `setBufferSizeInFrames`。App 目前固定传 0。 |
| Usage | `AAUDIO_USAGE_MEDIA`。 |
| xrun/回调开销 | 回调计数、xrun 采样、callback cost/overrun 进诊断。 |

延迟的主要部分不在 AAudio：播放窗口容量（默认 110 ms）是网络抖动吸收垫；低延迟开关只
改变流性能模式，不改变窗口容量。

### 3.3 回调与错误契约

- **data callback（RT）**：不加锁、不分配、不做 I/O、不调用 stop/close；必须填满
  output 并返回实际写入帧数。运行时错误只返回 `AAUDIO_CALLBACK_RESULT_STOP`，由控制线程
  执行真正的 close/restart。
- **error callback**：发布 pending error 并**即时投递事件**（不只等下一次 stop），事件携带
  **stream generation**；`PlaybackManager` 按 generation 过滤旧流的迟到事件，避免把已经
  重建的新流误判为死亡。
- **流身份**：`user_data` 指向 per-stream `StreamSlot`（含 generation），不把
  `AAudioStream*` 指针当身份令牌（close 后地址可能复用）；`stop()` 先清 live generation，
  再关闭流；退役槽位保留一代覆盖“close 返回后仍可能有一次迟到回调”的窗口。
- **close 同步性**：AAudio 的 error callback 不与 `AAudioStream_close()` 同步，所以回调
  对象用 `shared_ptr` 保活，`stop()` 只移出成员；data callback 内绝不 close（会死锁）。

### 3.4 设备路由

Android 的音频路由由 AudioPolicy 集中决策，AAudio 没有设备枚举 API。当前实现：

- native `AudioDeviceManager` 只产生一条合成的“System Default Output”（空 id = 跟随系统）；
- Kotlin 用 `AudioManager.getDevices(GET_DEVICES_OUTPUTS)` 取 sink 全集，经
  `nativeNotifyDevicesChanged` 推给 core；**路由决策全部在 core**，Kotlin 只转发快照；
- 用户显式选择时，JNI 把 `AudioDeviceInfo.id` 编码成 `"android:N"`，native 放行该 id 并
  传给 `AAudioStreamBuilder_setDeviceId`；`-1` = 跟随系统；
- 弹层只展示用户可感知的输出类型（扬声器/有线/蓝牙 A2DP/BLE/USB 等）；推给 core 的快照
  是**未过滤 sink 全集**（用于“活跃设备是否存在”的判断）；
- Android 上 `PlaybackManager::tick` 的默认设备跟随是 no-op（合成条目的 id 为空，无法比较），
  设备跟随完全由推送模型驱动；
- `resolve(INPUT, …)` 恒 `NotSupported`，`default_format(INPUT, …)` 也 `NotSupported`：
  采集未实现。

### 3.5 路由变化与 settle

AAudio 在路由切换/设备转换期间可能向**当前、活着**的流投递 `AAUDIO_ERROR_DISCONNECTED`，
不只是向被换掉的流。因此 Android 侧的恢复不是“立刻重开”：

- error callback 即时事件 → `PlaybackManager` 按 generation 过滤 → 控制线程分类：
  - 流在很短时间内“起来就死”（settle 窗口内）→ 走 settle 预算（5s/8 次、200ms 节流）；
  - 其余设备丢失 → 走设备丢失预算（10s/3 次）；
- 成功则继续播放；候选链耗尽才 `Fatal`，由监督 tick 停 runtime。预算的数字与完整语义见
  [devices_and_switching.md](devices_and_switching.md) §6/§7；不要在 App 层重复一套。

## 4. C API 与 JNI 边界

### 4.1 定位

`aqua_capi` 是 **Android/JNI 专用的 client 播放侧 ABI**，不是通用 SDK，也不是第二个
runtime（[decisions.md](decisions.md) §14）：

- opaque `aqua_client_t` 句柄 + 纯 C 类型；不泄漏 C++ STL；
- 业务全部由 `ClientRuntime` 实现，C API 只做搬运/校验；
- 库内部有自己的 IO 线程与 500ms 监督线程（与 CLI 的 control jthread 对等）；
- 桌面 CLI/GUI 不经过它，直接链 `aqua_client_core` / `aqua_server_core`。

### 4.2 生命周期与线程

```text
create → Created
start  → Starting → Running / Degraded   （阻塞到控制面连接完成）
stop   → Stopping → Stopped
destroy
```

- `create/start/stop/destroy` 必须由**同一个控制线程按序调用**；生命周期是一次性的，
  `start()` 失败的句柄只能 destroy 后重建，不能重试 start。
- 查询类 API（state / diagnostics / connect_result / audio error 等）线程安全，可任意线程
  轮询；Android App 用单线程 executor 把生命周期操作与轮询读串行化。
- 运行期终态（网络 `Degraded` / 播放 `Fatal`）由内部监督线程 stop runtime，App 观察到
  `STOPPED` 后在 Kotlin 层新建句柄重连；core 不重连。

### 4.3 配置语义（v1 zero-init / v2 显式 present）

**v1**（`aqua_client_config_t`）的 zero-init 惯例：**0 / 负值 / 非有限 = 采用 core
默认值**；“关闭某机制”的极值在 v1 上不暴露，需要时用 v2。**v2**
（`aqua_client_ms_config_t`）**不做 zero-init**：只有 `present` 置位的字段会被读取，
置位后 **0 有各自的显式语义**——capacity=0 非法；startup=0 只用几何地板；
fixed=0 自适应；floor=0 off；stall cap=0 关闭峰值项；decay=0 峰值永久保持；
threshold=0 关检测。App 在发 JNI 前先用 `PlayoutDefaults` 把“未设置”解析成 core
默认值，所以正常路径传给 v2 的都是显式有效值。

v1 关键项：

| 字段 | 0 / 空值语义 | 说明 |
|---|---|---|
| `rpc_ip` | 必填 | 具体 IP 字面量，不解析 DNS；经 `validate_client_endpoint`。 |
| `rpc_port` | 0 = 默认 | 控制面 TCP 端口。 |
| `client_name` | null/空 = 默认 | 长度不变量由 Core 守。 |
| `jb_capacity_slots` | 0 = 由毫秒默认换算 | **v1 兼容字段**；App 正常路径不再写它（见 v2）。 |
| `jb_min_target_slots` | 0 = 由毫秒默认换算 | **v1 兼容字段**；App 正常路径不再写它。 |
| `heartbeat_handshake_interval_ms` | 0 = 默认 | 只影响建连前；稳态 heartbeat 固定 1s。 |
| `playback_frames_per_buffer` | 0 = 后端自选 | AAudio 上是 buffer 容量上限，不是实际 size。 |
| `udp_force_port` | 0 = 服务端通告 | 只覆盖端口。 |
| `log_level` | -1 = 保持当前级别 | 0..5 = Trace..Fatal。 |
| `playback_low_latency` | 0 = NONE + SHARED | 非 0 = LOW_LATENCY + SHARED。 |
| `playback_prefer_current` | 0 = FollowSystem | App 当前恒 false（保留参数对齐 ABI）。 |
| `playback_device_id` | null/空 = 跟随系统 | 有值 = 指定设备（Android `"android:N"`）。 |
| `jb_fixed_target` | 0 = 自适应开 | 非 0 = 历史固定 4 槽（不是毫秒映射）。 |
| `jb_disable_concealment` | 0 = 掩盖开 | 非 0 = **全局**关闭掩盖（PCM 渲染器与 Opus PLC 都跳过，缺帧静音）。 |

v2 增量入口（`AQUA_CAPI_ABI_VERSION = 2`）：

- `aqua_client_create_ex(config, ms)`：`ms == NULL` 与 `aqua_client_create(config)`
  逐字段相同；`aqua_client_abi_version()` 返回 2，调用方用它判断能否构造 v2 结构体。
- `aqua_client_ms_config_t` 是**带尺寸/版本/位图**的输入结构体：`struct_size`
  （必须 >= 本库 sizeof）、`abi_version`（必须等于 2）、`reserved`（必须 0）、
  `present`（不得含未知位）。通过后只读取 `present` 置位的毫秒字段；未置位字段可以
  是未初始化垃圾。封装非法时 create 返回 NULL，数值非法由 Core 在 `start()` 前拒绝。
- 七个旋钮：capacity / startup target / fixed target / floor target / stall peak cap /
  stall decay / stall threshold，全部毫秒口径；置位即胜出对应旧 `jb_*` 字段，显式 0
  也会压掉 legacy（capacity 的 0 是非法值，不是默认哨兵）。`fixed` 与 `floor` 同时
  >0 由 Core 拒绝。
- **JNI 正常路径已切到 v2**（P6c）：`nativeCreateV2` 用固定 9 元 `DoubleArray`
  传 `[version, present, capacity, startup, fixed, floor, stall cap, stall decay,
  stall threshold]`，JNI 侧校验长度/版本/present 后填 `aqua_client_ms_config_t`
  并调用 `aqua_client_create_ex`。负载布局与装配在
  `aqua_core/src/c_api/aqua_capi_jni_config.h`，host `aqua_capi_test` 直接覆盖
  同一份实现（JNI 文件本身只在 Android 编译）。
- 旧 `nativeCreate` / `aqua_client_config_t` **保持冻结**：只有设备上是旧
  `libaqua.so`（没有 `nativeCreateV2`，Kotlin 侧捕获 `UnsatisfiedLinkError`）时
  AquaClient 才回退到它；V2 存在但返回 0（配置被拒）**不回退**，避免毫秒参数被
  静默换成槽/包周期参数。旧 `aqua_client_config_t` 的尾部**不得再追加字段**
  （不是二进制安全）。同样的 `UnsatisfiedLinkError` 捕获也只覆盖
  `nativeCreateV2` 缺失与 `diagnostics()` 取分组失败两处；其它 native 调用不捕获。
- App 的预设/默认值/持久化/UI 已全部毫秒化：**App 内的原始偏好** 0 = core 默认
  （容量 110 / 起步 11 / 断流上限 44 / 衰减 20 ms/s），断流门槛 -1 = auto；发 JNI 前
  统一解析成显式有效值（v2 的 0 不是默认哨兵，见上）。旧槽/包周期偏好只在新键缺失时
  按 `1000×175/48000` 一次性迁移（见 §5.1）。

完整字段与 C API 默认值见 [configuration.md](configuration.md) §8；不要在本文件再维护
第二张 C API 数值表。

### 4.4 诊断与查询通道

- 诊断在 C 头里分为**模块化分组**：每个分组是一个 `LongArray`，`[0] = 本组字段数`，
  其后按声明顺序；加字段只影响本组。App 解码 8 组：state / stream / net / jb / jc /
  playback / ledger / store。
- 扁平 `aqua_client_diagnostics_t` 仍在 C 头中定义（ABI/导出用）；App 不再按扁平下标解码，
  因此“字段总数”不是 App 的耦合点。
- 音频错误不在诊断快照内：独立通道 `aqua_client_get_last_audio_error` +
  `aqua_client_get_audio_error_epoch`。epoch 变化 + 错误非 NONE = 新错误；epoch 变化 +
  NONE = 已恢复（值语义是“正在发生”，不是历史锁存）。
- `nativeGetConnectResult` 返回 `IntArray(7)`：`{sessionId, advertisedUdpPort, encoding,
  channels, sampleRate, frameCount, learnedUdpPort}`；未连接返回 null。advertised /
  learned UDP 地址用单独的字符串查询。
- 设备：`nativeSetPlaybackDevice(handle, int)`（-1 = 跟随系统，其他编码为 `"android:N"`）、
  `nativeNotifyDevicesChanged(handle, IntArray)`（当前输出 sink id 全集）、
  `nativeGetPlaybackDeviceIds`（`[requested, stream]`）。
- JNI 返回的字符串在 `NewStringUTF` OOM 时可能为 null，Kotlin 侧按可空处理。
- 句柄来自 Java `jlong`，可能被伪造/已 destroy；JNI 入口用 magic 做浅校验，不把任意
  非零值当有效指针。

### 4.5 JNI 注册与 R8

- `JNI_OnLoad` 动态注册 `com.aquawius.aqua.native.AquaNative` 的全部 native 方法；
  Kotlin 对象只声明 `external fun`，没有 native 回调（轮询模型）。创建入口有两个：
  `nativeCreate`（v1，冻结）与 `nativeCreateV2`（毫秒负载，正常路径）；两者的
  JNI 签名都由注册表字符串锁定，签名写错即 `RegisterNatives` 失败。
- release 开启 R8；`proguard-rules.pro` 保留 `AquaNative` 全名查找。JNI 方法签名或类名
  改动必须同时改 C++ 注册表、Kotlin 声明与 keep 规则。
- 改过 C++/JNI 后必须重跑 `build_android.ps1` 再打包；Gradle 不会自动重建 native 库。
  只重建一个 flavor 会让另一个 APK 带旧 `.so`；首次调用缺失的新 native 方法会抛
  `UnsatisfiedLinkError`。它是可捕获的 Java 异常，但 Kotlin 只在两处捕获且范围刻意
  收窄：`nativeCreateV2` 缺失时回退 v1、`diagnostics()` 取模块化分组失败时降级为
  null。其余 native 调用（start/stop/state/connect result 等）不捕获，异常会向上
  终止 App。因此改过 JNI 后两个 flavor 都要重建。

## 5. App 行为

### 5.1 轮询与自动重连

- 主界面 `LaunchedEffect` 每 **500ms** 调一次 `controller.poll()`；诊断/连接结果每 **2 个
  tick（约 1s）** 刷新一次（`POLL_TICKS_PER_DIAG`），但音频错误 epoch 每 tick 都读，
  保证错误/恢复当拍可见。
- `AquaService` 另有 500ms 循环刷新音频焦点、MediaSession 与通知内容（内容不变则跳过）。
- core 的终态是 `STOPPED`。若用户没主动断开且“自动重连”开启，Controller 在停止检出后
  **3s** 重建会话；快速失败与慢失败共用同一退避。重连 = destroy 后重新 create，不复用
  已 stop 的句柄。
- App 把上次成功连接的服务器地址、播放窗口参数、名称、UDP 覆盖、日志级别等持久化到
  `SharedPreferences`；连接成功时保存。播放参数自 P6c 起是 **`config_version=2`
  毫秒键**（`playout_capacity_ms` / `playout_startup_target_ms` /
  `playout_stall_peak_cap_ms` / `playout_stall_peak_decay_ms_per_sec` /
  `playout_stall_threshold_ms` / `playout_fixed_target_ms`）；旧 `jb_capacity_slots`
  / `jb_min_target_slots` / `jb_stall_peak_cap` / `jb_stall_peak_decay` /
  `jb_stall_threshold` 只在新键缺失时一次性迁移：
  - 容量/起步/断流上限的旧槽值 × `1000×175/48000` 四舍五入；旧 0 保持“core 默认”；
  - 衰减本来就是 ms/s，原样保留；
  - 旧断流门槛是包周期，一律迁移成 auto（-1），**不**把 5 包换算成 18.2 ms；
  - 旧 `jb_underrun_penalty` 已无实现，忽略。
  `jb_preset` / `jb_custom` 键名保留（枚举项名字是持久化格式）。非自定义模式下
  AquaController 用所选预设重新播种参数，因此不会出现“界面写着 Wi-Fi、数值是 0”的
  首次启动错位。

### 5.2 前台服务、通知与音频焦点

- `AquaService` 是 `mediaPlayback` 类型前台服务；MediaStyle 通知提供“播放/停止”单一动作，
  系统媒体面板/锁屏/蓝牙按键经 MediaSession 回调走同一 Controller。
- 播放时持有 `AUDIOFOCUS_GAIN`（其他音乐 App 自动暂停）；`AUDIOFOCUS_LOSS`（永久丢失）
  断开本端，`LOSS_TRANSIENT` / `LOSS_TRANSIENT_CAN_DUCK` 不打断播放。
- 开启“允许同时播放”时不申请音频焦点，与其他 App 共存。
- Android 13+ 需要 `POST_NOTIFICATIONS` 才能显示通知；没有通知权限时 MediaSession 仍工作。
- Android 12+ 后台启动前台服务可能被系统拒绝（`ForegroundServiceStartNotAllowedException`）。
  代码捕获后只记日志：native 会话不依赖服务，播放可继续，但通知栏可能缺失。这是当前
  已知边界，不是崩溃。

### 5.3 权限

| 权限 | 用途 |
|---|---|
| `INTERNET` | TCP 控制面 + UDP 数据面。 |
| `POST_NOTIFICATIONS` | 通知栏播放控制（Android 13+ 运行时权限）。 |
| `FOREGROUND_SERVICE` / `FOREGROUND_SERVICE_MEDIA_PLAYBACK` | 后台播放保活。 |
| `REQUEST_IGNORE_BATTERY_OPTIMIZATIONS` | 设置页跳系统授权，避免长时后台被限制。 |

没有 `RECORD_AUDIO`：采集未实现。

### 5.4 诊断 UI

- 主页按“音频契约 → 连接质量 → 抖动 → 缓冲 → 目标 → 输出 → 听感”展示指标卡；速率是
  App 层对相邻两次快照差分得到的 `/s`（`RateSampler`），core 只给累计计数。
- 旧 `jitter_control` 组中没有数据源的显示项（欠载补偿、正常/告警水位带、抖动余量、
  收敛路径/限速状态、当前掩盖 run）已从主页移除或换成有来源的字段：避免长期显示 0
  被误读为“闭环在工作/水位在带内”。自适应卡改为展示实际 target/lead 与真实 T_max
  （来自 store 组），不再展示恒 0 的期望值/上下限。
- 高级页有应用日志、网络环境预设与「播放窗口」毫秒参数（缓冲容量 / 起步目标 /
  断流应对上限 / 断流记忆衰减 / 断流判定门槛 / 固定目标）；设置页有日志级别、低延迟、
  自动重连、屏幕常亮、同时播放、电池优化、主题；关于页显示版本与设备信息。预设表
  由旧槽值 × 3.645833 ms/槽换算，0 = core 默认（110/11/44/20 ms/s）、门槛 -1 = auto；
  旧的“卡顿后加固步长”滑块已删除（core 不读取该 C ABI 字段）。
- native 日志用 logcat，tag `aqua`；`log_level` 可调，默认 Info。

## 6. 构建与打包

### 6.1 native 库

前置：`ANDROID_NDK_HOME` 已设置、`VCPKG_ROOT` 可用；在仓库根执行：

```powershell
powershell -ExecutionPolicy Bypass -File aqua_app/aqua_android/build_android.ps1
```

| 参数 | 作用 |
|---|---|
| `-SkipDebug` | 只更新 release 库；debug jniLibs 保留旧文件（改过 JNI 后危险）。 |
| `-SkipRelease` | 只更新 debug 库；release jniLibs 保留旧文件（同上）。 |
| `-CleanVcpkg` | 每个 port 装完即删 buildtrees（CI 冷编译省磁盘）。 |

脚本流程：`cmake --preset android-arm64-{debug,release}` → `cmake --build <build-dir>
--target aqua_capi` → `llvm-strip --strip-debug` → 拷贝
`libaqua.so` 到 `app/src/<debug|release>/jniLibs/arm64-v8a/` → 拷贝并 strip
NDK sysroot 的 `libc++_shared.so` 到 `app/src/main/jniLibs/arm64-v8a/`。

- preset 关键值：`arm64-v8a`、`android-28`、`c++_shared`、Ninja、`arm64-android` triplet、
  `AQUA_BUILD_TEST=OFF`、`AQUA_BUILD_APPS=OFF`、`AQUA_BUILD_C_API=ON`、
  `VCPKG_MANIFEST_FEATURES=""`。完整 preset 表见
  [build_and_release.md](build_and_release.md) §3。
- NDK 版本不在脚本/preset 里硬编码；由 `ANDROID_NDK_HOME` 决定。strip 路径按 **Windows
  宿主**的 NDK 布局（`toolchains/llvm/prebuilt/windows-x86_64`）定位；Linux/macOS 宿主
  不在当前脚本支持范围。
- 只支持 arm64-v8a；没有 armeabi-v7a/x86_64 APK。

### 6.2 Gradle / APK

```powershell
cd aqua_app/aqua_android
.\gradlew.bat assembleDebug
.\gradlew.bat assembleRelease
```

- `minSdk = 28`（Android 9；AAudio 在 26/27 有已知断流问题），`compileSdk` / `targetSdk = 37`。
- `versionName` / `versionCode` 从根 `CMakeLists.txt` 的 `AQUA_VERSION` 字面量派生；
  当前为 0.5.0，`versionCode = major×1_000_000 + minor×1_000 + patch`。Gradle 没有第二个
  版本源。
- release 从 `aqua_app/aqua_android/keystore.properties` 读取签名材料（文件与 keystore
  均不入 git）；文件缺失时回退 **debug 签名**，产物仍可安装，但不是正式签名。
- release 开启 R8 + 资源裁剪；`proguard-rules.pro` 保留 JNI 类。
- AGP 按 buildType 合并 jniLibs：debug/release 各取自己的 `libaqua.so`，
  `libc++_shared.so` 在 `main` 共享。
- APK 产物：`aqua_app/aqua_android/app/build/outputs/apk/<debug|release>/app-*.apk`。
  安装/回归：

  ```powershell
  adb devices
  adb -s <device> install -r app\build\outputs\apk\release\app-release.apk
  ```

- CI 有手动 dispatch 的 Android job（构建两种 native 配置 + 两个 APK）；checkout 没有
  keystore，release APK 是 debug-signed。CI/Release 的完整流程见
  [build_and_release.md](build_and_release.md) §7。

### 6.3 测试边界

- Android preset 关闭 tests/apps，也没有 Android test preset；仓库不在 Android 上跑 ctest。
- `aqua_capi_test` 在 host 上覆盖 C API 版本/枚举/生命周期/初始播放设备，以及 P6c 的
  JNI v2 毫秒负载装配（长度/版本/present/七字段映射；实现与 Android 共用
  `aqua_capi_jni_config.h`）。JNI 各分组字段条数只有 Android 编译期 `static_assert`
  锁定，host 不执行 JNI 函数本身。
- 没有 `app/src/test` 或 `app/src/androidTest`；设备/路由/前台服务/音频焦点只能真机手动
  验证。不要把“APK 构建成功”当成“Android 行为已测试”。

## 7. 当前缺口与已知偏差

1. **采集/服务端未实现**：没有 AAudio capture、没有 loopback、没有 Android server；
   manifest 也没有录音权限。Android 只能作为接收端。
2. **没有自动化测试**：见 §6.3；JNI 运行期行为无 host 覆盖。
3. **P6c 真机验收未做**：本环境没有 Android 设备。两个 native flavor 与两个 APK 都能
   构建，但以下只能在真机确认（USER-VERIFIED）：首启预设是否与界面一致、PCM/Opus
   播放、重连、旧 `jb_*` 偏好升级、固定目标 / 断流门槛 -1 的生效情况。
4. **（已修正）C API `jb_min_target_slots` 注释**：已改为“0 = 由
   `PLAYOUT_DEFAULT_STARTUP_TARGET_MS` 推导”，ABI 不变；汇总见
   [configuration.md](configuration.md) §10.6。
5. **（已修正）App 的槽/包周期文案**：P6c 起高级页/预设/持久化全部毫秒口径，
   旧的“默认 30 槽 / 默认 3 槽 / 1 槽约 3.6 ms”与“卡顿后加固步长”滑块已删除；
   主页诊断仍显示槽（core 诊断契约未变）。
6. **（已修正）扁平诊断字段数注释**：C 头/JNI/Kotlin 注释与 `AQUA_DIAGNOSTICS_FIELD_COUNT`
   现已一致（当前 151 = 116 基础 + 35 尾部）；App 仍使用模块化分组，不以扁平数组
   下标签约。字段语义见 [diagnostics.md](diagnostics.md)。
7. **release 签名可能是 debug 签名**：没有 `keystore.properties` 时仍能产出可安装 APK，
   但不是正式签名；正式分发前必须用正式签名重新打包。
8. **后台前台服务启动可能被拒**：Android 12+ 的限制由系统决定；代码捕获异常并继续 native
   播放，通知栏可能缺失。重开条件是实机出现 FC 或系统回收导致播放中断。
9. **设备跟随依赖 Kotlin 推送**：native 不做 Android 设备枚举，`PlaybackManager::tick`
   在 Android 上是 no-op；Kotlin `AudioManager` 回调/SDK 行为变化会直接影响跟随与回退。
10. **ms 容量的下限依赖会话 ptime**：`aqua_client_ms_config_t` 的 capacity 是毫秒，
    core 连接时按会话 F 换算成槽并要求 4..512 槽；因此很小的容量（例如 15 ms）
    在 10/20 ms 包长的会话上仍可能被拒绝。App 不再有“槽数下限”这种与 ptime 无关的
    硬校验，连接失败原因看 core 日志（`event=client.config_rejected`）。
11. **只支持 arm64-v8a**：没有 32 位或 x86_64 APK；模拟器需要 arm64 镜像或自行改 ABI
    （当前 preset/脚本不提供）。

## 8. 关联文档

- 设备模型、路由与切换预算：[devices_and_switching.md](devices_and_switching.md)
- 客户端播放窗口/掩盖/速率：[client_playback.md](client_playback.md)
- C API 默认值与字段：[configuration.md](configuration.md) §8
- 诊断字段与日志：[diagnostics.md](diagnostics.md)
- 构建、preset、NDK、CI/Release：[build_and_release.md](build_and_release.md)
- C API 只服务 Android 的决策：[decisions.md](decisions.md) §14
- 当前残余与 Android 缺口：[known_issues.md](known_issues.md) §7
