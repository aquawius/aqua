# Aqua 客户端播放路径

本文件描述 Client 从 UDP 收包到设备回调的当前实现：收包/重组 → PacketStore → 网络观测与目标水位 → 播放
RT（解码/掩盖/速率/格式映射）→ WASAPI/AAudio；以及软速率环与各种硬着陆。
设备切换事务见 [devices_and_switching.md](devices_and_switching.md)，系统级线程与所有权见
[architecture.md](architecture.md)。行为以本文件列出的源码入口为准。

> **状态口径**：控制/播放验收已 CLOSED；产品 miss 预算仍 OPEN，是用户接受的残余
> （代表性实网约 26/min，采集侧约 54% / 网络侧约 46%，其中网络侧 late=90）。播放 chase 的是
> 缓冲水位、目标水位 T 与播放节奏， **不是把丢失的音频追回来**；conceal 只让听感连续，
> 不等于 recovered audio。网络侧、采集侧、输出侧稳定化均未启动。完整口径见
> [status.md](status.md)。

## 1. 端到端形状

```text
UDP datagram（transport strand）
  → NetworkFrame::decode（RTP 12B + 分片 2B）
  → endpoint/SSRC 校验、heartbeat 内部消化、PT=98 marker 分流
  → FrameAssembler（按 (ssrc,timestamp) 重组；超时 max(20ms, 2×ptime)）
  → 重组完成回调：(sequence = frame_index, media_frame, timestamp, ssrc, 仍编码的 payload)
      ├─ arrival tap（同一 strand）：JitterEstimator / SourceClockTracker / update_target
      └─ PushGate 放行时 PacketStore::push
  → 播放 RT（设备 callback）
      → ClientRuntime::pull_playback
          → StorePlaybackStage::pull
              → PlayoutController::pull
                  ├─ PacketStore::pull(expected, out_payload)（payload 直达 current_slot）
                  ├─ Opus 解码 / PCM 几何校验
                  ├─ 缺槽分类：源断档 → 静音；网络侧缺失 → 时间域 PCM 掩盖/Opus PLC（各 ≤50ms，全局开关）
                  ├─ 接缝/恢复淡化（约 1.33ms）
                  ├─ Recover 状态机：Content/Conceal/Starved/SourceSilence/DropToTarget/Resync
                  └─ 高水位 / 越窗 / 卡死 / hold 超时 → DropToTarget（只改播放头与 floor）
              → 速率执行器（u64 ±300ppm，PI + 漂移前馈；u16 ±1% 纯 P；均 slew 限幅）
              → PlaybackFormatStage（会话 → 端点几何；identity 或 mono→stereo）
      → WASAPI / AAudio 设备缓冲
```

收包观测在 transport strand 上完成；解码、掩盖、速率与格式映射在播放 RT 回调内完成。两者之间只有 PacketStore 这一条 SPSC
持时窗口，没有第二个抖动缓冲。

## 2. UDP 收包与帧重组

### 2.1 接收门

`UdpClient` 在单个 transport strand 上同步处理每个 datagram：

- 先解码 `NetworkFrame`：12B RTP 头 + 2B 分片头；长度不足、V/PT/M 非法、payload 超上界均按 malformed 丢弃。
- Heartbeat/HeartbeatAck 在传输层内部消化（建立/刷新 association，学习 peer endpoint），不进音频路径。
- 音频帧必须通过 endpoint 与 SSRC 门：首包钉住 SSRC（SSRC=0 丢弃；之后不等即丢并计数），来源必须是已学习 endpoint（或 SSRC
  命中已钉住流，用于服务端上游重定向）。
- **PT=98 时钟 marker 不进入内容路径**：它不占内容序号、不进 FrameAssembler、不进 PacketStore；通过校验后直接交给 marker
  tap。marker 的 timestamp 是源媒体时钟位置。
- 音频 payload 尺寸按会话 codec 校验：PCM 精确等于 `F × frame_bytes`，Opus 只校验非空且 ≤ `UDP_AUDIO_PAYLOAD_BYTES`
  ；分片包的尺寸交给组装器按总长判。不匹配的 datagram 按
  `audio_payload_mismatches` 丢弃并计数（不是通用 malformed 计数）。

### 2.2 分片重组

`FrameAssembler` 按 `(ssrc, timestamp)` 把同一帧的 1..N 个 datagram 拼回一整帧：

- 分片偏移由 `frag_index × 1400` 决定（发送端除最后一片外都发满），分片头不需要携带偏移。
- 同时最多 8 个未完成帧；单帧超过 `timeout_ns` 未凑齐即丢弃并计一次真实丢帧；缓冲不足时淘汰最旧帧并计数。超时由
  `max(20ms, 2×ptime)` 决定：分片在同一拍内到达，超时只需覆盖抖动。
- **帧序号由 timestamp 派生**：首帧的扩展 timestamp 记为 base；之后每帧的
  `media_frame = ext_ts − base`（采样帧精确量，余数是亚槽偏移），
  `frame_index = media_frame / F`。不能用 `ext_ts / F`：RTP 起点随机，余数会把连续几帧映射到同一个下标；也不是“首分片的
  wire seq”——丢一整帧时 wire seq 会跳 N，用 seq 作帧号会把 1 个缺口数成 N 个。
- 早于本流已交付首帧的帧（`ext < base`）按陈旧/乱序丢弃，不上交。
- 一帧的 payload 上限取 `max(F × frame_bytes, 1400)`（PCM 等价），Opus 编码结果必然更小。

重组完成后的回调先经过单向 `ReceiveLifetimeGate` 登记 RAII lease，再经过 `PushGate`： stop 先关闭生命门并排空已过门
tap，返回后 estimator/tracker/store 不再更新；resync 编排期间三个 tap（arrival 观测、marker 观测、push）整体跳过，瞬态包直接丢弃，不缓冲。
正常运行时只多无锁 CAS 与一次原子释放。

## 3. PacketStore：唯一持时窗口

`PacketStore` 是固定容量、单生产者/单消费者的槽环，只做排序与有界存储；不等待、不重锚、不掩盖、不调度。

- 容量默认按 `PLAYOUT_DEFAULT_CAPACITY_MS = 110ms` 折算成槽（`slots_for_ms`，四舍五入），也可由 CLI 的 `--capacity-ms` / C
  API 的 `capacity_ms` 覆盖；结构边界 4..1024 槽。一槽 = 一个包的 F 帧。
- 落槽身份：生产路径使用 u64 媒体序号（`frame_index`）直通；u16 旧路径才用 wire seq 扩展。
- 窗口 = `[play_floor, play_floor + capacity)`。到达分类：

| 结果                   | 含义                                                         |
|------------------------|--------------------------------------------------------------|
| `Accepted`             | 槽空闲/可回收，已发布                                        |
| `Duplicate`            | 同序号包已在槽内；`Ready` 槽保持不动，不进入 `Writing`       |
| `Late`                 | 序号严格小于 floor：播放头已越过                             |
| `OutOfWindow`          | 序号 ≥ floor + capacity：在窗口之外                          |
| `SlotConflict`         | 消费者正在读该槽的重复包，或槽状态竞争；丢重复包，不是丢音频 |
| `Oversize` / `Invalid` | payload 超过单帧上限 / PT 或空 payload 非法                  |

- 尚未建立 floor（pre-playout）时，窗口是“已存序号的最小..最大跨度”：跨度 ≥ capacity 的包判
  `OutOfWindow`，避免在播放头出现前无界接收。
- `pull(expected, out_payload)` 命中后一次 memcpy 到调用方缓冲， **拷贝完成才推进 floor 并释放槽**；payload 装不下时整包不拷（
  `copied_size=0`），调用方按几何错误分类，槽协议照常推进。
- 空洞不等待：`Missing` 立即返回，`pull` 同时推进 floor。播放头只由消费者推进；重锚只动消费者 floor/播放头，不 reset 生产者状态。
- `first_available()` / `first_available_media()` 供重锚 clamp 与长洞跳转使用；它们是低频诊断/ 异常路径的 O (capacity)
  扫描，不是强一致真值。

