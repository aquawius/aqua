# Aqua 运维与排障

本文是现场排障手册：按“症状 → 先看什么 → 动作”的顺序组织，不解释全部实现。
行为以代码为准，数值默认值/上限只在 [configuration.md](configuration.md) 维护；诊断字段的
完整语义与日志点位见 [diagnostics.md](diagnostics.md)。文中主机、路径、设备 id 一律用
`<server-ip>`、`<log-file>`、`<device-id>` 这类占位符，不写私有实验环境。

一条总原则： **先分责，再调参。** 延迟/断续可能来自采集、网络、播放或设备端点；在证明属于 哪一侧之前改播放参数或加大缓冲，通常只是把问题搬到另一处。

## 1. 快速分诊

### 1.1 先看哪个状态

| 现象           | 第一现场                                                               | 下一步                                   |
|----------------|------------------------------------------------------------------------|------------------------------------------|
| 客户端连不上   | server 启动行的 `bind/served`、`tcp:`；客户端错误详情                  | 查端口/地址族/防火墙/绑定地址，见 §2.1   |
| 连上但没声音   | client `state` → `net.rx` → `pb.pstate` → `po.on/anchored` → `po.miss` | 分清“没收到/没开播/在掩盖”，见 §2.2      |
| 有声音但断续   | client `po.late/oow/miss/conceal_*`；server `capture/dsp`              | 按 §4 分采集/网络/播放                   |
| 延迟越来越大   | client `po.lead/tgt/floor`、`ratio`、`drop/resync`                     | 看水位是否贴 T_max、速率是否饱和，见 §4  |
| 切换设备后异常 | client `state{ls,seq}`/`pb.pstate`；server `audio{sw,route,ls}`        | 先判断事务状态与预算，见 §6              |
| 客户端自行退出 | 日志尾部、`state`、`pb.pstate`、`heartbeat_failed`                     | 区分正常停止 / Degraded / Fatal，见 §6.2 |
| 服务端会话残留 | server `sess`、`rem/exp`                                               | 等 reaper 或查控制面存活，见 §3          |

诊断行的读序：

```text
Client: state → net → po → pb → stream → led
Server: state → audio → capture → pktz → ring → dsp → net → sess → led
```

每秒一行是 **Info** 级，默认可见；`--log-level debug` 增加启动配置与判定明细，`trace` 才 包含逐包 `event=playout.pot`/
`event=playout.pof` 和底层收发。字段是独立原子的近似读值， **同一行不是同一瞬间的事务**，
不要用单行内两个字段的小数差做因果结论（见 [diagnostics.md](diagnostics.md) §1.3）。

### 1.2 启动与退出码

最小启动（占位值按现场替换）：

```powershell
.\aqua_server_cli.exe
.\aqua_client_cli.exe --server-ip <server-ip>
```

常用排障启动：

```powershell
.\aqua_server_cli.exe --log-level debug --log-file <server-log>
.\aqua_client_cli.exe --server-ip <server-ip> --log-level debug --log-file <client-log>
```

退出码（当前 CLI 实现）：

|       退出码 | 含义                                                                                                  |
|-------------:|-------------------------------------------------------------------------------------------------------|
|            0 | 用户停止（Ctrl+C 一次）、正常运行结束，或 `--help` / `--version` / `--list-devices`                   |
|            1 | 参数/启动失败，或运行期终态失败（客户端 Degraded / playback fatal；服务端 Degraded / 采集切换 Fatal） |
| 128 + signal | 第二次 Ctrl+C 强制退出，跳过清理但会排空一次日志                                                      |

**两端终态失败都返回 1**：服务端在控制线程观察到 `Degraded` 或采集切换 `Fatal` 时 置失败标志，正常 `stop()` 后 `main` 返回
1（日志分别为 `event=server.degraded` /
`event=cli.capture_switch_fatal`）；客户端用 `event=cli.degraded` /
`event=cli.playback_fatal`。脚本可以直接用退出码判断，也可以结合日志尾部确认原因。

## 2. 常见症状

### 2.1 客户端连不上

按顺序检查：

```text
server 启动行：event=cli.started bind_v4=... bind_v6=... tcp_port=... udp_port=... served=...
client 启动：TCP connect 是否成功；错误消息是否带 detail/reject_reason/server_can
客户端 --server-ip 是否为具体字面量（不解析 DNS，不接受通配/ v4-mapped）
客户端与服务端的地址族是否一致；被 --bind-ipv4/--bind-ipv6 none 关掉的族连控制面都没有
端口是否被其他进程占用/被防火墙拦截
```

动作：

- 服务端只绑定了某一族、客户端却用另一族地址：换地址或调整 `--bind-ipv4`/`--bind-ipv6`；
- `--server-ip` 写主机名/通配地址：改成具体的 IP 字面量；link-local IPv6 必须带
  `%<ifIndex>`；
