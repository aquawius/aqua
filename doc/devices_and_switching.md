# Aqua 设备与切换

本文件描述当前采集/播放设备的管理边界、格式协商与切换事务：设备值对象、两根路由轴、 WASAPI/AAudio
后端契约、采集与播放切换的差异、预算与重试、以及“什么会重置、什么不会”。
系统级线程与所有权见 [architecture.md](architecture.md)；服务端采集/发送细节见
[server_audio_path.md](server_audio_path.md)；客户端窗口/控制细节见
[client_playback.md](client_playback.md)。

> 本文件不把设备切换写成“重连”或“重新协商”：设备切换是会话内的本地端点替换。会话、格式、
> 时间线、seq/SSRC 不因设备切换重建。
>
> **状态口径**：控制/播放验收已 CLOSED；产品 miss 预算仍 OPEN（代表性实网约 26/min，采集侧
> 约 54%、网络侧约 46%，是用户接受的残余）；网络侧、采集侧、输出侧的稳定化均未启动。
> 设备切换不是这些 miss 的修复手段；完整口径见 [status.md](status.md)。

## 1. 概念分离

| 概念               | 回答的问题                       | 类型/位置                                                 |
|--------------------|----------------------------------|-----------------------------------------------------------|
| 设备（device）     | 当前系统里有哪些端点、哪个是默认 | `AudioDevice` / `AudioDeviceManager`                      |
| 路由请求（route）  | 这条流绑到哪个端点、路由权归谁   | `AudioRoute`（给 backend 的请求）                         |
| 路由策略（policy） | 意图归谁、钉住的设备丢了怎么办   | `RoutePolicy`（manager 的决策状态）                       |
| 切换事务（switch） | 如何安全地把旧流换成新流         | `CaptureManager` / `PlaybackManager` 的 `stop → start` 链 |

`AudioRoute` 与 `RoutePolicy` 是两根正交的轴：前者是请求，后者是决策；同一条“钉住蓝牙”的流，采集侧要求丢失即
Fatal，播放侧要求降级到系统默认。这个差异由 `RouteLossAction` 显式表达，不再靠两个同名不同义的枚举值隐含。

## 2. 设备模型与平台入口

### 2.1 值对象

- `AudioDeviceId` 是不透明标识：同一平台会话内对同一设备稳定，可用于相等比较与缓存；跨会话、跨平台、跨机器无稳定性保证，也不可比较。设备选择
  **不持久化**。
- `AudioDevice` = `id + name + direction + is_default`，不持有任何平台对象或音频流。
- `AudioDeviceDirection` = `INPUT` / `OUTPUT`；`NONE` 只是未初始化哨兵，枚举/解析不会返回它。
- `AudioDeviceManager` 对外提供五类查询：`enumerate(direction)`、`default_device(direction)`、
  `default_format(direction, requested)`、`resolve(direction, requested)`、
  `supports_format(direction, device_id, format)`（另有控制面用的 `enumerate_checked()`）。它不持有音频流，不触碰实时线程。
- `CaptureManager` 在候选 `start_stream` 解析设备后、调用 backend `start()` 前，若会话格式已钉死，会先用 `AudioDeviceManager::supports_format` 做预检：明确不支持直接按 `FormatUnsupported` 失败，查询失败（除 `NotSupported` 表示查询不可用）按该错误失败，`NotSupported` 按未知放行给 backend 的最终严格检查。这样候选链无需先打开一个必然被拒绝的 backend 流，同时保留 backend 的最终校验。
- `requested == nullopt` 表示“由当前平台选择该方向的默认设备”。
- `supports_format` 是跨后端的格式能力查询，语义固定为严格原生格式：
    - `true`：后端能在该方向以**精确请求格式**（encoding + channels + sample_rate 完全相等）启动流，不依赖系统/引擎的隐式重采样或声道转换；
    - `false`：后端明确答复不支持该格式（WASAPI 的 S_FALSE 引擎重采样也算 false）；
    - 返回 `AudioError`：查询本身无法完成（`InvalidArgument` / `DeviceNotFound` / `BackendFailed` / `NotSupported` 等）。调用方**必须区分错误与 false**，不得把查询失败当成“不支持”而静默换设备或降级。
    - `device_id` 必须是具体端点 id：空 id / 未知 id 沿 `resolve()` 的映射返回 `InvalidArgument` / `DeviceNotFound`，不会隐式回退到默认设备。
    - 基类默认实现返回 `std::unexpected(AudioError::NotSupported)`，表示该后端没有能力查询（目前为 AAudio）；调用方应把 `NotSupported` 当作“未知/查询不可用”，其余错误按查询失败传播。该默认值保证历史 mock/stub（只实现必需虚函数）无需改动即可编译且行为不变。

### 2.2 Windows（WASAPI）

