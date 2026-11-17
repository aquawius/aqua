# Diagnostics

CLI `server` / `client` 每秒打印一行诊断（`--log-level debug`/`trace` 才输出），
形状如下（实际是一行，这里折行以便阅读）：

```text
Server diag: state{...} audio{...} capture{...} pktz{...} queue{...} dsp{...} net{...} sess{...}
Client diag: state{...} net{...} po{...} pb{...} stream{...}
```

每个诊断量按**模块**聚合成紧凑块，外层由 `SnapshotLine` 包成 `module{...}`。
块内是 `k=v` 空格分隔的键值对；块名与渲染方法见 第8节，各字段速查见 第7节。
读行时的直觉顺序：**state**（整体活着吗）→ **net**（链路通不通、有没有丢/错）→
**po**（播放窗口：lead/目标/重锚/缺失/掩盖，音质第一现场）→
**pb** / **stream**（播放侧是否真的在出声、有没有 xrun）。
"目标为什么是这个值"在快照的 `playout_decision` 组里（见 4.1），CLI 行不重复渲染。

> 这一行只在 **log level = debug / trace** 时打印。生产/Release 现场若只看
> info 及以上，看不到它——但 Android 侧的 JNI 诊断（读同一份快照）始终可用。

## 1. 两类指标

### Source

返回一个字符串快照，例如：

```text
state{running}
net{rx=..., tx=...}
po{lead=..., tgt=...}
```

### Counter

Counter 会在每次 snapshot 时计算：

```text
total=累计值
delta=距离上次快照的增量
rate=/s
```

rate 使用真实的 steady_clock elapsed，不假设 timer 绝对精确。

边界约定：

- **首拍**没有基线，显示 `T/0/0.0`（delta、rate 记为 0）。
- 计数器**回退**（当前 total 小于上次，极少见）时 `D` 记 0，避免出现负速率。
- `R` 用真实 `steady_clock` 间隔计算，不假定定时器精确为 1.000s。

纯**仪表**（gauge）字段（水位、队列深度、延迟毫秒、枚举名等）直接显示值，
没有 `/`。部分仪表带单位或精度后缀，例如 `hb_age=232ms`、`tgt=4(14.6ms)`、
`uratio=0.000045`、`fduty=0.000000`。

CLI 侧这套 `T/D/R` 由 `RateCounter`（见 第8节）维护；`SnapshotLine::log_debug()` 只负责把各块拼成一行。 **Android 侧等价逻辑在 Kotlin 层**（`AquaRates.kt` 的
`RateSampler`）： 诊断快照本身仍是"无时间状态的聚合快照"（契约不变、槽位不变），App 对相邻两次采样做差分、除以真实 elapsed 得到
/s， 主页卡片把它作为累计值下方的一行展示——累计值看不出"此刻是否在恶化"，速率才看得出来。两处只在 **拿到新诊断**时采样
（Android 侧诊断刷新约 1s 一次），计数器回退（重连后从 0 重计）时该拍跳过，避免算出负速率。

### 1.1 命名约定（fmt=2 起强制）

读完下面这张表就不会再把三件事搞混——**这三处曾经真的被读错过**：

| 名字 | 含义 | 单位 | 陷阱 |
|---|---|---|---|
| `jb.play_age` | **到达 → 开播**（抖动缓冲的等待） | ms | 与 `hb_age` 同名不同义（已改名） |
| `jb.arr2spk` | **到达 → 出声** = `play_age` + 端点缓冲 | ms | 名字里**不含网络段**，不是"端到端" |
| `net.hb_age` | 上次心跳 **ACK** 的年龄 | ms | 与音频延迟无关 |
| `dsp.enq_delay` | 块首样本采集 → 入队 | ms | loopback 上 `qpc_position` 是"刚被渲染"，恒 ≈0；WASAPI 麦克风 QPC 标记源 packet 首样本，块时长不会自动叠加到 timestamp age；实测 mean≈0.05ms、p99≈0.5ms |
| `dsp.swait` | **入队 → dispatcher 取帧/开始处理** | ms | 在 codec encode 和 socket send 之前；只表示 handoff 队列与 pacing 等待，不是 capture→send 总延迟 |
| `capture.resume_gap_fr` | quiescence 恢复时按墙钟折算的缺口 | 帧 | 曾经也叫 `gap`，与序列缺口撞名 |

其它约定：

- `.rate()` 打印 **`累计/窗口内增量/每秒速率`** 三段。第三段才是速率，第一段是总计。
  把 `und_ev`、`skip`、`pf` 这类字段当"瞬时值"读会得到完全错误的结论。
- 后缀 `_ev` = 事件计数，`_fr` = 帧数，`_ms` = 毫秒，`_latch` = **历史最大值**（不回零）。
- `fmt=2`：诊断字段格式版本，见下表。

### 1.2 改名表（fmt 1 → 2）