## 4. 网络观测：estimator、loss 分账与源时钟

### 4.1 观测点

`arrival_observer_` 在每个重组帧上（push handler 之前）依次做：

1. `JitterEstimator::observe(sequence, timestamp, ssrc, arrival_ns)`；
2. `SourceClockTracker::observe(...)`，并发布快照（playhead/loss/deficit 从现有原子访问器读，不反写
   controller/store/estimator）；
3. 自适应开启时 `PlayoutController::update_target(TargetInput, arrival_ns)`；固定 target 模式（`--fixed-target-ms > 0`，或
   core 内部 C++ 旧固定布尔） **不调用**它， estimator/tracker 仍照常观测（诊断可用），但观测结果不进 T。

到达时间戳在 transport strand 的 handler 内取 `steady_clock::now()`，包含 strand 派发排队延迟与 IOCP 完成 dequeue
的用户态底噪（实测 p99 约 16–22µs，远低于 0.5ms 门限）；生产代码没有更早的到达戳路径。

### 4.2 JitterEstimator

Estimator 只做网络观测，不驱动播放；实例在 push strand 上更新，pull/诊断只读快照。

- `tail_p99_ms`：单包 `|到达间隔 − 发送间隔|` 的 2048 包滑动窗口 P99（1ms 桶 × 64，桶 64 以上并入溢出桶）。样本数 < 128 时发布
  −1，controller 按“无尾部观测”落地板。
- `arrival_gap_p99_ms`：非 timeline、非 stall、非 loss_gap（纯丢包/早到/亚阈延迟）的按序到达间隔 P99，作为发送/采集节奏的实测上界（target
  的 block 项）。
- `stall_threshold_ms`： **毫秒权威口径**（`--stall-threshold-ms`，默认 `-1` = auto）。 auto = `max(5 × ptime, 15ms)`；`0` =
  关检测（每个间隔都进 J，裸 RFC 3550）；
  `>0` = 精确物理门，不套 15ms 下限。到达间隔的 `excess = 到达间隔 − 发送时间轴间隔`
  严格超出门即判 stall；该 `excess` 刷新 `stall_peak_ms`，无新 stall 时按 `20ms/s` 线性衰减。stall 不进 RFC 3550 J；峰值由
  target 的 stall 项补回。 core 内部 C++ 兼容包周期字段只在 auto 哨兵下回退（见
  [configuration.md](configuration.md) §7.3）；组件 `JitterEstimator` 只收最终毫秒门，不再自己乘包周期或套地板。门 = `0`
  时没有 stall 分类，`stall_peak_ms` 恒 0，因此 §5.3 的 30ms stall 事件触发评估永远不会发生（回到纯 5s 网格）。
- RFC 3550 J 是均值型观测量，默认 stall 门开启时只收 `normal + loss_delay`；`pure_loss`
  （|diff|≈0 会稀释均值）与 `loss_early`（负 diff 不是真实抖动）不进；`stall` 也不进。尾部分布收
  `normal + stall + loss_delay`；到达间隔分布只收 `normal`。
- 另有 transit、transit 电平、transit 台阶等纯诊断量，不进入控制。

### 4.3 到达缺口的六分类与延迟承诺

对每个前向到达包：

- `seq_gap = 本包 media_sequence − 上次最大 media_sequence`。`seq_gap == 1` 为连续；没有缺口时仍会按到达间隔/timestamp 判
  stall/normal。
- `diff_ms = 到达间隔 − (Δtimestamp × 1000 / sample_rate)`。
- **timeline gap（源跳变/源暂停）**：跳变前收到过 marker（`source_skip`），或到达间隔超过 stall 门且 `seq` 连续且
  `|diff| ≤ 2 × ptime`（源暂停按墙钟前跳）。不计 gap/loss/stall。待决 marker 由下一个内容包消费；首包建立基线时也会消费，因此冷启动静默的
  marker 不会被第二包继承并误佐证真实网络缺口。注意计数口径：只有带 marker 的 **seq 缺口**会累加 `timeline_gap_events`/
  `timeline_gap_packets`；`seq` 连续的源暂停只按 timeline 从 stall/J 中排除，不增加该计数。
- **stall（网络延迟断流）**：`diff > stall_threshold` 且非 timeline。计 `stall_events`，刷新 stall_peak（用 excess，不是 RAW
  间隔）。
- **loss（网络丢包/晚到）**：`seq_gap > 1 && !source_skip && diff ≤ stall_threshold`。再按
  `ESTIMATOR_LOSS_TOL_MS = 2ms` 分三账：
    - `loss_pure`：`|diff| ≤ 2ms`；
    - `loss_early`：`diff < −2ms`（恢复包比发送时间轴早到，不是真实抖动）；
    - `loss_delay`：`2ms < diff ≤ stall_threshold`（丢包伴随亚阈延迟，尾部/J 应见、到达间隔不应见）。三账互斥，和 =
      `loss_gap`（stall 检测开启时）。
- **normal**：其余（显式排除 timeline）。

`gap_events`/`missing_packets` 对每个非 marker 的 seq 缺口 **立即全量**计数；但 **`loss_gap_*`
延迟承诺**：缺口先进入固定 32 条 pending 环，窗口 = `max(50ms, 3 × ptime)`。窗口内被乱序包回填的槽不计
loss；窗口到期仍缺的槽才按“观测时的分类”提交为 loss。环形满时强制提交最旧一条（保守：宁可早记丢包，不丢账）。因此
`loss_gap_events` 可能滞后真实缺口至多一个窗口；它只用于 clean 窗判“无新丢包”， **不再驱动 T 上涨**。

`TargetInput.loss_events = loss_gap_events`（不是全量 `gap_events`，后者含瞬态乱序会污染 clean 窗）。estimator 快照里的
`gap_events` 另供源时钟/诊断，不参与 target。

### 4.4 SourceClockTracker

Tracker 只观测源媒体时钟，不拥有播放头/策略：

- 用 32 位 timestamp 半窗展开求 `exact_source_media = ext_ts − base`；前沿 `frontier_media` 只在前向包推进，late/reorder
  包不拉回。
- SSRC 变化 = 新流：`generation++`、内部状态重置。Pull 侧只跟 `generation`，变化即
  `resync_pending`。
- 漂移：最小延迟下包络估计。每包
  `offset = arrival − exact_media×1e9/nominal`，按 2s 分桶、32 桶滑窗（64s）；每桶取最小 offset，对有效桶的最小点回归，斜率取反得
  drift。网络抖动/台阶/启动突发/丢包只抬高候选 offset，不重播种；源 gap/静默恢复/SSRC 变化才清桶重播种。至少 24 个有效桶且首尾跨度
  ≥50s 才发布 `drift_valid`；|raw| >500ppm 判为伪影拒收，发布值按 20ppm/s 斜率限幅。
- `snapshot()` 是固定槽 + 读者 pin 的 POD，任意线程无锁读，允许落后一拍；字段包括 exact media、
  drift_ppm、drift_valid、marker_media/marker_arrival、源静默、最近 gap 分类。
- `note_marker()` 置源静默、记 marker 媒体位置/到达；内容恢复时清源静默。
- seq 连续但 RTP timestamp 跳变属于源时间线变化，`note_timeline_jump()` 清桶并重播种，不能交给下包络回归。

## 5. 目标水位 T

### 5.1 公式

**本节（5.1–5.4）描述自适应模式，是默认行为。** 固定 target 模式（§5.5）完全跳过评估：T 恒等于连接期解析出的固定槽数，下面这些公式/涨跌/评估节拍都不运行。

每 **5s** 评估一次（`PLAYOUT_TARGET_EVAL_PERIOD_NS`）；另有 stall 事件触发评估：单次 push 的
`stall_peak_ms` 超过 30ms 时立即评估一次（见 §5.3）。输入是实测抖动，不是播放头误差；公式输出的是期望设定值 `desired`，当前 T
再按 §5.3 的涨跌规则向它收敛，不移动播放头。

