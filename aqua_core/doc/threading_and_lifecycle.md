# 线程模型与生命周期

## 1. Server 线程角色

```text
io_context 线程（CLI main / GUI 主循环）
  ├─ UDP 接收（每族一个 transport strand）
  ├─ UDP ACK / 心跳应答、发送泵（每目标 lane 在 strand 上驱动）
  └─ session reaper（独立 strand）

Capture RT 线程
  └─ AudioCapture block 回调
       -> CaptureTimeline::push（时间戳 + 连续 seq）
       -> [Opus 会话且设备采样率 != 48k] SampleRateConverter（采集线程内）
       -> AudioBlockRing::write
       -> AudioNetworkDispatcher::publish_from_realtime（唤醒编码线程）

Capture event 线程
  └─ 运行期错误投递 -> on_capture_event（只置标志，不做 stop/start）

Dispatcher encode worker（jthread，数据驱动）
  └─ 从块环按各流帧长切帧 -> per-stream StreamPacketizer + 编码 -> EncodedFrameQueue

Dispatcher send worker（jthread，pacing 驱动）
  └─ 各流 EncodedFrameQueue -> 分片（<= 1400 B/datagram）-> UdpServer::broadcast_to

Control worker 线程（ServerRuntime 持有的 jthread）
  └─ ControlServer::run()（自己的 io_context）

Control poll 线程（CLI 专用 jthread，500 ms；GUI 在自身 io_context 定时器上）
  └─ service_capture_switching（设备枚举 + 切换事务）

Diagnostics 线程（CLI 专用 jthread，1 s；GUI server 有独立诊断线程）
  └─ take_diagnostics_snapshot + 紧凑诊断行
```

### 实时边界

Capture 回调只允许有界工作：`memcpy`、原子操作、写共享 PCM 环、一次唤醒提示。禁止 mutex、堆分配、
Asio post、网络 I/O 与控制面信令。设备切换事务（stop → join → start）发生在 control poll 线程，
不进入 RT 路径。**packetizer 没有独立线程**：per-stream 切分/编码在 encode worker 上，采集线程只
负责把 PCM 块写进环。

**已知偏差（待修）**：`AudioNetworkDispatcher::publish_from_realtime()` 中的
`std::atomic::notify_one()` 在部分标准库实现上不是 lock-free（libstdc++ 走全局 futex 表加互斥锁，
MSVC 走系统调用），它由 capture RT 线程每帧调用；WASAPI 采集循环在 DATA_DISCONTINUITY 分支也会
打日志（spdlog sink 带锁）。二者都在故障/切歌时成簇触发，是 xrun 的潜在来源。

## 2. Client 线程角色

```text
io_context 线程（CLI main / GUI 主循环；C API 场景为内部 IO 线程）
  ├─ UDP 接收（transport strand：分片重组 / arrival observer / marker observer / push 进 store）
  ├─ heartbeat timer（握手 1s / 稳态 1s；握手连续 miss 3 / 稳态 miss 5 判死，约 3s / 5s）
  └─ heartbeat ACK 记账（transport strand 写、state strand 读的字段用原子）

Control poll 线程（CLI 专用 jthread，500 ms；C API 为 control_thread；GUI 在自身
io_context 定时器上）
  └─ poll_control：playback 恢复、默认设备跟随、resync 静止编排、终态裁决
     （wait_control_wake 分片 <= 50 ms，stop 请求至多晚一个分片被观察到）

Playback RT 线程
  └─ backend pull 回调 -> ClientRuntime::pull_playback -> StorePlaybackStage/PlayoutController

backend event 线程
  └─ 运行期错误投递 -> on_playback_event（只置标志 + 唤醒控制线程，不执行 restart）

TCP 控制面
  ├─ connect / disconnect：同步请求，在调用 start()/stop() 的线程执行
  └─ keepalive：ControlClient 内部 jthread；失败回调经 CallbackGate 派发

Diagnostics 线程（CLI 专用 jthread，1 s；GUI client 在控制循环里发布快照；
C API 由调用方线程取快照）
  └─ take_diagnostics_snapshot + 紧凑诊断行
```

`ClientRuntime::connect_result()` 锁内按值返回：`start()` 在 `lifecycle_mutex_` 下写，C API/JNI
轮询线程可在 `start()` 阻塞于控制面握手时并发读（`take_diagnostics_snapshot()` 同样持锁；此前返回
`const&` 无锁，`std::string` 会撕裂）。

