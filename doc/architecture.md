# Aqua 架构

本文件是系统级架构：进程/线程/strand、两端数据路径、控制路径、所有权与生命周期、 背压与队列、错误与恢复模型、关键不变量。
**实现细节不在这里展开**：服务端采集/发送 见 [server_audio_path.md](server_audio_path.md)，客户端播放控制见
[client_playback.md](client_playback.md)，网络线格式见 [network.md](network.md)。

阅读约定：本文件所有“当前”描述都对应仓库中的实现；数值常量只引用定义位置，不复制
完整数值表（唯一汇总见 [configuration.md](configuration.md)）。

## 1. 系统边界与部署形态

```text
                TCP 控制面（v1，请求/响应，每客户端一条连接）
  ┌──────────┐ ─────────────────────────────────────────────┐
  │  Server  │                                              │  ┌──────────┐
  │ (采集端) │ ─────────────────────────────────────────────→ │  │  Client  │
  └──────────┘        UDP 数据面（RTP 风格音频 + heartbeat）   │  │ (播放端) │
       │                                                      │  └──────────┘
       └── 1 个采集源，多客户端；每条流一个 SSRC/编码器 ──────→  （可多个 Client）
```

- **一个进程一个 runtime**。`ServerRuntime` / `ClientRuntime` 都是 **一次性对象**：
  `Created → Starting → Running/Degraded → Stopping → Stopped`，`Stopped` 后不支持 再次 `start()`。更换 **音频格式**
  必须新建对象；更换 **音频设备**在会话内完成。
- 进程拓扑：CLI 是独立的 server/client 进程；GUI 在应用进程内嵌 runtime；C API 是共享库， 由调用方进程内嵌 runtime（库自己起
  IO/监督线程）；Android 由 Kotlin App 经 JNI 调 C API。
- Server 只有一路采集源；所有客户端共享同一条采集时间线与同一个块环。每个客户端 按自己协商出的流（codec、打包时长）获得独立的编码器与
  SSRC；会话采样率为 48 kHz 时 PCM/Opus 流可以并存（Opus 流要求 48 kHz）。
- 音频只走 UDP；TCP 控制面只承载信令（Connect/Disconnect/Keepalive），不承载音频。
- 支持 Windows（WASAPI 采集/播放）与 Android（AAudio 播放，采集未实现）。 CLI、GUI、C API/JNI 都是同一 core 的前端。

非目标（当前不做，也不作为“以后再说”的待办）：自适应码率、FEC/ARQ、core 内重连/ 重新会话/会话内格式热切换、公网认证/加密/NAT
穿透、多服务端发现、core 内 GUI。

## 2. 平面与分层

| 层           | 组成                                                                                         | 职责                                             | 依赖方向                         |
|--------------|----------------------------------------------------------------------------------------------|--------------------------------------------------|----------------------------------|
| 应用/前端    | CLI（`aqua_app/cli`）、GUI（`aqua_app/gui`）、C API/JNI（`aqua_core/src/c_api`）、Kotlin App | 参数解析、生命周期驱动、诊断呈现、平台 UI        | 只依赖 runtime/core 公共接口     |
| Runtime 总装 | `ServerRuntime` / `ClientRuntime`                                                            | 一次性生命周期、组件装配、控制线程编排、快照     | 向下编排所有 core 组件           |
| 控制面       | `ControlServer` / `ControlClient`、`StreamTable`、`SessionManager`                           | 握手/协商、会话与流、keepalive、存活与收割       | 独立于音频域                     |
| 数据面       | `UdpServer` / `UdpClient`、`UdpTransport`、`NetworkFrame`、`FrameAssembler`                  | 收发包、分片/重组、会话 endpoint 扇出、heartbeat | 只认 wire 字节，不认 audio 对象  |
| 音频域       | capture/playback 管理器与后端、时间线、块环、切分器、编解码、PacketStore、PlayoutController  | 采样处理、媒体时钟、窗口/水位、掩盖、设备        | 不直接做 socket IO               |
| 平台后端     | WASAPI、AAudio、设备枚举/轮询                                                                | 设备流生命周期、回调线程                         | 由管理器注入，不反向依赖 runtime |

**边界规则**：audio 域对象不跨越数据面边界（发送前在 dispatcher 内编码成 wire 帧）； net 层不构造 audio 域对象（接收侧把编码后的
payload 交给上层解码）。

## 3. 会话几何、单位与身份

### 3.1 一个会话只有一套几何

- 会话格式（采样率/声道/位深）在 `start()` 前解析一次，会话内不可变。服务端只维护 **一个** `effective_format_` 和 **一个**
  `AudioBlockRing`；不存在按采样率分族的第二套 缓冲或第二个 packetizer 生产者。
- 采集设备格式（`capture_format_`）与会话格式（`effective_format_`）是两个概念： PCM 会话下二者相等（PCM 不重采样）；Opus
  会话把会话采样率归一化到 48 kHz，设备采样率 不同时在 **采集线程**上用预分配 scratch 做一次流式转换。
- 每个客户端流可以不同：codec（PCM/Opus）、打包时长（由服务端能力决定是否允许）、 Opus 码率。 **采样率与声道必须与会话一致**
  ，否则握手直接拒绝，不做重协商。Opus 流还要求 会话采样率为 48 kHz，因此只有 48 kHz 会话能同时提供 PCM 与 Opus 流。
- 采集设备可以切换；切换候选必须原生支持钉死的采集格式（格式/SRC 不重建），候选 链耗尽则采集终态失败。时间线、块环、流表、dispatcher、UDP、会话一律不重建。