```text
jitter_ms = max(tail_p99_ms, min(stall_peak_ms, 44ms))
block_ms  = max(measured_arrival_gap_p99_ms 或 10ms 名义值, pull_interval_ewma_ms)
target_ms = clamp(jitter_ms + block_ms + packet_ms, floor_ms, T_max_ms)
desired_slots = max(1, ceil(target_ms / packet_ms))
```

- `tail_p99` 为负（样本不足）时 jitter 项取 0。
- `block` 优先用 estimator 的 **实测到达间隔 P99**（源跳变/stall/所有 loss_gap——纯丢包、早到、亚阈延迟——已剔除）；未建立时退回策略的
  `capture_block_ms = 10ms` 名义值。再与 pull 间隔 EWMA 取较大者，覆盖“一批到达”的粒度。
- `stall` 项上限 44ms：stall 是“恢复风险已经发生”的信号，不是稳态延迟要求；孤立的一次大停顿不该买下长期高水位。
- `T_max_ms = max_target_slots × packet_ms`，其中 `max_target_slots = capacity_slots −
  ceil(20ms / packet_ms)`（不足 1 槽按 1）。20ms 是时间量，因此各 ptime 的前向余量恒约 20ms； 2ms 槽即 55−10=45
  槽（90ms）。这是安全帽，不是产品常数。
- `floor_ms` 是合成地板（几何/漂移/可选手工下限取 max，见 §5.2）；手工下限默认关闭，且只作用于 u64 exact-media 路径，u16
  冻结路径不读它。固定 target 模式没有评估，因此手工下限与固定 target **互斥**（配置两者会被拒绝）。
- u64 路径的 `desired` 再按 `max_target_slots` 夹一次（防 ceil 舍入击穿上界）。

### 5.2 地板：几何地板、漂移地板与手工下限（手工下限仅 u64）

```text
floor_ms = min(max(geometric_floor_ms, drift_floor_ms, floor_target_min_ms), T_max_ms)
```

**几何地板**（每次 playback callback 消耗的包数 + 一个采集块，向上取整）：

```text
geometric_slots = ceil((callback_frames + capture_block) / F)
                  + (packet_ms ≥ 9ms ? 1 : 0)     // 粗槽多留一槽
```

- `callback_frames` 是后端本次 callback 实际请求的帧数（`pull_session_playback` 写入
  `last_callback_frames_`），是“一次回调用掉几个网络包”的权威口径；不是 `frames_per_burst`
  之类的后端自报值。
- `capture_block` 优先用 estimator 的 **观测到达间隔 P99** 折算成帧；未建立时用 10ms 名义值。即： **几何地板 = 实测到达
  P99 优先，10ms 兜底**。这是本地观测值，不依赖控制面下发采集块帧数。
- 会话 start 时的初值只能用名义引擎周期（`frames_per_buffer` 或 `sample_rate/100`）估；start 返回后与之后每次 500ms 控制
  tick 由 `sync_geometric_floor()` 用实际 callback 帧数和实测到达 P99 校正，值不变则不重复写。
- 粗槽（包时长 ≥9ms，典型为显式 Opus 10/20ms；默认 5ms 不触发）额外 +1 槽：一槽本身已经很粗，需要再多一槽吸收到达抖动。
- 构造期几何地板会夹到 `capacity−1`，保证 target 不顶到窗口边缘。

**漂移地板**（仅 u64 生产路径）：

```text
drift_floor_ms = drift_used × 10000ms + packet_ms + measured_block_ms + 2ms
drift_used     = 收敛档（drift_valid 且连续 6 次干净评估） ? 0.0004  // FF 残差界
                 : 0.0004                                          // 冷启界：raw 一律不进地板
```

- 0.0004 = 400ppm；两档当前同值，但保留独立语义：收敛档是 FF 收敛残差界，冷启档是“无收敛兜底”界。只有 `drift_valid` 且连续 6
  次（30s）干净评估的 **收敛档**才使用 FF 界；其余（短窗、源 gap、静默、切歌，以及 `drift_valid == true` 但尚未收敛）一律用冷启界。
- **`drift_ppm` 任何情况下都不进入地板**。`drift_valid` 只表示窗口长度/样本数够了，不是 “网络干净”判据：`udp_impair`
  的随机延迟/乱序会让 arrival-based 漂移估计出现数千 ppm 的假值；旧行为把 `max(|drift_ppm|, 400ppm)` 放进地板，曾把
  target 顶到 `T_max`。30s 干净收敛前地板保持冷启界，真实漂移由速率环的 FF/PI 吸收，不由地板兜底——这是刻意保守的取舍：random
  delay/reorder 不能经地板抬高 target。
- `TC_floor = 10s`，来自闭环临界阻尼瞬态窗 `max(time_constant, 2/Kp)`，不是随便取的窗口。
- 漂移地板同样夹到 `T_max`；`T_max` 不可被下界击穿，否则 clamp 反转会让 T 突破 cap、前向重锚失效。raw drift 已不进地板，但
  block 项用实测到达 P99（延迟阶跃/积压可达数百 ms）没有上界，因此防御性钳制仍然必需。
- u16 冻结路径没有漂移地板通道，`drift_floor_ms ≡ 0`。

**手工下限（`--floor-target-ms`，高级 opt-in，默认 0 = off，仅 u64 exact-media 路径）**：

```text
floor_target_min_ms = 0                      // 默认：不改变任何基线行为
                    = 用户请求的毫秒值      // >0：u64 固定的第三项硬下限
floor_ms = min(max(geometric_floor_ms, drift_floor_ms, floor_target_min_ms), T_max_ms)  // u64
floor_ms = geometric_floor_ms                                                          // u16 冻结
```

- 它是 **手动延迟地板**，不是自动 profile，也不替代 startup target：>0 会持续抬高 u64 稳态 target（因此抬高延迟），并且 **u64
  起步/prefill/reset 的 target 也抬到它**，所以不会先以低于请求值的深度开播、再等第一次评估补抬。
- **u16 legacy 是冻结路径，完全忽略本项**：不抬起步/prefill/reset，不进入 u16 的
  `effective_floor`；同一输入下 floor=20ms 与 floor=0 的 u16 轨迹逐位相同。确认 u16 会话后只打一次稳定诊断
  `event=playout.floor_target_ignored reason=u16_legacy`； **不因 u16 拒绝该选项**。
- 它 **只**参与 u64 合成地板：不改 `drift_floor_ms` 诊断、不改 drift 估计/FF、不改速率执行器、不新增评估节拍（仍是 5s 网格 +
  stall 事件触发）、不改 clean/fall/reserve/C2/ stall cap/high_water；也不要据它推断漂移地板发生了变化。
- 必须严格小于 `T_max = capacity − 20ms headroom`（默认 110ms ⇒ 90ms）。解析期先按毫秒容量检查，连接期再按换算后的实际
  capacity 槽/包时长精确检查；`>= T_max` 明确拒绝启动， **不静默钳制**（下界顶穿上界会让 clamp 反转、安全帽失效）。负值/非有限值同样拒绝。
  该拒绝只在 u64 exact-media 生产路径生效；u16 冻结路径忽略本项。
- 与 `--startup-target-ms` 的区别：后者只影响开播那一刻、不是运行期硬下限；本参数是持续硬下限且同时抬起步
  target。两者可以同时给，起步取二者的较高者并受同一 T_max 约束。
- 与固定 target（§5.5）互斥：固定模式不运行任何评估，本参数永远不会被评估；同时配置会被 Core 的聚合校验拒绝，而不是静默忽略。
- 「目标保持 floor」是预期行为：干净链路上 `desired = floor`，不会周期性改 target； floor 只阻止下降，不阻止抖动/漂移地板把
  target 抬到更高。