Android 侧另有：`aqua-lifecycle` 单线程 executor（所有 native 调用串行入队）与主线程（UI、
`AudioManager` 设备回调）。

## 3. 音频回调生命周期

capture 与 playback 后端遵守同一契约：

```text
start() 返回成功
    ↓
回调可以开始
    ↓
stop()
    ↓
等待回调不可能再运行（join 音频线程）
    ↓
返回
```

因此 Runtime 的 teardown 可以安全销毁或重建音频组件；后端不允许让回调在 `stop()` 返回后继续访问
回调对象或缓冲区。例外：AAudio 的 error callback 不与 `close()` 同步，`stop()` 不 join 它——
`event_callback_` 改 `shared_ptr` 持有，派发方拷引用后锁外调用，`stop()` 只移出成员，目标活到在途
派发结束（详见 `aaudio_backend_design.md` 第 5 节）。

**禁止在 block / event 回调内调用 `stop()` 或 `start()`**——`stop()` 会 join 该线程导致自死锁。
运行期错误必须走 event 回调置标志，由控制线程执行事务。

## 4. 切换事务的线程交接

两侧切换事务结构相同，都采用 break-before-make：

```text
控制线程：管理状态 = Switching
  捕获 previous_active_device
  backend->stop()          ← 同步 join，返回后旧回调不再访问共享缓冲
  依次尝试候选 [target, previous, system_default]
  首个成功 -> 管理状态 = Running；链耗尽 -> Fatal
```

join 保证了生产者/消费者的唯一性交接：server 侧时间线在事务期间没有生产者，client 侧播放窗口在
事务期间没有消费者。`AudioBlockRing` 与播放窗口（PacketStore）的既有内容一律保留（结转），不因
切换清空。

client 的候选链耗尽且末错误瞬时（`DeviceUnavailable` / `DeviceDisconnected` / `BackendFailed`）时，
**不再在事务内同步重试 2s**：事务返回 `RetryPending`，由 500ms supervision tick 的
`drive_pending_rollback()` 分次驱动（4 次，退避 200 ms × n）。因此切换事务只阻塞 control poll
线程，不阻塞网络 ioc、UDP 心跳或发送泵。

## 5. CallbackGate / PushGate / ResyncQuiescence

`CallbackGate` 用 mutex 保护 owner 指针：stop / 析构前 `detach()`，晚到的回调拿到锁后发现 owner
为空则静默丢弃；回调内用户代码抛出的异常被捕获，不越过异步线程边界。它解决"异步通知访问 runtime
生命周期"，不是音频 RT 同步原语。

`PushGate` 是 **resync 专用**的 push 静止门（设备切换 restart 不碰它）：

- recv strand 上的三个 tap（帧 push / arrival 观测 / marker 观测）入口各做一次 acquire load，
  仅 `Running` 放行；
- 控制线程置 `Quiescing` 后，向 recv strand 投递 drain 确认任务；strand FIFO 保证先于它的
  handler 全部执行完，CAS `Quiescing→Quiesced` 成功后 store / estimator 才可 reset；
- 确认超时 2s：还原 `Running`、保留 `resync_pending`，下一 tick 重试；迟到的确认 CAS 失败即 no-op。

播放窗口的 push / pull 由停止顺序（先停生产者与消费者、再拆 store）保证，不依赖这个 gate。

## 6. Server reaper

session reaper 使用独立 `ReapState`：

```text
asio::strand
    └─ steady_timer
```

首次启动、周期重挂与取消都在同一 strand 上完成。timer handler 通过 `weak_from_this()` 取回
`ServerRuntime`，因此 reaper 不会延长 runtime 生命周期。reaper 同时承担 UDP 收包健康观测：
heartbeat 计数按族拆分（v4 / v6 / 族未定 pending 三桶），逐族静默闸门在 strand 内读，无需原子。

## 7. stop 顺序

### Client

```text
enter Stopping
  ↓
control_.stop_keepalive()   先停探活（join ping 线程；**不持 lifecycle_mutex_**）
  ↓
取消设备事件合并窗口
  ↓
resync_quiescence_.finish() 还原 push 门、清挂起 resync
  ↓
playback.stop()             切断消费者（join 音频线程）
  ↓
udp.stop()                  停收包 / heartbeat / transport
  ↓
TCP Disconnect（best effort；控制面已死、UDP 已判死或 ACK 陈旧时跳过）
  ↓
Stopped
```

