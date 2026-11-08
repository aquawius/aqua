# 流程模型

> **v2 说明**：控制面已换成自有 TCP 二进制协议（无 gRPC/protobuf），服务端地址模型收敛为"每族一个地址、两条面各一个端口"。本文中若出现 `gRPC` / `--rpc-ip` / `--udp-ipv4` / `--udp-advertise-*` / "按族分槽通告"，以 `network_design.md`、`protocol.md`、`modules/control.md` 为准。

端到端时序：连接建立、稳态、故障与关闭。状态机与 stop 顺序见 `threading_and_lifecycle.md`。

## 1. 连接建立

```text
Client                              Server
   │── gRPC Connect(client_name) ───►│  创建 Session(Created)，返回
   │                                 │  session_id + udp/udp6 两个槽 + format + F
   │◄── ConnectResponse ─────────────│
   │  按自己的族选槽（v4→udp，v6→udp6）；槽不存在 = 该族不被服务 → 硬失败
   │  校验格式 / F / 端口；槽值是 wildcard sentinel 时回退到 rpc_ip
   │                                 │
   │── UDP heartbeat(session_id) ──►│  on_heartbeat(id, sender, family)：
   │                                 │  首包记 NAT endpoint + 族，置 Connected，
   │◄── UDP HeartbeatAck ──────────│  刷新 last_seen；之后续命只跟随 endpoint
   │                                 │  （每包回 ACK，且只从收到包的那条 socket 回，
   │                                 │   不碰 last_seen）
   │                                 │
   │◄════ UDP Audio datagrams ═══════│  之后持续广播到 Connected session
```

要点：

- gRPC 建/删 session、下发参数，并经 proto Keepalive 探活（session 存活由它刷新）；音频在 UDP 数据面，UDP heartbeat 只维持 NAT 映射与漫游 endpoint 更新，不续存活。
- heartbeat 之前 session 处于 `Created`，没有可信 UDP endpoint，server 不会向它广播。
- client 的 UDP remote 取自 ConnectResponse 中**自己族**的槽（`udp` / `udp6`）；槽值是 wildcard sentinel 时回退到 gRPC 的 `rpc_ip`（端口仍用响应中的端口）。槽不存在即该族数据面不被服务，Connect 直接失败（不静默回落到另一族）。

## 2. 稳态

```text
Server: capture → packetizer → SPSC queue → dispatcher → UDP broadcast
Client: UDP receive → JitterBuffer::push ; playback 回调 → JitterBuffer::pull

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

client 侧间隙由 JitterBuffer 水位机制吸收；server 侧间隙表现为 packet gap，由对岸 client 的 JitterBuffer 饥饿路径吸收。 seq
与会话都不重置。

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
Client: grpc.stop_keepalive() → playback.stop() → udp.stop() → gRPC Disconnect(best-effort)
Server: capture.stop() → cancel reaper → dispatcher.stop()+join
        → udp.stop() → grpc.shutdown()+join → sessions.clear()
```

原则：先停消费端/生产端，再停网络，最后清控制面，避免 teardown 与 RT 回调交叠（见 `threading_and_lifecycle.md` 第7节）。