- 枚举/默认设备走 `IMMDeviceEnumerator`；`resolve` 会把显式 id 转成 `IMMDevice` 并校验方向。
- `default_format` 返回端点的 shared-mode **混音格式**（`GetMixFormat`）对应的 `AudioFormat`。它不启动音频流，仅用于启动期格式探测与诊断。
- `supports_format` 复用 `resolve()` 解析设备，激活 `IAudioClient` 后调用 `IsFormatSupported(AUDCLNT_SHAREMODE_SHARED, ...)` 做严格判断：只有 `S_OK` 返回 `true`；`S_FALSE`（引擎可用 closest match 重采样）与 `AUDCLNT_E_UNSUPPORTED_FORMAT` 返回 `false`；方向/格式非法返回 `InvalidArgument`，空/未知设备沿用 `resolve()` 的 `InvalidArgument`/`DeviceNotFound`，其余 HRESULT（COM/激活/查询失败）按 `wasapi_error.h` 映射返回 `AudioError`。
- 设备 id 是 WASAPI endpoint id；控制面使用 `enumerate_checked()`，COM 初始化、enumerator 创建、`EnumAudioEndpoints` 或
  `GetCount` 失败返回 `AudioError`，按“本次无信息”处理；成功返回的零设备列表仍是有效空集。`enumerate()`
  保留给展示/CLI，失败时返回空列表。
- 桌面 client GUI 每 5 s 枚举一次；枚举失败时保留上次成功快照和用户选择，不向 core 推送空集，并在界面显示节流后的错误。

### 2.3 Android（AAudio）

- Android 没有可用的 native 设备枚举 API：`enumerate` 返回一条 `id` 为空的合成“System Default” 条目，`default_device`
  同样返回空 id；`default_format(OUTPUT)` 返回 `InvalidArgument`，
  `default_format(INPUT)` 返回 `NotSupported`（采集未实现）。
- 显式播放设备 id 采用 `"android:N"` 编码（N = Java `AudioManager` 的设备 id，非负）。`resolve`
  只接受这种格式；其它格式返回 `DeviceNotFound`。`-1`（`AAUDIO_UNSPECIFIED`）不得作为钉住 id。
- 设备发现/变更通知留在 Kotlin 层（`AudioManager.getDevices()`），core 不建 native 设备注册表； Kotlin 经 C API/JNI
  把当前输出设备快照推给 `ClientRuntime::notify_devices_changed`。
- `supports_format` 不 override，沿用基类默认的 `NotSupported`：AAudio 不暴露端点格式查询，系统 SRC 也不可预判，调用方不得把它当成 `false`。
- AAudio 的 `setDeviceId` 只对外接 USB/蓝牙等设备可靠；内建设备的路由可能仍由平台策略决定（见 §9）。

### 2.4 Linux（PipeWire）

- 设备来自 `Audio/Sink`、`Audio/Source` 节点；`id` 是 `node.name`，`name` 是 `node.description`。默认设备读取
  WirePlumber `default` metadata 的 `default.audio.sink` / `default.audio.source`；metadata 完全不可用时才按
  `priority.session` 兜底，metadata 指定了不存在的默认节点时返回“无默认”，不伪造默认设备。
- `default_format` 查询目标节点全部 `SPA_PARAM_EnumFormat` 对象并按独立能力组合校验默认值（如 `S32LE/2ch/48k`），
  不再硬编码；节点未暴露可解析能力时回退 `F32/2ch/48k` 并告警，PipeWire 会话查询失败则返回错误。
- 采集严格校验请求格式是否在 `EnumFormat` 支持集合内，不支持返回 `FormatUnsupported`；流设
  `stream.dont-remix=true`。节点未暴露可解析能力时按兜底格式允许通过。
- `supports_format` override 基类接口，按节点 `SPA_PARAM_EnumFormat` 做严格原生检查（节点未暴露可解析能力时返回 `true` 保持 best-effort）；查询失败（`BackendFailed`/`PermissionDenied` 等）按 `AudioError` 传播。采集启动经基类 `AudioDeviceManager::supports_format` 调用，不再 `dynamic_cast` 到具体管理器；若结果为 `NotSupported`（非 PipeWire 的 stub/mock 管理器），按“查询不可用/未知”放行并继续，其余错误与 `false` 语义保持原样。
- 播放按会话格式打开，由 PipeWire graph 做必要转换；不要求设备原生格式。
- 后端只做单条流：启动时把解析出的端点通过 `target.object + node.dont-fallback + node.dont-reconnect` 绑定
  （跟随系统时绑定启动时解析到的当前默认），丢失即后端失败；后续跟随默认变化与回退由 CaptureManager /
  PlaybackManager 的轮询、候选链与重启事务完成，不依赖流自动换端。采集侧候选链不支持即收敛到 Fatal；播放侧
  由 PlaybackManager 候选链回退默认。设备 ID/运行说明见 [linux.md](linux.md)。

## 3. 两根路由轴

### 3.1 `AudioRoute`（请求）

```cpp
enum class AudioRouteAuthority { System, Application };
struct AudioRoute { AudioRouteAuthority authority; std::optional<AudioDeviceId> device; };
```

- `System`：平台持有路由权，并保留后续改路由的权力。WASAPI 用默认 endpoint；AAudio 不调用
  `setDeviceId`。
- `Application`：把流绑定到 `route.device`。WASAPI 使用显式 endpoint；AAudio 调用 `setDeviceId`。
- `endpoint_request()` 只会把 `Application + 非空 device` 交给 backend；跟随系统时 **刻意**不带 id，让平台默认策略继续生效。
- 跨平台推论：流一旦绑定到具体端点，系统默认输出变化不会移动它。

### 3.2 `RoutePolicy`（决策）