先停 keepalive 必须在锁外：ping 线程的失败回调经 gate 派发，若 stop 线程持 `lifecycle_mutex_`
等 join、ping 线程等 gate、ioc 线程持 gate 等 lifecycle，会形成三方死锁（Android 上表现为断开
按钮不返回）。

先停 playback 很关键：它先切断 `pull()` → 播放窗口的消费者，避免 teardown 与音频回调交叠。

### Server

```text
enter Stopping
  ↓
control.shutdown()         先停止接受连接与信令（teardown 窗口不再产生新会话）
  ↓
control 线程 request_stop + join
  ↓
cancel reaper timer
  ↓
dispatcher.stop()（encode / send 两个 worker request_stop + join）
  ↓
udp.stop()
  ↓
capture.stop()             最后切断生产者
  ↓
sessions.clear()
  ↓
Stopped
```

### 停止协议（jthread + stop_callback）

所有自有线程都是 `std::jthread` + `std::stop_token`：停止 = `request_stop()`，循环条件判
`st.stop_requested()`，析构 auto-join 兜底（漏 join 的 `std::thread` 析构直接 `std::terminate`；
测试里 `ASSERT_*` 早退曾因此炸整轮）。

**阻塞型线程必须在线程体内注册 `stop_callback` 主动打断**，否则 `request_stop()` 唤不醒它、析构的
auto-join 永久挂住：

| 线程                      | 唤醒手段                                                                                    |
|---------------------------|---------------------------------------------------------------------------------------------|
| dispatcher encode worker  | `stop_callback` → `wake_generation_` 自增 + notify（平时阻塞在条件等待）                    |
| dispatcher send worker    | `stop_callback` → pacing 等待分片 + notify；`DISPATCH_IDLE_SLEEP` 保证空转可观察             |
| Server control 线程       | `stop_callback` → `control_->shutdown()`（`run()` 阻塞在 io_context）                       |
| C API io/监督线程         | `stop_callback` → `ioc.stop()`（`run()` 阻塞在 io_context）                                 |
| WASAPI audio / event 线程 | `stop_callback` → `SetEvent(stop_event_ / error_event_)`（阻塞在 `WaitForMultipleObjects`） |
| CLI diag 线程             | 循环内分片 sleep + 判 `stop_requested()`                                                    |
| 测试 `IoThread`           | `stop_callback` → `io.stop()`                                                               |
| CLI signal 线程（`signal_ioc` + `jthread`） | 独立 `io_context`：`stop_callback` -> `signal_ioc.stop()`；首次信号走优雅退出（`client.stop()`+主 `ioc.stop()`），第二次信号经独立 `signal_ioc` 派发后 `_Exit(128+signo)`=130 |

线程若被 **自身** 要求停止（WASAPI 自连接、TCP ping 线程内调 `stop_keepalive()`），必须跳过对自身的
join（`get_id() == this_thread::get_id()`），否则死锁（含 `std::jthread::join`，它同样抛
`resource_deadlock`）。全仓自有线程统一 `std::jthread`；控制面 keepalive 的 100ms 切片等待语义不变，
自 join 守卫保留。

**信号线程（两段式 Ctrl+C）**：`client_main` / `server_main` 各跑一条独立 `signal_ioc` +
`std::jthread signal_thread`。第一次 Ctrl+C / SIGTERM 走优雅退出（`client.stop()` + 主 `ioc.stop()`）；
若进程迟迟不退出，第二次信号（Linux/macOS 再按一次 Ctrl+C，Windows 用 Ctrl+Break——两者都注册了
`SIGBREAK`）经独立 `signal_ioc` 派发，直接 `_Exit(128 + signo)`：SIGINT → 130，SIGBREAK → 149
（Windows 的 SIGBREAK 编号是 21）。复用主 `ioc` 会让第二次信号永不派发（主 `ioc` 已停），故必须用
独立 `signal_ioc`。

## 8. Runtime 状态

- `Created`：尚未启动。
- `Starting`：正在建立设备、控制面与数据面。
- `Running`：正常运行。
- `Degraded`：运行期出现无法自愈的终止条件，需要上层停止。一次性终态。
- `Stopping`：正在 teardown。
- `Stopped`：生命周期结束，不支持再次 `start()`。