> “服务端通告采集块帧数”的字段 **没有上线，也不在当前路线图**。客户端在
> 计算几何地板时，用观测到的到达间隔 P99 作为采集块上界；估计未建立时退回 10 ms 名义值。

### 3.2 三层单位

| 层              | 单位           | 典型量                                                          | 理由                               |
|-----------------|----------------|-----------------------------------------------------------------|------------------------------------|
| 媒体/控制精确量 | 帧（u64）      | 播放头 P、前沿 H、目标 T、lead、reserve、漂移地板               | 整数精确，控制律按帧累加           |
| 策略/时间常数   | 毫秒（double） | 评估周期、快攻/快降速率、headroom、stall 帽、PLC 上限、clean 窗 | 与 ptime 解耦                      |
| 存储/窗口       | 槽（u32）      | 容量、PacketStore 索引、槽位游标                                | 整数索引/位图；一槽 = 一个包的帧数 |

规则：控制状态只在帧域累加；槽是 `ceil(frames / F)` 的派生视图；毫秒只作为策略输入， 不保存为控制状态。诊断同时显示槽与毫秒，避免把
desired 当 cur。

### 3.3 媒体身份与时间

- 源媒体时钟 = **已接收样本数 + 累计跳过的内容帧**，锚在采集墙钟上。
- 源丢内容（切歌缺口、停采）不合成假样本：时间线把缺口以帧为单位报告给块环， 媒体时钟向前跳；各流按自己的 F 量化成 timestamp。
- 真正的静默期由采集后端按墙钟发 `TimelineTick`：不写 PCM，只推进媒体时钟； dispatcher 以节流后的零负载 **时钟
  marker（PT=98）** 注解“源时钟走到这里、此处无内容”。
- 客户端帧身份 = 以本流首帧为基准的重组媒体 timestamp：`frame_index = (wire_ts − base_ts) / F`
  （u64，含亚槽余数；base_ts 是本流首个重组帧的媒体 timestamp）。wire seq 只做排序/丢包 检测， **每内容 datagram 严格 +1**
  （跨分片、跨帧不重锚）。marker 不占内容 seq 空间， 接收端在展开序号之前按 PT 分流，不进 PacketStore、不喂内容缺口统计。
- 唯一允许时间戳跳变的来源：源内容缺口（采集侧）、流身份变化（新会话/合成 resync）。 设备切换不重置 seq、不重置时间轴。

## 4. 服务器数据路径

```text
WASAPI Capture RT（MMCSS）                       ← CaptureManager 持有，故障时重建端点
  → on_capture_block
      → [仅 Opus 且设备采样率 ≠ 48k] 流式 SRC（采集线程内，预分配 scratch）
      → CaptureTimeline::push
          ├─ 块级 QPC 缺口 ≥1ms → sink.skip(帧)（上限 1s/次）
          └─ 真实 PCM 原样 sink.write（不打包、不合成）
      → AudioBlockRing（容量 9600 帧 ≈ 200ms@48k，唯一媒体分发路径）
      → Dispatcher encode worker（数据驱动，jthread）
          → 每流 StreamPacketizer（按该流 F 从环切帧）
          → PCM 直通 / Opus 编码
          → EncodedFrameQueue（每流 32 槽 SPSC）
      → Dispatcher send worker（pacing 驱动，jthread）
          → 分片（≤1400B/datagram；帧 ≤8192B）
          → RTP 头（12B，大端）+ 分片头（2B）；wire seq 逐 datagram +1
          → UdpServer::broadcast_to(stream_id)
              → SessionManager::connected_snapshot()（不可变快照）
              → 按会话族选 IPv4/IPv6 transport
              → 每个目标 endpoint 一条 TxLane（64 datagram SPSC → strand 泵）
```

关键点：

1. **采集 RT 只做有界工作**：QPC 对账、一次 `memcpy` 进块环、原子计数、一次唤醒提示。 不打包、不编码、不碰网络、不加锁、不分配。
   `publish_from_realtime` 里的唤醒是唯一 跨线程动作。
2. **块环坐标系**：样本下标（ring 内物理位置）与媒体帧（源内容位置）分离；
   `media_frame_at(sample_index)` 负责加累计跳变。读者掉队被覆盖时，切分器跳到最旧可读帧 并记一次 resync，而不是永久卡住。
3. **每流上下文**：`StreamContext` 拥有该流的 packetizer、帧缓冲、编码器、`EncodedFrameQueue`、 wire seq 游标与 pacing 相位。流表按
   generation 增量重建，幸存流复用，编码线程与发送 线程各碰自己那一半字段（队列是 SPSC 交接）。
4. **发送 pacing**：发送线程按各流的 `next_send` 醒来取预编码帧发送；晚醒时最多补发
   `DISPATCH_MAX_CATCHUP_BURST` 帧恢复相位，超过则钉回相位（`phase_resets`，正常应为 0）。 队列深度不引入稳态延迟：发送时刻由
   pacing 决定，队列只是预编码帧候车。
5. **扇出**：同一条 datagram 只发给 `stream_id` 精确相等的会话；未绑定（0）不参与。生产环境始终有 流表，会话在 Connect
   时即绑定；未配置流表的旧/测试路径才走全广播。 目标集合来自 SessionManager 的不可变快照；per-destination lane 让慢客户端只影响自己。
6. **时钟 marker**：编码线程按累计 skip 增量探测源跳变（累计计数每 tick 都增长，能覆盖 “同下标的连续静默
   tick”），以零负载帧与音频共用队列，保证“跳变注解先于其后音频”。 节流约 100ms 一条；内容恢复前的待决 marker 立即 flush。

## 5. 客户端数据路径

