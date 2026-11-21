# 配置参考

本文列出所有默认值与限制。常量的权威定义位置：

- `aqua_core/include/aqua/runtime/runtime_config.h`（server 控制面绑定地址、逐族数据面绑定地址与 server 音频路径）
- `aqua_core/include/aqua/runtime/runtime_state.h`（control poll）
- `aqua_core/include/aqua/net/udp/udp_config.h`（UDP 与 session）
- `aqua_core/include/aqua/net/control/control_config.h`（控制面，含默认端口与 client 名）
- `aqua_core/include/aqua/diagnostics/diagnostics_config.h`（诊断节奏）
- `aqua_core/include/aqua/audio/audio_format.h`（格式上限）
- `aqua_core/include/aqua/audio/buffer/buffer_config.h`（Buffer 组件全部默认值与策略常量）
- `aqua_core/include/aqua/runtime/client_runtime.h`（采集/回放事件窗口等运行时常量）
- `aqua_core/include/aqua/audio/playback/audio_playback_config.h`（回放帧粒度）
- `aqua_core/include/aqua/audio/capture/audio_capture_config.h`（采集帧粒度）

播放窗口数值的**语义与推导**见 `architecture.md` §8 与 `modules/playback.md`；日志点位见
`modules/observability.md`。本文是唯一的数值速查表，其它文档只引用不复述。

## 1. 网络与会话

| 常量                                     |            值 | 定义位置                                                  |
|------------------------------------------|--------------:|-----------------------------------------------------------|
| `DEFAULT_TCP_PORT`                       |         50051 | `control_config.h`（控制面 TCP 端口，两族共用） |
| `DEFAULT_UDP_PORT`                       |         50051 | `udp_config.h`（数据面 UDP 端口，两族共用；与控制面同号） |
| `DEFAULT_UDP_IPV4`                       |     `0.0.0.0` | `runtime_config.h`（**两条面共用**的 IPv4 绑定地址） |
| `DEFAULT_UDP_IPV6`                       |          `::` | `runtime_config.h`（**两条面共用**的 IPv6 绑定，`v6_only=true`） |
| `DEFAULT_CLIENT_NAME`                    | `aqua-client` | `control_config.h`                            |
| `UDP_RECV_BUFFER_BYTES`                  |         65536 | `udp_config.h`                                            |
| `UDP_SEND_BUFFER_BYTES`                  |         65536 | `udp_config.h`                                            |
| `UDP_AUDIO_PAYLOAD_BYTES`                |          1400 | `udp_config.h`（IPv6 1440 再让 40B 隧道/封装余量）        |
| `UDP_AUDIO_MAX_FRAME_BYTES`              |          8192 | `udp_config.h`（**一帧**的上限；一帧可跨多个 datagram）   |
| `DEFAULT_PCM_PACKET_MS`                  |           2 ms | `udp_config.h`（PCM 打包时长产品默认，§7）                |
| `DEFAULT_OPUS_PACKET_MS`                 |           5 ms | `udp_config.h`（Opus 打包时长产品默认，§6.4）             |
| `UDP_AUDIO_MIN_PACKET_MS`                |         0.5ms | `udp_config.h`（PCM 包时长下限，≤2000 包/s）              |
| `UDP_MAX_QUEUED_DATAGRAMS`               |            64 | `udp_config.h`（**每目标 endpoint 一条 lane**；溢出只影响该目标） |
| `SESSION_TIMEOUT`                        |       5000 ms | `udp_config.h`（只看控制面 Keepalive 刷新的 last_seen）   |
| `SESSION_REAP_INTERVAL`                  |        200 ms | `udp_config.h`                                            |
| `HEARTBEAT_HANDSHAKE_INTERVAL`           |       1000 ms | `udp_config.h`（握手期 heartbeat 节奏）                   |
| `HEARTBEAT_INTERVAL`                     |       1000 ms | `udp_config.h`（association 建立后）                      |
| `HEARTBEAT_HANDSHAKE_ACK_MISS_THRESHOLD` |             3 | `udp_config.h`（握手期：连续 3 周期无 ACK 即建连失败）    |
| `HEARTBEAT_ACK_MISS_THRESHOLD`           |             5 | `udp_config.h`（稳态：连续 5 周期无 ACK 即路径死亡）      |
| `CONTROL_IO_TIMEOUT`                     |       2000 ms | `control_config.h`（同步请求 IO 超时）         |
| `CONTROL_MAX_CLIENT_NAME_BYTES`           |           128 | `control_config.h`                            |
| `CONTROL_KEEPALIVE_INTERVAL`              |       1000 ms | `control_config.h`（探活节奏）                |
| `CONTROL_KEEPALIVE_MISS_THRESHOLD`        |             5 | `control_config.h`（传输连续失败阈值）        |