- 服务端在 NAT/端口映射后：检查 `--tcp-port`/`--udp-port` 的实际映射，见 §8；
- 握手被拒绝：错误消息会带服务端能力/原因（codec、几何、流数上限等），按消息修正请求， 不要反复重试同一组参数。

### 2.2 连上但没有声音

按链路顺序排除，不要一上来调 T：

| 检查                                               | 典型结论                                                      |
|----------------------------------------------------|---------------------------------------------------------------|
| client `state=running`、`pb.running=true`          | 进程与播放后端活着                                            |
| server `dsp.bc`/`dsp.pub` 是否在增长               | 服务端是否真的在发；`frames_without_clients` 说明有没有订阅者 |
| client `net.rx` 是否增长、`rxerr`/`rxunr` 是否异常 | 收包路径是否通                                                |
| `net.plm`（payload mismatch）是否增长              | 几何/codec 与握手不符，通常换 codec/F 后对端没按 ack 重建链路 |
| `po.on` / `po.anchored`                            | 是否已开播/攒够 prefill；长时间 false 看 `late/oow` 是否在涨  |
| `po.miss` / `po.late` / `po.oow`                   | 是“没数据”还是“数据来晚了/在窗外”                             |
| `po.lead` / `po.tgt` / `po.cap`                    | 水位是否贴 0 或贴容量                                         |
| `pb.pstate` / `pb.err` / `stream.xrun`             | 播放端点是否起流/欠载/报错                                    |

常见解释：

- `rx=0`：先查 UDP 路径（族、端口、防火墙、`--udp-port-override`），不是播放问题。
- `rx>0` 但 `plm>0`：payload 几何与握手不一致；检查 codec/F/profile 是否在连接后改过。
- `anchored=false` 长期不变：prefill 不够（`lead` 上不去）或包全被 store 拒绝（`oow/late`
  在涨）；先看服务端是否在发、客户端是否用错流。
- `anchored=true` 但 `sil≈pf`（输出静音）：窗口没有可用槽，查服务端/网络与 `miss`；不要 把静音当成“设备没坏所以正常”。
- `lead` 长期贴 `cap`：消费慢/时间线失配，看重锚/`drop` 与 `ratio`；长期贴 0：供给不足， 看 `miss`/`uratio`。

### 2.3 声音断续/卡顿

先看客户端 `po` 的缺槽归属：

```text
miss = conceal_src + conceal_loss
conceal_src  ← 采集侧源断档（服务端没产生内容）
conceal_loss ← 网络侧晚到/丢失（包在窗口外或没到）
```

- `conceal_src` 涨：看 server `audio{cstate,qst}`、`capture{qe,q_ms,resume_gap_fr}` 与
  `state`。这是采集侧路径，客户端加缓冲不恢复样本；切换/停采/切歌空档属合法源事件， 设备故障才走切换。
- `conceal_loss` 涨：看 client `net.rx`、`late`、`oow`、`arrival_gap_p99`、`tail_p99`、
  `stall`，以及 server `dsp{drop,df,ef,paced,catchup,cu_reset}`。这是网络/ 估计上尾或发送 pacing 的问题，优先分责（§4）。
- `plc/fill` 涨但 `miss` 不涨：掩盖在工作，属恢复行为；掩盖不是恢复原始样本。
- 周期性（约 1s）空隙：先怀疑测量装置/日志写入/控制线程阻塞，而不是先改播放参数； 当前诊断行在专用线程，但 `trace`/RT
  日志、外部控制台重定向仍可能改变 timing。

### 2.4 延迟高或水位异常

按顺序看：

```text
po.tgt（设定值）是否明显高于 po.floor（运行期地板）
po.tgt 是否贴 po.tmax（T_max = capacity − headroom）
po.lead 是否长期贴 tgt（正常）还是贴 cap（积压/消费慢）
po.ratio 是否贴 u64 ±300ppm / u16 ±1%（速率执行器饱和）
drop/drop_fr/resync 是否增长（硬着陆/重锚）
stream.xrun / pb.cb_over / pb.catchup 是否增长（播放端欠载/回调慢）
stream.ep / out_buf / clk_lat_ns（端点周期与延迟）
po.arr2spk（到达→出声；不含网络段，也不含系统 SRC）
```

- `tgt` 高但 `lead` 不涨：prefill/上游供给问题，不是 T 太高。
- `tgt` 贴 `tmax`：先查 `tail_p99`/`stall_peak` 为什么高；`tmax` 是安全帽，不是可长期顶住 的目标。
- `ratio` 长期饱和：u64 超过 ±300ppm 权限（或 u16 超过 ±1%）；查 `drift`/`bl_ewma`。
- `arr2spk` 高但 `lead` 正常：瓶颈在回放端点/回调周期，降低 T 不会改善 headline。
- 设备切换后 `lead` 冲高：切换空档的音频堆在 store；u64 速率权限只有 ±300ppm， 不能快速吐 lead，高水位主要由 DropToTarget
  离散处理，可能听见一次 drop/静默。