```text
UDP datagram（transport strand）
  → NetworkFrame::decode（RTP 12B + 分片 2B）
  → 校验 endpoint/SSRC、heartbeat 内部消化、PT=98 分流到 marker tap
  → FrameAssembler（按 (ssrc,timestamp) 重组；超时 max(20ms, 2×ptime)）
  → 校验/重组后的回调：(sequence = frame_index, media_frame, timestamp, ssrc, 仍编码的 payload)
      ├─ arrival tap：JitterEstimator（六分类/乱序回填/tail/stall/arrival）
      ├─ SourceClockTracker（源时钟/漂移观测）
      ├─ 自适应 target（5s 网格 + stall 超阈值时事件触发一次评估，只改设定值）
      └─ PacketStore::push（PushGate 放行时）
  → 播放 RT（后端 callback）
      → ClientRuntime::pull_playback
          → StorePlaybackStage::pull
              → PlayoutController::pull
                  ├─ PacketStore::pull(expected, out_payload)（payload 直达 current_slot）
                  ├─ Opus 解码 / PCM 几何校验
                  ├─ 缺槽分类：源断档 → 静音；网络侧缺失（丢包/晚到）→ PLC/填充（≤50ms，之后静音）
                  ├─ 接缝淡化（1.33ms）
                  ├─ Recover 状态机：Content/Conceal/Starved/SourceSilence/DropToTarget/Resync
                  └─ 高水位 / 越窗 / 卡死（迟到占比 + 填充增长） / hold 超时 → DropToTarget（只改播放头与 floor）
              → 速率执行器（u64 ±300ppm，PI + 漂移前馈；u16 ±1% 纯 P；均 slew 限幅）
              → PlaybackFormatStage（会话 → 端点几何；PCM 直通或 mono→stereo）
      → WASAPI / AAudio 设备缓冲
```

关键点：

1. **收包观测在 transport strand**：arrival 观测、marker 观测、push 进 store 三个 tap 都先经过单向 `ReceiveLifetimeGate` 登记
   RAII lease，再经过 `PushGate`；stop 先关闭 生命门并排空已过门 tap，返回后三个 tap 不再更新
   estimator/tracker/store；resync 编排期间则由 `PushGate` 整体跳过（瞬态包丢弃，不缓冲）。
2. **PacketStore 是唯一的持时窗口**：固定容量、SPSC、按扩展序号落槽；窗口
   `[play_floor, play_floor+capacity)`，`Late` 在 floor 之前，`OutOfWindow` 在窗口之外。 同序号重复包直接判 `Duplicate`，不改变
   `Ready` 槽；`SlotConflict` 表示消费者正在读该槽或 不同序号竞争同一模槽。store 只做排序与有界存储，不等待、 不重锚、不掩盖、不调度。
3. **播放头只由消费者推进**：`pull(expected)` 命中后一次 memcpy 到调用方缓冲，拷贝完成 才推进 floor；重锚只动消费者
   floor/播放头，不 reset 生产者状态。
4. **解码在播放回调线程**：Opus payload 以编码态存进 store，`load_next_slot` 时解码； PCM 是直通。解码/几何校验 → 缺帧处理 →
   接缝淡化 → 速率重采样 → 端点格式映射， 顺序是契约，不得重排。
5. **缺槽必须继续推进**：缺帧不阻塞 RT；输出掩盖或静音并前进时间轴。掩盖上限按毫秒 （默认 50ms），超过后直接静音；PCM 用“40ms
   真实历史 + 最近 10ms 模板重复 + 时间包络”， Opus 用解码器 PLC；两者由同一个全局开关门控。
6. **源断档 vs 网络丢包在缺槽分类上分开**：marker 确认的源静默、或播放头尚未越过
   `source_gap_until` 的缺口 → 源断档（静音），计入 `conceal_src`；其余缺槽 → 网络侧， 计入 `conceal_loss`（PLC/填充）。两者都算
   miss，但归因不同。estimator 的待决 marker 由下一个内容包消费，首包建立基线时也消费，不能继承到第二包。
7. **自适应目标水位**：5s 网格评估；单次 push 的 stall 峰值超过 30ms 时另有一次 stall 事件触发评估（≥1s
   限速、相等时间戳合并、与网格同拍合并、不重排网格）。输入是 tail P99、stall 峰值、实测 block、几何/漂移地板、丢包基线（只用于
   clean 窗）。输出是 目标设定值 T（帧精确），涨跌不移动播放头。调参顺序与 profile 梯度见
   [playback_tuning.md](playback_tuning.md)。
8. **重锚/丢弃**：连续越窗，或迟到占比持续偏高且填充增长（卡死判定）→ DropToTarget； H 冻结且到达前沿不可达（`A−H > cap−T`）→
   前向重锚（落点 `max(H, A_frames) − T`， 按当前动态 T re-prefill）；高水位由 `bl_ewma` + 2 拍确认，避免采集突发误触发。u16
   旧路径另有 “连续 Late 到阈值后退重锚”的冻结行为，不属于当前产品路径。
9. **resync**：generation/SSRC 变化 → 控制线程编排：push 门 Quiescing → recv strand drain 确认 → 停止播放（join RT）→ store
   reset + Prebuffer → estimator reset → 重启播放。 生产环境没有会话内更换 SSRC 的触发器（重发起 = 新会话 = 新
   runtime），该路径由 合成回归测试覆盖。

## 6. 控制路径

### 6.1 协议与会话

- 自有 TCP 二进制协议 **v1**：8 字节帧头（magic/version/type/body_len，小端定宽）， body 上限 4
  KiB；请求/响应严格交替，一条连接一个客户端，服务端不主动推送。