### 5.3 涨、跌、reserve 与干净窗

控制状态在 u64 路径以 **帧**为单一真相（`current_target_frames_`），槽值 `ceil(frames/F)` 只是派生显示；u16 路径仍以槽状态为准（见
§9）。

- **涨（fast attack）**：触发条件 = `desired_frames > cur_frames`（包含地板/block 单独抬高）。每次评估步长 =
  `min(gap, 5ms/s × 5s)`，即最多 25ms，按帧精确累加；绝不因丢包上涨（loss 只用于 clean 窗）。上涨后把“高于当时地板的部分”记为独立
  reserve 基数，并重置 reserve 干净票。上界夹到 `max_target_frames`。
- **跌**：只有 clean 窗才允许。
    - 地板驱动（`desired ≤ floor_slots`）：步长 = `min(gap, 20ms/评估)`，按帧精确；20ms 是 **每评估的帽**，理论上限
      4ms/s，不是实际回落率。
    - 抖动驱动：6 票（6 次评估 = 30s）才 −1 槽（F 帧），且不低于 `max(desired, floor + reserve)`。
    - 非 clean：不跌，票清零，T 保持。
- **clean 窗** = `loss_clean && stall_clean && state_clean`：
    - `loss_clean`：本次评估的 `loss_events` 与上次评估相同（没有新 loss_gap）；
    - `stall_clean`：`stall_peak_ms ≤ 0`；
    - `state_clean`：上一拍 Recover 状态不是 `Starved`。
- **reserve**：上涨买到的 cushion（帧），在 clean 窗内线性衰减到 0。衰减票独立于漂移地板降档票，共享 clean 谓词；
  `reserve_evals = round(30000ms / 5000ms) = 6`，即持续 30s clean 把 reserve 降到 0，不永久棘轮。
  `reserve_frames = base × (6 − clean_votes) / 6`。
- 5s 评估门与漂移地板收敛门（连续 6 次干净 + `drift_valid`）是两套独立计数；任何非 clean 都会把收敛票清零并弹回冷启界（valid
  与否同值，均为 400ppm；raw 不进地板）。
- **stall 事件触发评估（默认开）**：5s 网格之外，若本次 push 的 `stall_peak_ms >
  event_eval_stall_threshold_ms`（默认 30ms），且 `now_ns` **严格晚于**上次事件评估、 间隔 ≥ `event_eval_min_interval_ms`（默认
  1000ms），立即执行 **一次**同一条评估体。相等 `now_ns` 的重复 push 合并为同一拍（不评估、不消耗限速窗口）；`now_ns` 回退按
  reset 语义视为到期。仅 u64 生产路径参与，u16 冻结路径永不进入。一次触发一次评估，重复触发按间隔合并；与周期评估同拍时合并为一次。事件评估
  **不推进也不重排** 5s 网格相位（只更新事件时间戳）。 25ms/eval 涨帽、clean 门控、reserve、`high_water` 与 clean 语义都不变；没有稳态
  +4/+6ms 地板余量。阈值 0 关闭；启用事件触发时间隔必须 >0。阈值 30ms 高于干净 5G 实测最大 stall（18.9ms，留约 11ms
  余量）、低于实测拥塞瞬态 stall（~45ms）；2.4G PCM10 的 stall 门是 50ms，正常不会产生 >30ms 的 `stall_peak`，预期不触发。真机
  5G 已跑通事件触发路径（clean/burst/切换会话里都实际触发过，最高评估时 `stall_peak_ms` 约 113ms，未观察到 estimator
  显式乱序计数），但 **没有做关闭/开启的收益 A/B**：恢复包乱序仍可能把部分 flush 归为纯 loss、使 stall 分类不触发，
  收益未量化。默认开是 owner 对“稳定性优先于低延迟招牌”的取舍，不写成实网已验证。事件评估不改写公式，只是把“已经发生的恢复风险”提前兑现一次；调参梯度见
  [playback_tuning.md](playback_tuning.md)。

**target trace（诊断，不参与控制）**：`target_generation` 在每次 **实际** T 变更时 +1 （帧级/槽级 rise、fall、强制 T
钩子生效值变化、reset 重播种到不同值），语义约定
"target_generation 不变 ⇒ T 不变"。控制面日志两行，都由 `AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG`
门控（ **不需要**打开 `AQUA_CLIENT_RT_DEBUG_LOG`，因此不扰动实验）：

- `event=playout.target_eval t_ns=… eval=… trigger=… event_eval_count=… target_generation=… tail_p99_ms=… stall_peak_ms=…
  loss_events=… arrival_gap_p99_ms=… block_ms=… floor_ms=… drift_floor_ms=…
  max_target_ms=… target_ms=… desired_slots=… current_slots=… reserve_ms=… rise_votes=…
  fall_votes=… floor_driven=… decision=…`：每次真实评估一行，`trigger=periodic|event`
  （事件与周期同拍合并时记 `periodic`），`decision` 是
  `rise/fall_floor/fall_jitter/hold/wait_rise/wait_fall/rise_capped/reserve_hold`。
- `event=playout.target_chg t_ns=… target_generation=… from_slots=… to_slots=…
  from_frames=… to_frames=… reason=… desired_slots=… reserve_ms=…`：每次实际变更一行，
  `reason=rise/fall_floor/fall_jitter/forced`。

`t_ns` 与 estimator 的 `event=playout.*` 行是同一个单调钟（transport strand 的
`steady_clock` 纳秒，即 `arrival_ns`/`update_target` 的 `now_ns`），用于把 target 决策与网络/估算事件按时间对齐；1s 快照对应
`po.apply{gen=…}` / `po.hdrop{…}`，字段语义见 [diagnostics.md](diagnostics.md) §2.3/§4。

### 5.4 开播预填充与动态 T 的区别

首次开播的 prefill 门槛用 **策略初始目标**（构造时由
`max(startup_target, 几何地板+1)` 决定，固定槽数；固定 target 模式直接用
`slots_for_ms_ceil(fixed_ms)`）。前向重锚后的 re-prefill 则使用 **当前动态 T**，避免恢复时仍按旧 startup 深度开播。动态 T
用于稳态目标（速率环的 target）、高水位判据、hold 预算与重锚落点。快照里 `target_slots`/`target_ms` 是当前动态 T，`desired`
是公式输出；首次开播的 prefill 深度不应误解成当前动态 T。固定 target 模式下 prefill 深度与动态 T **恒相等**（reset
也重播种回固定槽数），这是与自适应模式最直观的区别。手工下限 `--floor-target-ms`（仅 u64）同时作用于首次起步、reset
与目标评估：首次起步/reset 取 `max(策略初始目标, ceil(floor_ms / packet_ms))`，因此不会出现“开播低于请求下限”的窗口； u16
冻结路径不读它。前向重锚 re-prefill 使用已受 floor 约束的当前 T，且与固定 target 互斥。

开播后的第一条 Info 行
`event=client.playout_start play_slot=… skipped_slots=… skipped_ms=… init_target_slots=<策略初始目标> target_slots=<实际动态 T> target_generation=<T 代次>`
（无论开播时是否发生过跳槽都会出一次）同时给出两者与代次，`target_generation=0` 表示本次会话尚未发生过实际 T 变更。

### 5.5 固定 target（`--fixed-target-ms`）：关闭自适应评估

`--fixed-target-ms <ms>` 是 **毫秒权威**的固定目标（默认 `0` = 自适应，行为与基线逐位一致）。`>0` 时整个控制律被替换成一个常量：

```text
fixed_slots = clamp(slots_for_ms_ceil(fixed_ms, F, sample_rate), 1, capacity - 1)
initial_target = prefill_target = reset_target = fixed_slots
```

- **不运行**：5s 周期评估、stall 事件触发评估、涨/跌票、reserve、漂移地板、
  `update_target()` 本身。estimator/source clock 仍观测（诊断字段照常更新），但结果不进 T。
