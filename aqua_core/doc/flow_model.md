# 流程模型

> reflect 说明：控制面是自有 TCP 二进制协议（无 gRPC/protobuf），控制面与数据面共用同一数字端口、
> 按地址族各一条 socket。细节以 `architecture.md`、`protocol.md`、`modules/control.md` 为准。

端到端时序：连接建立、稳态、故障与关闭。状态机与 stop 顺序见 `threading_and_lifecycle.md`。

## 1. 连接建立

```text
Client                                Server
   │── TCP Connect(name, capabilities, │  建 Session，协商/复用它要的那条流
   │      desired + acceptable) ──────►│  （校验能力 → join/新建 → 分配 stream_id + SSRC）
   │◄── ConnectAck(实际 profile) ──────│  session_id + udp_port + format + F +
   │     或拒绝(reason + server_can)   │  codec + packet_us + 实际码率
   │  数据面地址 = 控制连接的远端地址   │
   │  端口 = ack.udp_port（不可推导）   │
   │                                 │
   │── UDP heartbeat(session_id) ────►│  首包确定 association：记 NAT endpoint + 族，
   │◄── UDP HeartbeatAck ────────────│  只从收到包的那条 socket 回
   │                                 │
   │◄════ UDP Audio datagrams ════════│  只发给绑定了该 stream_id 的 session
```

要点：

- 控制面是自有 TCP 二进制协议：Connect / Disconnect / Keepalive / Error；**媒体不经控制面**。
- session 存活由 proto Keepalive 刷新（TCP）；UDP heartbeat 只维持 NAT 映射与漫游 endpoint，
  不参与存活判定。
- heartbeat 之前 session 处于 `Created`，没有可信 UDP endpoint，server 不会向它广播。
- 客户端只按应答建链路：格式、F、SSRC、端口全部用 ack 的值，不自行推导；拒绝是结构化的
  （`reject_reason` + 人类可读 detail + `server_can`）。

## 2. 稳态

```text
Server: capture → 共享 PCM（block ring / 帧队列）→ 每流 packetizer+编码器 → 分片 → dispatcher → 按 stream_id 扇出
Client: UDP receive → 重组（ssrc,timestamp）→ PacketStore::push ; 设备回调 → pull_playback → PlayoutController

heartbeat 首包建连（首个有效 ACK 确定 association）；之后 heartbeat 每 1s 一次做 NAT 映射 + endpoint 续命，server 每包回 ACK；
session 存活由 proto Keepalive（1s/800ms）刷新 last_seen
Server reaper 每 200ms 扫一次，删除 last_seen 超过 5s 的 session
control timer 每 500ms 一次：server 检查 capture 切换，client 检查 playback 恢复与默认设备跟随
```

只有 proto Keepalive（+ 建连跃迁）刷新 `last_seen`；heartbeat 只刷新 endpoint；Audio datagram 不更新（见 `protocol.md` 第5节）。

## 3. 设备故障与切换

设备故障不再是终止事件，而是一次会话内的端点重建。两条驱动路径：

```text
错误驱动（路径 1）
  backend event 回调（DeviceDisconnected，事件带 stream generation）
    → manager 按 generation 过滤：不属于当前流的事件计入 stale_events_dropped 后丢弃
    → 置待处理标志（不 stop、不置 Degraded）
    → control tick（500ms）执行 restart 事务

主动跟随（路径 2，仅跟随系统 / RouteIntentOwner::None）
  管理状态 tick 轮询系统默认设备
    → 与当前实际设备不同 → 执行 restart 事务
```

restart 事务（两侧同构）：

```text
管理状态 = Switching
  退认当前流（active_generation = kNoStreamGeneration）→ teardown 期间的事件即被丢弃
  捕获 previous_active_device
  stop 旧流（同步 join）
  候选链（按意图归属分化：跟随系统 = [目标, 先前的实际设备, 系统默认]；
  钉住(User) = [目标] 单层、不可用即 Fatal）逐个尝试，首个成功即 Running
  （成功即认领新流：active_generation = backend.generation()）
  链耗尽 → Fatal → CLI 停止会话
```

client 侧的失败在进候选链之前先分类（`PlaybackManager::restart_on_error()`）：流刚起来就死（backend 已 `!is_running()`
且流龄 < 400ms）判为 **路由未稳定**，走独立的 5s/8 预算并按 200ms 节流；其余走 **设备丢失**的 10s/3 预算。节流命中时不改任何状态直接返回，
由路径 1 之外既有的"静默死流"兜底在下一个 tick 重新驱动。capture 侧无 settle 预算（见
`playback_switching_design.md` 第16.3节、`capture_switching_design.md` 第4节）。

切换期间的空隙由播放窗口吸收：窗口内的缺包走掩盖（PCM 重复+衰减 / Opus PLC），水位偏差由目标
（tail/stall 预测）与 ±1% 速率执行器缓慢修正；窗口外的迟到批次由 store 的 backward reanchor 重新锚定。
seq 与会话都不重置。

## 4. 故障路径总表

| 事件                                              | 检测者                               | 结果                                                |
|---------------------------------------------------|--------------------------------------|-----------------------------------------------------|
| 设备断开 / 失效                                   | capture / playback event 回调        | 先按 stream generation 过滤归属，再走 restart 事务；成功则继续，链耗尽 → Fatal → stop |
| 设备丢失重试超限（10s 内 3 次）                   | `CaptureManager` / `PlaybackManager` | 直接 Fatal，不再触碰后端 → CLI stop                 |
| 路由未稳定重试超限（5s 内 8 次，**仅 client**）   | `PlaybackManager`                    | 直接 Fatal → CLI stop；节流期间不改状态，由 supervision tick 再驱动 |
| 事件属于已退役的流（迟到讣告）                    | manager 的 generation 过滤           | 计入 `stale_events_dropped` 后丢弃，不触发任何事务  |
| 非设备的后端错误                                  | event 回调                           | 置 `Degraded`，CLI control poll（500ms）stop + exit |
| HeartbeatAck 连续 miss（握手期 3 次 / 稳态 5 次） | client 存活定时器                    | liveness failure → `Degraded`（双致命其一）         |
| session 超时（5s 无 Keepalive）                   | server reaper                        | `remove_expired_sessions`                           |
| loopback quiescence（无 render client）           | capture 20ms 超时探测                | 上报 `Quiescent` 状态（**不是错误**），不合成样本；接收端自行 conceal |
| 畸形 / 长度不符的 payload                         | UDP 解码校验                         | 计数并丢弃，不终止接收循环                          |

`Degraded` 是一次性终态：没有回到 `Running` 的路径，由上层（CLI）负责停进程。自动重连不在 runtime 状态机内——它属于应用层
策略（Android App 在 Kotlin 层以 3s 退避重连，runtime 不感知）。

## 5. 关闭

```text
Client: stop_keepalive() → 取消设备事件合并窗口 → playback.stop() → udp.stop()
        → TCP Disconnect(best-effort；控制面/UDP 已判死则跳过)
Server: control.shutdown()+join（先停止接受连接与信令）→ 取消 reaper
        → dispatcher.stop() → udp.stop() → capture.stop() → sessions.clear()
```

顺序理由（architecture.md §11）：先停控制面，teardown 窗口里就不会有新客户端拿到一条
永远没有音频的会话；发送侧先于采集停止，数据面不会比会话活得更久。

原则：先停消费端/生产端，再停网络，最后清控制面，避免 teardown 与 RT 回调交叠（见 `threading_and_lifecycle.md` 第7节）。