```cpp
enum class RouteIntentOwner { None = 0, Application = 1, User = 2 };
enum class RouteLossAction { FallbackToSystem, Fatal };
struct RoutePolicy { RouteIntentOwner owner; RouteLossAction on_loss; optional<AudioDeviceId> intent; };
```

| 归属                              | 语义                               | 丢失动作                                 | 设备回归是否自动切回 |
|-----------------------------------|------------------------------------|------------------------------------------|----------------------|
| `None`（`follow_system`）         | 跟随系统默认，无钉住意图           | 采集侧候选链（耗尽才 Fatal）；播放侧降级 | 无意图可回           |
| `Application`（`prefer_current`） | App 自动钉住首流实际落点；“别乱跑” | 降级到系统默认                           | **否**（非 sticky）  |
| `User`（`preferred_device`）      | 用户手选/启动配置指定              | 采集侧 Fatal；播放侧降级                 | **是**（sticky）     |

采集侧没有 `Application` 归属：server 无 UI，没有“保持当前实际设备”的用户语义；运行期也没有手动切换入口，sticky 意图就是启动配置值。

- `intent` 是 sticky 目标；fallback 降级 **不覆盖**它。`restart_target(actual)` 的推导：
    - `None → nullopt`（跟随系统默认）；
    - `Application → intent`，读不到则退回 `actual`（首流实际落点）；
    - `User → intent`。
- `auto_returns()` 只对 `User` 为真：设备回归自动切回；`Application` 不会。
- 诊断标签/编码是对外契约：`follow_system`/`prefer_current`/`preferred_device` 与
  `RouteIntentOwner` 的数值绑定，C API/Kotlin 镜像，不得重排。
- 采集侧 `CaptureManager::kLossAction = Fatal`，播放侧 `PlaybackManager::kLossAction =
  FallbackToSystem`；两端不对称是产品决定，不是遗漏。

### 3.3 起步路径

- 采集：`source`（input/loopback）方向固定；路由来自 `config.capture.route`。`device` 为空 = 跟随系统该方向的默认；有值 =
  `User` 钉住。采集候选必须解析到与 source 对应的方向（loopback 在 OUTPUT 方向解析）。
- 播放：`config.playback.route` 为空 = 跟随系统（`None`）；有值 = `User` 钉住。连接属性
  `playback_prefer_current` 为真时，首流成功后回读实际落点，把策略升级为 `Application` 并把 route 改成 pin；读不到落点时保持
  `None`，退化为跟随系统的 restart 语义。
- 播放起步时若钉住的设备打开失败：以系统默认重试一次（“永不主动静音”），成功后补装 sticky
  `User` 意图（`adopt_user_intent`），使自动切回/诊断与运行期 fallback 一致；重试失败才整体启动失败。采集侧没有这个兜底：钉住的采集设备不可用即
  Fatal。

## 4. 格式协商

### 4.1 会话格式不可变

- 会话格式（采样率/声道/编码）在采集启动时钉死，会话内不重协商、不转码、不由服务端通知改变。
- 改变格式 = 新建 runtime/新会话；设备切换 **不**改变会话格式。
- 采集候选、播放候选都必须按会话格式工作；这是“会话存活、格式不可变、端点可替换”三条原则在设备层的落点。

### 4.2 采集侧：严格原生格式

- `CaptureManager` 在首流成功后把实际格式钉进 `active_config_.format`；后续每个成功候选都复核
  实际流格式，必须与钉住的格式完全一致（encoding + channels + sample rate 严格相等），否则该候选按 `FormatUnsupported`
  失败并尝试下一个候选。
- WASAPI 采集用 `IsFormatSupported` 时 **只接受 S_OK**；S_FALSE（引擎可用 closest match 重采样）
  也视为不支持。理由：采集到被系统重采样过的音频会与会话格式不符，而采集侧不做格式转换。
- PipeWire 采集同样严格原生：按目标节点 `SPA_PARAM_EnumFormat` 校验 format/rate/channels，不支持直接
  `FormatUnsupported`，并设置 `stream.dont-remix=true`；节点能力不可解析时退回固定默认格式。
- Opus 会话的“会话格式”是 48k，但采集设备仍按自己的原生格式打开；原生编码不是 s16/f32（如 S32/S24/U8）时，
  采集线程先做位深归一化到 F32；设备采样率 ≠ 48k 时，再由 **采集线程内的流式 SRC**
  （§server_audio_path）转换成会话率。SRC 不属于设备格式协商，切换候选时不重建；PCM 会话不做转换。
- 候选链耗尽 = 没有设备能原生支持会话格式 → `Fatal`，Server 终止会话；不会静默换到不兼容设备。

### 4.3 播放侧：会话格式打开，端点差异由引擎/映射处理

- 播放流按 **会话格式**打开，客户端不做采样率转换（速率环的分数重采样只修时钟漂移，不是格式转换）。
- WASAPI 共享模式：请求格式与端点混音格式不同是允许的。`IsFormatSupported` 返回 S_FALSE 时引擎会重采样；只有 FAILED 才是
  `FormatUnsupported`。当端点混音采样率/声道数与会话不同时，启动日志明确写出
  `event=client.device_mix device_sample_rate_hz=… session_sample_rate_hz=…`
  （引擎在重采样，那段转换延迟不在账本里），`AudioStreamInfo.engine_resampling` 记录该事实。