- `Connect` 携带客户端名、能力位、desired/acceptable 流偏好；服务端用 `StreamTable`
  分配或复用流，回 `ConnectAck`：session_id、stream_id、ssrc、格式、F、实际打包时长、 UDP 端口、拒绝原因与 `server_can`。
- 拒绝是结构化的（codec/采样率/声道/打包时长/码率/帧过大/流数上限），不静默降级。 客户端不支持服务端选定的 codec 时连接直接失败。
- 数据面地址 **不下发**：客户端用控制连接对端的地址作为 UDP 目标，仅用 `udp_port`
  覆盖端口；`--udp-port-override` 只改端口，不改地址。

### 6.2 存活分层

| 层             | 机制                                                           | 判定                                                                          | 失败后果                             |
|----------------|----------------------------------------------------------------|-------------------------------------------------------------------------------|--------------------------------------|
| 控制面/session | TCP Keepalive（1s）                                            | 连续 IO 失败判 TransportDead；服务端明确 `session_valid=false` 判 SessionGone | 客户端 `Degraded` 终态，控制面不重试 |
| UDP 关联/路径  | Heartbeat/HeartbeatAck（5B）                                   | 握手期连续 3 个周期无 ACK / 稳态连续 5 个周期无 ACK                           | 客户端 `Degraded` 终态               |
| 服务端 session | `last_seen` 只由 Keepalive 刷新；UDP heartbeat 只维护 endpoint | 超时 5s 后由 reaper 删除（扫描 200ms）                                        | 服务端停止向该会话单播               |

- 服务端对每个合法 heartbeat 都回 ACK：首包建立关联（Created→Connected），之后只刷新 NAT endpoint（漫游/重绑静默跟随，不碰
  `last_seen`）。
- reaper 在独立 strand 上跑定时器，用 `weak_from_this()` 取回 runtime；它同时承担 **逐族 UDP 收包健康**
  观测（IPv4/IPv6/族未定三桶），族静默闸门在 strand 内读，不用原子。
- 控制面死亡是终态：core 不做重连/重新会话；重发起由 GUI/App 新建 runtime 完成。

### 6.3 控制线程与编排

- 服务端：`ControlServer` 有 **自己的 io_context**，由 `ServerRuntime` 的 `control_thread_`
  跑 `run()`；连接状态只在该线程访问，SessionManager 自身线程安全。
- 客户端：`ControlClient` 的 keepalive 有自己的后台线程；`connect/disconnect` 在调用
  `start()/stop()` 的线程同步执行。
- 两端的设备事务（枚举、stop/start、回滚）都在 **控制线程**上串行执行：
    - CLI client：专用 control jthread，500ms tick + 事件唤醒（`wait_control_wake` 分片 ≤50ms）；
    - CLI server：专用 control jthread，500ms 驱动 `service_capture_switching`；
    - C API：内部 control 线程，500ms 监督 tick；
    - GUI server：专用 control jthread，500ms 驱动 `service_capture_switching`（与 CLI 一致）；
    - GUI client：专用 control jthread，500ms tick + 事件唤醒；设备切换请求排队到该线程。
- 控制线程只做短事务；网络 ioc 只留收包/发包/心跳/发送泵。设备枚举/切换的数百毫秒 阻塞不得落在网络 ioc 上，否则收包停摆、心跳
  ACK 停发，被对端读成网络抖动。

## 7. 线程、strand 与实时边界

### 7.1 服务端（CLI，典型）

| 执行域                   | 归属                                         | 职责                                                                        | 停止方式                           |
|--------------------------|----------------------------------------------|-----------------------------------------------------------------------------|------------------------------------|
| io_context 主线程        | CLI main                                     | UDP 收包（每族一条 transport strand）、发送泵、heartbeat ACK、reaper strand | `ioc.stop()`；graceful stop 后退出 |
| Capture RT               | WASAPI 后端                                  | 采集回调 → 时间线/块环；只做有界工作                                        | `stop()` 同步 join 音频线程        |
| Capture event            | WASAPI 后端                                  | 运行期错误投递（只置标志/唤醒）                                             | join                               |
| Dispatcher encode worker | `AudioNetworkDispatcher` jthread             | 数据驱动：切帧 + 编码 + 入队                                                | `stop_callback` → wake + notify    |
| Dispatcher send worker   | `AudioNetworkDispatcher` jthread             | pacing：出队 + 分片 + 扇出                                                  | `stop_callback` → 打断 pacing 等待 |
| Control worker           | `ControlServer` + jthread                    | TCP 连接/协商/keepalive/会话                                                | `stop_callback` → `shutdown()`     |
| Control poll             | CLI 专用 jthread（500ms）                    | 采集切换/默认设备跟随/诊断边沿                                              | 分片 sleep + `stop_requested`      |
| Diagnostics              | CLI 专用 jthread（1s）                       | 聚合快照 + 紧凑行                                                           | 分片 sleep                         |
| Signal                   | `SignalGuard`（独立 `signal_ioc` + jthread） | 两段式 Ctrl+C                                                               | `SignalGuard.stop()`               |

### 7.2 客户端（CLI，典型）

