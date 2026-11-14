# 模块：AudioCapture / CaptureManager / WASAPI Capture

## 抽象

`AudioCapture` 是输入 push 接口：

```text
OS -> AudioBlock 回调
```

契约要点（见 `audio_capture.h` 头注释）：

- **只交付真实样本**：block 回调可以带 SILENT 内容（真实数字静音），但 backend
  **不合成**静音、不重采样、不打包、不懂网络；
- block 携带时间线元数据：`device_position`、`qpc_ns`（首样本墙钟）、`frames`、
  `flags`（Silent / DataDiscontinuity）；
- block 回调运行在 backend 的实时音频线程上，必须 RT-safe；
- `block.data` 仅在回调内有效；
- 回调签名 `noexcept`，异常不得越界；
- `start()` 成功前不会触发回调；`stop()` 返回时保证回调不再被调用（实现需 join 音频线程）；
- `stop()` 之后可以再次 `start()`，同一实例复用——这是设备切换的基础；
- 错误事件必须带 **stream generation**（`audio_stream_event.h`），并且与**时间线状态
  事件分离**：`AudioCaptureStateEvent`（Quiescent / Resumed + gap_frames）走独立
  callback，不是 `AudioError`；
- 控制 API（`start` / `stop` / `is_running` / `info`）由同一控制线程调用； **禁止在
  block / event / state 回调内调用它们**。

时间线连续性不由 backend 负责。backend 后面的 `CaptureTimeline`
（`audio/capture/capture_timeline.h`）负责：用块级 QPC 识别真实断流、在恢复时按墙钟
推进媒体时间戳、把变长 block 重切成定长 `AudioFrame`。接收端欠载由客户端
播放窗口的掩盖（PCM 填补 / Opus PLC）负责。

## CaptureManager

`CaptureManager`（`src/audio/capture/capture_manager.cpp`）托管采集流生命周期，是切换事务的唯一编排者。它不触碰
packetizer、网络与会话。

```text
ServerRuntime --> CaptureManager --> AudioCapture --> WASAPI
```

职责：

- **路由**：`config.route`（`AudioRoute`）是唯一设备选择入口。`follow_system()` = 跟随该 source 方向的系统默认（意图归属
  `None`）；`pin(id)` = `User` 归属—— **钉住该设备，不可用即
  `Fatal`，绝不降级到系统默认**（"只要这个设备的数据"语义；见
  `capture_switching_design.md` 第4节/第5节）。丢失动作是显式常量
  `CaptureManager::kLossAction = RouteLossAction::Fatal`，与 client 侧恒为 `FallbackToSystem` 相反。capture 侧 **不使用**
  `RouteIntentOwner::Application`（server 无交互界面，没有"保持当前"的用户语义）。
- **候选链（按意图归属分化，见 `capture_manager.cpp` 的 `push_dedup` 段）**：
    - `None`（跟随系统）→ `[目标(nullopt), 先前的实际设备, 系统默认(nullopt)]` 去重，逐个尝试，首个成功即 Running； 链耗尽 =
      `Fatal`。候选保持 **未解析**形态（nullopt 指"尝试那一刻的系统默认"），禁止提前解析去重—— 事务中途默认设备变化时，显式的
      previous 候选是救命回退。
    - `User`（钉住）→ `[目标]` 单层，不可用即 Fatal。
- **格式不可变**：首流成功后把 `info().format` 钉进配置，后续候选以显式格式启动；不支持即视为该候选失败。
- **防抖**：错误驱动与默认跟随共用 10s / 3 次预算，超限直接 Fatal。**无** client 侧那套 settle 预算——它是为 Android
  的异步 AudioPolicy 重路由而生的，Android capture 未实现，WASAPI 的设备失效也没有对应窗口期。
- **事件归属**：manager 只放行等于 `active_generation_` 的事件；错误与状态各自计数
  （`stale_events_dropped` / `stale_state_events_dropped`），事务开头先退认，因此
  teardown 期间的临终错误/状态在 manager 内即被拦下。
- **状态**：`CaptureSwitchState`（Inactive / Starting / Running / Switching / Fatal）。

候选的实际设备由 `AudioDeviceManager::resolve()` 解析后交给 backend（capture 后端没有设备回读接口），解析失败即该候选失败。
完整决议见 `../capture_switching_design.md`。

## WASAPI loopback

Server 默认 `OUTPUT_LOOPBACK`：数据来自系统 render engine 的混音，事件粒度不是 packetizer 需要的定长 F，因此 Capture →
Packetizer 必须允许变长 block。

### 设备缓冲（引擎周期）停在哪里

共享模式 + 事件驱动被 WASAPI 强制要求 `IAudioClient::Initialize` 的 buffer duration 与 period 都为 0
（文档原文：caller must set both to 0）。此时缓冲由**引擎的调度周期**决定 —— 不显式请求周期性，拿到的就是引擎
**默认**周期，而不是最小周期。实机（48kHz、同一张 USB 声卡）三条路径的对照：

```text
回放（IAudioClient3 min_period）     周期 336 帧 / 7.0ms   端点缓冲 738 帧 / 15.4ms   ← 默认即最小
采集 INPUT（IAudioClient3，已实现）  周期 336 帧 / 7.0ms   端点缓冲 738 帧 / 15.4ms   ← 取到最小
采集 LOOPBACK（旧式，引擎默认周期）  周期 480 帧 / 10.0ms  端点缓冲 1056 帧 / 22.0ms  ← 结构上取不到更小
```