### 2.5 设备切换异常

先看切换维度，再看音频维度：

```text
Server: audio{sw,route,ls}（切换状态/路由归属/最近 outcome+耗时；
        错误在独立的 last_audio_error 通道，不在快照里）
Client: pb.pstate / state{route,ls,seq}（ls = 最近 outcome+耗时，seq = 切换事务序号）
        switch_result 是快照字段，CLI 渲染成上面的 ls/seq
```

| 现象                              | 含义 / 动作                                                                     |
|-----------------------------------|---------------------------------------------------------------------------------|
| `switch=switching` 长时间不变     | 事务卡在设备打开；看日志里哪个候选在失败，必要时按预算等待 `Fatal`              |
| `last_switch=rolled_back`         | 目标不可用，已回到先前实际设备；用户意图未变，属临时降级                        |
| `last_switch=fell_back_to_system` | 目标与回滚都失败，落到系统默认；检查目标设备是否真的可用                        |
| `switch=fatal`                    | 候选链耗尽或预算超限；客户端停 runtime，服务端采集 Fatal 也会停会话             |
| 频繁切换（间隔很短）              | 插拔风暴/蓝牙反复连接；达到预算后 Fatal 是保护，不是新 bug                      |
| 切换后短暂无声                    | 预期：break-before-make 产生包空档，由窗口掩盖/重锚吸收；长时间不恢复按 §2.2 查 |
| `stale_events_dropped` 非零       | provenance 过滤拦下了旧流迟到事件；只能说明机制在工作，不等于采集丢数据         |

Android 上“切设备后连续几次 route-settle restart，随后恢复”通常是 AudioPolicy 重路由， 走独立 settle 预算（5s/8、200ms
节流），不消耗设备丢失预算；连续 8 次后降级到系统默认也是
预期路径。具体预算和终态见 [devices_and_switching.md](devices_and_switching.md)。

### 2.6 Android 专项

| 现象                | 检查                                                    | 动作                                                      |
|---------------------|---------------------------------------------------------|-----------------------------------------------------------|
| 后台/锁屏后停声     | 前台服务是否在运行；系统是否回收进程；电池优化          | 确认 FGS 与电池白名单；不要把“后台被系统杀”当 native 崩溃 |
| 连接后无声/路由不对 | `route_mode`、`stream.device_id`、Kotlin 推送的设备全集 | AAudio 路由可能由系统策略决定；显式钉 USB/蓝牙更可靠      |
| 切换后短暂断流      | `switch_result`、`stale_events_dropped`、logcat `aqua`  | 区分 settle 重路由与真正 Fatal                            |
| release APK 闪退    | R8/`VerifyError`、JNI 符号                              | 真机点一次连接；确认 `libaqua.so` 与当前 JNI 接口匹配     |
| 安装失败/签名冲突   | 设备上已有包的签名                                      | 卸载旧包再装；切签名会清应用数据                          |

Android 只有播放，没有采集；设备列表来自 Kotlin 推送，轮询在 Android 上是 no-op。这些是 平台边界，不是配置错误。

## 3. 控制面与 UDP 健康

### 3.1 判定分层

| 层                | 机制                               | 实际判死条件                         | 后果                                 |
|-------------------|------------------------------------|--------------------------------------|--------------------------------------|
| 客户端控制面传输  | TCP Keepalive，1s 一次；IO 超时 2s | 连续 **3** 次请求失败                | `TransportDead` → client `Degraded`  |
| 客户端控制面会话  | KeepaliveAck                       | `status=Ok` 且 `session_valid=false` | `SessionGone`，立即终态              |
| 服务端会话        | `last_seen` 只由 Keepalive 刷新    | 超过 5s 未刷新                       | reaper 删除会话/释放流（扫描 200ms） |
| 客户端 UDP 建连期 | Heartbeat，1s 一次                 | 连续 **3** 个周期无 ACK              | UDP 路径判死 → client `Degraded`     |
| 客户端 UDP 稳态   | Heartbeat，1s 一次                 | 连续 **5** 个周期无 ACK              | 同上                                 |
| 服务端 heartbeat  | 每个合法 heartbeat 尝试回 ACK      | 队列溢出可能丢 ACK；非法/族冲突不回  | 客户端按 miss 判死                   |

要点：控制面存活与 UDP 健康是两层；UDP 音频不刷新 `last_seen`，也不刷新 endpoint； 控制面断开不会立刻清 UDP
endpoint，反之亦然。两端检测时刻可以不同，不是单边误杀。

### 3.2 看哪些字段

客户端 `net`：