| 旧名 | 新名 | 原因 |
|---|---|---|
| `jb.age` | `jb.play_age` | 与 `net.age` 同名，读错过两次 |
| `jb.age_p99` / `jb.age_max` | `jb.play_age_p99` / `jb.play_age_max` | 同上 |
| `jb.e2e` | `jb.arr2spk` | 它不含网络段，`e2e` 会让人以为是采集→出声 |
| `jb.rate` | `jb.ratio` | 与采样率 `stream.rate` 撞名 |
| `jb.drift` | `jb.lead_slope` | 与"时钟漂移"无关，是水位趋势斜率 |
| `jb.max_und` | `jb.max_und_latch` | 它是历史最大值，不是当前值 |
| `net.age` | `net.hb_age` | 是心跳 ACK 年龄，与音频无关 |
| `net.gap` | `net.gap_ev` | 与 capture 的 `gap` 撞名（后者已改为 `resume_gap_fr`） |
| `dsp.bage` | `dsp.enq_delay` | 原名暗示"采集年龄"，实际只到入队 |
| `capture.pq/pe/pr/gb` | `capture.poll/empty/ready/getbuf` | 缩写无法自解释 |
| `capture.disc` / `packetizer.disc` | `capture.disc_ev` / `packetizer.drop` | 同名不同义 |

### 1.3 读"年龄"之前先看 `anchored`

`po{anchored=false}` 表示播放头**还没锚定**（pre-roll / 未达到 startup 水位）。此时
`play_age` 与 `arr2spk` **恒为 0**——那是"还没有数据"，不是"0ms 延迟"。
实测启动阶段首个有效样本的 `play_age` 可达 ~900ms（设备打开 + pre-roll 期间积压的音频），
所以任何平均值都必须跳过启动窗口；脚本 `e2e_latency.ps1` 默认 `-SkipStartupSec 5`。
## 2. Debug gating

`SnapshotLine::log_debug()` 先判断 Debug 是否启用；未启用时连 source 都不调用。这一点很重要：诊断 getter 本身可能跨多个
atomic 读取，如果用户不看 debug 日志就不应该为它付成本。

RT 路径的调试日志开关 `AQUA_SERVER_RT_DEBUG_LOG` / `AQUA_CLIENT_RT_DEBUG_LOG`（默认关；Debug 构建预设显式开启、
Release 预设关闭）一旦开启会在 server 音频实时链（采集/packetizer/dispatcher）与 client `pull()/decide()`、
播放回调中同步调用 spdlog， **破坏严格 RT 契约**，仅用于短时间问题复现。

决策层的调试日志开关 `AQUA_CLIENT_JB_TARGET_CONTROL_DEBUG_LOG`（同样默认关、debug 预设开）覆盖 estimator /
controller / push strand 的判定日志。它运行在非实时线程上，不影响音频实时性，但会给每包处理路径加上带锁的
格式化，同样只用于短时间排查。三个宏的边界、点位全表与"看到某行日志该去哪查"的排查表见 `modules/observability.md`。

## 3. CLI 诊断节奏

CLI main 使用 1s diagnostics timer。额外有 500ms control poll：检测 runtime 是否进入 `Degraded`，若是则主动 stop +
`io_context.stop()`。

## 4. Client 关键指标

包括：

- UDP rx/tx packets/bytes/error/drop
- Heartbeat ack count/miss/age
- malformed / wrong-session / unexpected-sender
- 播放窗口（`po`）：容量/槽时长、lead 与 target、重锚次数与原因、缺失/迟到/窗外
- 拉取：`pull` / `pf` / `sil`（次数 / 帧 / 静音帧）
- 掩盖：`plc` / `fill` / `plc_fail` / `dec_fail` 与 `uratio` / `fduty`
- 接收序列缺口（`gap_ev` / `gap_fr`：对端丢包或重排的规模）
- 观测层（`JitterEstimator`）：`jit` / `base` / `tr` / `trlvl` / `reord` / `dup` / `late`
- playout age：`play_age` / `play_age_p99` / `arr2spk`（到达→开播 / 到达→出声）
- lead 趋势：`lead_slope` / `span` / `slope_n`
- playback callback pull 统计（`pb`）

### 4.0 lead 趋势（`lead_trend` 组，S3）

瞬时 `lead_ms` 每拍都在抖，单看它分不清"正常抖动"和"水位在单向漂移"。这一组给的是**趋势**：

| 字段 | 含义 | 怎么读 |
|---|---|---|
| `lead_trend.slope_ms_per_min` | 最近 180s 内 `lead_ms` 对时间的最小二乘斜率 | 正 = 水位在长（延迟在涨）；负 = 在缩（迟早欠载）。局域网零丢包时若有稳定斜率，就是两端**时钟漂移** |
| `lead_trend.min_ms` / `max_ms` | 同一窗口内的极值 | 极差大而斜率≈0 = 水位在来回"喘"，通常来自槽级 FILL/DROP 修正（S5 的执行器要解决的事） |
| `lead_trend.residual_std_ms` | 去掉线性趋势后的标准差 | 把"漂移"与"抖动"分开的量；漂移大而残差小 = 单向；残差大而斜率小 = 来回 |
| `lead_trend.samples` / `window_seconds` | 实际参与统计的样本数与窗口长度 | 样本 < 2 说明刚启动/刚 reset，此时斜率无意义 |

采样节奏：诊断 tick 上每 ≥500ms 一个点，窗口 180s，环容量 512；`setup_playback` 时 reset；**预滚期（play_sequence==0）不采样**——那段时间 lead 从 0 爬到 target，算进斜率会让每次连接的 drift 都是几十 ms/min。
它只观测、不参与任何控制决策 —— 控制律仍然只看瞬时量。

判读入口：