| 执行域            | 归属                                         | 职责                                                                        | 停止方式                        |
|-------------------|----------------------------------------------|-----------------------------------------------------------------------------|---------------------------------|
| io_context 主线程 | CLI main                                     | UDP 收包 strand（重组/arrival/marker/push）、heartbeat 定时器、推送门 drain | `ioc.stop()`                    |
| Control poll      | CLI 专用 jthread（500ms）                    | 错误恢复、resync 编排、默认设备跟随、终态裁决                               | `wait_control_wake` 分片 + stop |
| Playback RT       | WASAPI/AAudio 后端                           | `pull_playback`：取帧/解码/掩盖/速率/格式映射                               | `playback.stop()` join          |
| Backend event     | 后端                                         | 运行期错误投递（只置标志 + 唤醒）                                           | join                            |
| Control keepalive | `ControlClient` jthread                      | 1s Keepalive + 失败判定                                                     | `stop_keepalive()` join（锁外） |
| Diagnostics       | CLI 专用 jthread（1s）                       | 聚合快照 + 紧凑行                                                           | 分片 sleep                      |
| Signal            | `SignalGuard`（独立 `signal_ioc` + jthread） | 两段式 Ctrl+C                                                               | `SignalGuard.stop()`            |

C API：库内 `io_thread`（跑 io_context 与 UDP/timer）+ `control_thread`（500ms 监督 tick）， 调用方线程可随时取快照；线程在
runtime 之前声明、逆序 join。GUI server：runtime io_context 跑在会话线程上，控制 tick 在独立 jthread（与 CLI 同构）；GUI
client：runtime io_context 跑在会话线程上，控制 tick 与设备切换在另一个独立 jthread 上。

### 7.3 strand 与串行域

- 每个 `UdpTransport` 的状态（socket、接收 handler、发送泵、完成回调）只在自己的 **strand** 上执行；server 在启用两族时有
  IPv4/IPv6 两条 transport（两条 strand）， client 按远端地址族只有一条。
- `UdpServer` 的扇出从 SessionManager 取不可变快照，按会话族路由到对应 transport； endpoint 的唯一写入者是收到它的那条
  socket，因此 endpoint 族与 socket 族必然一致。
- 控制面 `ControlServer` 用单线程 `run()`，连接状态不需要 strand；TCP 连接的 “请求→响应→再挂读”保证同一连接没有并发写。
- 跨域数据只经三种方式交接：不可变快照（`shared_ptr<const vector>`）、原子计数/门、 固定容量 SPSC 队列。热路径不共享可变普通成员。

### 7.4 实时边界（硬契约）

Capture/playback 回调内 **禁止**：mutex/阻塞锁、动态分配、同步文件/网络 IO、睡眠等待 业务条件、依赖另一个 RT producer
的共享可变状态。允许：`memcpy`、原子操作、有界计算、 一次唤醒提示。

回调生命周期契约（capture 与 playback 相同）：

```text
start() 返回成功 → 回调可以开始
stop()          → 等待回调不可能再运行（join 音频线程）→ 返回
```

因此 runtime teardown 可以安全销毁/重建音频组件。 **禁止在 block/event 回调内调用 stop ()/start ()**：`stop()` 会 join
当前线程导致自死锁；运行期错误必须走 event 回调置标志， 由控制线程执行事务。例外：AAudio 的 error callback 不与 `close()`
同步，`stop()` 不 join 它——回调只携带 generation，并经注册表取得 `shared_ptr<StreamState>`；stop 先 retire/注销 再 close
data stream，迟到回调查不到状态或被 active 门控静默丢弃，不访问已析构的 slot/self。

## 8. 所有权与生命周期

### 8.1 Runtime 状态机

```text
Created ──start()──> Starting ──成功──> Running ──终态条件──> Degraded
                         │                  │                     │
                         └──失败──> Stopping <──stop()────────────┘
                                             │
                                             └──> Stopped（终态，不可再 start）
```

- `Degraded` 是 **一次性终态**：网络/控制面死亡或不可自愈的运行期错误，由上层观察到后
  `stop()`。core 不在 `Degraded` 里重试。
- `Fatal`（播放/采集候选链耗尽）不是 runtime 状态，而是音频管理器的终态；监督 tick 给出 `StopFatal`，由前端 stop runtime 并退出。
- `stop()` 可从其它线程并发调用：内部用 lifecycle mutex 与 `start()` 串行化，会等当前
  `start()` 完成后 teardown。`stop()` 幂等。

### 8.2 组件生命周期（声明顺序 = 契约）

服务端：块环与流表必须在 dispatcher/control 之前声明（dispatcher 与 control 持裸指针）； dispatcher/control 在采集 RT
与各自线程启动 **之前**构建完毕；control 在 control 线程 之前声明。采集设备只在构造期做格式探测，运行期由 CaptureManager
按候选链重建端点。

客户端：源时钟跟踪器先于播放窗口声明（pull 持裸指针）；push 门先于 resync 状态机声明 （状态机构造引用门）；estimator 与
callback gate 用 `shared_ptr` 保活，残留 strand 任务/ 晚到通知不会访问已销毁对象；stop 顺序上先停 playback（切断消费者）再停
UDP，store/ tracker 最后销毁。

### 8.3 停止顺序

服务端：

```text
Stopping
  → control.shutdown()（停止接受连接与信令）
  → control thread request_stop + join
  → cancel reaper timer
  → dispatcher.stop()（encode/send 两个 worker request_stop + join）
  → udp.stop()
  → capture.stop()（最后切断生产者）
  → sessions.clear()
  → Stopped
```

客户端：

```text
Stopping
  → control_.stop_keepalive()（锁外；先停探活并 join ping 线程）
  → 取消设备事件合并窗口
  → resync_quiescence_.finish()（还原 push 门、清挂起 resync）
  → playback.stop()（切断消费者，join 音频线程）
  → udp.stop()（收包/heartbeat/transport）
  → TCP Disconnect（best effort；控制面已死/UDP 已判死/ACK 陈旧时跳过）
  → Stopped
```