```text
rx / rxB / rxerr / rxunr       收包与错误
tx / txB / txerr / drop / q    发送队列与丢弃（enqf = enqueue failure）
ack / miss / hb_age / hb_fail  心跳 ACK 计数、miss、年龄、失败标志
learned                         学到的对端 endpoint；空 = 还没收到回包
udp_fam                         数据面实际族（0 未知）
plm                             payload mismatch
nona                            非音频 datagram
est_* / jit / tr / trlvl        estimator 观测
```

服务端 `net` / `sess`：

```text
net{served,rx,rxB,rxerr,tx,txB,txerr,drop,enqf,q,hb_recv,hb_rej,sess_est,sess_ref,hb_ack,...}
net{v4rx,v4tx,v4hb,v6rx,v6tx,v6hb}   两族都服务时才展开的逐族收发/心跳
sess{act,crt,con,ref,rem,exp,rmbc,age_old,age_new}   活跃/新建/连接/刷新/删除/过期/被 reap
audio{cstate,sw,route,ls,qst}        采集状态/切换状态/路由/最近 outcome/停采时长
capture{qe,q_ms,resume_gap_fr,...}   停采事件/停采时长/最近恢复缺口
dsp{enc,bc,pub,drop,df,ef,paced,catchup,cu_reset,...}  编码/广播/发布/丢弃/发送/追赶
```

判读：

- `v4hb`/`v6hb` 恒 0 而该族 `rx` 在涨：有包进来但没有合法心跳，常见于客户端族与所连 socket 不匹配；先查地址族与绑定。
- `rx` 有流量但 `ack` 不涨：服务端没回 ACK（未知会话/族冲突/发送队列长期满）或回包路径不通； 对照 server `net` 与
  `event=udp.heartbeat*` 日志。
- `learned` 为空：客户端从未收到服务端 UDP 回包；数据面目标可能错（NAT/`--udp-port-override`）。
- `q`/`tx_dropped` 持续增长：发送队列满，先区分慢客户端隔离（只有该 lane）还是全网拥塞。
- `sess.rem/exp` 增长：客户端消失/超时；reaper 清会话是正常，不代表服务端主动踢人。
- `plm` 增长：几何/codec 不匹配；先对齐 codec/F/profile，不要归因网络。

### 3.3 “TCP 通但没声音”的固定动作

1. 看客户端是否已经 `ConnectAck` 成功、`udp_fam` 是否与 server 的 `served` 一致；
2. 看客户端 `learned` 是否非空；为空则 UDP 回程不通或端口指错；
3. 若 `--udp-port-override` 指到错误端口：无音频、heartbeat 无 ACK → `Degraded`，客户端退出码 1；
4. 若在 NAT/端口映射后：确认 `--tcp-port`/`--udp-port` 的实际映射；客户端数据面目标是 控制连接的远端地址 + `ConnectAck`
   端口，`--udp-port-override` 只覆盖端口、不覆盖地址；
5. 服务端被 `--bind-ipv4 none` / `--bind-ipv6 none` 关掉的族连控制面都没有，不存在“控制面通但数据面 没服务”的组合；启动行
   `served=` 就是答案。

客户端判死后 **不会自动重连**；core 不做重连/会话恢复。恢复方式是由上层（App/GUI/脚本） 新建 runtime，得到新 `session_id`
、新流、新 SSRC、新时间戳基准；旧会话由 reaper 清理。

## 4. 延迟与抖动归因（采集 / 网络 / 播放）

### 4.1 三张责任表

| 归属       | 证据                                                                                                                                                                                                                             | 进一步动作                                                                         |
|------------|----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|------------------------------------------------------------------------------------|
| **采集侧** | client `conceal_src` 增长；server `audio{cstate,qst}`、`capture{qe,q_ms,resume_gap_fr}` 显示采集事件；server `dsp.bc` 仍可能发 marker                                                                                            | 查采集设备/源断档/loopback quiescence；这是服务端没产生内容，客户端不能恢复；见 §5 |
| **网络侧** | client `conceal_loss`、`late`、`oow` 增长；`po.gap_p99` 高（tail/stall 见 `event=playout.target_eval`，需 `AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG` + Debug 级别）；server `dsp.paced` 正常、`dsp.drop/df/ef` 不涨；`net.rx` 有缺口 | 对比 LAN/Wi-Fi；查 AP/链路/省电/发送 pacing；T 只能覆盖到窗口上限                  |
| **播放侧** | `stream.xrun`/`pb.cb_over`/`pb.catchup` 增长；`arr2spk` 高；`stream.ep`/`out_buf` 异常；`lead` 正常但输出仍断                                                                                                                    | 查端点周期、回调耗时、设备独占/共享、系统 SRC；降 T 不能修端点问题                 |

`arr2spk` 是“到达 → 出声”， **不含网络段**，也不是采集→出声；系统端点 SRC 的延迟不在账本里。
`lead` 是水位，不是延迟；`tgt` 是设定值，不是实际 lead。不要用 `lead` 大小代替端到端延迟判断。