- AAudio：打开后回读实际 format/channels/sample_rate；encoding 与 channels 必须与请求完全一致，否则 `FormatUnsupported`
  。sample_rate 可不同，由 AAudio/系统做 SRC；AAudio 不查询端点格式，也不做应用侧转换。
- PipeWire：按会话格式打开，由 graph 的 `audioconvert`/`resample` 完成必要的格式、采样率或声道转换；
  不做设备原生格式校验，也不做应用侧 SRC。
- `PlaybackFormatStage` 只支持 identity 与 mono→stereo（同采样率、同编码、1→2 声道）；其它几何映射在启动期
  `FormatUnsupported`，不会在 RT 路径上临时转换。当前生产装配按会话格式打开播放流，stage 实际是 identity；mono→stereo
  是已实现但非默认装配的分支。
- 播放候选切换时，`PlaybackManager` 只按 `active_config_` 重开同一会话格式的流；不会为候选设备重新协商格式。

### 4.4 缓冲与格式是两层

- `frames_per_buffer` 是 **设备 I/O 粒度**（一次 callback 的帧数），不是网络包 F。两者唯一交汇点是几何地板
  `ceil(callback_frames / F) + ...`（见 [client_playback.md](client_playback.md)）。
- WASAPI：`frames_per_buffer == 0` 表示取 `IAudioClient3` 的最小引擎周期（INPUT）或引擎默认周期（loopback 只能如此）；非 0
  会折算到 `[min_period, max_period]` 内的 fundamental 倍数。
- AAudio：`frames_per_buffer == 0` 表示不设置容量，由 AAudio 按 performance mode 决定；非 0 只设置
  `setBufferCapacityInFrames` 上限，实际 buffer size 由 AAudio 决定（本后端不调用
  `setBufferSizeInFrames`）。
- WASAPI 播放的 `endpoint_padding_periods`（默认 1.5）控制端点缓冲水位；它与播放窗口的 T 是两层独立延迟：调小端点 padding
  降低设备层延迟，但也减少设备欠载裕度。

## 5. 切换事务

### 5.1 共享不变量

两侧共用同一套事务骨架与结果词汇（`SwitchOutcome`/`SwitchResult`）：

1. **Session alive**：切换不触碰控制面/UDP/session。
2. **Format immutable**：切换必须保持会话格式，无转码、无重协商。
3. **Endpoint replaceable**：采集流/播放流生命周期与会话生命周期独立。
4. **Timeline continuous**：seq/timestamp 不因切换重置；采集时间线/块环、播放 PacketStore/ 播放头都不重建。
5. **break-before-make**：`stop()` 同步 join 旧音频线程，返回后旧回调不再访问共享缓冲；唯一生产者/消费者在此交接。
6. **流事件带 generation**：backend 每次成功 `start()` 递增 generation；manager 只放行当前 generation 的事件，teardown
   期间的旧流临终事件被计数后丢弃。

### 5.2 事务步骤

```text
Switching
  → active_generation = kNoStreamGeneration   // 先撤销对旧流的认领
  → 捕获 previous_active_device（必须在 stop 前读）
  → backend->stop()（同步 join；旧回调不再运行）
  → 按候选链依次 start 候选
  → 首个成功 → Running；链耗尽 → Fatal / RetryPending
```

- 候选链形态由“目标是否有值”和“意图归属”决定，见 §5.3/§5.4。
- 成功结果按成功候选的角色判定：首候选一次成功 = `Switched`；落在先前实际设备 =
  `RolledBack`；显式候选全败后落系统默认 = `FellBackToSystem`；链耗尽 = `Fatal`；播放侧挂起回滚重试 = `RetryPending`
  （中间态，终态仍收敛到 `RolledBack` 或 `Fatal`）。
- `SwitchResult.duration_ms` 是 `stop → 候选链 → start` 的墙钟总耗时，用于识别被 join/open 拖住的切换。
- 播放侧 `switch_seq` 每笔事务递增一次（成功/回滚/兜底/链耗尽都算），用于区分“又切了一次”与 “结果值恰好相同”；采集侧没有这个序号（无
  UI 需要）。

### 5.3 采集切换

- 触发：
    1. backend 事件 `DeviceDisconnected`（设备拔出/失效）→ 置待处理标志，控制线程执行
       `restart_on_error()`；
    2. `DeviceSetPoller` 确认“正在采集的设备已不在集合中” → eager `restart_on_error()`；
    3. 跟随系统时，系统该方向的默认设备变化 → `tick()` 内 `switch_to(nullopt)` 跟随。
- 候选链：
    - 跟随系统（`None`）：去重后的 `[target(nullopt), previous_active_device]`（末项
      `nullopt` 通常与 target 相同而被去重，因此实际回滚候选是 previous）；
    - 钉住（`User`）：`[target(intent)]`，无回滚、无系统默认兜底。设备不可用 → 链耗尽 →
      `Fatal` → Server 停止（“只要这个设备的数据”，绝不静默换源）。
- 触发源白名单：只有 `DeviceDisconnected` 驱动切换；其它后端错误仍保持 `Degraded` 语义。不能用“静音/低能量”等音频特征推断设备失效——“活着但无声”是
  loopback 的合法稳态。