## 2. 音频几何与缓冲

| 常量                                     |     值 | 说明                                                |
|------------------------------------------|-------:|-----------------------------------------------------|
| `JB_MIN_CAPACITY_SLOTS`                  |      4 | 容量下限：低于 4 时 target 与窗口边界无法保持严格序 |
| `JB_MAX_CAPACITY_SLOTS`                  |    512 | 容量上限（reanchor O(N) 扫描的 RT 护栏）            |
| `JB_DEFAULT_CAPACITY_MS`                 |    110 | 播放窗口容量默认值（毫秒，`--jb-capacity-ms`）      |
| `JB_ADAPTIVE_DEFAULT_MIN_TARGET_MS`      |     11 | target 起步下限默认值（毫秒，`--jb-min-target-ms`） |
| `PLAYOUT_TARGET_EVAL_PERIOD_NS`          |     5 s | target 评估周期（秒级慢变设定值）                   |
| `BLOCK_RING_CAPACITY_FRAMES`             |   9600 | 共享 PCM 块环容量（帧；200 ms @48 kHz）             |
| `ENCODED_FRAME_QUEUE_CAPACITY_SLOTS`     |     32 | 每流编码帧交接队列（预编码帧；深度不引入稳态延迟）  |
| `DISPATCH_MAX_CATCHUP_BURST`             |      5 | 发送线程晚醒时单次最多补发的**帧**数；超过才 phase reset |
| `DISPATCH_IDLE_SLEEP`                    |    1 ms | 发送线程无流可发时的短睡，也是 stop 的最坏观察延迟  |
| `CLOCK_MARKER_THROTTLE`                  |  100 ms | 源静默期时钟 marker 的墙钟节流                      |
| `MIN_FRAMES_PER_SLOT`                    |     16 | PCM 显式 F 的下限（`udp_config.h`）                 |
| `AUDIO_FORMAT_MAX_CHANNELS`              |     64 | 声道上限                                            |
| `AUDIO_FORMAT_MAX_SAMPLE_RATE`           | 768000 | 采样率上限                                          |
| `AudioPlaybackConfig::frames_per_buffer` |      0 | 0 = 后端自选；WASAPI 取设备最小周期                 |
| `AudioPlaybackConfig::endpoint_padding_periods` | 1.5 | WASAPI 端点水位（引擎周期倍数）；<=0 = 灌满，正值钳到 [1 周期, buffer] |
| `AudioCaptureConfig::frames_per_buffer`  |      0 | INPUT 取最小周期；loopback 得默认周期               |

> 定义位置：JB 四项与 target 评估周期在 `audio/buffer/buffer_config.h`；
> `MIN_FRAMES_PER_SLOT` 在 `udp_config.h`；块环、编码帧队列、追赶/空闲/时钟 marker
> 在 `runtime_config.h`；格式上限在 `audio/audio_format.h`。
> 两个 `frames_per_buffer` 的逐后端语义（含"取不到更小"的原因）见
> `audio/playback/audio_playback_config.h` 与 `audio/capture/audio_capture_config.h`。

**打包时长是主旋钮（`--packet-duration-ms`）**：F 的决策优先级是
**显式 `--audio-packet-frames` > 显式打包时长 > codec 产品默认**，两个显式参数互斥。
显式时长给出时 `F = floor(packet_duration_ms × sample_rate / 1000)`，server 是唯一权威，
并在启动日志与握手里报出**请求值**和**实际值**（44.1kHz 上 2ms 落在 88 帧 = 1.995ms）。

- PCM：默认 2 ms；任意 >0 的时长，但派生/显式 F 必须 `>= 16`、
  `F × frame_bytes <= UDP_AUDIO_MAX_FRAME_BYTES (8192)`，且 `F / sample_rate >= 0.5 ms`。
- Opus：默认 5 ms；产品只开放 **2.5 / 5 / 10 / 20 ms**（48 kHz 下 120/240/480/960 帧）。
  40/60 ms 是编码器能力，不在产品菜单里。Opus 的 F 由这张档位表决定，不参与帧上限/
  包时长下限检查。

一帧**可以跨多个 datagram**：判据是帧上限 `UDP_AUDIO_MAX_FRAME_BYTES = 8192` 而不是
单包预算，48 kHz/2ch/F32 的 5 ms（1920 B）会被切成两个包正常发出。