### 4.2 先做链路对照

同一对机器、同一份二进制，分别走有线和无线各跑 ≥60 秒；中途不要重启，启动头 10 秒的 爬坡/起流湍流不算稳态：

| 结果               | 结论                                 | 去向                                                          |
|--------------------|--------------------------------------|---------------------------------------------------------------|
| 有线也断续         | 发送端/接收端代码、设备、系统调度    | 查 server `capture/dsp` 与 client `pb/stream`，不要先怪 Wi-Fi |
| 有线干净、无线断续 | 链路层属性（AP/网卡/驱动/共存/省电） | 只能在“缓冲深度/延迟”之间取舍，见 §4.4                        |
| 两边都干净但听感差 | 不是网络丢包                         | 看 `stream.xrun`、采集 quiescence、格式协商/系统 SRC          |

### 4.3 服务端与客户端的检查点

服务端：

1. `event=server.dispatch_pacing mode=` 是否出现（`high_res_timer` / `time_begin_period` /
   `sleep_until_default`）；退化到低分辨率定时器会让发送节拍变粗；
2. `dsp.paced`（paced sends）增速是否约等于发包率；明显偏低 = 排表被降速；
3. `dsp.catchup` 是“追赶补发的帧数”，不是 episode 数；增长表示队列触发过追赶，单凭它 不能证明 worker 被饿死，结合
   `dsp.cu_reset`、`dsp.df/ef`、CPU 争用与客户端缺口判断；
4. `audio.cstate`/`capture.q_ms`/`resume_gap_fr`、`ring.backlog`、`dsp.drop/df/ef` 是否异常；
5. `net` 逐族心跳是否停摆；`sess` 是否异常增长；
6. 运行期事件按 `event=server.*` 读：`event=server.degraded`（`err=`）是会话降级、
   `event=server.capture_error` → `event=server.capture_recovery_start` 是采集设备错误与 恢复事务、
   `event=server.capture_quiescent`/`event=server.capture_resumed` 是源断档与 恢复、
   `event=server.udp_health state=degraded` 是逐族收包停摆；启动/退出路径是
   `event=cli.config` / `event=server.config` / `event=cli.started` / `event=cli.shutdown*` /
   `event=cli.stopped`（schema 见 [diagnostics.md](diagnostics.md) §8.3）。

客户端：

1. `net.rx` 速率与 `dsp.bc` 是否匹配（差一个数量级先查端口/族/过滤）；
2. `net.jit` 与 `po.gap_p99`：稳态 `jit` 应在亚毫秒到低毫秒；周期性成对到达通常意味着 发送端 burst。`tail_p99` /
   `stall_peak` / `desired` / `reserve` 只在 Debug 构建 +
   `AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG` 的 `event=playout.target_eval`/`event=playout.target_chg` 行里（
   `playout_decision`
   快照组 CLI 不渲染；这两行是控制面日志， **不需要**打开 RT 日志宏）；
3. `po.lead/tgt/floor/tmax/bl_ewma/ratio`：T 是否贴地板、是否被顶到上限、速率是否饱和；
4. `po.late/oow/miss/conceal_*`：越窗与缺失的归属；
5. `pb/stream`：callback 周期、`stream.xrun`、`pb.catchup`、`pb.cb_over`、端点缓冲；
6. 运行期事件按 `event=client.*` 读：`event=client.degraded`（`reason=udp_path_dead` /
   `heartbeat_ack_missing` / `control_plane_dead`）、`event=client.device_error` →
   `event=client.recovery_start`、`event=client.resync`、`event=client.route_rejected`、
   `event=client.playout_start`；启动/退出路径是 `event=cli.config` /
   `event=cli.session_ready` / `event=cli.shutdown*` / `event=cli.stopped`
   （schema 见 [diagnostics.md](diagnostics.md) §8.3）。

### 4.4 延迟预算与唯一主旋钮

端到端大致由：采集设备周期 + 编码/排队 + pacing 排队 + 网络单程 + 播放窗口 T + 回放端点周期 构成。 **其中只有 T
是运行时软件主旋钮**；设备周期、网络单程和端点延迟不能靠改 T 消掉。

T 的约束（数值以 [configuration.md](configuration.md) / [client_playback.md](client_playback.md)
为准）：

- 运行期地板 = `min(max(几何地板, 漂移地板), T_max)`；几何地板至少覆盖“一个回放 callback + 一个采集块”折成的槽，粗槽 codec
  还会多留一槽；
- 上界 `T_max = capacity − headroom`，headroom 是时间量（不随 ptime 变成固定槽数）；
- `--startup-target-ms` 只影响 **起步** target，不是运行期硬下限；把它当“运行期地板”会误判；
- 目标公式只应由实测抖动/到达块/包周期驱动；loss 不应直接抬 T。

在无线链路上要覆盖 p99 空隙，只能把 T 抬到能盖住它，或增加容量（当前不自动扩容）。经验换算：