- 防抖：错误驱动 restart 与默认变化跟随 **各自独立**计数（对称播放侧）。 **错误驱动**耗尽预算按链耗尽处理（Fatal）；
  **默认跟随**耗尽只限速本窗口，当前设备上的流仍是好的，只是不再跟随，窗口滚过后继续（`event=capture.follow_suppressed`，不
  Fatal、不占用错误预算）。两者共享计数会让用户连拨三次系统默认输出就把错误预算烧光，之后一次真实设备错误直接停服。
- 采集没有自动切回：钉住丢失即 Fatal，不存在“降级后等设备回来”的中间态；跟随系统的默认变化由轮询继续跟。
- 切换期间旧流 stop、新流 start 之间没有生产者。`CaptureManager` 调用一次 producer-gap hook：
  `ServerRuntime` 执行 `CaptureTimeline::close_stream()`，丢掉旧墙钟锚点；新流首块重新锚定。这不是源内容缺口，不生成
  skip/marker。

### 5.4 播放切换

- 触发：
    1. backend 事件属于设备丢失（`DeviceDisconnected/DeviceUnavailable/DeviceNotFound`）→ 控制线程执行
       `restart_on_error()`（事件线程只置标志并 `wake_control`，不执行 stop/start）；
    2. `DeviceSetPoller` 确认活跃输出设备消失 → eager restart；确认设备集合变化 → 按归属决策；
    3. 仅 `None` 归属时，`tick()` 比较系统默认输出与当前实际设备，变化则内部跟随；
    4. 用户显式 `set_playback_device(target/nullopt)`；
    5. `User` 意图设备回归且当前不在其上 → 自动切回；
    6. `None` 归属下新增输出设备 → 若默认确实变化则跟随（避免无关设备触发一次 stop/start）。
- 候选链：
    - 显式 target：`[target, previous_active_device, system_default]`，去重；首个成功；
    - `nullopt`（自动/用户跟随）：单候选直达当前系统默认，不回滚 previous（旧设备正是要离开的那个；回滚只会延迟失败并引发横跳）。
- 链末兜底：显式 target 的候选链全部失败且错误是瞬时的（`DeviceUnavailable`/
  `DeviceDisconnected`/`BackendFailed`）时，不立即 Fatal，而是挂起“回滚到上一设备”的有界重试：
  `RetryPending`，状态保持 `Switching`，由 500ms supervision tick 分次驱动（4 次，退避 200ms × n；实际间隔取 max (tick,
  backoff)），成功即 `RolledBack`，仍失败或错误非瞬时才
  `Fatal`。这修的是移动端“换个设备把整条连接搞断了”的形态，不改变“最终失败才 Fatal”的语义。
- 预算分流（见 §6.3）：设备丢失 10s/3；默认跟随独立 10s/3（耗尽只暂停跟随，绝不 Fatal）；路由未稳定（settle）5s/8，最小间隔
  200ms，400ms 内“起来就死”判 settle；settle 耗尽降级到系统默认并消费一次设备丢失预算，两级都耗尽才
  Fatal。降级目标自身打不开时不是一次即终态：同样挂起 `RetryPending`，由 tick 按退避重试 **同一个系统默认目标**，每次尝试各取一
  unit 设备丢失预算——普通跟随（非降级）仍保持单候选直达、失败即 Fatal，因为它的语义是 “旧设备正是要离开的那个”，回滚只会延迟失败。
- 播放侧没有 producer-gap hook：切换是替换消费者，PacketStore/播放头/seq 保留；切换空档由
  播放窗口的渲染断流判定/缺槽掩盖吸收（见 [client_playback.md](client_playback.md)）。

### 5.5 采集 vs 播放：差异一览

| 维度           | 采集（Server）                                                     | 播放（Client）                                               |
|----------------|--------------------------------------------------------------------|--------------------------------------------------------------|
| 替换的角色     | 生产者                                                             | 消费者                                                       |
| 丢失动作       | `Fatal`（绝不换源）                                                | `FallbackToSystem`（永不主动静音）                           |
| 候选链         | 跟随系统：[默认(新), previous]（末项默认常被去重）；钉住：[intent] | 显式 target：[target, previous, 默认]；跟随：单候选默认      |
| 自动切回       | 无（钉住丢失即 Fatal）                                             | `User` 意图设备回归自动切回；`Application` 不切回            |
| 重试预算       | 错误 restart 10s/3；默认跟随独立 10s/3                             | 设备丢失 10s/3；默认跟随独立 10s/3；settle 5s/8 + 200ms 节流 |
| 链末兜底       | 无（直接 Fatal）                                                   | tick-paced 回滚重试（4 次，`RetryPending`）                  |
| 切换空档处理   | 时间线 `close_stream()` 重新锚定；接收端 JB 吸收                   | 不清 store/播放头；渲染断流判定/掩盖吸收                     |
| 运行期手动切换 | 无入口（server 无 UI）                                             | `set_playback_device`（用户选择）                            |
| 状态维度       | `CaptureSwitchState`                                               | `PlaybackState`                                              |

## 6. 触发路径、轮询与预算

### 6.1 设备事件推送

- Android：Kotlin `AudioManager` 回调 → C API/JNI → `ClientRuntime::notify_devices_changed`
  → 1s 合并窗口（首份通知钉死 deadline，窗口内只覆盖快照，最新快照胜出）→ 控制线程
  `poll_control` 到期消费 → `PlaybackManager::on_devices_changed`。