- **零丢包 + 斜率恒定** → 时钟漂移（该换连续速率执行器，S5）；
- **斜率≈0 + 残差大** → 槽级修正的呼吸（同上）；
- **斜率负 + `underrun_events` 同步增长** → 网络丢包或源暂停（S6 之后源暂停不再计 underrun，就能彻底分开）。
### 4.1 决策输入（`playout_decision`）

`po` 给的是结果；`playout_decision` 回答"target 为什么是这个值"（C API / GUI 读快照字段，
CLI 行不单独渲染）：

| 字段 | 含义 |
|---|---|
| `adaptive` | 是否跟随实测抖动（`--jb-fixed-target` 时为 false，target 固定 4 槽） |
| `geometric_floor_slots` | 一次设备回调 + 一个 10ms 采集块折合的槽数，target 的无条件下限 |
| `tail_p99_ms` / `tail_samples` | 尾部到达偏差的 P99；`<0` = 窗口未满（冷启动门，抖动项按 0 计） |
| `stall_events` / `stall_peak_ms` / `last_stall_gap_ms` / `arrival_interval_ms` | 断流侧：门剔除次数、近期最坏间隙、最近到达间隔 |

判读入口：

- `po.tgt` 贴到容量 2/3 附近 → 抖动/断流信号把 target 顶住了，先看 `stall_peak_ms` 与
  `tail_p99_ms` 谁在贡献；
- `tail_p99_ms < 0` → 窗口未满，target 贴几何地板是预期行为；
- `po.ratio` 长期偏离 1.0 → 两端时钟漂移由速率执行器吸收；持续顶到 ±1% 说明漂移超出执行器范围。

Android/C API 的旧 `jitter_control` 组仍按旧字段名映射（值来自本组或 0），属于 GUI/Android
收敛时的遗留，CLI 行不出现。

### 4.2 播放设备切换的提示判据（Android）

"设备真的换了吗"要看 **事务序号**而不是结果枚举：

- `switch_seq`：每笔切换事务（成功 / 回滚 / 兜底 / 链耗尽）递增一次，是 UI 提示的 **主判据**。outcome + error
  只能表达"最近一次结果"，两笔不同的事务完全可能 给出相同的值——典型的"手动 pin 蓝牙"与"蓝牙断开后自动回落扬声器"都是
  `Switched + None`，只看枚举会把后一笔整个吞掉（V0.2.2 起"回落了但不提示"
  的成因）；
- `requested_device_id` / `stream_device_id` 查询对里的 **实际输出设备**变化作为 **辅助判据**：覆盖"core 没发起事务、Android
  自己把流重路由了"的情况。部分平台 （AAudio `getDeviceId` 返回 UNSPECIFIED）回读为空，因此不能当唯一判据。

同一拍只提示一次（事务序号优先）；显式切换（`setPlaybackDevice`）路径会预置序号 锁存，避免同一件事弹两次横幅。core
侧不维护"提示过没有"这类 UI 状态。

## 5. Server 关键指标

包括：

- capture events / packet queries / packets ready / GetBuffer
- capture silent / quiescent（源没有真实数据；不含任何合成输出）
- packetizer input blocks/bytes/frames/un-aligned
- handoff queue accept/consume/drop
- dispatcher wakeups / encode / broadcast / no-clients / failures
- UDP rx/tx/drop/errors
- Heartbeat established/refreshed/rejected
- Session created/connected/refreshed/removed/expired
- **capture_switch**：state / route / active_device_id / requested_device_id / last_outcome / last_switch_error

`capture_switch` 是管理级状态，与流级的 `capture.state`（active/silent/quiescent）正交：前者讲设备切换事务，后者讲采集时间轴。
排障设备问题时以前者为准，见 `operations_and_troubleshooting.md` 第6节。

## 5.5 延迟账本（led）

账本回答一个问题：**各段加起来，是不是等于我们独立测到的总延迟？** 延迟预算最常见的
失败不是"某一段变慢"，而是"有一段没人记账"——数字都正常，加起来却对不上。

```text
led{dec*=0.87 store=16.3 ep=4.2 sum=21.4 tot=21.6 un=+0.2}
```

| 记号 | 含义 |
|---|---|
| `name=1.23` | 参与求和的段 |
| `name*=1.23` | **参考值**：显示但不求和（它包在别的段内部，例如解码发生在 store 等待里） |
| `name*=—` | **未埋点/不适用**：不是 0，渲染成 `—` 且不计入求和 |
| `sum` | 各段之和（只含参与求和的段） |
| `tot` | 独立测量的总延迟；客户端是到达→出声，服务端没有独立测量时 tot = sum |
| `un` | 未归因 = tot − sum，**应接近 0**；持续偏大说明有环节没埋点 |

客户端账本（互不重叠）：`store`（存店等待）+ `ep`（端点缓冲）= `tot`；`dec` 是
`store` 内部的参考值。服务端账本：`blk`（采集块→入队）+ `wait`（入队→出队，队列模式）
或 `lag`（环里积压的音频时长，环模式）+ `enc`（编码）+ `send`（发包）。

**为什么区分 `—` 和 `0`**：块龄在部分后端拿不到时间戳（本机 WASAPI 的
`qpc_position=0`），此时它是"不知道"；渲染成 `0.00` 会让 `un` 假性变小，账本失去意义。

## 5.6 模块化诊断：跨 Android 边界的契约