```text
槽数 ≈ 目标覆盖的空隙时长 / (F / sample_rate)
```

但 **先确认空隙属于网络侧**；采集侧断档加大 T 只会增加延迟，不会恢复样本。100ms 级抖动
需要弹性容量，当前未实现，不能声称可用（见 [known_issues.md](known_issues.md)）。容量、 stall cap、起步 target 与事件触发评估的调参顺序和
profile 梯度见
[playback_tuning.md](playback_tuning.md)。

### 4.5 测量装置本身

- 长期开 `trace`/RT 日志会改变 timing，不能作为性能/稳定性基线；`--packet-trace` 是逐包语料， 不是长期运行模式。
- 1Hz 诊断行在专用线程，但仍会写控制台/文件；重定向到慢速终端或网络盘可能反过来影响观测。
- 测稳态至少连跑 60s；设备切换、起流、target 爬坡的头部数据要单独排除。

## 5. P2 产品 miss 证据（OPEN，用户接受的残余）

这一节记录的是 **产品 miss 预算**，与控制/播放链路验收是两件事。控制/播放链路已 CLOSED； 产品 miss 仍
OPEN，且是用户接受的残余，不写成“技术达标”、也不写成“播放已经修好”。

代表性实网测量：Wi-Fi 自然抖动、无代理、无注入，约 10.5 分钟：

| 指标                  |                                                             数值 | 说明                                                                         |
|-----------------------|-----------------------------------------------------------------:|------------------------------------------------------------------------------|
| miss                  |                                         271（按槽计），约 26/min | 整体约 25.8/min，远高于 1/min 预算                                           |
| 采集侧 `conceal_src`  |                                                       147（54%） | 4 次服务端采集停滞簇，各 7–9 次 discontinuity、约 190ms；服务端 net drop = 0 |
| 网络侧 `conceal_loss` |                                              124（46%，late=90） | Wi-Fi 抖动上尾 vs 约 12ms 的薄 T（地板主导）；到达跨度最大值 51.1ms          |
| 闭合关系              |                                                  271 = 147 + 124 | `miss = conceal_src + conceal_loss`，精确闭合                                |
| 网络真实丢包          |                                                                0 | 不是丢包，是晚到/越窗                                                        |
| 其他                  | `gap_ev=24`、`oow=0`、`reanc=0`、`freanc=0`、`epoch=8`、`drop=8` | 8 次 drop 全部是高水位修剪，不是越窗自激                                     |

结论必须同时成立：

1. 控制/播放链路 CLOSED；
2. 产品 miss 预算 OPEN，且是 **用户接受的残余**，不标“≤1/min 技术达标”；
3. 采集侧 54% 与网络侧 46% 分开归属：网络侧归 P3（估计上尾/跨度），采集侧归 P4 （源断档稳定化）；两者都未启动；
4. 播放没有“修好”这些 miss；它只是用掩盖接住了听感， **conceal ≠ 恢复的音频**。

最坏合成刺激（到达延迟 `U[0,50]ms`）的失败证据保留：爬升期 miss 12252/min、最安静抖动 分钟 156/min。该数据属于网络侧鲁棒性目标，
**不是控制/播放验收通过的证据**；不删、不改 断言、不平均掉。

复现说明：这是一次代表性实网长跑结论，不是单条命令可复现的实验；不要在文档/工单里写私有 机器、IP、路径或临时日志位置。需要重新测时，按
§4.2 的对照方法在代表性网络上跑足时长， 并同时记录 `conceal_src`/`conceal_loss`、`late/oow`、到达跨度上界与 server 侧
`dsp/capture`。 完整状态与重开条件见 [status.md](status.md) 与 [known_issues.md](known_issues.md)。

## 6. 设备切换与终态

### 6.1 切换事务的“正常”长什么样

| 结果                  | 含义                                                                     |
|-----------------------|--------------------------------------------------------------------------|
| `switched`            | 目标设备成功，继续 Running                                               |
| `rolled_back`         | 目标失败，回到先前实际设备；临时降级，用户意图不变                       |
| `fell_back_to_system` | 目标与回滚都失败，落系统默认                                             |
| `fatal`               | 候选链耗尽，或预算超限；manager 终态，supervision 在 ≤500ms 内停 runtime |

关键点：

- `Fatal` 是 manager 的终态，不是 runtime 的常驻状态；`Running + pb.pstate=fatal` 是短暂 共存（≤500ms），不是“还能继续跑”。
- 预算：采集错误 restart 10s/3；采集默认跟随独立 10s/3（耗尽只暂停跟随）；播放设备丢失 10s/3；播放默认跟随 10s/3（耗尽只暂停跟随，
  绝不 Fatal）；播放 route-settle 5s/8（200ms 节流，耗尽先降级，借用设备丢失预算封顶）； 链末回滚 4 次、200ms×n、tick pacing。