服务端只有一条媒体分发路径（旧的 `--dispatch-source` / `--audio-queue-capacity` 已随帧队列
路径退役）：

```text
采集 RT -> AudioBlockRing -> [编码线程] 每流 StreamPacketizer + 编码器
        -> 每流 EncodedFrameQueue -> [发送线程] pacing + 分片 + UDP fanout
```

因此每条流可以有自己的打包时长与 codec：PCM 请求只要采样率/声道一致并满足帧上限与
0.5 ms 下限；Opus 请求再受 48 kHz、1–2 声道、2.5/5/10/20 ms 产品档位约束。

F 的默认推导（两个显式参数都未给出时）：
`F = floor(sample_rate × DEFAULT_<CODEC>_PACKET_MS / 1000)`——产品默认 PCM 2 ms、Opus 5 ms，
不随设备格式（声道/位深）漂移。例：48 kHz stereo F32 → 96（2 ms，PCM）；48 kHz Opus →
240（5 ms）；44.1 kHz PCM → 88（1.995 ms，向下取整）。

## 3. 运行期节奏

| 常量                            |      值 | 说明                                                          |
|---------------------------------|--------:|---------------------------------------------------------------|
| `RUNTIME_CONTROL_POLL_INTERVAL` |  500 ms | control tick（server 切换 / client 恢复与跟随）               |
| `DIAGNOSTICS_SNAPSHOT_INTERVAL` | 1000 ms | 诊断快照与输出（`diagnostics_config.h`）                      |
| 设备事件合并窗口                | 1000 ms | client 侧 `notify_devices_changed` 去抖（`client_runtime.h`） |

## 4. 设备切换

| 项                | 值               | 说明                                           |
|-------------------|------------------|------------------------------------------------|
| 候选链            | 3 层             | `[目标设备, 先前的实际设备, 系统默认]`，去重   |
| 设备丢失 restart 预算 | 10s 窗口内 3 次 | **仅错误驱动 restart**；耗尽落 Fatal。与默认跟随预算**完全独立** |
| 默认跟随预算      | 10s 窗口内 3 次 | client 内部自动跟随（tick / 设备快照 / 默认变化）。耗尽只"本窗口内不再跟随"，流继续跑在当前设备，**不落 Fatal** |
| 路由未稳定（settle）预算 | 5s 窗口内 8 次，最小间隔 200ms | **仅 client**（`PlaybackManager`）。判据三条缺一不可：已认领当前流、backend 已 `!is_running()`、流龄 < 400ms（`kRouteSettleWindow`）。节流命中时不改任何状态直接返回，由 500ms supervision tick 的 silent-death 分支再驱动。耗尽时降级到系统默认并**从设备丢失预算取额度**；两级预算都耗尽才 Fatal。capture 侧**无**此预算 |
| 候选链耗尽后的回滚重试 | 4 次，退避 200ms × n | 由 500ms supervision tick 驱动（`drive_pending_rollback`），**同步事务内不再重试 2s**；期间 state = Switching，UDP/心跳不受影响 |
| client 显式选择   | 不计数并重置 error / settle **两套**窗口 | 用户手动选择设备（`set_playback_device`）；跟随预算不在此路径 |
| server 手动切换   | 不提供           | server 无运行时切换入口，sticky = CLI 配置     |

## 5. 播放窗口策略（`playout_policy.h`）

> 旧 JitterBuffer / TargetController 已删除。现行路径是 `PacketStore` + `PlayoutController`
> （architecture.md §8）；下面只列**现行**常量。

容量与 target（生产路径 = u64 时间线；u16 legacy 只保留冻结回归）：

```text
capacity        = --jb-capacity-ms（默认 110ms）→ connect 时按会话 F 四舍五入成槽，
                  且必须落在 4..512 槽
initial target  = 自适应：max(min_target_slots, 几何地板 + 1 槽)，再钳到 1..capacity×2/3
                  固定（--jb-fixed-target）：4 槽
几何地板        = ceil((一次设备回调帧数 + 一个采集块) / F)，packet_ms >= 9 时再 +1 槽，
                  且 <= capacity-1
block           = max(实测到达间隔 P99（未建立时 10ms）, 一次 pull 间隔 EWMA)
漂移地板(u64)   = drift_used × 10000ms + packet_ms + 实测 block + 2ms
                  drift_used = 收敛档 400ppm；否则 max(|drift_ppm|, 400ppm)
有效地板(u64)   = min(max(几何地板, 漂移地板), T_max)
desired         = clamp(max(tail_p99, min(stall_peak, 44ms)) + block + packet_ms,
                       有效地板, T_max)
T_max           = u64: max(1, capacity - ceil(20ms / packet_ms)) × packet_ms
                  u16: capacity × packet_ms - 2 × packet_ms
评估节奏        = 每 5s 一次
上涨            = u64: <= 5 ms/s（每拍 <= 25ms，按帧精确累加）
下降            = u64: clean 门控（无新丢包 + 无 stall + 非 Starved），每拍 <= 20ms
                  （headline 有效约 4 ms/s）；reserve 在连续 30s clean 内线性衰减到 0
                  u16: 冻结的 2 票上涨 / 6 票下降、每次 1 槽
```