诊断字段原本只有一条扁平数组（`aqua_client_diagnostics_t`）跨 JNI，Kotlin 按**绝对下标**
解码。加一个字段会移动其后所有下标；C 头 / JNI 写入序 / Kotlin 解码三处不同步时，表现
是"整块静默丢弃"或"读到错位数据"。

**新约定**（每个模块一份，互不影响）：

1. 结构体第一个字段是 `field_count`，等于 `AQUA_<MODULE>_FIELD_COUNT`；
2. JNI 返回 `LongArray(field_count)`：`[0] = field_count`，其后按声明顺序；
3. Kotlin 用 `[0]` 校验，字段数不足时按已读部分截断（新 core + 旧 UI 不崩）；
4. 加字段只改本组四处：C 头、capi 搬运、JNI 写入、Kotlin 本组解码。

时间量跨 JNI 用**微秒**（整毫秒会把 0.87 ms 截成 0，账本里最关键的零头就没了）。

**七个模块，各自独立**（C getter / JNI 数组 / Kotlin 解码器）：

| 模块 | C 结构体 | JNI | Kotlin | 字段数 |
|---|---|---|---:|
| 状态 | `aqua_client_state_t` | `nativeGetStateDiag` | `AquaStateDiag` | 8 |
| 输出流几何 | `aqua_client_stream_diag_t` | `nativeGetStreamDiag` | `AquaStreamDiag` | 26 |
| 网络 | `aqua_client_net_diag_t` | `nativeGetNetDiag` | `AquaNetDiag` | 32 |
| 抖动缓冲 | `aqua_client_jb_diag_t` | `nativeGetJbDiag` | `AquaJbDiag` | 45 |
| 决策层 | `aqua_client_jc_diag_t` | `nativeGetJcDiag` | `AquaJcDiag` | 26 |
| 播放执行 | `aqua_client_playback_diag_t` | `nativeGetPlaybackDiag` | `AquaPlaybackDiag` | 14 |
| 延迟账本 | `aqua_client_ledger_t` | `nativeGetLedger` | `AquaLedger` | 7 |

**加一个字段的完整步骤**（只影响本组）：

1. C++ 快照里加成员（`client_diagnostics_snapshot.h`，加到对应子结构末尾）；
2. 本组 C 结构体加字段（`aqua_capi.h`），`AQUA_<MODULE>_FIELD_COUNT` +1；
3. 本组 capi 搬运加一行（`aqua_capi.cpp`）；
4. 本组 JNI 数组加一项（`aqua_jni.cpp`），并改该函数的 `static_assert(COUNT == N)`；
5. Kotlin 解码器加一个访问器（索引 = 在组内的序号 + 1），`EXPECTED_FIELD_COUNT` +1。

**为什么下标不会错**：每组数组的 `[0]` 是自身长度，Kotlin 只在本组内按下标读；别的模块
加字段不会移动这里的任何下标。C side 的 `static_assert` 与 Kotlin 常量两处锁住组内计数。

**单位**：毫秒/槽 → 微秒或千分之一；比值（water/ratio/duty）→ ×1e6；`ns` 与计数原样。
跨 JNI 一律 `jlong`，负数原样保留（例如 `tail_p99_ms < 0` 表示窗口未满）。

**迁移期并存**：旧的扁平数组 `aqua_client_diagnostics_t` + `AquaDiagnostics` 仍在（
Kotlin UI 还读它，且它承载尚未归组的少量 tail 字段）。两套契约由 C API 测试逐值比对，
不允许各说各话；等 UI 切到七个分组后即可删除。

## 6. 快照口径

`ServerDiagnosticsSnapshot` / `ClientDiagnosticsSnapshot` 是一次性聚合：各字段为独立的原子近似读，跨字段不保证同一时刻一致，
仅供监控与显示， **不用于控制决策**。

两处容易误读的口径：

- `dispatcher.dropped_frames` 转发的是 `AudioFrameQueue` 的丢弃数，dispatcher 自身没有丢弃计数器；
- session 的 `removed` 已包含 `expired` 与 `removed_by_clear`，三者不能相加求总数。
- 诊断字段数是 **三方契约**：JNI 写入序列（`aqua_jni.cpp` 的 `constexpr build_diagnostics()`）+ C 头
  `AQUA_DIAGNOSTICS_FIELD_COUNT` + Kotlin `AquaDiagnostics.fromArray` 必须同步。前两者由 `static_assert`
  在编译期锁定（加字段忘改常量 = 编译失败）；Kotlin 侧 size 不符会让 `fromArray` 返回 null（UI 停在
  "正在收集数据…"）。JNI 侧是"填满 C++ 数组后一次 `SetLongArrayRegion` 提交"，不是逐字段写数组。
- 音频错误通道（`last_audio_error` / `audio_error_epoch`） **不在快照内**：两者打包进同一个 64 位原子 （低 8 位 =
  错误值，高位 = epoch），一次 CAS 发布，读方不会看到"新错误 + 旧 epoch"。
- 渲染层（`SnapshotView` / `FieldBlock`，见 第8节）只服务于 CLI 日志，不影响 C API 契约：
  Android 侧按自己的逻辑从累计计数器算速率（`AquaRates.kt` 的 `RateSampler`）：
  诊断快照本身仍是"无时间状态的聚合快照"（契约不变、槽位不变），App 对相邻两次采样做差分、除以真实 elapsed 得到
  /s，主页卡片把它作为累计值下方的一行展示——累计值看不出"此刻是否在恶化"，速率才看得出来。两处只在 **拿到新诊断**时采样
  （Android 侧诊断刷新约 1s 一次），计数器回退（重连后从 0 重计）时该拍跳过，避免算出负速率。