- Windows：`notify_devices_changed` 没有生产调用者；设备集合由 `DeviceSetPoller` 轮询驱动。
- 合并窗口的意义：蓝牙连接风暴/一次用户拨动会触发多次 add/remove；到期只决策一次，避免连续 stop/start 与预算被烧光。

### 6.2 设备集合轮询

`DeviceSetPoller` 每 500ms（控制 tick）采样一次：

- **去抖**：连续 2 次采样一致才上报变化（约 0.5–1s 确认延迟），避免 WASAPI 转换期瞬时枚举不全被误判成设备被拔；枚举顺序不作为判据（排序后比较）。
- **无信息门控**：原始列表含空 id 项而过滤后为空 ⇒ 平台无枚举信息（Android 合成条目），返回 `nullopt`
  ，不去抖、不上报、不冲掉基线。原始空列表（WASAPI 真零设备）是 **有效空集**，正常上报（`present=[]`）——全拔时活跃设备必消失，采集侧据此主动
  Fatal。
- 首次上报是基线，`added/removed` 均为空；不会把连接初期的初始设备列表当成“新增设备”。
- 采集侧只回答“正在采集的设备是否还在”；播放侧复用同一份 `on_devices_changed` 决策（活跃设备消失 / 跟随系统新增 / User
  回归切回 / Application 只响应消失）。
- 推送与轮询并存且不互斥；Android 上轮询恒为“无信息”，不会出现两个生产者同时喂决策。

### 6.3 预算与终态

| 预算                     | 常量                         | 适用                                                                    | 耗尽后果                                                                                                                     |
|--------------------------|------------------------------|-------------------------------------------------------------------------|------------------------------------------------------------------------------------------------------------------------------|
| 采集错误 restart         | 10s 窗口 3 次                | 错误驱动 restart                                                        | `Fatal`（无 capture 的会话语义上无意义）                                                                                     |
| 采集默认跟随             | 10s 窗口 3 次                | 内部跟随系统默认（独立计数）                                            | 只限速本窗口，流继续在当前设备；绝不 Fatal                                                                                   |
| 播放设备丢失             | 10s 窗口 3 次                | 错误驱动 restart                                                        | `Fatal`                                                                                                                      |
| 播放默认跟随             | 10s 窗口 3 次                | 内部跟随系统默认                                                        | 只暂停本窗口跟随，流继续在当前设备；绝不 Fatal                                                                               |
| 播放路由未稳定（settle） | 5s 窗口 8 次，最小间隔 200ms | 流在 400ms 内“起来就死”                                                 | 降级到系统默认并消费一次设备丢失预算；降级目标失败时按 tick 退避重试同一目标（每次各计一次设备丢失预算），两级都耗尽才 Fatal |
| 播放链末回滚             | 4 次，200ms × n，tick pacing | 显式 target 链耗尽且瞬时错误；settle 降级目标（系统默认）失败且瞬时错误 | `RolledBack` / `FellBackToSystem`（成功）或 `Fatal`（超限/非瞬时/设备预算耗尽）                                              |

- 预算窗口只在控制线程访问，与生命周期串行。
- 用户显式 `set_playback_device` 重置设备丢失与 settle 两套预算，不计数。
- “默认跟随”与“设备丢失”必须分开：用户连拨三次默认设备不应把客户端打死。
- `Fatal` 是 manager 的终态，不是 runtime 状态：supervision 观察到后在 ≤500ms 内 stop runtime。
  `Running + Fatal` 是短暂共存，不是正常运行态。

## 7. 什么重置、什么不重置

| 对象                               | 采集切换                                                 | 播放切换                                                        |
|------------------------------------|----------------------------------------------------------|-----------------------------------------------------------------|
| session/控制面/UDP                 | 不重置                                                   | 不重置                                                          |
| 会话格式/SSRC/流表                 | 不重置                                                   | 不重置                                                          |
| seq/媒体时间线                     | 不重置                                                   | 不重置                                                          |
| 块环/时间线                        | 保留；`close_stream()` 清墙钟锚点，新流首块重锚          | 不适用                                                          |
| 采集时间线统计                     | 时间线累计保留；backend 的 per-run 统计在 `start` 内重置 | 不适用                                                          |
| PacketStore/播放头/epoch           | 不适用                                                   | **保留**；设备切换本身不清空，只有显式重锚/渲染断流/Resync 会动 |
| JitterEstimator/SourceClockTracker | 不适用                                                   | 设备切换**不** reset（Resync 才有 per-stream reset）            |
| backend 流                         | stop → start；generation 递增                            | stop → start；generation 递增                                   |
| active_device/路由意图             | 更新实际设备；sticky 意图不变（采集无自动切回）          | 更新实际设备；fallback 不覆盖 sticky 意图                       |
| 预算窗口                           | 自动 restart 计数；跟随限速可重置窗口                    | 用户显式选择重置两套；跟随额度独立                              |
| 挂起回滚                           | 无                                                       | 新事务/start/stop 清空；`tick` 是唯一驱动者                     |
| PushGate/Resync                    | 不涉及                                                   | 设备切换**不碰** gate；只有 Resync 触碰                         |