Runtime 本身是一次性对象：要更换 **音频格式**必须创建新实例。但 **设备**可以在会话内切换——capture
与 playback 各自有管理状态（`CaptureSwitchState` / `PlaybackState`）跟踪切换事务，切换不改变会话、
格式与时间线。

## 9. 组件生命周期与所有权

### Server

成员声明顺序就是生命周期契约（逆序析构）：

```text
block_ring_ / stream_table_   先于 dispatcher_ / control_ 声明
dispatcher_、control_         持有指向它们的裸指针
control_                      先于 control_thread_ 声明
```

`block_ring_` 与 `stream_table_` 必须在 dispatcher 线程与采集 RT **启动之前**构建完毕：
`on_capture_block` 在 Starting 态直接解引用 `block_ring_`，dispatcher 的环指针 set 后从不清除；
若在线程已跑后才原地重建，会出现空的 optional 解引用窗口与读旧环的数据竞争。`ControlServer` 的
`stream_table` 指针同理，必须在 `control_` 析构前有效。

### Client

```text
source_clock_       先于 playout_store_ 声明（tracker 比 controller 长寿；pull 持裸指针）
push_gate_          先于 resync_quiescence_ 声明（状态机构造时引用 gate）
estimator_          shared_ptr：recv strand 的 tap / 残留 handler 按值持有，runtime 析构后不野
callback_gate_      shared_ptr：晚到的 keepalive/设备通知按值持有，detach 后静默丢弃
```

`PlaybackManager` 拥有 `AudioPlayback`；`ClientRuntime::stop()` 先停 playback（join 音频线程）再停
UDP，最后才销毁 store / tracker，因此 RT pull 不会看到半拆的窗口。`playback_` 与 `test_playback_`
的注入是一次性 move，生产路径 `test_playback_` 恒为空。

## 10. S10 乱序回填记账（JitterEstimator）

S10 的记账发生在 **push strand**（UDP 接收 strand），只影响统计与 `TargetInput`，**不延迟播放**：

- 瞬时 seq 缺口（forward、`seq_gap>1`、无 marker、`is_loss_gap`）不立即计入 `loss_gap_*`，
  而是进入固定 32 槽的 `PendingGap` 环；deadline = arrival + 有效回填窗
  `max(JB_REORDER_BACKFILL_MS=50ms, 3 × packet_ms)`；
- 每次 `observe()` 入口先 flush 所有 deadline 已到的 pending：仍未回填的包提交 `loss_gap_*`
  （含三分账），被乱序包回填的则按 reorder 抵扣、不记 loss；
- 环满时强制提交**最旧**的一条（存储护栏，不是语义窗）；`gap_events` / `missing_packets` 仍
  立即全量计数（诊断口径不变）；
- `ClientRuntime` 的 `TargetInput.loss_events` 接 `loss_gap_events`（不是含乱序的 `gap_events`），
  供 clean-window / reserve 判定；控制器不因记账延迟改变播放头。

因此最坏情况下 loss 计数晚一个回填窗（约 50–60 ms）被提交，播放路径与 store 的 push 时刻完全不变。

## 11. 诊断

- **CLI 诊断线程**：1 s 一次 `take_diagnostics_snapshot()` + 一行紧凑日志。诊断线程独立于网络
  ioc，避免同步控制台/文件写入卡住 recv 与发送泵（Windows 控制台写可阻塞数毫秒到数十毫秒）。
  GUI server 用独立诊断线程；GUI client 在 500ms 控制循环里发布快照（见 `client_session.cpp`）。
- **快照**：`take_diagnostics_snapshot()` 是 C API 契约、任意线程可调；内部在 `lifecycle_mutex_`
  下组装，各计数器用原子近似读值，多线程并发下不保证各字段来自同一瞬间（同一行内的各模块块来自
  同一次快照调用）。
- **RT 日志**：生产 RT 路径没有无门控逐包日志；`--jb-trace` 是显式 opt-in（trace 级、需
  `--log-level trace`），`AQUA_CLIENT_RT_DEBUG_LOG` / `AQUA_SERVER_RT_DEBUG_LOG` 默认关闭。
  打开 RT debug 会同步写日志（sink 带锁），不能作为生产性能基线。
- **诊断字段口径**见 `diagnostics.md`；日志点位与排查表见 `modules/observability.md`。