- 用户显式选择设备会重置设备丢失/`settle` 两套预算；跟随额度独立。
- 设备切换允许包空档，但 **不重置** seq/媒体时间线、不清窗口、不重建会话；不要为了“让切换 更干净”去清 store 或重发 seq。

### 6.2 终态判别

| 终态       | 触发                                          | 客户端表现                                                           | 服务端表现                                          |
|------------|-----------------------------------------------|----------------------------------------------------------------------|-----------------------------------------------------|
| `Degraded` | 控制面传输/会话死亡、UDP 判死、非设备后端错误 | `state=degraded`，控制线程 `StopDegraded`，`client.stop()`，退出码 1 | `state=degraded`，control tick 停 runtime，退出码 1 |
| `Fatal`    | 播放/采集候选链耗尽或重试预算超限             | `pb.pstate=fatal`，`StopFatal`，退出码 1                             | 采集切换 `Fatal`，停 session，退出码 1              |
| 正常停止   | 用户 Ctrl+C 一次                              | 正常 stop，退出码 0                                                  | 正常 stop，退出码 0                                 |
| 强制停止   | 第二次 Ctrl+C                                 | `_Exit(128+signal)`，跳过清理，日志排空一次                          | 同左                                                |

两端运行期终态失败都返回 1，正常停止返回 0；仍应结合日志最后一屏的 `state`、
`pb.pstate`、`pb.err`、`heartbeat_failed` 与 `state{ls,seq}` 判断原因。 若进程被强杀/崩溃，日志可能被截断；`--log-file` 的逐条
flush 能保住已写部分，但不会补写 未落盘内容。

### 6.3 设备故障 vs 静音

**不要用“静音”或“低能量”判断设备故障。** loopback 在没有 render client 时静默是合法稳态 （只上报 Quiescent，不合成样本）；只有
`DeviceDisconnected` 与设备集合变化会触发切换。 同样，`stale_events_dropped=0` 不代表 provenance 机制坏了，只代表没有迟到事件；非零才说明
它拦下过旧流事件。

## 7. 日志与证据采集

### 7.1 级别与落盘

- 默认 Info；1Hz 诊断行就是 Info，不需要 `debug`。
- `--log-level debug`：启动配置（client 侧 `event=cli.config` / `event=cli.playback_options`， server 侧
  `event=cli.config` / `event=server.config`）、判定明细、设备切换细节。
- `--log-level trace`：逐包 `event=playout.pot`/`event=playout.pof`（需 `--packet-trace`）、底层收发。
- `--log-file <path>`：同一日志流 tee 到文件；启动截断、逐条 flush。排障优先用它， 控制台只作为实时观察。
- 编译期宏 `AQUA_SERVER_RT_DEBUG_LOG` / `AQUA_CLIENT_RT_DEBUG_LOG` /
  `AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG` 只由构建配置决定，改 `--log-level` 看不到； Debug preset 打开，Release 关闭。RT
  宏打开会破坏实时契约，不能作为生产基线。
- 热路径错误日志有 1s 节流；节流只影响密度，不影响计数。

### 7.2 采集一份可分析的证据

```powershell
# server（独立终端）
.\aqua_server_cli.exe --log-level debug --log-file <server-log>

# client
.\aqua_client_cli.exe --server-ip <server-ip> --log-level debug --log-file <client-log>

# 复盘：筛选 event=<domain>.<action>、Client diag: 与 Server diag: 行
```

需要逐包到达语料时再短时开：

```powershell
.\aqua_client_cli.exe --server-ip <server-ip> --packet-trace --log-level trace --log-file <trace-log>
```

`--packet-trace` 行数随包率增长（Opus 5ms 约 200 行/s，PCM 2ms 约 500 行/s），只用于离线对齐； 不要把它当性能基线长期开着。用
Git Bash 的 `kill` 停 Windows 原生进程不可靠（可能留下 残留进程锁住 exe）；优先 Ctrl+C 一次优雅停止，日志尾部完整性依赖
`--log-file` 的 flush。

## 8. 部署与局域网限制

### 8.1 安全边界

Aqua 按 **可信局域网**设计，当前没有：

- TCP 控制面加密/认证/TLS、消息完整性；
- UDP 数据面认证/重放保护；`session_id` 只是随机标识符， **不是认证凭证**；
- 限流/配额/对端身份验证；流数上限是资源约束，不是安全控制。

后果：能到达控制端口的主机都可以尝试 `Connect`；知道 `session_id` 的主机可以伪造 UDP heartbeat 改写 endpoint；音频包没有逐包
MAC。 **不要把控制端口/UDP 端口直接暴露到公网**， 也不要把 `session_id` 当访问控制。通配绑定会暴露到本机所有接口（含
VPN/TUN/虚拟网卡）， 需要限制网段时显式 pin 地址；安全边界细节见 [network.md](network.md)。