- **只受结构容量约束**：上限是 `capacity − 1`（target 必须留在窗口内）， **不套**自适应起步的
  `capacity × 2/3` 比例——那是给 jitter 吸收留余量的产品规则，会悄悄改小用户明确要求的固定值。
- **低于几何地板只 warn**：`event=client.fixed_target_below_floor`（once/session），不拒绝、也不抬升。固定就是固定；目标比一次
  callback 抽走的还浅时欠载是预期代价。
- 校验：必须有限、`>= 0`、`>0` 时 **严格小于** `T_max = capacity − 20ms headroom`
  （解析期按毫秒容量、连接期按会话实际槽几何各验一次；越界拒绝，不静默钳制）。
- 与另外两个 target 旋钮的关系：
    - **startup target**（`--startup-target-ms`）：只影响自适应开播那一刻；固定模式不使用它。显式传入时启动期 warn 一次（
      `event=client.fixed_target_startup_ignored`）。
    - **floor target**（`--floor-target-ms`）：只在自适应评估里作为运行期硬下限；固定模式没有评估，因此 **互斥**——同时配置会被
      `validate_client_playout_config` 拒绝，而不是静默忽略一个显式下限。
    - test-only 强制槽钩子（`--test-force-target-slots`）在固定模式下同样 inert （它位于 `update_target()` 内），启动期 warn
      一次（`event=client.fixed_target_force_hook_ignored`）。
- 诊断/provenance：快照 `playout_decision.adaptive=false`、`fixed_target_ms=<请求值>`；
  `init_target_ms` 与 `target_ms` 都显示解析后的固定值；连接期 `event=client.playout_fixed_target`
  记录 `source=ms` 与槽数。
- 旧 CLI 拼写 `--playback-fixed-target` 已硬切为未知选项；core 不再保留旧布尔四槽路径。

## 6. 播放 RT：pull 的硬动作

### 6.1 开播

- 首个被接受的包提供 `first_accepted`；消费者用它 `seed` 播放头。
- u64 路径：`ready = seeded && (started || BL ≥ initial_target_frames)`，其中
  `BL = H − P`，`H = media_frontier + F`（精确媒体前沿）。
- 未 ready：输出静音，状态 `Prebuffer`，`holding=true`；不推进播放头。
- 第一次 ready：只做一次“开播即目标深度”：
    - u64：若 `H > initial_target`，落点 `P = H − initial_target`（帧），同步推进 floor，
      `jump_to_media` 保留槽内偏移；记录 `start_skip_frames`/`start_lead_frames`。
    - u16：槽基 `jump_to(highest − initial_target_slots)`，行为冻结。
    - 之后 `started=true`，播放头只按实际消耗的槽/帧前进。

### 6.2 Recover 状态机

| 状态            | 含义                                   | 播放头动作                                |
|-----------------|----------------------------------------|-------------------------------------------|
| `Prebuffer`     | 未开播/重锚后重新攒初始预填充深度      | 输出静音，P 不动                          |
| `Content`       | 常规播放                               | P 按交付帧数前进                          |
| `Conceal`       | Content 子态：已知洞 `P < m` 且 H>P    | 先出洞，P 前进到 m                        |
| `Starved`       | 前沿无内容 `H ≤ P`，无 marker/OOW      | hold，P 完全不动                          |
| `SourceSilence` | marker 确认源静默                      | P 随 marker ratchet 单调前进（不是 hold） |
| `DropToTarget`  | 高水位/OOW/卡死/hold 超时/前向重锚     | 有内容时修剪到目标深度；Starved 若回退会暴露旧包则保持 P 并重新预缓冲 |
| `Resync`        | generation/SSRC 变化，等控制线程 reset | 只输出静音                                |

缺槽不阻塞 RT：每个 callback 继续填满请求帧数并前进时间轴；掩盖/静音是输出内容，不是停表。

### 6.3 缺槽的掩盖与归因

`load_next_slot()` 按 `expected = clock_.sequence()` 从 store 取槽：

- 命中且尺寸正确：PCM 直通；Opus 解码成 F 帧 PCM。解码在播放回调线程，解码器状态构造期预分配，不在 RT 分配。
- `Missing` 且 **源断档**（源静默标志，或播放头尚未越过恢复包的 `source_gap_until_seq_`；亚槽洞则用精确媒体
  `source_gap_until_media_`）：输出数字静音，`conceal_source_slots++`；不碰解码器 PLC。
- `Missing` 且 **网络侧缺失**（`concealment` 全局开关默认开；关 = 下面两路都不执行、缺口直接静音）：
    - Opus（有解码器）：`decode_plc` 外推一个 F 帧槽，直到连续掩盖达到
      `max_plc_slots = max(1, floor(max_plc_ms / ptime))`（默认 `max_plc_ms=50ms`；`≤0`
      表示关闭 Opus PLC）；超过后静音并继续计数。
    - PCM（无解码器）：`PcmConcealer` 用 **真实解码 PCM** 合成。40ms 历史环只提供上下文/能量（容量按 `ceil(40ms×rate/1000)`
      帧换算，48k=1920、96k=3840、 192k=7680；上限 768k，构造/会话采样率确定时分配、pull 零分配）， **重播模板是最近 10ms**（
      `ceil(10ms×rate/1000)` 帧，48k=480、96k=960；历史不足 10ms 时用全部真实历史）。一次掩盖从模板起点开始、只循环这
      10ms（20ms 缺口 = 最近 10ms 播两遍，不再从 40ms 前起播），绝不把掩盖输出写回历史（无 g^N 语料污染）。合成是"模板循环 +
      接缝 crossfade"，第一版不做 WSOLA/FFT/phase vocoder，也不做瞬态检测。增益是 **时间**的函数（按帧推进、不按槽）：
      `g(t)=gain0·2^(-0.5·t/10ms)`（0–40ms），随后 raised-cosine 从 0.25 降到 0 （40–50ms，`pcm_fill_ms` 更短时按 80% 处切分）；
      `t=cap` 严格为 0。`gain0` 来自真实音频通道平均均方的 EMA 与最近 10ms 均方之比，钳在 `[0.5,1]`：只衰减、不放大，静音门内保持
      1。立体声共用一个增益，但每个声道独立记录末样本做 splice（不 downmix）。
      `pcm_fill_ms` 是 **真实帧上限**：毫秒→帧统一 `std::llround`（44.1k/15ms = 661.5 → 662，不静默截断），cap 处包络严格
      0，0/非有限 = 关闭。
    - 以上计入 `conceal_loss_slots++`；PLC 失败/几何错误另计。PCM 与 Opus 两条路径互斥。
- 已知的亚槽洞 `P < m`：先按源/网络分类填洞；PCM 与槽级 Missing 用 **同一个**
  `PcmConcealer`、同一套按帧状态。带亚槽洞的真实包 **不能**在洞补完前推进历史或结束 episode（否则最近 10ms 模板会读到未来包）；该包的
  `push_real_slot_to_history` / episode 结束都推迟到 `P == m`。结算顺序是：结束洞的 episode → 把原始真实 PCM 推进历史 →
  对真实包开头用 **洞的实际末样本**做一次恢复 crossfade。因此洞后的槽级缺口从 `t=0` / 新 cap 重新开始，不继承洞的
  elapsed/gain；槽级 Fill 之后紧跟亚槽洞时也只有这一次恢复 crossfade（不会叠加 Fill 槽尾淡入）。Opus 走 `decode_plc`，defer
  顺序相同。洞触及的网格槽数计入对应 conceal 分账。
- 长洞跳转：若下一个可用包的精确起点 `m_next` 与 P 的差超过 PLC 上限（`max_plc_slots × F`），不逐槽掩盖，直接静音跳到
  `m_next − T`（深度 T），继续播放；这是输出侧跳跃，不是 drop/epoch。
  `max_plc_ms` 只保留给这条跳转几何/时间线；PCM 合成时长由 `pcm_fill_ms` 单独决定。