`--jb-min-target-ms` 只抬高**起步** target；运行期地板由几何地板与漂移地板合成，
不是一条持续生效的硬下限（u16 legacy 没有漂移地板，只有几何地板）。`--jb-stall-peak-cap`
决定的 44ms 是 stall 项的绝对上限，与 T_max 的安全帽是两件事。

掩盖 / 重锚 / 速率（`PlayoutPolicyConfig` 默认值）：

| 项 | 值 | 说明 |
|---|---:|---|
| `max_plc_ms` | 50 | Opus 连续 PLC 时长上限；超过转静音 |
| `pcm_fill_ms` | 50 | PCM 缺槽填补上限；**0 = 关闭**（`--jb-no-conceal`） |
| `pcm_fade_ms` | 1.33 | 接缝淡化长度；`splice=false` 时整段跳过（`--jb-no-splice`） |
| `reanchor_after_rejects` | 3 | 连续越窗多少次判重锚 |
| `reanchor_cooldown_ms` | 56 | 重锚冷却（实际取 max(56, 2×callback 间隔)） |
| `late_reanchor_ms` | 100 | 连续 Late 多久判"播放头结构性领先"并后退重锚 |
| `restart_gap_ms` | 100 | 相邻 pull 间隔超过它判流中断 |
| `restart_lead_ms` | 15 | 恢复时 lead 超 target 多少才动手 |
| 速率执行 | ±1% | `RateActuatorConfig`（PI + 源时钟漂移前馈）；只修播放时钟 vs 媒体时钟的缓慢漂移 |

### 5.1 CLI 暴露的旋钮

| CLI | 默认 | 说明 |
|---|---:|---|
| `--jb-capacity-ms` | 110 | 播放窗口容量（毫秒；connect 时按 ptime 换算，必须落在 4..512 槽） |
| `--jb-min-target-ms` | 11 | **起步** target 下限；0 = 只用几何地板，负值拒绝。运行期地板见 §5 |
| `--jb-stall-peak-cap` | -1 | stall 项上限。>0 = 槽覆盖（× packet_ms）；**0 = 关闭该项**；<0 = 44ms |
| `--jb-stall-decay` | 20 | 峰值衰减（ms/s）。**0 = 永久保持**；<0 = 默认 |
| `--jb-stall-threshold` | 5.0 | stall 门（包周期倍数）。**≤ 0 = 关检测**（裸 RFC 3550） |
| `--jb-fixed-target` | off | 关闭自适应 target，固定 4 槽起步、不跟随抖动 |
| `--jb-no-conceal` | off | PCM 缺槽直接静音（Opus PLC 不受影响） |
| `--jb-no-splice` | off | 关闭接缝 crossfade（整包硬拼接） |
| `--jb-rate-control` | on | ±1% 连续速率执行器；接受显式 true/false |
| `--jb-no-rate-control` | off | `--jb-rate-control=false` 的简写；两者同时出现时简写胜出 |
| `--jb-test-force-target-slots` | 0 | **仅测试**：强制 target 槽数（钳到 capacity-2），绕过 5s 评估与投票 |

除 `--jb-stall-threshold`（≤0 = 关检测）外，stall 峰值/衰减遵循"0 = 关闭机制、负值 = 退回默认"；
容量必须 >0、min-target ≥0（0 = 只用几何地板），两者的 0 语义见上表。C API 的 zero-init
惯例相反（0 = 默认），见第 6 节。

### 5.2 内部常量（无 CLI 入口）