### 8.2 地址、NAT 与端口映射

- 控制面与数据面共用同一族绑定地址；`--bind-ipv4`/`--bind-ipv6` 的 `none` 会同时关掉该族控制面与 数据面。
  `served=v4+v6 / v4 / v6` 是启动期的事实。
- IPv6 socket 是 v6_only；link-local 必须带 zone（`fe80::...%<ifIndex>`）；`::ffff:` 在传输层被拒。
- NAT/端口映射：服务端用 `--tcp-port` / `--udp-port` 指定实际映射端口；客户端的数据面目标是 控制连接的远端地址 +
  `ConnectAck` 端口，`--udp-port-override` 只覆盖 **端口**，不覆盖地址。 服务端不下发数据面地址，没有逐族地址通告参数。
- 多网卡/容器/端口映射场景要同时验证控制面 TCP 与数据面 UDP 的实际映射；只测 TCP 通不够。

### 8.3 会话与规模限制

- 一个 server 进程、一路采集源；客户端可多个，但流表最多 8 条不同配置的流，超过结构化拒绝。
- 没有多服务端发现/负载均衡、没有 NAT 穿透、没有 TCP 媒体通道；音频恒走 UDP。
- core 不做重连/会话恢复/会话内格式热切换；重发起 = 新 runtime = 新会话。
- 客户端消失后服务端靠 reaper 清理（约 5s，扫描 200ms），期间可能继续向旧 endpoint 发包； 这是设计内行为。
- Android 只支持播放、没有采集；设备跟随由 Kotlin 推送驱动，轮询是 no-op。Android 不上架 Google Play，按 APK
  侧载；后台依赖前台服务，电池优化可能杀进程。

### 8.4 当前无法承诺的能力

- 生产 codec 不做 FEC/NACK/RTX/自适应码率；掩盖不是恢复，随机丢包仍是 miss。
- 100ms 级抖动需要弹性容量，当前容量连接时定死、不自动扩容，不能声称可用。
- marker 周期约 100ms；marker 丢失超过 200ms 转 Starved hold，源跳变可能被误判为网络丢失， 没有冗余 marker 通道。
- 重 burst 下心跳 ACK 丢失会导致客户端优雅退出（最坏约 3–9s 检测），core 不重连。
- 采集侧源断档是已接受残余；加大缓冲只增加延迟，不恢复样本。

完整残余与重开条件见 [known_issues.md](known_issues.md)。

## 9. 常见误读

1. `lead` 是水位，不是端到端延迟；`tgt` 是设定值，不是实际 lead。
2. `tgt` 与 `desired` 不是一回事；快照只有 `tgt`，`desired` 只在 Debug 的 T 决策日志里。
3. `conceal_src` / `conceal_loss` 是播放侧掩盖槽的归属，不是网络丢包计数；`miss` 才按槽 计总缺失，且
   `miss = conceal_src + conceal_loss` 只在播放侧成立。
4. `reanc` 在 u64 生产路径趋零；恢复看 `drop`/`drop_fr`/`resync`，不要拿 `reanc_src`/`supp`
   解释生产恢复（它们只在 u16 冻结路径有对账值）。
5. `empty_skip` 不是 underrun（缓冲满 = 跑在设备前面）；`catchup` 远大于引擎周期才是“我们 迟到了”；AAudio 的 `xrun_count` 与
   WASAPI 的边界语义不可互换。
6. `stale_events_dropped` 非零说明 provenance 过滤拦下过旧流事件，不是“采集丢了这么多”。
7. `arr2spk` 不含网络段，也不是采集→出声；系统端点 SRC 的延迟不在账本里。
8. 1Hz 诊断行不是事务；同一行内的字段不保证同一瞬间，也不是控制决策的输入。
9. 服务端与客户端运行期终态失败都返回 1，正常停止返回 0；原因仍需结合日志判断，见 §6.2。
10. 静音/低能量不等于设备故障；loopback 无 render client 时静默是合法稳态。

## 10. 关联文档

- 系统边界、线程、错误与终态模型：[architecture.md](architecture.md)
- 服务端采集/发送与队列/pacing：[server_audio_path.md](server_audio_path.md)
- 客户端窗口/目标/掩盖/重锚：[client_playback.md](client_playback.md)
- 控制面 v1、UDP wire、存活、地址族与安全边界：[network.md](network.md)
- 设备模型、切换事务与预算：[devices_and_switching.md](devices_and_switching.md)
- 诊断字段、渲染键与日志点位：[diagnostics.md](diagnostics.md)
- 数值/默认值与 CLI 参数：[configuration.md](configuration.md)
- 当前残余与重开条件：[known_issues.md](known_issues.md)
- 状态与 P2 双结论：[status.md](status.md)
- 测试矩阵与失败复现：[testing.md](testing.md)
- 构建/preset/Android 打包：[build_and_release.md](build_and_release.md)