## 7. 渲染字段速查（CLI 行）

块内键名走「短而稳定」路线。`T/D/R` 表示该字段是 第1节 的速率三段式；未标注的即仪表值。
列可能随版本增减（以 `SnapshotView::render_*` 实现为准），这里只解释含义。

### Server

**state**：`state` 运行状态，`sess` 活跃 session 数，`udp` 数据面端口。

**audio**（采集链路总体）：`capture` 采集是否运行，`err` 最近音频错误，
`fmt` 音频格式（`2ch/48k/enc3`，Hz 整除 1000 简写为 k），`F` 每包帧数，
`src` 采集源（0=input，1=loopback），`cstate` 采集状态，`sw` 切换状态，
`route` 路由模式，`dev` 指定设备 ID（仅 route=preferred 且指定时出现），
`ls` 最近切换结果/耗时，`cf`/`cb` 累计采集帧/字节，
`pkt` 每包帧数 last/min/max，`qst` 当前/最大 quiescent 毫秒。

**capture**（采集回调层）：`ev` 音频事件，`poll` packet 查询，`empty` 空 packet，
`ready` 就绪 packet，`getbuf` 取缓冲成功，`cbk` 回调次数，`scb` 静音回调，
`qe` 进入 quiescent 次数，`q_ms` 累计 quiescent 毫秒，
`cf` 采集帧，`cby` 采集字节，`epbuf` 端点缓冲帧数（采集侧延迟的硬地板，
WASAPI 实测 1056 帧 @48k ≈ 22ms），`stale` 错误事件归属丢弃数（非零说明
provenance 过滤真的拦下了东西），`stale_st` 同样口径的状态事件丢弃数，
`disc_ev` **引擎断流事件数**
（`AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY`：引擎重建渲染流、**切歌的典型场景**、
xrun 的潜在来源；成簇触发，单行日志数不出次数）。
`resume_gap_fr` 最近一次恢复时的时间线欠账（采样帧）：源停顿后媒体时间戳前进了多少，
由 `CaptureTimeline` 按块级 QPC 计算。backend 不再合成样本，因此没有
`ssb/gsf/deficit/srun` 一类字段——服务端不制造音频。
WASAPI clock probe 字段：`capgen` 是采集流 generation（restart 后变化），`posepoch`
在 `DATA_DISCONTINUITY`、`TIMESTAMP_ERROR` 或 QPC 缺失后递增；`posok` 表示当前 epoch 有有效样本，
`posdev`/`posqpc_ns`/`posfr`/`possteady_ns` 分别是同一 epoch 的首末 device position、QPC ns、
累计 captured-frame 游标和 steady-clock ns。position/QPC 的 0 值不代表无数据，必须看 `posok`。
只在 `posok=true` 且两次快照的 `capgen`、`posepoch` 相同时比较端点；`Δposfr` 应与 `Δposdev`
一致，`Δposdev / Δposqpc_ns` 给设备时钟速率，`Δposfr / Δpossteady_ns` 给采集帧率。
`pos_invalid` 统计 timestamp-error flag 或 QPC 缺失（QPC=0）的样本，`disc_ev` 保留 WASAPI discontinuity 计数；不要跨 generation
或 epoch 计算速率。`cf` 仍是本次流的累计帧数，便于在长时间快照日志间核对总帧数增长。
这些值由独立原子读取，单行不是跨字段事务快照；相邻包更新可能造成最多一个采集块量级的边界偏差。

**pktz**（打包器）：`blk` 输入块，`by` 输入字节，`frm` 发出帧，
`unal` 对齐错误拒绝，`drop` 待丢弃。
注意 `blk`/`by` 在对齐校验**之前**计入，**含随后被 `unal` 拒绝的块**；
所以 `by` 与 `frm × slot_bytes` 的差值里混着被拒块的字节，
不能拿它推算丢失量（完整对账口径见 `modules/packetizer.md`）。

**queue**（采集→网络缓冲）：`depth` 当前深度（槽），`hwm` **终身**峰值（自进程
启动单调，不重置），`hwm_r` **最近一个 reap 周期（200ms）内**的峰值，
`backlog_ms` 积压的**时间**维度（depth × 包周期，槽数本身不告诉你延迟），
`acc`/`con`/`drop` 接受/消费/丢弃。
`hwm` 与 `hwm_r` 要一起看：终身峰值在长跑 server 上是"历史"（启动瞬间的突发会
把它钉在那里，此后不再变化），`hwm_r` 才是"最近最深到几"。