关键结论：设备切换允许出现包空档，但 **禁止** seq 重置/时间轴重置/会话重建；播放侧不因切换清空窗口或重新 pre-roll。

## 8. 后端契约

### 8.1 通用

- `start()` 成功前不触发回调；`stop()` 返回时保证回调不再运行（join 音频/事件线程）。
- 回调是 `noexcept`；block/pull 回调在实时线程上，禁止锁/分配/IO/睡眠；事件回调在 backend 内部线程，必须快速返回，且不得在其中调用
  `stop()/start()`。
- 每次成功 `start()` 递增 generation；所有事件带 generation，manager 过滤旧流事件。
- 运行期错误经事件回调投递，不在回调线程执行事务；设备事务只在控制线程执行。
- 后端不合成内容样本、不做格式协商之外的转换（采集侧不做重采样；播放侧在会话格式上打开）。唯一例外是 WASAPI `SILENT`
  packet：payload 内容未定义，后端必须提供数字静音缓冲，但这不是时间线补偿，也不代表“源产生了内容”。

### 8.2 WASAPI 采集

- loopback 使用 `AUDCLNT_STREAMFLAGS_LOOPBACK` + 事件驱动；`IAudioClient3` 低周期只对 INPUT 生效（loopback 带该 flag
  会被判非法，且同一对象后续旧式 Initialize 也会失败）。
- 采集线程 MMCSS：Pro Audio → Capture → 默认优先级，降级有日志。
- 静默检测：20ms 事件等待超时；连续两个周期无真实 packet 判 Quiescent；只上报，不合成样本。
- 停止时先置 stop_event 唤醒等待，再 join 音频线程与事件线程，最后关闭句柄；自连接场景跳过对自身的 join，但仍 join 另一个线程。
- `info()` 用互斥快照，restart 窗口内不会读到撕裂值。

### 8.3 WASAPI 播放

- 共享模式事件驱动；`IAudioClient3` 可用时尝试最小/选定引擎周期，失败回退旧式
  `Initialize`（两次调用 flag 集必须一致，否则回退会变成死代码）。
- 格式协商接受 S_OK 与 S_FALSE（引擎可重采样），仅 FAILED 拒绝；是否重采样由真正的
  `GetMixFormat` 判定，不能用 `closest_match` 判（会判反）。
- 端点缓冲水位由 `endpoint_padding_periods` 控制；`output_buffering_frames` 暴露当前端点缓冲中的帧数，供诊断与渲染断流阈值使用。
- `stop()` 同步 join 回调线程；`stream_info()` 提供实际设备、引擎周期、混音格式、回调/欠载统计。

### 8.4 AAudio 播放

- `low_latency` 为真时请求 `AAUDIO_PERFORMANCE_MODE_LOW_LATENCY`；若 `openStream` 返回
  `AAUDIO_ERROR_UNAVAILABLE`，自动以 `PERFORMANCE_MODE_NONE` 重试一次（有日志），避免因性能模式请求失败直接判死。
- 路由权威为 `System` 时不调用 `setDeviceId`；为 `Application` 且 id 是 `"android:N"` 时调用。
- 打开后回读 format/channels/sample_rate：encoding/channels 必须精确匹配，sample_rate 允许系统 SRC；`device_id` 回读为空表示
  `UNSPECIFIED`（跟随系统），不能作为钉住 id。
- AAudio 的 `frames_per_buffer` 只作为容量上限；实际 buffer size 由 AAudio 决定，本后端不设置。
- error callback 与 `close()` 不同步：回调 `user_data` 只携带 generation，通过
  `(AAudioStream*, generation)` 注册表取得 `shared_ptr<StreamState>`，不访问 `StreamSlot`
  或裸 `self`。stop 先 retire 状态并移除注册项，再关闭 data stream；已取到状态的迟到回调由 active 门控静默丢弃。致命错误经事件回调投递到控制线程。

### 8.5 PipeWire 采集/播放

- 设备格式来自节点全部 `SPA_PARAM_EnumFormat` 对象的 SPA Choice 默认值；每个对象保持独立能力组合，避免
  跨 format/channels/rate 误组合。capture 严格校验格式支持集合并设 `stream.dont-remix=true`；playback 允许 graph 转换。
- capture 支持未显式格式时用设备默认格式；节点能力不可解析时兜底 `F32/2ch/48k` 且放行（best-effort）。
- 采集空闲检测使用 data loop 上的定时器（20ms tick / 40ms quiescent，source 的创建/销毁在 data loop 上同步执行），
  与 process 回调同线程串行；启动即建立静默基线；ERROR / 非主动 UNCONNECTED / core error 走设备丢失事件路径。
- PipeWire 的 `target.object + node.dont-fallback + node.dont-reconnect` 用于绑定启动时解析出的端点（含跟随系统
  解析到的当前默认）；播放失败由 PlaybackManager 候选链回退，采集候选链不支持即收敛到 Fatal。

## 9. 已知残余与边界

以下不是“以后优化一下”的待办，而是当前实现/平台事实；文档不得写成已解决。