| 常量 | 默认 | 说明 |
|---|---:|---|
| `JB_ADAPTIVE_TARGET_CAPACITY_RATIO` | 2/3 | **起步 target** 的结构上限（上 1/3 留给抖动吸收） |
| `JB_ADAPTIVE_DEFAULT_INITIAL_TARGET_SLOTS` | 4 | 固定模式的起步槽数 |
| `PLAYOUT_TARGET_EVAL_PERIOD_NS` | 5s | target 评估周期 |
| `target_headroom_ms` | 20 | T_max 的前向余量（u64；按 packet_ms 折槽） |
| `max_rise_rate_ms_per_s` | 5 | 快攻击速率上限（u64） |
| `max_fall_step_ms` | 20 | 每拍下降上限（u64；有效约 4 ms/s） |
| `target_reserve_decay_ms` | 30000 | 快攻击 reserve 的 clean 衰减窗（u64） |
| `capture_block_ms` | 10 | 到达 block 的兜底值；有实测 P99 时优先用实测 |
| `drift_floor_tc_ms` | 10000 | 漂移地板的时间常数 |
| `drift_ff_error_bound` / `drift_cold_bound` | 400ppm | FF 收敛残差界 / 无估计兜底界 |
| `drift_floor_margin_ms` | 2 | 漂移地板余量 |
| `JB_ESTIMATOR_REORDER_WINDOW_PACKETS` | 64 | u64 位图一位一包 |
| `JB_TIMELINE_GAP_TOLERANCE_PACKETS` | 2.0 | 源暂停 vs 网络 stall 的区分容差（包周期） |
| `JB_ESTIMATOR_STALL_FLOOR_MS` | 15.0 | stall 门的物理下限：2ms 槽下 5 包周期只有 10ms，会把采集块成串到达误判为断流 |
| `JB_REORDER_BACKFILL_MS` | 50.0 | 乱序回填记账窗；有效窗 = max(50ms, 3 × packet_ms)，只延迟 loss 记账，不延迟播放 |
| `JB_LOSS_TOL_MS` | 2.0 | 丢包三分账的到达时刻容差（ptime 独立） |
| `JB_TRANSIT_STEP_MIN_MS` | 10.0 | transit 台阶诊断的物理下限（避免把采集时钟噪声报成路径切换） |
| `JB_TRANSIT_STEP_PACKETS` / `JB_TRANSIT_LEVEL_GAIN` | 2.5 / 1/64 | transit 台阶诊断（不进控制） |
| `JB_TAIL_WINDOW_PACKETS` | 2048 | 尾部滑动窗口（包，约 7.5s @274 包/s） |
| `JB_TAIL_HISTOGRAM_BUCKETS` | 64 | 1ms/桶 + 溢出桶 |
| `JB_TAIL_QUANTILE` | 0.99 | 尾部分位数 |
| `JB_TAIL_MIN_SAMPLES` | 128 | 不足时 P99 无效（发布 -1，抖动项按 0） |
| `SOURCE_CLOCK_DRIFT_VALID_WINDOW_NS` | 60s | 漂移估计进入 valid 所需的连续无 gap 窗 |
| `SOURCE_CLOCK_DRIFT_MIN_SAMPLES` | 256 | valid 所需最少样本 |

### 5.3 有线局域网（"极低延迟"）档建议

对纯局域网、延迟优先的部署，收益最大的两项（都有 CLI 入口）：

```text
--jb-stall-decay 30~50    # 出厂 20 ms/s。一次 40ms 瞬断的峰值 1s 内衰减完，
                          # 不再把 target 挂在高位十几秒。
--jb-stall-peak-cap 8~12  # 出厂 -1（= 44ms）。按槽覆盖：2ms 槽下 8~12 槽 = 16~24ms。
```

**为什么出厂不直接取这套**：间歇性 Wi-Fi 才是默认负载，出厂的慢衰减/高上限用延迟换稳定；
纯 LAN 用户按上面两项收紧即可，不需要重编译。

### 5.4 端到端延迟预算（当前收敛档实测参考，48kHz / stereo F32 / PCM 2ms 槽）

```text
loopback 采集周期          10.0 ms   平台锁定
packetizer / 块环残留      ~0 ms     96 帧整除 480 帧采集块；稳态环近空
dispatcher pacing          ~1 ms
网络                       0.15 ms   干净局域网
播放窗口 target            ~12–13 ms 当前收敛档（几何 + 漂移地板）
端点 padding               ~7.7 ms   WASAPI 低延迟周期 × 1.5
                                    ──
                                    实测 arr2spk ≈ 29–30 ms
```

这是 LAN 干净链路的参考值；Wi-Fi 抖动会抬高 target 尾部项，不再假装 22 ms target
是当前默认。诊断里的 `arr2spk` / `play_age` 才是现场口径。

### 5.5 结构性约束（不是调优值，不要动）