- 恢复：每个 PCM 掩盖槽结束后置 `continuity_pending_`，下一段真实音频用约 1.33ms 的按声道 crossfade 从掩盖末样本接回；亚槽洞的起点是该洞
  **实际输出的末样本**（PCM fill / 静音 0 / PLC 末样本），不是槽级 Fill 的尾样本；如果掩盖已经 cap 到 0，则自然从 0
  淡入。槽缝、掩盖起点/历史环回与恢复点都只改输出样本、不动时间轴；
  `--disable-splice` 关闭这些 crossfade（掩盖的时间包络仍生效）。
- **miss 与 conceal 的分账**：`missing_slots` 是播放窗口缺失槽总数（按槽计）；
  `conceal_source_slots` / `conceal_loss_slots` 分别是其中被判为源断档 / 网络侧且实际执行了
  掩盖（PLC/渲染）的槽数。一个槽可能只有一部分帧被掩盖（`pcm_fill_ms` 在槽中间截止），该槽仍按"触及 1 槽"计入
  fill/conceal，剩余帧按 `pull_silence_frames`/`silence_frames` 记账。连续整槽缺失超过上限后退化为静音，仍计入
  `missing_slots`，但不再计入 `conceal_*`
  （亚槽洞的静音兜底仍按触及槽计入 `conceal_loss`）。代表性实网的 271 = 147 + 124 是该次运行的实际闭合，不是跨运行的恒等式。掩盖不是恢复的样本。

### 6.4 解码、速率、格式的顺序

一个 callback 内的顺序是契约，不得重排：

```text
PacketStore::pull（payload 直达 current_slot）
  → decode（Opus）或 PCM 几何校验
  → 缺槽掩盖
  → 接缝淡化
  → 速率重采样（u64 ±300ppm；u16 ±1%）
  → PlaybackFormatStage（identity 或 mono→stereo）
  → 设备输出
```

速率在解码/掩盖之后、格式映射之前：Opus 会话的解码输出与会话 PCM 同几何，速率执行器在 PCM 域工作。`PlaybackFormatStage` 只支持
identity 与 mono→stereo；不做 SRC、位深转换或队列。WASAPI 共享模式可能由引擎做采样率转换（端点混音格式 ≠
会话格式时），这段延迟不由本路径记账，文档与诊断必须如实说明。

## 7. 软速率环（PI + 前馈 + 重采样）

`StorePlaybackStage` 每拍从 controller 拉取源帧，用 `RateActuator` 把水位误差变成播放速度倍率，交给 `StreamResampler`
执行。u64 生产路径的连续权限压到 **±300ppm**（≈0.5 音分），target 的网络运动交给离散 drop/conceal；u16 冻结路径仍是 ±1% 纯
P。它不修缺口/丢包，也不移动播放头。

### 7.1 控制律

- 输入：`lead_ms = lead_frames × 1000 / sample_rate`；目标 `target_ms = current_T_slots ×
  packet_ms`；`dt_ms` 由传入的 `now_ns` 实测（首拍/重置拍用标称 ptime，夹在 0.1..100ms）。
- `bl_ewma`：lead 的一阶低通，τ=75ms；首拍播种，避免启动瞬态。
- u64 路径（PI + FF，权限 ±300ppm）：
  ```text
  lim   = max_ratio_u64                   // 0.0003 = ±300ppm / ≈0.5 音分
  e     = bl_ewma_ms − target_ms
  Kp    = 1 / 5000ms
  I    += Ki × e × dt_ms                  // Ki = 1e-8，条件积分 anti-windup，|I| ≤ lim
  ratio = 1 + clamp(FF + Kp×e + I, ±lim)
  ```
  `FF` = `SourceClockTracker` 的 `drift_ppm × 1e-6`（已过 500ppm 合理性门和 20ppm/s 斜率限幅），外层再夹 ±1% 后交给
  actuator；`drift_valid=false` 或 tracker 无效时 FF=0。输出再做 ±300ppm 限幅与 1%/s 斜率限幅；target 阶跃经 PI
  的瞬态也被钳在听阈下。
- 状态门控：
    - `Normal`（Content/Conceal）：正常 PI；
    - `Freeze`（Starved/Prebuffer/SourceSilence，或 `no_content`）：冻结 EWMA/I，ratio 保持上一拍，不喂新
      lead/target，避免静默结束首拍反向修正；
    - `Reset`（DropToTarget/Resync）：I=0、ratio=1、EWMA 重播种为当前 lead（落点 BL≈T）。
- u16 冻结路径：纯 P，死区 3ms，`ratio = 1 + clamp((e ∓ deadband)/5000ms, ±1%)`，无积分、无 FF；`no_content` 时喂 `target` 作为
  neutral lead。逐位冻结，只由回归测试覆盖。

### 7.2 执行器与重采样

- `want = k × ratio` 的平滑积分（`accum_ += k × ratio`，取整后消费）；这避免用
  `frames_needed()` 的缓冲余量做输入（后者会带来约 0.9% 的消费抖动，比要修的时钟差还大）。
- `StreamResampler` 是 Catmull-Rom 三次插值的 **流式**分数重采样器，跨 pull 保持相位与历史； ±300ppm 内带内失真远低于可闻阈值（±1%
  旧实测约 −60dB）。支持全部 PCM 编码（F32/S16/S24/S32/U8，内部统一为 float 域，按会话编码推入/拉出）。
- scratch 在 configure 期按 `ceil(max_frames × (1 + max_ratio)) + 2` 帧预分配；RT 路径不扩容。需求超出 scratch
  属契约违例：退回直通并计 `scratch_overflows`，绝不扩容。
- 速率路径每拍交付恰好 k 帧（重采样器补齐）；直通路径 `frames_filled` 就是 controller 报告值。
- 饱和计数：`|ratio−1|` 顶到当前路径限幅（u64 ±300ppm / u16 ±1%）时累加，仅供诊断（“是否靠饱和硬撑”），不进 T。

## 8. 硬着陆

### 8.1 高水位

```text
high_water = bl_ewma_ms > T_ms + max(10ms, arrival_gap_p99_ms)
```

连续 **2 拍**成立 → DropToTarget。用速率环的 `bl_ewma`（τ=75ms）而不是 raw BL，滤掉采集突发与 T 阶跃的 PI 滞后；hold/ratchet
冻结 EWMA、Reset 重播种为 T，因此锁死/静默期不会误火。1 拍滞后由 2 拍判据覆盖。

### 8.2 DropToTarget

触发源（每个 drop 拍都写 `last_drop_reason`）：

| 触发源            | 条件                                              |
|-------------------|---------------------------------------------------|
| `HighWater`       | 上节判据连续 2 拍                                 |
| `StarvedOow`      | Starved 且连续越窗计数非 0                        |
| `StarvedStuck`    | Starved 且窗内 late 分数 > 50% 且 loss 掩盖在增长 |
| `HoldTimeout`     | Starved hold 预算耗尽（含 marker 丢失转 hold）    |
| `ForwardReanchor` | 前沿抽干且到达前沿不可达（见 §8.3）               |

落点：

```text
正常：P_target = clamp(H − T, first_available_media, H)
Starved：若 H−T < P_entry 且 [H−T, P_entry) 中有隐藏 Ready 包，则 P_target = P_entry 并重新预缓冲；否则保持既有目标
前向：P_target = A_frames − T，绕过 H clamp（见 §8.3）
```

- `H = content_head`（u64 = `media_frontier + F`；u16 = `(highest+1)×F`）。
- 可用内容 < T 时落到最早可用，并 `fast_start`：下一拍立即播，不重新 prefill。
- Drop 是 **真跳变**：`reanchor_to_media` 使 epoch++，播放头/floor 同步，清掩盖与淡入状态，计
  `drop_events`/`drop_frames`；解码器 PLC 连续计数清零。若 Starved 回退会暴露仍在 store 的旧 `Ready` 槽，则保持 P，`drop_frames` 为 0，并重新预缓冲。