1. **Android/macOS 没有采集**：`create_capture()` 在这两个平台返回 `nullptr`；Android Server 无法启动采集会话，AAudio 只用于播放。Linux 使用 PipeWire 采集/播放。
2. **Android 没有设备枚举**：native `enumerate` 只返回合成空 id 条目；真实设备列表由 Kotlin
   `AudioManager` 推送。因此 `DeviceSetPoller` 在 Android 上恒为“无信息”，设备跟随只能由推送驱动；`tick()` 的默认设备比较在
   Android 上也是 no-op。
3. **AAudio `setDeviceId` 对部分设备不可靠**：内建设备的路由可能仍由平台策略决定；显式钉住 USB/蓝牙更可靠。设备 id 的
   `"android:N"` 语义只在当前会话/进程内有效。
4. **采集格式严格**：候选设备必须原生支持会话格式（WASAPI capture 连 S_FALSE 都拒绝；PipeWire 按节点
   `EnumFormat` 校验，节点能力不可解析时 best-effort 放宽）。跟随系统时，不支持该格式的新默认设备会先回落
   previous；previous 也不可用才会链耗尽 → Fatal。这是“格式不可变”的代价，不是 bug。
5. **loopback 引擎周期**：约 10ms 的引擎默认周期是采集侧硬地板；采集设备切换不能降低它。
6. **切换有可闻空档**：break-before-make 必然产生 stop→start 间隙；采集侧由接收端抖动缓冲吸收，播放侧由窗口/掩盖吸收。服务端/客户端都不补样本、不重置
   seq。
7. **播放端点可能被系统重采样**：WASAPI 共享模式接受 S_FALSE，端点混音格式与会话不同时由引擎转换；PipeWire
   播放由 graph adapter 转换。这段转换延迟本路径不记账，`engine_resampling` 只覆盖 WASAPI 诊断；
   PipeWire 匹配原生格式仅靠节点匹配 + WirePlumber passthrough，无法从 API 保证内部零转换，以实测为准。
8. **Resync 在生产没有触发器**：会话内不变格式也不变 SSRC；真实重发起 = 新会话 = 新 runtime。设备切换不碰
   PushGate/resync；该路径由合成回归测试覆盖。
9. **设备选择不持久化**：路由是连接属性，每次连接按配置/用户选择起步；设备 id 跨会话不稳定。
10. **没有格式热切换/转码/全设备遍历**：不提供 converter、动态格式协商、多输出图或遍历式 fallback；候选链固定有限层。
12. **预算内失败是设计行为**：采集链耗尽即 Fatal；播放 settle 耗尽先降级、两级预算都耗尽才 Fatal。不要为了“看起来更稳”把
    Fatal 改成无限重试——那会让坏路由永久占着会话。

## 10. 源码入口

| 职责                                 | 入口                                                                                                                          |
|--------------------------------------|-------------------------------------------------------------------------------------------------------------------------------|
| 设备值对象/方向                      | `aqua_core/include/aqua/audio/devices/audio_device.h`                                                                         |
| 设备系统接口/工厂                    | `aqua_core/include/aqua/audio/devices/audio_device_manager.h`、`aqua_core/src/audio/devices/audio_device_manager_factory.cpp` |
| 路由请求（第一根轴）                 | `aqua_core/include/aqua/audio/devices/audio_route.h`                                                                          |
| 路由策略（第二根轴）                 | `aqua_core/include/aqua/audio/devices/route_policy.h`                                                                         |
| 设备集合轮询/去抖                    | `aqua_core/include/aqua/audio/devices/device_set_poller.h`、`aqua_core/src/audio/devices/device_set_poller.cpp`               |
| 采集管理器/切换                      | `aqua_core/include/aqua/audio/capture/capture_manager.h`、`aqua_core/src/audio/capture/capture_manager.cpp`                   |
| 播放管理器/切换                      | `aqua_core/include/aqua/audio/playback/playback_manager.h`、`aqua_core/src/audio/playback/playback_manager.cpp`               |
| 切换结果共享类型                     | `aqua_core/include/aqua/audio/audio_switch_result.h`                                                                          |
| 采集/播放状态维度                    | `aqua_core/include/aqua/audio/capture/capture_state.h`、`aqua_core/include/aqua/audio/playback/playback_state.h`              |
| 采集/播放配置（route/format/buffer） | `aqua_core/include/aqua/audio/capture/capture_config.h`、`aqua_core/include/aqua/audio/playback/playback_config.h`            |
| WASAPI 设备枚举/格式                 | `aqua_core/src/audio/devices/wasapi/wasapi_device_manager.cpp`                                                                |
| AAudio 设备模型                      | `aqua_core/src/audio/devices/aaudio/aaudio_device_manager.cpp`                                                                |
| WASAPI 采集后端                      | `aqua_core/src/audio/capture/wasapi/wasapi_audio_capture.cpp`                                                                 |
| WASAPI 播放后端                      | `aqua_core/src/audio/playback/wasapi/wasapi_audio_playback.cpp`                                                               |
| AAudio 播放后端                      | `aqua_core/src/audio/playback/aaudio/aaudio_audio_playback.cpp`                                                               |
| 播放设备事件/恢复编排                | `aqua_core/src/runtime/client_runtime_control.cpp`（`notify_devices_changed`/`poll_control`/`service_*`）                     |
| 采集错误与切换服务                   | `aqua_core/src/runtime/server_runtime_switching.cpp`（`on_capture_event`/`service_capture_switching`）                        |