**dsp**（网络分发器）：`enc` 编码帧，`bc` 广播帧，`nocl` 无客户端帧，
`ef` 编码失败，`df` 分发失败，`drop` 丢弃（**口径 = handoff 队列满丢**，
与 `queue.drop` 同一个数字的别名；dispatcher 自己没有独立的网络队列丢包计数），
`pub` 发布，`wake` worker 唤醒。
pacing / 追赶组：`paced` pacing 模式发出的包数，`catchup` 追赶模式中发送的包数
（不是 episode 数；`catchup_on` 是采样瞬间是否正在追赶，短 episode 可能被快照漏过），
`period_ns` 有效包周期（ns，0 = pacing 关闭），`cu_depth`/`cu_low` 是按当前 packet interval
换算后的**实际运行槽阈值**，`cu_speed` 是追赶倍速。`cu_max` 是历史字段名，表示 schedule
debt 可落后的 packet interval 倍数，不是单拍最多发送包数。
窗口队列/排程指标每条诊断行各自结算一次：`enq_pre_*` 在 producer 读到 push 前游标深度，
`enq_post_*` 是发布后再次读取 consumer 游标得到的深度（consumer 可立即取走新包，故可为 0）；
`deq_start_*` 是 `consume_one_timed` 在调用 dispatcher callback 前采得的 `head-tail`，**包含当前即将处理的帧**。
各组提供样本数、均值、p50/p99 与峰值；分位数按 1 槽分桶。dequeue depth 单独只是剩余 backlog
上下文，不是 packet age，也不能单独解释 `swait` 的来源；对照 enqueue 前/后深度可看队列何时堆高。
`debt_*` 只统计正常 pacing 发送开始时 `now - next_send` 的正值（100µs 分桶），追赶包数另由 `catchup`
累计计数的窗口增量表示。`debt_clamp_ev` 是正常时刻表欠账钳制次数，`catchup_ep_ev` 只计高水位从 inactive
切到 active 的次数，`reanchor_ev` 计媒体时间跳变、追赶退出及排程异常触发的时刻表重锚；`batch_max` 是一次
dispatcher drain 调用中的最大发包数，追赶路径每次调用至多发一包。所有窗口字段是独立原子累计后读清，
窗口边界附近可能有少量跨行分配偏差。

**net**（传输层）：`served` 本实例在服务哪几族数据面（`v4+v6` / `v4` / `v6` / `none`），
`rx`/`tx` 收发包（**两族合计**），`rxB`/`txB` 收发字节，`rxerr`/`txerr` 收发错误
（`rxunr` 单独计 ICMP 不可达噪声，不计入 `rxerr`，见 `modules/udp_transport.md` 第4节），
`drop` 发送丢弃，`enqf` 入队失败，`q` 队列深度（仪表），`hb_recv` 收到心跳，
`hb_rej` 拒绝心跳，`sess_est`/`sess_ref` 建立/刷新 session，`hb_ack` 心跳 ack，
`mal` 畸形包，`nonhb` 非心跳包。

**两族都在服务时**额外展开逐族字段：`v4rx`/`v4tx`/`v4hb`/`v6rx`/`v6tx`/`v6hb`。这是"哪一族零收包"的唯一
直接观测点（合计口径说不出这件事，而它正是双栈下最可能的故障形状）；单族实例不展开（合计就等于那一族）。
`v4hb`/`v6hb` 是逐族心跳，供对照 `rx` 判断"有包但无合法心跳"，也是收包健康告警（`check_udp_receive_health`）
逐族闸门的同一份数据。

**sess**（session 管理）：`act` 活跃数（仪表），`crt` 创建，`con` 已连接，
`ref` 刷新，`rem` 移除，`exp` 过期，`rmbc` 被清空移除。
活跃度年龄组：`age_n` 有活跃度记录的 session 数，`age_old` 最老那个多久没动（ms），
`age_new` 最新那个多久没动（ms）。`act` 只说"有几个"，不说"它们多久没动"——
`age_old` 接近 session_timeout（默认 5s）说明那个 session 下一轮就会被 reap，
半死的连接在聚合计数里完全看不出来。
`sess_ms` **存活时长**：最老的那个 session 连了多久（ms，距 created_at）。它与
`age_old` 是**两个不同的量**——后者是"距上次控制面 keepalive"，在 1Hz keepalive 下
是锯齿状（0~1s 循环），单看它容易误判成"会话在反复重建"。

### Client

**state**：`state` 运行状态，`route` 播放路由，`ls` 最近切换结果/耗时，
`seq` 切换序号（每次切换事务 +1，比 outcome 更能区分"又切了一次"）。

**net**（命名同 server）：`ack` 心跳 ack，`miss` ack 丢失数（仪表），
`hb_age` 最近 ack 年龄（仪表），`hb_fail` 心跳失败（仪表），`hshk` 握手发送尝试，
`miss_ev` ack 丢失事件，`af` 音频帧接受，`gap_ev` 序列缺口事件，`gap_fr` 缺失帧，
`mal` 畸形，`unsnd` 未知发送方，`wsa` 错误 session 的 ACK，`plm` payload 不匹配，
`nona` 非音频包，`jit`/`base`/`tr` 抖动/基础/中转延迟 (ms)，
`trlvl` transit 慢跟随电平 (ms，1 位小数)、`tstep` 单包 |Δtransit| 超阈值的次数，
`reord`/`dup`/`late` 重排/重复/迟到包。
第二轮（2026-10-19）：`est_pk` estimator 观测包总数（**丢包率的分母**，此前
只有分子），`est_gap`/`est_miss` estimator 自己的缺口事件/缺失包（与上面的
`gap_ev`/`gap_fr` 是两套独立计数，可交叉验证），`base_set` 底噪是否已确立
（消掉"base=0 是没建立还是真为 0"的歧义），`rx_consec` 连续收包错误数
（>0 = 接收路径正在 5→250ms 退避，是直接的延迟贡献项），`rx_ecode` 最近一次
收包错误原始码（"对端发包超大 / 本地收缓冲溢出 / socket 真死"三种处置完全不同，
混在一个 `rxerr` 里分不出来），`udp_fam` 数据面实际族，`sentinel` **恒 false**
（旧协议的通配回落已删除，字段仅为 C API 兼容保留），`learned` **实际对端**
（控制连接推导出的数据面目标；空 = 尚未学到）。

