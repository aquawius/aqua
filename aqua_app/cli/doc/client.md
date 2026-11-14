# aqua_client

最简启动只需要 Server 地址：

```text
./aqua_client_cli --rpc-ip 192.168.1.10
```

默认配置：

```text
控制面：<rpc-ip>:50051（自有 TCP 二进制协议）
数据面：控制连接的远端地址 + ack.udp_port
回放设备：系统默认 OUTPUT 设备
回放格式 / codec / F：由 ConnectAck 决定（客户端不推导）
播放窗口容量：110 ms
Client 名称：aqua-client
```

控制面与数据面共用 Server 的同一个数字端口；客户端只需要 Server 的可达 IP 和 TCP 端口，UDP 端口由握手下发。

## 参数

```text
--rpc-ip                必填，Server 的可达 IPv4/IPv6 地址（不解析 DNS 主机名）
--rpc-port              Server 控制面 TCP 端口，默认 50051
--udp-force-port        覆盖握手下发的 UDP 端口（只换端口、不换地址；NAT/转发场景用）
--client-name           Client 名称，默认 aqua-client（1..128 字节）
--request-codec         pcm|opus；空 = 不表态，跟随 Server 的默认流
--request-packet-ms     请求打包时长（0 = 不表态 = 跟随会话）
--request-opus-kbps     请求 Opus 码率（0 = 不表态；仅 Opus 有意义）
--jb-capacity-ms        播放窗口容量，默认 110 ms；按会话 ptime 换算后必须在 4..512 槽
--jb-min-target-ms      target 硬下限，默认 11 ms；有效下限 =
                        max(本值, 几何地板 × 包时长)
--jb-stall-peak-cap     stall 项上限。-1（默认）= 44 ms；>0 = 槽覆盖（× 包时长）；
                        0 = 关闭 stall 项，target 只剩尾部项
--jb-stall-decay        峰值衰减，默认 20 ms/s；0 = 永久保持；<0 = 默认
--jb-stall-threshold    stall 门（包周期倍数），默认 5；≤ 0 = 关检测（裸 RFC 3550）
--jb-fixed-target       关闭自适应 target（固定 4 槽起步，不跟随抖动）
--jb-no-conceal         关闭 PCM 缺槽填补（缺帧直接静音；Opus PLC 不受影响）
--jb-no-splice          关闭接缝 crossfade（整包硬拼接，输出样本级 A/B）
--jb-no-rate-control    关闭 ±1% 速率执行器（身份路径，bit-exact A/B）
--jb-trace              每收一个包打一行 JBT（trace 级；需 --log-level trace）
--drop-audio-percent    仅测试：按固定哈希丢弃该比例的已收包（0..100）
--playback-buffer-frames
                        回放设备 I/O 粒度（采样帧），默认 0 = 设备允许的最小周期。
                        它是音频层缓冲，不是网络包长 F；两者只在几何地板
                        ceil(本值 / F) + 1 处交汇
--playback-device-id    OUTPUT 回放设备 ID；省略 = 跟随系统。启动期解析失败即拒绝启动
--log-level             trace|debug|info|warn|error|fatal
--log-file <path>       日志同时写入文件（启动即截断；逐条 flush，硬杀不丢尾部）
--list-devices          列出 OUTPUT 设备后退出
--version / --help
```

### 数值旋钮的 0 / 负值语义

- `--jb-stall-peak-cap`、`--jb-stall-decay`：**0 = 关闭对应机制**，负值 = 用内置默认。
- `--jb-stall-threshold`：**≤ 0（含负值）= 关检测**，没有"退回默认"这一档。
- `--jb-capacity-ms` / `--jb-min-target-ms` 不接受 0（会被默认值替换）；C API 的
  zero-init 惯例不同（0 = 默认），见 `configuration_reference.md` §5.1。

## 协商与拒绝

握手请求表达的是**意图**（desired + acceptable），回复才是事实：

```text
Client → Connect(name, capabilities, desired, acceptable)
Server → ConnectAck(session_id, udp_port, stream_id, ssrc, codec, F, packet_us,
                    bitrate, format)          // 成功
       | ConnectAck(reject_reason, detail, server_can)  // 拒绝
```

- 未指定的字段由 Server 用会话配置补齐；客户端只按 ack 建链路，不自行推导。
- 拒绝时 CLI 退出码为 1，日志给出"原因 + 人类可读 detail + 服务端能提供什么"，例如
  `opus accepts 2.5/5/10/20 ms only; server can: opus 48000 Hz 2ch 10 ms`。
- 同一会话可以请求与 Server 默认不同的 codec（帧几何不变时），以支持"PCM 低延迟 +
  Opus 省带宽"并存。

## 数据面

```text
TCP connect → ConnectAck
数据面地址 = 控制连接的 remote_endpoint().address()
数据面端口 = ack.udp_port（--udp-force-port 可覆盖）
UDP heartbeat 建 association → 接收音频
```

`--udp-force-port` 指错时的现象：会话建立（TCP 正常）但 `rx=0`、心跳无 ACK，约 5s 后
`network degraded, exiting`，退出码 1。

## 设备语义

`--playback-device-id` 始终表示 OUTPUT 回放 endpoint。显式指定时 CLI 在启动前解析该 ID：
不存在或方向不符会**拒绝启动**（不静默回落到别处）。运行中设备消失由 `PlaybackManager`
按候选链降级到系统默认。

## 音频格式

Server 是格式的唯一权威：ConnectAck 的 `format` / `codec` / `frame_count` 决定播放窗口几何与
解码器。客户端不在 CLI 中指定采样率/声道/编码；端点不支持会话采样率时由操作系统混音器转换，
这段延迟不在延迟账本内。

## 退出码

| 退出码 | 含义 |
|---:|---|
| 0 | 用户停止（Ctrl+C 一次）或正常运行结束 |
| 1 | 启动失败（参数、设备、握手拒绝、控制面连不上）或运行期终态失败（Degraded / playback fatal） |
| 130 | 第二次 Ctrl+C 强制退出（跳过清理） |

## 诊断

每秒一行紧凑诊断（`state/net/po/pb/stream/led`）。`po` 是播放窗口：

```text
po{on anchored cap lead tgt lead_slope span play epoch reanc ratio
   lstart lskip lp50 lp99 lover fwd tgt_chg play_age play_age_p99
   play_age_max arr2spk dec_us pull pf sil miss late oow plc fill
   plc_fail dec_fail uratio fduty}
```

`lead` 是播放头领先发送端的音频量（槽 + ms），`tgt` 是目标，`ratio` 是速率执行器倍率，
`reanc`/`epoch` 是重锚次数与代次，`miss`/`oow`/`late` 是缺槽/窗外/迟到。字段口径与排查表见
`aqua_core/doc/diagnostics.md` 与 `modules/observability.md`；逐包语料用 `--jb-trace` +
`--log-level trace` + `--log-file`。