即：**回放与 INPUT 采集都停在设备最小周期上，只有 loopback 不是**。loopback 取不到更小的原因是硬的 ——
`IAudioClient3::InitializeSharedAudioStream` 只接受 `AUDCLNT_STREAMFLAGS_EVENTCALLBACK`，
带上 loopback 必需的 `AUDCLNT_STREAMFLAGS_LOOPBACK` 直接返回 `AUDCLNT_E_INVALID_STREAM_FLAG`
（实机实测 0x88890021）。INPUT 采集不带这个 flag，同一调用实测返回 S_OK，因此 backend 对它走
IAudioClient3、对 loopback 只走旧式路径（`config.source` 前置分支）。

周期折算与回放共用 `audio/public/wasapi/wasapi_engine_period.h` 的 `choose_engine_period()`
（请求 0 = 设备最小周期）。采集侧暂未在 CLI 暴露对应旋钮，所以 `AudioCaptureConfig::frames_per_buffer`
恒为 0、INPUT 恒取最小周期。

两条实机 API 行为（**分支必须前置于调用**的依据）：

1. **被拒的 flag 是"黏"的**：`InitializeSharedAudioStream` 因 flag 返回
   `AUDCLNT_E_INVALID_STREAM_FLAG` 之后，**同一对象**随后带**同一批 flag** 的旧式 `Initialize`
   也会返回同一个错误 —— 回退路径等于不存在；而周期类失败（`AUDCLNT_E_INVALID_DEVICE_PERIOD`）
   之后旧式 `Initialize` 依然可用。所以 loopback 连试都不能试，INPUT 才能安全地"试了再回退"。
2. 回放侧的同类回退之所以成立，也是因为它的 flag 集恒为已确认受支持的 `EVENTCALLBACK`。

## 事件饥饿检测与时间线（backend 只报告，不补偿）

WASAPI loopback 在最后一个 render client 消失后可能进入 quiescence，audio event 可能长期不触发；切歌等 render 流重建期间
engine 也可能反复 signal event 但不产出 packet（空事件），或零星吐小包（部分饥饿）。

**backend 的职责到此为止：发现"没有真实数据"，上报状态，不制造样本。** 20ms 的 `WaitForMultipleObjects` 超时是探测器：

```text
连续 2 个探测周期（40ms）没有真实 packet → state = Quiescent，发一次 AudioCaptureStateEvent
真实 packet 恢复                          → state = Active/Silent，发一次 Resumed + gap_frames
```

- `gap_frames` 由块首 QPC 与"上一块最后样本的 QPC"之差按采样率折算，只作为时间线层的**交叉校验/诊断**；
- SILENT packet（`AUDCLNT_BUFFERFLAGS_SILENT`）是**真实内容**，照常交付，不算 quiescence；
- `DATA_DISCONTINUITY` 是引擎的断流提示，只计数（`data_discontinuity_events`），不触发补偿；
- backend **不再**保留 `frame_balance / grace / synth cap` 这套对账状态，也不再生成任何静音块。

时间线由 `CaptureTimeline` 负责（`audio/capture/capture_timeline.h`）：

```text
每块:  gap_ns = block.qpc_ns − (上一块首样本 qpc + 上一块时长)
       gap_ns ≥ 1ms → next_timestamp += round(gap_ns × sample_rate); 丢弃 pending 半帧
       packetizer.push(block, next_timestamp)   // 产出的 AudioFrame 带 timestamp
       next_timestamp += block.frames
```

设计要点：

- **sequence 连续、timestamp 跳变**。源停顿时没有假包，接收端 JB 在排空时把 `play_seq` 停在 `highest+1` 并
  conceal；恢复包一到就接上。客户端据此还能区分：`seq 连续 + timestamp 跳变 = 源停顿`，
  `seq 缺口 + timestamp 正常 = 网络丢包`。
- **不再用墙钟当样本主时钟**。正常样本由设备时钟产生；QPC 只用于识别"中间缺了多久"。这消除了原先慢设备被周期性插入
  30ms 静音（约 100ppm 漂移每 5 分钟一次）以及服务端补静音与客户端 concealment 双补偿的问题。
- 设备切换沿用同一模型：break-before-make 的时长就是一次 gap，由 `CaptureTimeline` 的 QPC 检测覆盖；
  `producer_gap_hook` 仍负责丢弃旧设备的 pending 半帧。

## 运行期错误

设备失效通过 event 回调（backend 的 event 线程）通知，回调内 **只置标志，不做 stop/start**（`stop()` 虽会跳过对自身的
join，但在回调线程里拆流会推迟句柄与回调回收，也让本次调用只起到"置停止"的作用）。事件先经 `CaptureManager` 的 generation
过滤——不属于当前流的事件计入 `stale_events_dropped()` 后丢弃，到不了下表。

| 错误                 | 去向                                                                                 |
|----------------------|--------------------------------------------------------------------------------------|
| `DeviceDisconnected` | `ServerRuntime` 置切换待处理标志 → control tick 执行 restart 事务；**不置 Degraded** |
| 其它（后端内部错误） | 置 `last_audio_error_`，runtime 迁 `Degraded` → CLI 停止                             |

backend 自身不换设备：重建端点是 `CaptureManager` 的事务，backend 只保证"同一实例 stop 后可再次 start"。

## 源静默 tick（S6）

后端在 quiescent 期间**每个超时周期**（20ms）额外交付一个 `AudioBlock`：`data` 为空、
`qpc_ns` 是当前 QPC、`flags` 带 `TimelineTick`。它仍然不合成任何样本——tick 只说
"这段时间源没有产生样本"，由 `CaptureTimeline` 翻译成等长的静音时间线标记（PT 98，
零负载）。`frames` 字段在 tick 上没有意义（时间线自己按 QPC 算欠账）。