先停 keepalive 必须在锁外，否则 ping 线程、gate、lifecycle 锁可能三方死锁；先停 playback 是为了让 teardown 不与音频回调交叠。

### 8.4 门与静止

| 机制                     | 保护对象                           | 语义                                                                                                                                                       |
|--------------------------|------------------------------------|------------------------------------------------------------------------------------------------------------------------------------------------------------|
| `CallbackGate`           | 异步通知访问 runtime 生命周期      | mutex 保护 owner 指针；`detach()` 后晚到回调静默丢弃；回调异常不越过线程边界                                                                               |
| `ReceiveLifetimeGate`    | stop 后的 UDP 晚到事件             | recv strand 三个 tap 入口用 CAS 登记 RAII lease；进入 Stopping 时单向关闭并等待已过门 tap 排空，残留 handler 不再访问 runtime 依赖                         |
| `PushGate`               | resync 期间的 store/estimator 静止 | recv strand 三个 tap 入口 acquire load，仅 `Running` 放行；控制线程置 `Quiescing` → strand drain 确认 CAS 到 `Quiesced` → 事务；超时 2s 还原并保留 pending |
| `ResyncQuiescence`       | resync 编排状态机                  | Idle/WaitDrain/Execute/Timeout；tick 驱动、不 sleep、不阻塞 ioc                                                                                            |
| `DeviceEventMergeWindow` | 设备快照决策                       | 首份通知钉 1s deadline，窗口内后续只覆盖快照；到期决策一次，最新快照胜出                                                                                   |

### 8.5 线程停止协议

所有自有线程都是 `std::jthread` + `std::stop_token`：停止 = `request_stop()`，循环条件判
`stop_requested()`，析构 auto-join 兜底。 **阻塞型线程必须在线程体内注册 `stop_callback`
主动打断**（条件等待、pacing 等待、io_context.run、WASAPI event、信号 ioc），否则
`request_stop()` 唤不醒、析构 join 永久挂住。线程若被自身要求停止（WASAPI 自连接、 ping 线程内调 `stop_keepalive()`
），必须跳过对自身的 join；外部调用则必须等待 handler 与 线程退出，不能在 handler 活跃时提前返回。

两段式 Ctrl+C：第一次信号走优雅退出；第二次经独立 `signal_ioc` 派发后直接
`_Exit(128+signo)`（SIGINT→130、SIGBREAK→149）。复用主 ioc 会让第二次信号永不派发。

## 9. 背压、队列与溢出策略

所有跨线程/跨模块缓冲都是 **固定容量 + 明确溢出策略**；没有无界队列，也没有“满了就阻塞 RT 线程”的设计。

| 缓冲                | 容量                        | 满/溢出策略                                                                   | 说明                                              |
|---------------------|-----------------------------|-------------------------------------------------------------------------------|---------------------------------------------------|
| UDP 内核收发缓冲    | 各 64 KiB                   | 内核丢包                                                                      | 吸收调度/网络突发；不是协议缓冲                   |
| 每目标 TxLane       | 64 datagram（2 的幂）       | 外部生产者入队：drop-newest；strand 本地入队：drop-oldest；in-flight 不受影响 | 每目标一条 lane，慢客户端不影响别人               |
| 发送追赶            | 一次唤醒最多 5 帧           | 超过则钉回相位（`phase_resets`）                                              | 晚醒小突发由接收端抖动缓冲吸收；正常应为 0        |
| `AudioBlockRing`    | 9600 帧（≈200ms@48k）       | 覆盖最旧；落后读者 `read()` 返回 0 并由切分器 resync                          | 环是“已写入未被各流取走”的积压窗口，稳态近空      |
| `EncodedFrameQueue` | 每流 32 槽                  | drop-newest                                                                   | 只装预编码帧；深度不引入稳态延迟                  |
| `PacketStore`       | 默认 110ms 折槽，4..1024 槽 | `Late`/`OutOfWindow`/`SlotConflict` 拒收；显式重锚                            | 唯一持时窗口；不自动扩容                          |
| 乱序回填 pending 环 | 固定 32                     | 满时强制提交最旧一条                                                          | 存储护栏，不是语义窗；语义窗 = max(50ms, 3×ptime) |
| 估计器乱序位图      | 64 包                       | 超窗未回填判丢包                                                              | 存储上限；不延迟播放                              |
| 采集 SRC scratch    | 100ms 输出                  | 输出不足时只消费部分输入并计数告警                                            | 正常应吃得下；不吃满是几何/配置问题               |
| 控制面 body         | 4 KiB                       | 拒绝                                                                          | 控制面唯一输入边界，严格解码                      |
| 流表                | 最多 8 条流                 | 结构化拒绝 `stream_limit_reached`                                             | 客户端数少，流数必须有界                          |
| 设备事件合并        | 1s 窗口                     | 最新快照胜出                                                                  | 蓝牙连接风暴只决策一次                            |
| 诊断快照            | 结构体                      | 无队列；原子近似读                                                            | 不保证各字段同一瞬间                              |

队列的共同规则： **容量只覆盖抖动/突发，不用队列深度换稳定性**；缓冲一旦被用作“等待 更多数据”的手段，就等于把延迟加到端到端链路上，文档不得把它描述成“更稳”。

## 10. 错误与恢复模型

### 10.1 分类