| 常量 | 值 | 为什么不能动 |
|---|---:|---|
| `JB_ADAPTIVE_TARGET_CAPACITY_RATIO` | 2/3 | **起步 target 的钳制比例**；运行期上限是 T_max（cap−headroom），不是本比例 |
| `JB_MIN_CAPACITY_SLOTS` | 4 | 低于 4 时 target 与窗口边界无法保持严格序 |
| `JB_MAX_CAPACITY_SLOTS` | 512 | 纯护栏（RT 路径上的 O(N) 扫描与内存上限） |
| `JB_ESTIMATOR_REORDER_WINDOW_PACKETS` | 64 | u64 位图一位一包；再大要换结构 |
| `max_plc_ms` / `pcm_fill_ms` | 50ms | PLC 缺口 SNR 的拐点在 4~8 包之间（见 §5） |

### 5.6 日志节奏常量（不影响音频行为）

| 常量 | 值 | 说明 |
|---|---:|---|
| `JB_CONTROL_LOG_REJECT_INTERVAL_MS` | 1000 | push 拒绝汇总的节流周期（ms） |

## 6. C API / Android App 默认值

Core 的权威单位是**毫秒**（§5）；C API 的 `*_slots` 字段是显式槽覆盖，`0` = 由对应的
毫秒默认值换算。App 复用第 1–5 节的 Core 默认值，下表是 App 层自有默认；参数经 C API
透传给 `ClientRuntime`。**注意**：Android App 仍以槽为单位传递参数，其高级页文案里的
"默认 30 槽 / 12 槽 / 5.0 ms/s"等是旧常量快照，不随 Core 默认自动更新；实际语义以
本表的 C API 字段为准。

| 参数             | App 默认              | C API 字段                                    | CLI 等价                | 说明                                                                                                      |
|------------------|-----------------------|-----------------------------------------------|-------------------------|-----------------------------------------------------------------------------------------------------------|
| 服务器 IP        | `192.168.1.100`       | `rpc_ip`                                   | `--rpc-ip`           | 首页可编辑；留空回退 `127.0.0.1`                                                                          |
| RPC 端口         | `50051`               | `rpc_port`                                    | `--rpc-port`            | 1..65535；非法回退 50051                                                                                  |
| 播放窗口容量     | 0（由 Core 110ms 换算） | `jb_capacity_slots`                         | `--jb-capacity-ms`      | 0 = 由 110ms 换算（2ms 槽 → 55）；显式 4..512 槽（App UI 上限以代码为准；512 是 reanchor O(N) 扫描的 RT 护栏） |
| 自适应 jitter    | 开                    | `jb_fixed_target`（0=开）                     | `--jb-fixed-target`     | 切回既有固定 target/水位                                                                                  |
| PCM concealment  | 开                    | `jb_disable_concealment`（0=开）              | `--jb-no-conceal`       | 缺帧 repeat-last + 短淡出；关=硬静音                                                                      |
| splice 跨接淡入  | 开                    | 仅 CLI（C API / App 未暴露）（内部 bool）              | `--jb-no-splice`        | 修正拼接 1.33ms 淡入；关=硬拼接，做涂抹 A/B                                                               |
| target 起步下限  | 0（由 Core 11ms 换算） | `jb_min_target_slots`（0=由 ms 换算）         | `--jb-min-target-ms`    | 只抬高**起步** target：max(本值, 几何地板+1)；运行期地板由几何/漂移地板决定                               |
| stall 峰值项上限 | 0.0（默认 44ms）       | `jb_stall_peak_cap_slots`（0/负=默认）        | `--jb-stall-peak-cap`   | 0 的"关闭峰值项"极值只在 CLI 提供（zero-init 惯例：0 = 默认）                                             |
| stall 峰值衰减   | 0.0（Core 默认 20 ms/s） | `jb_stall_peak_decay_ms_per_sec`（0/负=默认） | `--jb-stall-decay`      | 0 的"峰值永久保持"极值只在 CLI 提供                                                                       |
| stall 门阈值     | 5.0                   | `jb_stall_threshold_packets`（0/负=默认）     | `--jb-stall-threshold`  | ≤0 的"关检测（裸 RFC 3550）"极值只在 CLI 提供                                                             |
| 欠载惩罚步长     | —                     | `jb_underrun_penalty_slots`（ABI 保留）       | —（已移除）             | 播放策略没有欠载反馈项；该字段仅为 ABI 兼容保留，Core 不读取                                              |
| 握手间隔         | 0（Core 默认 1000ms） | `heartbeat_handshake_interval_ms`             | —                       | 0=默认；UI 0..2000 ms；仅建连前生效（建连后固定 core 常量 1000ms）                                                                                     |
| 客户端名称       | 机型名（首跑）        | `client_name`                                 | `--client-name`         | Core 默认 `aqua-client`；App 首跑取设备名，"恢复默认"回 `aqua_android`                                      |
| UDP 端口覆盖     | 空（用 server 通告）  | `udp_force_port`                              | `--udp-force-port`      | NAT / 端口映射场景                                                                                        |
| 日志级别         | -1（Info）            | `log_level`                                   | `--log-level`           | 0..5 = Trace..Fatal                                                                                       |
| playback 帧/回调 | 0（backend 自适应）   | `playback_frames_per_buffer`                  | `--playback-buffer-frames` | WASAPI 取设备最小周期；AAudio 不显式指定容量                                                            |