**po**（播放窗口）：`on` 是否已建立，`anchored` 播放头是否锚定（false 时 `play_age`/`arr2spk`
恒 0 = 还没有数据，不是"0ms 延迟"），`cap` 容量槽，`lead` 当前 lead 槽(ms)，`tgt` 目标槽(ms)，
`lead_slope`/`span`/`slope_n` lead 趋势（ms/min、窗口极值、样本数），`play` 播放序列号，
`epoch` 重锚代次，`reanc` 重锚次数（T/D/R），`ratio` 速率执行器倍率（1.0 = 不修正），
`lstart`/`lskip` 开播深度/跳过的槽（整段会话恒定），`lp50`/`lp99`/`lover` lead 分位数与
超双倍 target 次数，`fwd` 稳态前推次数（正常恒 0），`tgt_chg` target 变更次数，
`play_age`/`play_age_p99`/`play_age_max` 到达→开播（ms），`arr2spk` = `play_age` + 端点缓冲，
`dec_us`/`dec_p99_us`/`dec_max_us` 解码耗时（PCM 恒 0），
`pull`/`pf`/`sil` 拉取次数/帧/静音帧，
`miss` 缺失槽，`late` 迟到，`oow` 窗外，`plc`/`plc_fail` Opus PLC 槽/失败，
`fill`/`fill_duty` PCM 填补槽/占空比，`dec_fail` 解码失败槽，`uratio` 欠载比例。
P1.1b 恢复计数：`drop`/`drop_fr` DropToTarget 事件/帧，`resync` Resync 事件（与 `reanc` 同口径，
u64 下 `reanc_src` 恒 0/0/0，恢复走 drop/resync，勿混）。
P1.2e 漂移/PI/地板观测（仅 u64 有意义）：`drift` 源时钟漂移估计 (ppm)，`drift_ok` 漂移估计是否
有效（连续窗 ≥60s + 样本足够；false 时 FF=0、地板用保守档），`bl_ewma` exact BL=H−P 的 EWMA (ms，
PI 误差输入)，`I` 速率环积分项（ratio 偏移量，稳态 →drift_true−drift_ff），`dfloor` 漂移瞬态地板 (ms，
两档：收敛 18 / 保守 34；T 取 max(几何, dfloor)，T 变永不移动 P)。

"目标为什么是这个值"看 `playout_decision`（4.1）；旧 `jb`/`jc` 组已删除，C API 的旧字段
仍按名字映射（Android/GUI 收敛时移除）。

**pb**（播放）：`running` 是否运行，`pstate` 播放状态，`err` 最近音频错误，
`pull`/`pf`/`sil` 拉取次数/帧/静音帧。
第二轮（2026-10-19）：`stale` 播放事件因过期被丢弃的次数（事件归属契约的
**唯一可观测量**——文档钦定，此前两个快照里都没有），`empty_skip` WASAPI 侧
"事件到了但端点缓冲**已满**、无事可写而跳过渲染"的次数。
⚠️ **它不是 underrun**：缓冲满 ⇒ 设备还没消费完 ⇒ 我们跑在设备**前面**（输出
延迟顶在上限）。真正的"**我们迟到了**"信号是 `catchup`/`catchup_max` 偏大
（设备已把缓冲吃空，我们必须一次补一大块；正常 ≈ 引擎周期，远大于周期即迟到）。
AAudio 侧的 `xrun`（`xrun_count`）才是真正的欠载计数 —— **两边语义不同，
不可互换**。
`cb_frames` 最近一次设备回调请求的帧数（几何地板的权威输入），`rate_adj`
系统 SRC 是否改过采样率。
`fmt_ovf` 是 `PlaybackFormatStage` 的累计 callback geometry/scratch overflow 次数；
非零表示本次输出被填成静音。出现时先核对 backend callback 请求的帧数/字节数是否超出
启动时预分配的 stage 几何契约，以及 output frame size 是否与 endpoint profile 一致。
第三轮（2026-10-20）：`cb_cost_ns`/`cb_cost_max_ns` **回调自身的耗时**（最近/峰值，
**ns 口径**；只量 frame_callback 本身，不含 GetBuffer/ReleaseBuffer），`cb_over`
耗时超过引擎周期的次数。"这一拍还能不能更短"的判据是 `cb_cost_ns / ep 的时长`，
不是绝对毫秒——换采样率/换周期后毫秒的含义就变了。
⚠️ 因为那两次 COM 调用被**故意排除**，`cb_over` 是"迟到的**充分条件**"而不是
必要条件：回调占了 60% 预算时，整拍仍可能因为 COM 调用而超时，而那种情况
**不会**被 `cb_over` 捕获。判断"够不够"要看比值，不能只看 `cb_over` 是不是 0。