| 类别                  | 例子                                                   | 处理                                               | 终态？             |
|-----------------------|--------------------------------------------------------|----------------------------------------------------|--------------------|
| 配置/启动错误         | 格式非法、端口为 0、端点非法、设备不可用               | `start()` 失败并写可操作日志，runtime 回 `Stopped` | 是（对象不可复用） |
| 可恢复的设备/网络事件 | 设备拔出、默认设备变化、采集断档、网络晚到/丢包        | 会话内事务或无状态掩盖/重锚                        | 否                 |
| 会话/控制面死亡       | TCP keepalive 失败、UDP heartbeat 判死、服务端会话消失 | `Degraded`，上层停止                               | 是                 |
| 音频端点链耗尽        | 播放/采集候选链 + 重试预算都失败                       | 管理器 `Fatal`，监督停 runtime                     | 是                 |
| 流身份变化            | generation/SSRC 变化（合成回归可触发）                 | resync：静止 → reset → Prebuffer → 重启播放        | 否                 |

### 10.2 设备切换事务（两端同构）

```text
控制线程：管理状态 = Switching
  捕获 previous_active_device
  backend->stop()          ← 同步 join；返回后旧回调不再触碰共享缓冲
  依次尝试去重候选 [target, previous, system_default]
  首个成功 → Running；链耗尽 → 服务端 Fatal；客户端 Fatal 或 RetryPending
```

- break-before-make：join 保证生产者/消费者唯一性交接。服务端时间线在事务期间没有 生产者，客户端播放窗口在事务期间没有消费者；块环与窗口内容保留（结转），不清空。
- 服务端采集侧丢失动作恒为 `Fatal`（钉住的采集源不可用即停，不静默换源）；客户端播放侧 恒为 `FallbackToSystem`（“永不主动静音”）。
- 服务端预算分两档（对称客户端）：错误驱动 restart 10s/3（超限 Fatal——采集侧没有 “降级到别的声源”这条退路）、默认设备跟随
  10s/3（耗尽只暂停跟随，绝不 Fatal、不占用 错误预算）。两者共享计数会让用户连拨三次系统默认输出就把错误预算烧光。
- 客户端预算分三档：设备丢失（10s/3）、路由未稳定 settle（5s/8，节流 200ms）、默认设备 跟随（10s/3，耗尽只暂停跟随，绝不
  Fatal）。链末回滚重试不在调用线程 sleep：事务返回
  `RetryPending`，由 500ms supervision tick 分次驱动（最多 4 次，退避 200ms×n），终态
  `RolledBack` 或 `Fatal`。
- 设备切换不改变会话、格式与时间线；不触发 seq/时间轴重置，不碰 resync 门。

### 10.3 媒体侧恢复

| 现象                         | 检测                                                 | 恢复动作                                                                                                      |
|------------------------------|------------------------------------------------------|---------------------------------------------------------------------------------------------------------------|
| 源断档（切歌/停采）          | 采集 QPC 缺口 ≥1ms 或静默 tick；marker 注解          | 服务端只推进媒体时钟；客户端按源断档分类静音（不计 PLC），播放头按 marker ratchet                             |
| 网络晚到/丢失                | PacketStore `Missing`/`Late`                         | 缺槽 PLC/填充（≤50ms）→ 之后静音；连续越窗或卡死判定 → DropToTarget；u16 旧路径的连续 Late 后退重锚属冻结行为 |
| 高水位积压                   | `bl_ewma` > T + max(10ms, gap_p99) 持续 2 拍         | DropToTarget：播放头落到 clamp(H−T, first_available, H)                                                       |
| 播放头领先于发送端           | 连续 Late 达到 `late_reanchor_ms`（仅 u16 冻结路径） | 后退重锚到“最新已见 − target”；u64 路径由卡死判定走 DropToTarget                                              |
| 窗口锁死（H 冻结、A 不可达） | `A−H > (cap−T)×F` 且前沿为空                         | 前向重锚：落点 `max(H, A_frames) − T`，re-prefill                                                             |
| 流重启/设备切换空档          | pull 间隔超过端点几何阈值                            | 重锚到目标深度；不清 store                                                                                    |
| 流身份变化                   | 源时钟 generation 变化                               | resync（§5 点 9）                                                                                             |

### 10.4 错误通道

两端的 `last_audio_error` 都是“当前未恢复错误”的值语义（不是历史锁存）：成功的恢复 事务清零；`RetryPending`
不算成功，不清零。错误与事件纪元打包进同一个 64 位原子 （`audio_error_epoch()`），轮询方一次读取即可得到“新错误 + 新
epoch”，不会读到 新错误配旧 epoch；同值重复不推进纪元。服务端另有采集 `quiescent/last_gap` 状态。 两端的
`last_start_error()` 同形：`start()` 失败给出可行动的中文短句（含 `reason=`
代码），成功启动清空。

后端用 `has_pending_error()` 覆盖“错误已锁存 → event callback 返回”的投递窗口；监督线程 在该窗口内不得把已停止消费的流当成
silent death 重启。WASAPI 与 AAudio 都实现该 fence； 未提供 fence 的后端由 runtime 的一拍错误投递握手兜底。旧 generation
的迟到事件仍由 PlaybackManager/CaptureManager 的 provenance 检查丢弃。

### 10.5 终态裁决

两端都用 `poll_control()` 做“一拍事务 + 终态裁决”，裁决只给结论、不执行 stop （各前端停自己的 io_context 并退出）。

客户端 500ms 监督 tick 依次执行：错误驱动恢复 → resync 检查 → 默认设备跟随 → 到期设备 快照决策 → 几何地板校正，然后裁决：

- 网络/控制面死亡 → `StopDegraded`；
- 播放链耗尽（`Fatal`）→ `StopFatal`；
- 否则 `Continue`。

服务端的 `poll_control()` 先跑 capture 切换服务（错误驱动 restart + FollowSystem 跟随）， 再裁决：后端内部错误（非设备丢失）已置
`Degraded` → `StopDegraded`；capture 链耗尽 / 重试预算超限 → `StopFatal`。裁决原因经 `TerminalReason` /
`last_terminal_error()` 可查。