App 层自有设置（不进入 Core）：

| 设置             | 默认 | 说明                                                                    |
|------------------|------|-------------------------------------------------------------------------|
| 自动重连         | 关   | 播放异常停止 3s 后后台重连（UI 层实现；core 契约为"终态即停"）          |
| 播放时屏幕常亮   | 关   | 播放期间保持屏幕常亮                                                    |
| 允许同时播放     | 关   | 关 = 播放时持有音频焦点；开 = 不申请焦点、与其它 App 共存               |
| 低延迟模式       | 开   | 对应 AAudio `PERFORMANCE_MODE_LOW_LATENCY`（与 Android 代码默认一致）   |

JB 调优旋钮在 App 高级页的呈现约定（2026-09 起）：

> 本节描述的是 **App UI 层**的呈现/预设约定；Core 语义以 §5 为准。其中"卡顿加固步长"
> （欠载惩罚）对应的 Core 机制已无实现，App 侧滑块文案待随下次 App 改动清理。

- 数值滑块的 **0 位 = "采用 core 默认值"**，与上表的 zero-init 语义一致（滑块显示"默认 X"而不是 0）；
- 高级页顶部的预设是一条 **延迟梯度滑块**（从左到右 = 延迟从小到大 / 网络从优良到恶劣： 极低延迟 → LAN → Wi-Fi
  （默认） → Wi-Fi 稳定优先 → Wi-Fi 拥挤 → 公网 → 50 ms → 100 ms → 弱网 → 200 ms → 恶劣）， 取值以
  `AquaClient.kt` 的 `JbPreset` 为准（本文只记顺序与约束），并按
  **低延迟模式**定标 （非低延迟模式设备取数更大，需要更右侧的档）。预设默认只写需要偏离 core
  默认的项、其余留 0 —— 这样 core 默认值演进时预设不会被冻结成一份过期的显式旧值；
  **例外**：参与下面「排序约束」的那几项（容量 / 最低水位 / 断流应对余量 / 记忆衰减 /
  卡顿加固步长）一律**显式固化**，因为 core 调参顺手改掉其中一项就会破坏阶梯单调性
  （2026-10 实例：若 LAN 的断流余量留空跟随 core，core 由 8 升到 12 时它会漂到 12
  而 WIFI 仍是显式的 10 ⇒ 逆序）。理由与当前取值见 `AquaClient.kt` 的 `JbPreset` 头部注释；
- 预设的**单一事实来源是 `AquaClient.kt` 的 `JbPreset` 枚举**，本文档只记录顺序与约束、
  不复写每档数值（复写必漂移——2026-09 那条"漏了「Wi-Fi 稳定优先」、且 50ms/公网 顺序
  与代码相反"的旧序列就是被复写出来的）。改档位后要重新校验下面两条约束；
- **排序约束**：滑块从左到右 = 「越右越抗网络」，因此容量 / 最低水位 / 断流应对余量 /
  卡顿加固步长单调**不减**，断流记忆衰减单调**不增**；另有一条硬约束「**最低水位 ≤ 2/3 × 容量**」
  （否则下限会被结构上限夹住、拖了不生效）。预设的 hint 统一写「下限 …｜上限 …」两个数
  （上限 = 2/3 × 容量），断流余量 / 记忆时长等机制差异写在 summary 里；
- 滑块下方是「自定义配置」开关：关 = 只能用预设滑块（下面的高级滑块由预设整体赋值、 不可拖动）；开 =
  预设滑块锁定、可逐项微调高级滑块。两者互斥，避免"预设说明文字随 拖动变长变短"导致整页跳动；开关与选中的预设都持久化；
- 高级页的「最低水位」与「缓冲容量」 **双向绑定**（1 : 2）：调最低水位时容量自动跟到 至少 2 倍（否则最低水位会被 2/3
  容量上限悄悄夹住、拖了不生效）；调小容量时反向把 最低水位压到容量的一半以内；
