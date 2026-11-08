# 模块：WASAPI 后端

Windows 上采集与回放各有一个 backend 实现。两者结构对称：自己管理线程与同步对象，Runtime 只见抽象接口。

## 1. 线程与句柄

```text
audio_thread   实时音频线程（采集：事件等待 + drain packet；回放：提交 buffer）
event_thread   运行期错误事件线程
stop_event     stop 请求（manual reset）
audio_event    engine 数据就绪信号
error_event    错误事件信号
running flag   运行标志
```

控制线程调用 `start()` / `stop()`。两个工作线程都是 `std::jthread`，停止握手仍是 Win32 事件：`stop()` 调
`request_stop()`，由线程体内注册的 `stop_callback` 执行 `SetEvent(stop_event_)`（event 线程对应
`SetEvent(error_event_)`），再 join。`running_` 只是状态旗（`is_running()` 与错误派发顺序用），不是停止机制。

**禁止在 block / event 回调内调用 `stop()`**：虽然 `stop()` 会显式跳过对自身的 join，但句柄与回调的回收会被推迟，
且自连接路径下本次调用形同"只置停止"。

### MMCSS 任务注册（两级降级链）

音频线程进入实时循环**之前**注册 MMCSS 任务（`ScopedMmcssTask`，`wasapi_lifecycle.h`）：首选 `Pro Audio`
（MMCSS 媒体类里最高的一档），失败则试降级档（采集 `Capture` / 回放 `Playback`），仍失败就**不使用 MMCSS**。

- **注册失败不改变启动结果** —— MMCSS 只是调度优先级，拿不到也照常工作。降级链的意义在于：任务档在各
  Windows 版本 / 被裁剪的镜像里可能不全（任务名不存在时 `AvSetMmThreadCharacteristicsW` 直接返回 NULL），
  换一个档名就能过。
- 每次启动**无条件**打一条日志：首选成功 `info`；降级 `warn`（不带错误码）；全失败 `warn`（带 `GetLastError()`）。旧实现把失败
  藏在 RT 调试宏里，release 下完全静默，"这条链路没有实时优先级"因此无从知晓 —— 而它是 pacing 抖动的
  来源之一（`known_issue.md` §30）。
- **明确不做**：`AvSetMmThreadPriority` 提任务内部优先级、以及任何 `SetThreadPriority` 补偿
  （`known_issue.md` §30 把"提优先级"记为**实测之后再评估**的取舍，不在本次范围内）。
- 位置安全：注册发生在音频线程的最开头、尚未进入实时循环，所以同步日志不违反 RT 契约。

### 启动握手是有界等待

`start()` 在派发 audio_thread 之后，用 `StreamStartState`（`wasapi_lifecycle.h`）等音频线程回报启动
结果，**上限 `kStartHandshakeTimeout` = 5s**（`wait_for_start_state`）。两侧对称。

为什么必须有上限：握手期间控制线程完全阻塞在等待上，**既不能超时也不会响应 `stop()`**——`stop()`
由同一个控制线程调用，这里没人调得到。正常路径音频线程必会 `signal_start_state`（每个早退分支
+ 两个 catch 都覆盖），但坏驱动 / 被拔掉的设备上 `CoCreateInstance` / `GetMixFormat` / `Activate`
可能长时间不返回，此时 `start()` 会永久挂死，表现为客户端"卡在连接中"且 `stop()` 救不回来。
运行循环侧早有 20ms 超时兜底，启动握手此前没有对应机制。

残余：超时后 `stop()` 里的 join 仍会等音频线程真正退出，所以这能把"无声挂死"变成"一条 Error 级
现场 + 尽力收敛"，但**不能**把永久阻塞的 COM 调用变成可恢复错误——那属于驱动/OS 层面的问题。

## 2. Playback callback

WASAPI 在需要输出时调用 Core 的 pull 回调：

```text
ClientRuntime::pull_playback()
        ↓
JitterBuffer::pull()
```

中间没有额外 ring buffer。

## 3. Capture

`WasapiAudioCapture` 以事件驱动方式读取 endpoint buffer（`WaitForMultipleObjects`，20ms 有界等待）。一次事件可产生多个
packet，因此交给 Core 的 `AudioBlock` 是变长的，由 `AudioPacketizer` 重切成定长帧。

每个 block 附带 `GetBuffer` 给出的 `device_position` / `qpc_position`（100ns → ns）以及 SILENT /
DATA_DISCONTINUITY 标志。**backend 只交付真实样本**：SILENT packet 是真实数字静音，照常交付；没有任何 packet 时只上报
`Quiescent` 状态，不合成静音。

状态回调（`AudioCaptureStateCallback`）运行在实时音频线程上，只允许原子写；错误回调仍在独立的 error event 线程上。

## 4. 事件饥饿检测与时间线

loopback 在 quiescence 期间不产生 audio event，切歌等场景还会出现空事件（signal 但不产包）或部分饥饿。当前实现：

```text
20ms 超时探测（事件或超时唤醒统一走 drain 路径）
连续 40ms（2 个探测周期）没有真实 packet → state = Quiescent，上报一次状态
真实 packet 恢复 → 上报 Resumed + gap_frames（首样本 QPC 欠账）
```

backend 不生成任何样本。媒体时间轴由下游 `CaptureTimeline` 负责：块级 QPC 识别真实断流，恢复时按墙钟推进
`AudioFrame.timestamp`，并把变长 block 重切成定长帧。源停顿在 wire 上表现为 **sequence 连续 + timestamp 跳变**；
接收端 JitterBuffer 在排空时停在 `highest+1` 并 conceal，恢复包一到就接上。

`AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY`（engine 官方断流信号，切歌的典型场景）只计数（`data_discontinuity_events`），
不触发任何补偿。

## 5. 设备生命周期

backend 不"自动换设备"：它只保证同一实例 `stop()` 后可以再次 `start()`（端点重建是 `CaptureManager` / `PlaybackManager`
的事务）。运行期设备失效经 event 回调上报，映射规则为：

```text
AUDCLNT_E_DEVICE_INVALIDATED / AUDCLNT_E_RESOURCES_INVALIDATED -> DeviceDisconnected
AUDCLNT_E_SERVICE_NOT_RUNNING                                  -> BackendFailed
AUDCLNT_E_UNSUPPORTED_FORMAT（启动期）                          -> FormatUnsupported
AUDCLNT_E_DEVICE_IN_USE / AUDCLNT_E_ENDPOINT_CREATE_FAILED      -> DeviceUnavailable
E_ACCESSDENIED                                                  -> PermissionDenied
```

请求显式格式时，启动路径先 `IsFormatSupported()` 校验；未指定格式则用设备 mix format，并在 `info()` 中报告实际格式。

## 6. Exclusive

Aqua 当前产品契约不采用 WASAPI Exclusive。任何试图以独占模式重新设计 buffer/clock 的实现都不属于当前架构。