- 高水位修剪在有内容时保持 `started`（不足 T 时 fast_start）；前向重锚重新 prefill。Starved 仅在回退区间含隐藏旧包时清 `started` 并重新 prefill，否则保留原有 Starved 目标轨迹。

### 8.3 前向重锚（窗口锁死逃生）

当 `H` 冻结（前沿没有新 Accepted 包）而到达前沿 A 已经跑远，播放头永远追不上，必须把落点从 “冻结的 H”切到“真实到达前沿”：

```text
A_frames = last_seen_extended × F          // 含被拒 OOW 包的到达前沿
forward  = frontier_empty
           && T_slots < capacity_slots
           && A_frames > H + (capacity_slots − T_slots) × F
P_target = forward ? A_frames − T_frames : H − T_frames
```

- 谓词用 **加法**写，避免 `A−H` 下溢；`frontier_empty` 已包含 u64 + started。
- 落点先 clamp 到 `first_available_media`（只上抬）； **前向分支不得执行 `P_target > H` 的 H clamp**，否则锁死时 `A−T > H`
  会被压回 H，前向重锚归零。
- 前向重锚后 `started=false`， **不 fast_start**：等新包到达、BL 达到当前动态 T 后按正常开播路径重新 prefill，避免落点深度
  0 连续 underrun。
- 这是“丢音频换恢复”的硬动作：epoch++、`drop_frames` 计实际跳跃、`forward_reanchors` 单独计数、
  `last_drop_reason=ForwardReanchor`。不变式：落点后窗上界
  `floor+capacity = A_slot+(capacity−T_slot) > A_slot`，A 及后续包必在窗内，H 必解冻。

### 8.4 源静默（SourceSilence ratchet）

- marker 到达 → 源静默标志；播放头前面的缺口按源断档分类为静音（不计 PLC），不喂网络统计。
- 当前沿抽干（`H ≤ P`）且源静默、tracker 可用时，进入 SourceSilence：播放头随 marker 的源媒体位置单调前进（ratchet），而不是
  hold。
- marker 外推：距最近 marker 超过一个 marker 周期（100ms）时，用名义采样率外推
  `s_est = marker_media + sample_rate × elapsed`；`P_target = s_est − T`，只允许前跳，不回拨； ratchet 是“P 声明前进”，不
  bump epoch（不是时间线断裂）。
- marker 丢失：超过 2 个 marker 周期（200ms）没有新 marker，转 Starved hold；hold 预算
  `hold_cap = min(capacity_ms − T_ms − packet_ms, 200ms)`，耗尽后 DropToTarget（HoldTimeout）；若回退目标会暴露隐藏旧包，则保持 P 并等待恢复流量达到 T 后重新预缓冲。
- 内容恢复时，Accepted 包把 `gap_until` 设为恢复包的真实 store 序号（以及精确媒体起点），播放头越过它才清；恢复包之前的缺口按源断档静音，之后的缺口按网络侧
  PLC/填充。
- 注意：marker 是“源时钟注解”，不是内容；marker 丢失时源跳变可能被误判为网络缺口，这是当前已知假设（见 §12）。

### 8.5 设备重启 / 渲染断流

每次 pull 用 `now_ns` 与上次 pull 的间隔判断流是否中断：

```text
threshold_ns = max(render_gap_threshold_ns, 3 × pull_interval_ewma_ms × 1e6)
render_gap_threshold_ns =
    max(2×callback_ms, output_buffering_ms + 2×callback_ms) × 1e6
```

- `render_gap_threshold_ns` 由控制线程按端点几何设定：`output_buffering_ms` 是当前压在设备缓冲里的帧数折算的毫秒（
  `AudioStreamInfo::output_buffering_frames`），不是“端点容量”常数；该值未上报（0）时按一个 callback 计。未设定阈值时退回策略
  `restart_gap_ms=100ms`。阈值取 “当前端点缓冲 + 2 个 callback”与“2 个 callback”的较大者，能抓住 70–85ms 的设备切换空档，而
  100ms 固定值会漏。
- 间隔超过阈值、且 `lead > T + 15ms` 时，把播放头重锚到 `seen − T`（`seen` 取
  `producer_highest` 与 `last_seen_extended` 的较大者），epoch++，计 `render_gap_events` 与
  `stream_restart_reanchor`。lead 不够大则不跳：设备切换留下的空档由正常缺槽掩盖吸收。
- 这种重锚 **不清 store**、不重置 seq/时间线，只改消费者 floor/播放头；下一拍照常 pull。

### 8.6 Resync

`SourceClockTracker` 的 generation 变化（SSRC 变化）会让 pull 置 `resync_pending` 并只输出静音。控制线程随后编排：

```text
PushGate Quiescing
  → recv strand drain 确认（Quiesced）
  → playback.stop()（join RT，切断消费者）
  → PlayoutController::service_resync()（reset → Prebuffer）
  → JitterEstimator::reset()
  → playback.restart()（同设备重建）
  → PushGate 还原 Running
```

超时（2s 未 Quiesced）会还原 gate、保留 pending，下一 tick 重试；不半活。生产会话内没有更换 SSRC 的触发器（重发起 = 新会话 = 新
runtime），该路径基本只由合成回归测试覆盖。

## 9. u64 生产路径与 u16 冻结路径

- **生产恒为 u64 精确媒体**：帧身份 = 以首帧为基准的 `(timestamp − base) / F`（media_frame 保留亚槽余数），不依赖 wire seq
  做帧身份。architecture.md 里“timestamp / F”中的 timestamp 指这个 **相对首帧的媒体时间**，不是 wire 上的随机初值。控制状态在
  u64 路径以帧为真相，速率环走 PI + 漂移前馈（±300ppm 连续权限），T_max 用 20ms headroom，前向重锚/卡死判定/源静默 ratchet
  都按精确媒体量工作。
- **u16 是冻结的旧数据通路**：槽状态、纯 P 速率、`cap−2` 上界、2 票涨/6 票跌、无帧控制态、无漂移地板通道、无
  reserve。它被逐位冻结，只由冻结回归测试覆盖；存在的唯一理由是防止重构意外改变旧路径。生产代码在首个 u64 包到达后由
  `has_u64_media()` 动态门控到 u64 分支；文档不得把 u16 行为写成当前产品行为。

## 10. 播放设备与格式

- 播放设备生命周期由 `PlaybackManager` 管理；`ClientRuntime` 只驱动 `pull_playback` 与控制线程事务。设备切换是
  break-before-make：stop 同步 join 回调线程，再按候选链 start； **不清空 PacketStore、不重置播放头/seq/时间线**，切换空档由
  §8.5 的渲染断流判定吸收（详见
  [devices_and_switching.md](devices_and_switching.md)）。
- 打开播放流时使用 **会话格式**，不做客户端 SRC。WASAPI 共享模式允许请求格式与端点混音格式不同（`IsFormatSupported` 返回
  S_FALSE 时由引擎重采样），日志会明确写出
  `event=client.device_mix device_sample_rate_hz=… session_sample_rate_hz=…`（引擎在重采样，那段转换延迟不在账本里）。
  AAudio 则要求实际 encoding/channels 与请求完全一致，sample_rate 允许系统 SRC；不匹配返回 `FormatUnsupported`。AAudio
  不查询端点格式，也不设置 buffer size （`frames_per_buffer` 只是容量上限）。
- `PlaybackFormatStage` 只处理 identity 与 mono→stereo；其它几何映射在 configure 期失败。当前生产装配按会话格式打开流，stage
  实际是 identity；mono→stereo 是已实现的映射能力，不是当前默认播放路径会走到的分支。
- 设备切换后的 callback 帧数/引擎周期可能变化：`sync_geometric_floor()` 会用实际 callback
  帧数重算几何地板（以及渲染断流阈值），只改设定值下限，不动播放头与已缓冲数据。

## 11. 生命周期与 teardown

停止顺序（与 [architecture.md](architecture.md) 一致）：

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