裁决函数只给结论，不执行 stop；各前端停自己的 io_context 并退出。

## 11. 关键不变量

以下每一条都是“破坏即 bug”，跨模块共享：

| 编号   | 不变量                                                                                                                                                                                                  |
|--------|---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|
| INV-1  | **RT 契约**：capture/playback 回调内无锁、无分配、无同步 IO、无睡眠；只做有界工作与原子发布                                                                                                             |
| INV-2  | **一个会话一套几何**：一个会话格式、一个块环、一个采集时间线；PCM 不重采样，Opus 仅采集侧一次 SRC；设备切换不重协商格式                                                                                 |
| INV-3  | **时间轴连续**：设备切换允许包空档，禁止 seq 重置/时间轴重置/会话重建                                                                                                                                   |
| INV-4  | **媒体时钟 = 样本 + 累计跳过**；内容缺口以 timestamp 跳变表达，不用假样本填充；marker 只注解时钟，不占内容 seq                                                                                          |
| INV-5  | **帧身份 = `(wire_ts − base_ts) / F`**（相对本流首帧的媒体 timestamp，u64，含亚槽余数）；wire seq 只做排序，每内容 datagram 严格 +1，不重锚                                                             |
| INV-6  | **单生产者**：采集时间线/块环一个 RT 写者；encode worker 单线程；send worker 单线程；PacketStore 一生产者一消费者；每条 TxLane 一个外部生产者                                                           |
| INV-7  | **唯一播放路径**：PacketStore + PlayoutController；处理顺序 decode → conceal/fill → splice → rate → format，不得重排                                                                                    |
| INV-8  | **播放头只由消费者推进**；重锚只动消费者 floor/播放头；缺帧不得阻塞 RT                                                                                                                                  |
| INV-9  | **所有队列有界且溢出策略明确**；不用队列深度换稳定性                                                                                                                                                    |
| INV-10 | **目标水位护栏**：`T_max = capacity − headroom`（仅 u64，20ms 时间量折槽）；漂移地板钳到 T_max，不得反转上界 clamp；高水位只认 `bl_ewma` + 2 拍；loss 永不驱动涨；reserve 在 clean 窗内衰减，不永久棘轮 |
| INV-11 | **掩盖有上限**：连续掩盖 ≤50ms（PCM 填充/Opus PLC 同语义），超限直接静音；不得制造“像音频”的假信号                                                                                                      |
| INV-12 | **网络族语义**：每族一条 socket（v6_only），控制面与数据面共用该族绑定地址；“能连上控制面 ⇒ 该族数据面在服务”由构造成立；`::ffff:` 永不进入系统                                                         |
| INV-13 | **生命周期**：runtime 一次性；`stop()` 返回后回调不再运行；禁止在回调内 stop/start；晚到通知经 gate 丢弃                                                                                                |
| INV-14 | **控制面不承载音频**；UDP 心跳不刷新 `last_seen`；控制面死亡不重试                                                                                                                                      |

## 12. 已知偏差与边界

以下不是设计目标，而是当前实现与理想状态之间的已知差距；文档不得把它们写成“已解决”。

1. **采集 RT 上的非严格实时操作**：
    - `publish_from_realtime()` 的 `std::atomic::notify_one()` 在部分标准库实现上不是 lock-free（libstdc++ 走全局 futex
      表加锁，MSVC 走系统调用），由采集 RT 每块调用一次；
    - WASAPI 采集循环在 `DATA_DISCONTINUITY` 分支的日志只在 `AQUA_SERVER_RT_DEBUG_LOG`
      打开时存在（生产默认关闭）；打开后是同步写日志（sink 带锁），不能作为性能基线。
      `notify_one` 在故障/切歌时成簇触发，是 xrun 的潜在来源，未移除。
2. **到达时间戳包含用户态底噪**：生产口在 transport strand 上取 `steady_clock::now()`， 包含 strand 排队与 IOCP 完成
   dequeue 的延迟；实测 p99≈16–22µs，远低于 0.5ms 门限， 因此不修代码，只在仿真 harness 里参数化建模。
3. **resync 编排在生产没有触发器**：会话内既不变格式也无变 SSRC；真实重发起 = 新会话 = 新 runtime。`PushGate`/resync
   路径由合成回归测试覆盖，生产代码保留但基本不执行。
4. **u16 旧路径冻结**：只用于冻结回归，不是产品行为；生产恒走 u64 精确媒体路径。
5. **采集块字段未上线**：几何地板用观测到的到达间隔 P99 估计采集块，未建立时 退回 10ms 名义值；不在当前路线图。
6. **控制面协议没有推送**：服务端不能主动通知格式/流变化；重协商只有断开后重新 Connect。
7. **Android 只有播放**：AAudio 采集未实现，设备跟随由推送驱动，轮询在 Android 上是 no-op。

## 13. 关联文档

- 服务端采集/发送细节：[server_audio_path.md](server_audio_path.md)
- 客户端窗口/控制/掩盖细节：[client_playback.md](client_playback.md)
- 控制面与 UDP 线格式、会话/地址：[network.md](network.md)
- 设备模型与切换预算：[devices_and_switching.md](devices_and_switching.md)
- 快照字段与日志点位：[diagnostics.md](diagnostics.md)
- 数值与默认值：[configuration.md](configuration.md)
- 当前状态与残余：[status.md](status.md)、[known_issues.md](known_issues.md)
- 决策与“不要再引入”：[decisions.md](decisions.md)