**stream**（音频流）：`backend` 后端，`rate` 采样率，`ch` 通道数，
`perf` 性能模式，`fpb` 每 burst 帧，`cap` 缓冲容量帧，`cb` 回调次数，
`pad` 当前 padding 帧，`xrun` xrun 次数。
第二轮（2026-10-19）：`ep` **选定**引擎周期，`ep_min`/`ep_max`/`ep_def`/`ep_fund`
引擎周期的四个界（`ep_fund` 是 `ep` 的"粒度单位"——选定周期必是它的整数倍，
两个都报才解释得了"周期为什么是 336 而最小是 48"）。
**注意**：`fpb` 自 2026-10-19 起在 WASAPI 侧报的是**选定周期**而非历史上的
fundamental（后者可能小好几倍，几何地板因此算错——已修）。
`resample` 端点混音格式的**采样率或声道数**与请求格式不同 ⇒ 引擎要做重采样/混音
转换（Windows 上音频发飘/发晚的头号原因，此前只有一行启动日志），`mix_rate`/`mix_ch`
端点混音格式。
`buf_size` 后端**实际**缓冲帧数（WASAPI = 端点缓冲；AAudio = `getBufferSizeInFrames`
——**真正决定 AAudio 输出延迟的是它，不是 capacity**），`out_buf` **此刻**压在输出
设备缓冲里的帧数（WASAPI = GetCurrentPadding；AAudio = 已写入帧数 − 设备已播位置）。
两者同在"采样帧"这条时间轴上，除以采样率即毫秒 —— 这是**输出侧延迟的地板**。
远端协商格式（服务端给的原样，与本机播放流的实际参数对照）：`rmt_rate`/`rmt_ch`/
`rmt_enc`/`rmt_kbps`/`rmt_F`。
第三轮（2026-10-20）：`clk_lat_ns` 端点**自报**的输出延迟（`IAudioClient::
GetStreamLatency`，与 `out_buf` 的记账差是两条独立证据；0 = 未上报），
`clk_pos` 设备播放位置、`clk_hz` 设备时钟频率 —— **位置是时钟单位不是采样帧**，
除以频率才是秒（实测频率 384000 Hz、位置/频率 = 会话时长）。

## 8. 架构：快照 → SnapshotView → SnapshotLine 三层

```text
采集线程/网络线程  ──写入──>  Snapshot (POD 值语义聚合)
                                        │  take_diagnostics_snapshot() 每秒刷一次
                                        ▼
                              SnapshotLine (加 module{...} 外壳, 每秒一行)
                                        │  add_source("net", [&]{ return snapshot_view.render_net(*s); })
                                        ▼
                     SnapshotView (每个模块一个 render_* 方法, 持持久 RateCounter)
                                        │  b.field(...).rate(...)
                                        ▼
                        FieldBlock + RateCounter (字符串拼接底层)
```

- **Snapshot**（`server_diagnostics_snapshot.h` / `client_diagnostics_snapshot.h`）：值语义 POD 聚合，是「采哪些量」的唯一真相源，被
  CLI 日志 **和** C API（Android/JNI）共用。读取是 relaxed atomic 的近似读，不保证一拍内完全自洽——但 diag tick 会先
  整体刷新一次快照，保证同一行内各块来自同一份近似读值。
- **SnapshotView**（`snapshot_view.h` / `snapshot_view.cpp`）：每个模块一组**持久的 `RateCounter`**，这就是该模块的「诊断 State 结构」。
  跨拍的 delta/rate 状态只活在 SnapshotView 实例里，不参与快照。快照负责「采什么」，SnapshotView 负责「怎么显示」，二者解耦。
- **FieldBlock / RateCounter**（`field_block.h` / `field_block.cpp`）：底层 `k=v` 拼接与
  `T/D/R` 速率格式化助手。`FieldBlock::field()` 用**模板**覆盖全部整型宽度、`enum class`
  与浮点（浮点默认 2 位小数、可显式指定精度），另有 `const char*` 精确匹配重载
  （否则字符串会掉进 `bool` 重载打成 `true`）；`bool` 打印 `true/false`，
  `std::string_view` 原样输出。

> 想新增一个模块的诊断：在快照里加字段 → 在对应 `SnapshotView::render_*` 里渲染 →
> 在 `server_main` / `client_main` 里用 `line.add_source("模块名", ...)` 注册。

## 9. 真实样例

下面两行来自一次本地回环 run，展示各块拼在一起的样子（列随版本增减，
以 `render_*` 实现和 第7节 为准，不要逐字对照旧快照）：

```text
Server diag: state{state=true sess=0 udp=50051} audio{capture=true ...} capture{ev=0/0/0.0 pq=440/40/32.4 ...} pktz{...} queue{depth=3 hwm=16 ...} dsp{...} net{served=v4+v6 rx=0/0/0.0 ... v4rx=0/0/0.0 v4tx=0/0/0.0 v6rx=0/0/0.0 v6tx=0/0/0.0} sess{act=0 ...}
```

```text
Client diag: state{state=true route=follow_system ...} net{rx=685/343/275.8 ... jit=0.40 ...} po{on=true anchored=true cap=55 lead=10(20.0ms) tgt=11(22.0ms) play=4920 epoch=0 reanc=0/0/0.0 ratio=1.00000 ...} pb{running=true ...} stream{backend=wasapi ... xrun=0/0/0.0}
```