- JB 参数是 **连接属性**（JB 构造时确定）：在 App 里改完需重新连接才生效，不会打断当前播放；
- 这些旋钮的"关闭该机制"语义（0 = 关峰值项 / 关断流检测）只保留在 CLI —— 产品路径不该因为滑块拖到 0
  而静默关掉一层保护。App 侧的 0 一律是"默认值"；欠载惩罚项已无实现，App 上的对应滑块文案待清理。

## 7. 不能通过 CLI 修改的协议固定项

- Audio wire header 12 bytes（RTP，大端）+ 分片头 2 bytes；Heartbeat / HeartbeatAck 5 bytes（小端）；
- Audio wire sequence 为 u16（接收端展开成 u64 extended sequence），timestamp 为 u32 （媒体时钟），SSRC 为 u32（每 run
  随机），session id 为 u32；每个内容 datagram 的 wire seq 严格 +1，同一帧的各分片共享 timestamp；
- 一个 AudioFrame **可以跨多个 datagram**（> 1400 B payload 时分片，接收侧 `FrameAssembler` 按
  (ssrc, timestamp) 重组；时钟 marker PT=98 不占内容 seq）；
- Server 一次运行期间 `AudioFormat` 与 F 固定（设备可切换，格式不可变）。

## 客户端请求的 codec / 打包时长

客户端在握手时**只表达它想要什么**，几何（采样率/声道/帧数）由服务端补全；这里出现
的 `0` 或空串都表示"不表态"，与服务端当前配置一致。

| 选项 | 单位 | 默认 | 语义 |
|---|---|---|---|
| `--request-codec` | — | 空 | `pcm` / `opus`；空 = 跟随服务端 |
| `--request-packet-ms` | ms | 0 | 请求的打包时长；0 = 跟随服务端 |
| `--request-opus-kbps` | kbps | 0 | Opus 码率；0 = 服务端默认（64） |

**能答应什么，由服务端裁决，不由客户端假设**：

- 一条流 = 一组 `(codec, packet_us, sample_rate, channels, encoding, opus_kbps)` 配置。两个
  客户端配置相同 → **共享一条流**（一个编码器、一份 datagram）；配置不同 → 各一条流。
- 每条流有自己的 packetizer 与帧长（ring 分发路径），所以第二条流**可以同时换 codec 和
  打包时长**；约束只剩 codec 自身的能力：PCM 要求采样率/声道一致、F>=16、一帧 <= 8 KiB、
  包时长 >= 0.5 ms；Opus 固定 48 kHz、1–2 声道、2.5/5/10/20 ms。
- Opus 只接受 48 kHz、1–2 声道、2.5/5/10/20 ms。**PCM 的默认 2 ms 在 Opus 上非法**，
  这类请求会在握手阶段被拒绝，理由写在应答里（`reject_reason` + `server_can`）。

可用的组合（服务端 PCM @5 ms，位深 s16/f32）：

| 客户端请求 | 结果 |
|---|---|
| 不表态 | 接受，落在服务端那条 PCM 流 |
| `--request-codec opus` | 接受，新建 Opus 流（5 ms = 240 帧） |
| `--request-codec opus --request-packet-ms 2` | 拒绝：2 ms（96 帧）不是 Opus 产品档位 |
| `--request-packet-ms 10`（服务端 5 ms） | 接受，新建 10 ms PCM 流（同一采样率/声道，独立 packetizer） |

两条流同时在线时用 `scripts/analyze_cli_log.py` 或诊断行的 `po`/`stream` 块按包率/SSRC 核对，
确认没有串流。

## 客户端抖动缓冲：毫秒口径

| 选项 | 单位 | 默认 | 语义 |
|---|---|---|---|
| `--jb-capacity-ms` | ms | 110 | 缓冲容量（延迟/稳定性的主旋钮），跨 codec 一致 |
| `--jb-min-target-ms` | ms | 11 | target 的**起步**下限（不是运行期硬地板，见 §5） |

CLI 不再提供槽覆盖参数。C API 仍保留显式槽覆盖：`jb_capacity_slots` /
`jb_min_target_slots` 非 0 时优先，0 = 由对应毫秒值换算（§6）。

换算发生在连接建立时（需要会话的 F 与采样率）：PCM 2 ms 槽上 110/11 ms → 55/6 槽；
Opus 5 ms 槽上 → 22/2 槽。毫秒口径与 ptime 解耦，切 codec 不会悄悄改变物理缓冲深度。