- 先停 keepalive 必须在锁外，避免 ping 线程、gate、lifecycle 锁三方死锁。
- 先停 playback 是为了让 teardown 不与音频回调交叠；`AudioPlayback::stop()` 返回后旧回调不再被调用。
- 晚到通知（设备事件、ping 回调、resync drain）经 `CallbackGate`/`PushGate` 的 shared 状态丢弃；UDP 三个 tap 先由
  `ReceiveLifetimeGate` 永久拦截，stop 在控制线程排空已过门 tap，返回后不再更新 controller/tracker/estimator。
- `stop()` 幂等；runtime 是一次性对象，`Stopped` 后不支持再次 `start()`。

## 12. 已知限制

以下都是当前实现与理想状态之间的真实差距；不要写成“已解决”。

1. **容量是连接时定死的**：默认 110ms 的固定槽环，不自动扩容。修正后的 desired 在 100ms 级抖动下可能超过窗口容量，需要弹性容量；未实现，不能声称可用。
2. **掩盖有硬上限**：PCM 时间域渲染最多 `pcm_fill_ms=50ms`（真实帧精确截止）， Opus PLC 最多 `max_plc_ms=50ms`
   ，之后直接静音。掩盖不是数据恢复；miss 仍按槽累计，
   `conceal_source` 与 `conceal_loss` 分开归属。
3. **PCM 掩盖第一版是时间域合成**：重复最近 10ms 真实历史（40ms 历史只做上下文/ 能量）+ 时间包络，没有 WSOLA/FFT/phase
   vocoder，也没有瞬态检测。持续和弦/稳定音色的调制与电平已按 P0 指标验收；鼓点/瞬态的重复与涂抹仍是 P2 的残余，不能声称
   "掩盖后听不出丢包"。
3. **网络侧估计上尾**：代表性实网中网络侧占产品 miss 约 46%（late=90，span_max 51.1ms），是 target
   的估计上尾/跨度覆盖不足，不是靠播放端再掩盖能消掉的。该残余未关闭。
4. **采集侧断档**：约占 54%，服务端没有发出样本，客户端只能静音/PLC；播放端无法修复。
5. **marker 可靠性假设**：marker 周期 100ms；marker 丢失超过 200ms 转 Starved hold，源跳变可能被误判为网络丢失。没有冗余
   marker 通道。
6. **到达时间戳含用户态底噪**：生产口在 transport strand 上取 `steady_clock::now()`，包含 strand 排队与 IOCP 完成 dequeue
   的延迟；实测 p99 约 16–22µs，远低于 0.5ms 门限，因此不修代码，只在仿真 harness 里参数化建模。
7. **resync 编排在生产没有触发器**：会话内既不变格式也不变 SSRC；真实重发起 = 新会话 = 新 runtime。`PushGate`/resync
   路径由合成回归测试覆盖，生产代码保留但基本不执行。
8. **u16 冻结**：只用于冻结回归，不是产品行为；生产恒走 u64 精确媒体路径。
9. **设备引擎 SRC 不在账本里**：WASAPI 端点混音格式与会话格式不同时由系统重采样，那段延迟本路径看不到；输出侧 headline
   的瓶颈在端点与 callback，不在 T。
10. **Android 只有播放**：AAudio 采集未实现；设备跟随由推送驱动，轮询在 Android 上是 no-op
    （详见 [devices_and_switching.md](devices_and_switching.md)）。
11. **生产 codec 不做丢包恢复**：Opus PLC 只是掩盖；没有 FEC/NACK/RTX。PCM 缺槽是 “最近 10ms 真实模板重复 + 时间包络”，不是恢复原始样本。

## 13. 源码入口

| 职责                                                              | 入口                                                                                                                                    |
|-------------------------------------------------------------------|-----------------------------------------------------------------------------------------------------------------------------------------|
| UDP 收包、endpoint/SSRC 门、marker 分流、重组、arrival/marker tap | `aqua_core/src/net/udp/udp_client.cpp`                                                                                                  |
| 分片重组与帧身份                                                  | `aqua_core/include/aqua/net/udp/frame_assembler.h`、`aqua_core/src/net/udp/frame_assembler.cpp`                                         |
| wire 帧/PT/头长度                                                 | `aqua_core/include/aqua/net/udp/network_frame.h`、`aqua_core/src/net/udp/network_frame.cpp`                                             |
| PacketStore                                                       | `aqua_core/include/aqua/audio/playback/playout/packet_store.h`、`aqua_core/src/audio/playback/playout/packet_store.cpp`                 |
| 网络估计与六分类/延迟承诺                                         | `aqua_core/include/aqua/audio/playback/playout/jitter_estimator.h`、`aqua_core/src/audio/playback/playout/jitter_estimator.cpp`         |
| 源时钟/漂移/generation                                            | `aqua_core/include/aqua/audio/playback/playout/source_clock_tracker.h`、`aqua_core/src/audio/playback/playout/source_clock_tracker.cpp` |
| 播放策略常量/公式                                                 | `aqua_core/include/aqua/audio/playback/playout/playout_policy.h`                                                                        |
| 播放头与 `pull` 门面                                              | `aqua_core/include/aqua/audio/playback/playout/playout_controller.h`、`aqua_core/src/audio/playback/playout/playout_controller.cpp`     |
| target 播种/评估/reserve/floor                                    | `aqua_core/src/audio/playback/playout/playout_target.cpp`                                                                               |
| Recover/reanchor/resync                                           | `aqua_core/src/audio/playback/playout/playout_recovery.cpp`                                                                             |
| PCM/Opus conceal、sample DSP 与 splice                            | `aqua_core/src/audio/playback/playout/playout_conceal.cpp`、`aqua_core/src/audio/playback/playout/pcm_concealer.h`                      |
| lead 直方图读取与百分位                                           | `aqua_core/src/audio/playback/playout/playout_diagnostics.cpp`                                                                          |
| 播放头精确媒体坐标                                                | `aqua_core/include/aqua/audio/playback/playout/playout_clock.h`                                                                         |
| 速率执行器（u64 ±300ppm，PI + 漂移前馈；u16 ±1% 纯 P）            | `aqua_core/include/aqua/audio/playback/playout/rate_actuator.h`、`aqua_core/src/audio/playback/playout/rate_actuator.cpp`               |
| 流式分数重采样                                                    | `aqua_core/include/aqua/audio/playback/playout/stream_resampler.h`、`aqua_core/src/audio/playback/playout/stream_resampler.cpp`         |
| store 播放分支 + 速率路径                                         | `aqua_core/include/aqua/audio/playback/playout/playout_store_stage.h`、`aqua_core/src/audio/playback/playout/playout_store_stage.cpp`   |
| 会话→端点格式映射                                                 | `aqua_core/include/aqua/audio/playback/playback_format_stage.h`                                                                         |
| Client 总装、启动/停止                                            | `aqua_core/src/runtime/client_runtime.cpp`、`aqua_core/include/aqua/runtime/client_runtime.h`                                           |
| Client 播放装配与 arrival/marker tap                              | `aqua_core/src/runtime/client_runtime_setup.cpp`                                                                                        |
| Client RT pull、格式映射与年龄统计                                | `aqua_core/src/runtime/client_runtime_pull.cpp`                                                                                         |
| Client 恢复、resync、设备事务与控制终态                           | `aqua_core/src/runtime/client_runtime_control.cpp`                                                                                      |
| Client 诊断快照                                                   | `aqua_core/src/runtime/client_runtime_diagnostics.cpp`                                                                                  |
| Client 配置校验与 target 解析                                     | `aqua_core/src/runtime/client_runtime_config.cpp`、`aqua_core/include/aqua/runtime/client_runtime_config.h`                             |
| 播放设备管理/切换                                                 | `aqua_core/src/audio/playback/playback_manager.cpp`                                                                                     |
| 缓冲/评估/漂移常量                                                | `../aqua_core/include/aqua/config/playout_config.h`                                                                                     |
