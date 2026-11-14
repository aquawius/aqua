# JitterBuffer 决策层设计（JitterEstimator + TargetController）

本文描述 **决策层**：谁观察网络、谁决定 target、为什么这样决定。执行层（水位带 / FILL / DROP / reanchor / concealment
的状态机与边界）见 `buffer_design.md`；模块 API 与接线见 `modules/jitter_buffer.md`；数值一律引用
`configuration_reference.md`，本文不复述常量值。

改造过程的历史叙述（草案、Phase 划分、实施状态记录）不在这里——它在 git 历史里，或者已经转化成第 11 节的 ADR。

## 1. 目标与范围

**目标**：在固定容量 JitterBuffer 之上，让播放延迟自己找位置——网络干净时贴近结构性下限，链路恶化时按实测抖动 **有界地**
抬高，链路恢复后 **缓慢**回落。三个可验收的诉求：

1. 干净链路上不为了保险付延迟：抖动项 → 0 时 target 落到下限，不是停在起始值；
2. 抖动/拥塞下不欠载：抖动项覆盖网络抖动，stall 峰值项覆盖被 stall 门剔除的尾部；
3. 任何输入都不失控：target 有结构上限、有硬下限、单次事故不买入长期延迟债务。

### 三个工作区（读懂 target 先看自己在哪个区）

实测（干净 WLAN）的大部分时间 `margin ≪ effective_min`——target 由谁定，取决于
三个量的大小关系，一次只可能是一个：

| 区 | 条件 | 谁定 target | 延迟含义 |
|---|---|---|---|
| **地板区** | `max(抖动项, stall 项) < effective_min` | 地板 + penalty（`floor_bound=1`） | 结构性 + 可闻欠载史；调 `gain`/P99 **动不了它**，只认 `--jb-min-target` / 几何地板 / penalty |
| **margin 区** | 抖动项或 stall 项超过下限 | 胜出的 margin 项（`src=` 列） | 真正的"按抖动付延迟"；只有这里调参才有效 |
| **上限区** | clamp 到 `2/3 × capacity`（`cap_bound=1`） | 结构上限 | 抖动吸收余量耗尽，再恶化靠 concealment + reanchor 续命 |

诊断时先看 `fl_b/cap_b/src` 三列定位到区，再谈调参——跨区调参是无用功
（2026-09 实测：干净链路 `tail margin≈1.8 < floor≈4~5`，全程地板区）。

### k×J 的删除（大版本重构：只剩一种 margin 哲学）

v1 的 k×J 抖动项已删除。它的覆盖域只剩两块，且缺席代价都有上界：冷启动 0.5s
（P99 未出数，抖动项为 0 直接落地板；缺口由 concealment 盖住，可闻的由 penalty
事后补——12:54:22 实测 12 个冷启动单槽零惩罚），60ms 级快响应（突发抖动比 P99
早约 0.5s 看到，代价是地板多蹲半秒，几个被掩盖的单槽）。实测里 k×J 从没在冷启动
之外决定过一次 target——删它省下的是一整套心智模型（公式/影子/逃生舱/单测），
丢掉的只是一层薄保险。`J`（RFC 3550 测量值）保留，只当诊断，不进控制律；
真需要关自适应时用 `--jb-fixed-target`（执行层直连固定水位带，保留）。

**明确不做什么**（避免重复讨论）：

- **不改执行层算法**：Fill/Drop 曲线、reanchor 判定、concealment 规则全部保留，决策层只提供 `target_slots`；
- **不做音高修正 / 波形拼接**：concealment 上限是"整包重复 + 增益表淡出 + 只衰减能量匹配"，理由见 ADR-8；
- **不引入新的缓冲层**：JB 仍然是 playback 路径上唯一的缓冲，决策层不持有 PCM；
- **不做 late 插入**：late 包只记 `late_useful_packets` 潜力，不改变播放时间线（ADR-8）；
- **base_delay 不进控制律**：只作为诊断量保留（ADR-1）；
- **不给 controller 加 timer**：它是事件驱动的（第 3 节推论 1）；
- **不暴露结构性约束**：2/3 上限、死区恒 0 这类不是旋钮，见 `configuration_reference.md` 的"结构性约束"小节。

## 2. 术语与几何

| 术语               | 定义                                                                                                                                          |
|--------------------|-----------------------------------------------------------------------------------------------------------------------------------------------|
| `F`（frame_count） | 一个包携带的 sample frame 数。由 server 在 Connect 时下发（默认档 175）。                                                                     |
| `packet_ms`        | 一个包的媒体时长 = `F × 1000 / sample_rate`（默认档 F=175、48kHz：175×1000/48000 = 3.646ms；F 随格式变化）。决策层所有槽/毫秒换算的唯一基准。 |
| `slot`             | 环形缓冲的一格，存一个完整 `AudioFrame`（= 一个 UDP 音频包）。                                                                                |
| `capacity`（N）    | 环形槽数 = `--jb-capacity`（默认 30 槽 ≈ 109ms）。                                                                                            |
| `target`           | **JB 该持有多少已到达的数据**（槽）。稳态中心，也是恢复目标。                                                                                 |
| `lead`             | `highest_received_seq - play_seq + 1`（槽）。当前实际持有量。健康态 `lead ≈ target`。                                                         |
| 水位带             | 由 `target` 按构造期比例推出的四档阈值（`warning_low / normal_low / normal_high / warning_high`），`pull()` 用它判断该 Fill 还是 Drop。       |
| 几何地板           | 一次 playback callback 消耗的包数 = `ceil(callback_frames / F)`。`target ≤ 地板` 意味着"每个 callback 必然把 JB 抽空"，是结构性不可能。       |

`target` 的物理意义是 buffer budget， **不是**网络单程延迟：它回答"要存多少包才能平滑播放"，不回答"包在路上飞了多久"。

### 三个时钟域（设计不变式）

控制环横跨三个时钟，职责必须钉死。跨域只经原子快照交换，任一域不直接调用另一域的方法。

| 时钟域       | 驱动                    | 只许做什么                                                            | 产出                            |
|--------------|-------------------------|-----------------------------------------------------------------------|---------------------------------|
| **网络时钟** | push strand（UDP 收包） | "我观察到什么"：estimator 统计、controller 算 target、JB 接受的包写环 | `target_slots_`（原子）         |
| **播放时钟** | RT callback             | "现在该播什么"：水位判定、Fill/Drop/reanchor/concealment              | PCM、`underrun_events_`（原子） |
| **监督时钟** | 500ms `poll_control`    | 低频结构状态：设备切换、几何地板校正                                  | `min_target_`（原子）           |

推论两条：

1. **controller 是事件驱动的（按包到达率采样），不加 timer 线程。** 真断流（0 包）期间没有可控对象——target 是为 **到达的数据**
   定水位，断流饥饿归播放时钟侧的 underrun / concealment / reanchor 处理。断流期间 controller 的 内部状态（`fall_carry` /
   dwell / penalty / 峰值衰减） **冻结是语义正确的**：冻结值是对网络的最后一次可用估计， 盲飞期间按墙钟继续衰减反而丢信息。恢复后第一个包立即刷新（stall
   峰值取到完整断流间隙，经 cap 后贡献有限）。
2. **RT 线程不写 controller。** 几何地板校正走 `last_callback_frames_` 原子缓存 + 监督线程比对 （`sync_geometric_floor`
   ），RT 侧只做一次 relaxed store。

## 3. 总体架构

```text
UDP 收包 (push strand)
  ├─ JitterEstimator::observe(seq, ts, ssrc, arrival_ns)
  │     → J(RFC 3550 均值，仅诊断) / transit / base_delay(仅诊断) / stall_events / stall_peak(衰减峰值)
  │     → tail 直方图 P99（|到达间隔−发送间隔| 的 2048 包滑动窗口；它就是抖动项，
  │        冷启动 128 包内发布 -1，抖动项为 0 直接落地板）
  ├─ TargetController::update(arrival_ns, penalty_events, stall_peak, tail_p99, stall_events)
  │     desired = ceil( clamp( margin_slots, effective_min, 2/3 × capacity ) )
  │     margin_slots = max( P99/包周期 + 1, min(stall_peak/packet_ms + 1, cap) )
  │     涨即时 / 风暴冻结跌 / 涨后 dwell 锁跌 / 跌 fall_rate 限速（远距加速）/ 欠载惩罚抬下限
  ├─ JitterBuffer::set_target_slots(target)      ← 只写一个原子
  └─ JitterBuffer::push(frame)                   ← 执行层接受/拒绝（含 reanchor 探测）
pull() (RT 线程，只读)
  → 按 target 查表得四个水位带 → lead 低于 / 高于带 → Fill / Drop；排空 → concealment
  → 7 个拼接点 crossfade（DROP 着陆 / FILL 重播 / 掩盖进出 / 进出静音 / reanchor 后静音）
```

职责边界（不可越界）：

- **JitterEstimator = 只观察网络**：不驱动 JB，不触发任何 recovery；
- **TargetController = 只算 target**：不执行播放，不碰 `lead`；
- **JitterBuffer = 唯一播放缓冲**：执行层状态机全部留在 `pull()` / `push()` 内。

所有 `--jb-*` 参数只作用在中间两环（算 target、换算水位带），不动执行层状态机。

线程模型见 `../threading_and_lifecycle.md`；`target` 的写入是"push strand 单写 + RT/诊断多读"的 relaxed 原子，
水位带由构造期预计算的带表按 target 现算，不存在"target 已更新、band 还是旧值"的中间态。

## 4. 观测层（JitterEstimator）

### 4.1 RFC 3550 J 与它的不足

`J += (|D| - J) / 16`，`D = 到达间隔 - 发送间隔`。J 是 **均值型**观测量，而 target 必须覆盖 **峰值**：

> **2026-09 更新（发送端 pacing 之后 + 大版本重构）**：下面两条"burst 撑大 J"的证据是 **历史样本**——
> 当时 server 收到 capture 通知就一次性清空队列（480 帧/10ms 抓一次、180 帧/包 → 每 10ms 一串
> 2~3 包，串内间隔 ≈ 0），`J ≈ 4.6ms`、transit 峰峰值 `8.75ms ≈ 2×均值`，而 target 必须覆盖
> **峰值**（这段"均值撑不起峰值"的论证是 P99 取代均值的直接动机，k×J 已随大版本重构删除）。
> 现在 server 按 packet 周期 pacing 摊平发包（`modules/server_audio_path.md`），到达抖动本身
> 已降到亚毫秒级——**margin 现在由尾部分位数项和 stall 峰值项决定**（第4.2节/第4.5节）。

- 历史样本：确定性 burst 下 `J ≈ 4.6ms`，transit 峰峰值 `8.75ms ≈ 2×均值`；
- 再叠加 playback callback 周期与发包周期的拍频，最坏相位会周期性排空（这正是尾部项要覆盖的形状）。

### 4.2 stall 门：把断流从 J 里摘出去

到达间隔超过 `stall_threshold` 个 **包周期**即判为 stall（时间断流），该间隔 **不计入 J**，只记 `stall_events` 并刷新峰值。

为什么必须剔除：J 是均值，一次 100ms 瞬断会把 J 顶高好几毫秒，之后十几秒的 target 都被这次历史事故绑架（双机实测： 一次 170ms
的 Wi-Fi stall 把 target 从 7 顶到 21 并挂了 14s，随后 45 个滞后包 burst 回补把 30 槽环打爆 —— busy 拒绝

+ 4 次 reanchor）。

阈值必须显著大于 burst 串间间隔（≈2.7 包周期），否则正常发包会被误判；实测取 5 包周期，35ms 级及以上的真 stall （双机实测 35~
170ms）稳稳落在线外。`stall_threshold ≤ 0` = 关检测，回到裸 RFC 3550（ADR-6）。

**注意**：stall 只影响 J 与峰值，不影响 transit / base_delay —— 它们回答"这包多晚"的绝对量，不参与抖动统计。

**源暂停（timeline gap）不是 stall**：采集静默时服务端不发包，恢复后 `CaptureTimeline` 按 QPC 缺口把 timestamp
前跳（seq 连续）。此时**到达间隔与发送间隔一起变大**（`|到达 − 发送| ≈ 0`），与网络 stall 的"发送间隔不变、只有到达变晚"
正好相反。判据是 **seq 连续 + `|diff| ≤ JB_TIMELINE_GAP_TOLERANCE_PACKETS × 包周期`**（seq 这条不可省：连续丢包同样让到达间隔与
timestamp 跳变相等，只是它一定有序列号缺口）：命中则既不计 `stall_events`、不刷峰值，也不进 J 与尾部直方图。否则每次源停顿都会把峰值推到 12 槽 cap 并挂十几秒（`decay=5ms/s`），纯粹是延迟债务，还会误触发风暴判定。

### 4.3 stall 峰值跟踪与衰减

被 stall 门剔除的到达间隙是"**buffer 必须独自挺过的最长时间**"，近期最坏值直接指示 target 需要的水位 （NetEq DelayManager
的 peak detection 思路）：

```text
每包：stall_peak -= elapsed_ms × decay_rate / 1000        （无 stall 时的线性衰减）
      if (is_stall) stall_peak = max(stall_peak, gap)     （刷新为 max）
```

衰减速率的取舍是"记多久"与"挂多久"的权衡：

- **太慢（小）**：一次大事故把 target 钉在高位很久 —— 延迟债务重；
- **太快（大）**：周期性中小 stall 之间可能衰减过头，下次 stall 前 target 掉得太低，再次欠载。

周期性中小 stall（下载拥塞实测 ≈2.7 次/s、间隔 ≈370ms）之间只衰减约 3.7ms，峰值紧贴近期最坏值 —— 拥塞期间 target 保持反应；而单次大
stall 的"钉高位"时长有界可解释（170ms 事故衰减到与尾部项的交叉点约 14s， 50ms stall 约 2.4s）。`decay = 0` =
峰值永久保持（把"近期最坏"变成"历史最坏"，用于复现钉高位症状）。

### 4.4 transit / base_delay / 乱序（诊断量）

- **transit**：相对锚点的差分，首包建立 anchor 以消去 timestamp 的随机 offset。只用于诊断路径漂移。
- **transit_level**：transit 的慢跟随电平（每包 EWMA，`JB_TRANSIT_LEVEL_GAIN`）。`base` 是"历史最好"，
  `level` 是"现在在哪"——`level − base` 持续拉大 = 路径变差（抖动只让 level 轻晃）。
- **transit_step**：单包 `|Δtransit| ≥ JB_TRANSIT_STEP_PACKETS`（默认 2.5 包周期，随 F/采样率自动缩放）记一次，方向 + 幅度一并记录。
  非 stall 台阶（路由/AP 切换）只在这里出现，是路径切换的最早信号（2026-09 实测：台阶比链路崩塌早 46 秒，
  当时 J/stall/target 全正常）。**只观测、不进控制律**（与 base 同哲学）。
- **base_delay**：transit 的累积最小值 = 路径底噪的简化口径（长期单调漂移下只会偏低）。 **不进控制律**（ADR-1）。
- **seq 分类**：滑动 64 位窗内已见 = duplicate；窗内未见但落后 = reordered；窗外 = late。 落后包 **不更新** transit / J /
  到达基线（RFC 口径只对按序到达做 J，落后包的到达间隔为负会污染统计）。
- **timestamp 非单调** = 发送端时间轴重置：重建 transit 锚点并跳过本次 J 更新，不触发任何 JB 动作。
- **SSRC 变化** = 新流：全部重置后按首包处理。

### 4.5 尾部直方图 P99（抖动项的默认输入）

- **量**：单包绝对偏差 `|到达间隔 − 发送间隔|`（差分天然漂移不变；刻意不用
  `transit − base`，累积最小 base 在持续漂移/阶跃下永不更新、相对值会钉死高位）。
- **结构**：近 2048 包（≈7.5s）滑动窗口 + 64 桶（1ms/桶，≥64ms 进溢出桶），
  环 + 增量计数，P99 每包 64 桶线性扫。strand 内 O(1)/零分配/无锁，对外只经原子发布。
- **语义**：均值噪声碰不到 P99（2000 个包里排前 1% 才搬得动它）；真恶化时新极端
  一进来就是 P99。涨快跌慢内建：涨 = 新样本，跌 = 等旧样本滑出窗口。
- **冷启动门**：128 包（≈0.47s）前发布 −1，controller 取抖动项 0 落地板——窗口未满时
  P99 ≈ 最大值，启动期一次断流能把 target 一步顶到顶。
- 只进走到 transit 计算的包（按序 + 时间轴有效）；乱序/迟到/重置包不进；
  stall 包也进（它的 |D| 是合法尾部样本，只是密度不到 1% 时 P99 看不见，
  由 stall 峰值项负责它）。

## 5. 决策层控制律（TargetController）

### 5.1 完整公式

```text
desired       = ceil( clamp( margin_slots, effective_min, max_target ) )
margin_slots  = max( 尾部分位数项, min( stall_peak / packet_ms + 1, stall_peak_cap ) )
  尾部分位数项 = tail_P99 / packet_ms + 1（相位余量，JB_TAIL_PHASE_MARGIN_PACKETS）
         （冷启动 128 包内无数据 → 抖动项为 0，直接落地板）
effective_min = max( --jb-min-target, 几何地板 + 1 ) + penalty     （夹到 max_target）
max_target    = 2/3 × capacity                                      （结构性，非旋钮）
```

| 项                                     | 来源                                            | 作用                                                                                                      |
|----------------------------------------|-------------------------------------------------|-----------------------------------------------------------------------------------------------------------|
| 抖动项（`tail_P99/packet_ms + 1`）       | estimator 尾部直方图（第4.5节）                  | **唯一的预测项**：尾部运动才搬家，均值噪声碰不到；`+1 包` = 挺过最坏到达后水位不归零 |
| `min(stall_peak/packet_ms + 1, cap)`   | estimator 的 stall 峰值 × `--jb-stall-peak-cap` | **尾部补丁（有限幅）**：接管被 stall 门剔除的拥塞间隙。`+1 包` = 挺过间隙后水位不归零（留一包垫到达相位） |
| `effective_min` 的地板部分             | `max(--jb-min-target, 几何地板+1)`              | **结构性下限**：几何地板无条件托底（ADR-3）                                                               |
| `effective_min` 的 penalty 部分        | `--jb-underrun-penalty` + 累计上限 + 回落速率   | **闭环安全网**：预测项覆盖不了随机尾部与丢包，反馈项补这个洞                                              |
| `2/3 × capacity`                       | `--jb-capacity`                                 | **结构上限**：上 1/3 留给抖动吸收（ADR-2）                                                                |

**为什么两项取 max 而不是相加**：两者都是"需要多少水"的估计，相加会重复计。

**为什么惩罚抬下限而不是加到 margin 上**：尾部项已经很高时不该重复叠加，而尾部失算（随机尾部 / 丢包）时下限才真正起作用。

**几何地板的口径**：构造期用 start 时的请求帧数（`frames_per_buffer`）估算；playback 启动后 `ClientRuntime`
以 `pull_playback` 观测的 **实际** callback 帧数为准（RT 线程原子缓存、监督线程 500ms 轮询比对，变化即
`update_geometric_floor()` 校正）。backend 自选周期（`frames_per_buffer = 0`，**即默认值**：CLI 的
`--playback-buffer-frames` 不指定时为 0，WASAPI 取 IAudioClient3 的 `minimum_period`，也就是设备允许的最小周期）
或设备切换事务改变 callback 几何时自动跟进，不需重启会话。

### 5.2 迟滞：涨快跌慢 + dwell + 风暴冻结 + 无死区

| 机制     | 行为                                                           | 为什么                                            |
|----------|----------------------------------------------------------------|---------------------------------------------------|
| 涨       | **恒即时**（超死区立即跟进到 desired，限速余量清零）           | 恶化必须立刻跟进，不允许延迟                      |
| 跌       | 按 `fall_rate` 限速（槽/秒，离目标≥4 槽时 4 倍速），小数余量跨拍累积 | 恢复要缓慢，防止在槽边界摆动时 target 来回抽动；远距加速治风暴过后的 overhang |
| 涨后锁跌 | dwell 窗口内**禁止下跌**，且不攒限速余量（否则窗口一过会跳变） | 峰值保持：摆动期把 target 钉在较高值            |
| 风暴冻结 | stall≥1 个/秒时**冻结一切下跌**（涨仍即时），连续完整 2s 窗口零事件才退出 | 断流频发期逐个追 spike 只会上蹿下跳，端稳等风暴过去 |
| 死区     | **恒定 0**（ADR-4）                                            | 它不是阻尼机制，与跌侧限速叠加会产生永久偏移      |

判读要点：稳态下 target 不动时，"desired 真的等于 current"与"被 dwell / 限速 / 风暴按住了"必须可区分 ——
`TargetController` 在每次 `update()` 结算一个 `path`（`steady` / `rise` / `fall` / `dwell_lock` / `storm_hold` /
`deadband` / `no_time_base`）并对外提供 `last_desired()`；日志用法见 `modules/observability.md`。

### 5.3 欠载反馈闭环（只对可闻欠载开火）

```text
可闻欠载增量 → penalty += Δ × per_event      （封顶 max_slots）
无新欠载      → penalty -= Δt × decay_rate   （下限 0）
penalty 用 static_cast<uint32_t> 截断取整后加到 effective_min（<1.0 的零头是
有意的容忍死区：零星可闻缺口衰减到 1.0 以下后不再钉地板）
```

"可闻"的口径由调用方经 `select_penalty_events()` 映射（`target_controller.h`，
ClientRuntime 与离线 harness 共用同一函数）：concealment 开启时只有掩盖封顶
溢出（`concealed_saturated_slots`）才计罚——孤立短缺口（≤ 掩盖上限，默认 5 包
≈ 18ms）被 repeat-last + 淡出盖住，人耳基本不可闻，为它买延迟是亏的；
concealment 关闭时每个缺口都是静音，退回 `underrun_events`（旧行为）。

这是"允许小的音频质量欠缺下的低延迟"的核心取舍：干净链路上偶发的单槽缺口
（实测约 0.2 次/s）只进 concealment 计数，不抬地板，target 贴住几何地板；
连续缺口超过掩盖上限才抬地板。代价是单包散点丢包主要由 concealment 吸收，
penalty 对它失明——散点丢包严重的链路请用 `--jb-min-target` 预垫下限（第9.2节）。

- 计数器的 **单调性**依赖传入的计罚计数；计数器倒退只可能来自 JB reset（新会话），按"无新欠载"处理， 不产生负增量；
- 只有可闻欠载能让 `penalty` 非零，被盖住的缺口不增延迟；
- `per_event = 0` 关闭整条反馈闭环 —— 分离"预测项"与"反馈项"各自贡献的关键对照。

### 5.4 尾部诊断深度（P99 去哪里读）

抖动项只有一种实现（P99/包周期 + 相位余量，第4.5节；冷启动 128 包内抖动项为 0）。
它的深度读数分两处：

| 读数 | 位置 | 回答的问题 |
|---|---|---|
| `tailm`（抖动项，槽）/ `p99`（ms）/ `tsamp`（窗内样本数） | 1/s 诊断 `jc` 行 | P99 成熟了吗（`tsamp < 128` 则 P99 无效）、尾部在哪、给了几槽 |
| `p99_ms` / `tsamp` | `--jb-trace` 的 JBT 行（逐包） | 门限跨越时刻、冷启动填充过程；离线回放的输入 |

同 trace 对照（以前影子列的活）现在由回放 harness 接管：
`AQUA_JB_TRACE` 指向现场日志跑 `SameTraceBoundsHold`，同一份到达节奏、
多相位扫描——归因干净，不需要在线双算。

## 6. 执行层联动

决策层只写 `target_slots_`，执行层按 target 现算水位带并响应。以下只写 **联动关系**，算法细节在 `buffer_design.md`。

- **水位带随 target 等比缩放**：`wl / nl / nh / wh` 由构造期预计算的带表按 target 查表得到，保持与固定模式相同的
  band/target 倍率。 **不能只改 target**：JB 的 config 校验强制 `warning_low < normal_low < target < normal_high <
  warning_high`，只把 target 折小会低于 `normal_low` 而被拒绝（自适应模式直接起不来）。
- **FILL / DROP**：`lead < normal_low` → FILL（慢放重复当前槽）；`lead > normal_high` → DROP（跳槽追上）。
  `warning_high` 以上是 deadline-high DROP（跳步最大）；`warning_low` 以下是强制静音 Hold（时间轴修正）。
- **reanchor**：由 producer 在"远超前距离 ≥ capacity 且缺口 ≥ min_gap"时探测、consumer 在安全时机应用； hold-stuck
  兜底防止"等 target 等不到"变成永久静音。
- **concealment**：`lead` 排空或槽缺失时重复上一个真实包 + 增益表淡出（默认半功率指数 -3dB/槽，5 包共 -12dB）
  × 只衰减能量匹配（防"鬼畜鼓点"重播），超过连续上限转静音。
- **splice crossfade**：DROP 着陆 / FILL 重播 / 掩盖进出 / 进出静音 / reanchor 后静音共 7 个拼接点，
  后续输出前 64 帧（≈1.33ms）从最后一个已播采样线性淡出。只改输出样本值，不动时间轴与 target；
  出问题关 `cfg.splice.enabled` 一行（`--jb-no-splice`）。
  可观测性：`JB::splice_events()` 是唯一的 arm 漏斗计数（只在真正 arm 时自增），
  CLI 诊断渲染成 `jb{... splice=N/s ...}` 的速率——"现场是否真的在拼接、有没有连发"
  从此不靠耳朵；离线侧由 `jitter_control_replay_test` 的 splice 开/关对照量化。

## 7. 不变式与验收口径

### 7.1 不变式（破坏即 bug）

1. **三时钟域职责不变式**（第 2 节表）：跨域只经原子快照；RT 线程不写 controller，controller 不做 IO/分配。
2. **几何地板无条件托底**：`effective_min ≥ 几何地板 + 1`，任何旋钮只能抬高不能压低。
3. **结构上限不可顶穿**：`target ≤ 2/3 × capacity`。理由见 ADR-2（顶穿的实测后果）。
4. **水位带严格序**：`wl < nl < target < nh < wh`（整除后 `capacity = 4` 时 `wl == nl` 是已知的退化，行为安全）。
5. **JB 接受/拒绝语义与 target 无关**：远超前检测（"是否请求 reanchor"）与"是否接受该包"有意分离。

### 7.2 验收口径（观察指标，不是不变式）

| 指标                      | 口径                                      | 说明                                                                                                   |
|---------------------------|-------------------------------------------|--------------------------------------------------------------------------------------------------------|
| `underrun_ratio`          | `underrun_frames / pull_frames`           | 预算 `< 0.1%` **只对无损无 stall 的稳态成立**；有丢包/断流时它是"链路本来就在丢"的度量，不是控制器缺陷 |
| `max_underrun_run`        | 单次最长连续缺帧槽数                      | **是观察指标，不是不变式**：它是"这次事故有多长"的描述量，不设通过阈值                                 |
| `fill_duty` / `drop_duty` | Fill 慢放多播帧 / Drop 跳过槽的帧占比     | 判"真振荡"看这两个，不看 target 方向反转次数（后者会误报）                                             |
| `busy` 拒绝率             | `push_rejected_slot_busy / push_accepted` | 顶穿结构上限的直接证据；正常应为 0                                                                     |
| 听感                      | concealment 是否盖过静音                  | `--jb-no-conceal` 做 A/B                                                                               |

## 8. 参数手册

**数值一律见 `configuration_reference.md`；每个常量的物理含义、调整方向与实测依据写在
`aqua_core/include/aqua/audio/buffer/buffer_config.h` 的就地注释里。** 本节只给分类与判据。

### 8.1 CLI 旋钮（有明确"延迟 ↔ 稳定"权衡）

| CLI                     | 调它的理由                                         |
|-------------------------|----------------------------------------------------|
| `--jb-capacity`         | 主刻度：越大越抗抖动、稳态延迟越高。下限是结构性的 |
| `--jb-min-target`       | 抬高最低延迟。只能抬高（几何地板无条件托底）       |
| `--jb-stall-peak-cap`   | stall 峰值项最多把 target 推多高。0 = 关闭该项     |
| `--jb-stall-decay`      | 峰值记多久。0 = 永久保持                           |
| `--jb-stall-threshold`  | stall 门阈值。≤0 = 关检测（裸 RFC 3550）           |
| `--jb-underrun-penalty` | 每次欠载抬升下限的槽数。0 = 关闭反馈闭环           |

### 8.2 开关（非旋钮）

| CLI                 | 作用                                                                                   |
|---------------------|----------------------------------------------------------------------------------------|
| `--jb-fixed-target` | 关自适应，回固定 `target / startup` 比例。A/B 对照基线（打开时 controller 根本不创建） |
| `--jb-no-conceal`   | 缺帧直接静音，不走 repeat-last + 淡出                                                  |
| `--jb-no-splice`    | 回到整包硬拼接。crossfade 是否涂抹瞬态的 A/B（只改输出样本，不动控制）                 |

### 8.3 已内部化（无 CLI 入口）

这批只有一个很窄的合理区间，暴露出去只会制造误调：起步 target、回落限速（含远距加速倍率）、涨后 dwell、惩罚的累计上限与回落
速率、 reanchor
的跨度上限 / 最小缺口 / hold-stuck 阈值、warning 步长曲线、concealment 连续上限、尾部窗口 / 桶数 / 分位数 /
冷启动门、风暴阈值与窗口、splice 混合长度。要改就改
`buffer_config.h` 重新编译。

### 8.4 结构性约束（不是旋钮，不要动）

`JB_ADAPTIVE_TARGET_CAPACITY_RATIO`（2/3）、
`JB_MIN_CAPACITY_SLOTS`（4）、`JB_MAX_CAPACITY_SLOTS`（512 护栏）、`JB_ESTIMATOR_REORDER_WINDOW_PACKETS`（64， 结构决定）。理由见
`configuration_reference.md` 与第 11 节 ADR。

### 8.5 候选清单（暂不暴露，出现明确需求再加）

`JB_ADAPTIVE_FALL_RATE_SLOTS_PER_SEC`（恢复速度）与 `JB_ADAPTIVE_RISE_DWELL_MS`（峰值保持窗口）有价值， 但当前只在"恢复太慢 /
target 抽动"类问题上才会想动；旋钮一次加太多会让归因变难。真遇到再加， 加的时候照第 8.1 节的模式同步 C API 与文档。

## 9. 调参与排障 playbook

完整"症状 → 先看哪行日志 → 动哪个旋钮"表在 `modules/observability.md`。这里给决策顺序与按环境的推荐起点：

1. **先默认跑**，看 `target p50/p95`、`underrun_ratio`、`drop_duty`、听感；
2. **先分清缺口的性质**：`JitterEstimator stall:` 刷屏说明链路在断流 —— 那不是 target 能救的；
   `network stall` 与 `stall_peak` 一起看，判断是"抖动超出预测"还是"stall 尾部被门剔除"；
3. **再动对应的一项**：抖动看尾部 P99（`tailm`/`p99`/`tsamp` 三列，第5.4节）；stall 尾部看 `--jb-stall-peak-cap` / `--jb-stall-decay`；
   反馈是否在起作用 → `--jb-underrun-penalty 0` 对照；怀疑分位数本身 → 同 trace 回放（`SameTraceBoundsHold`）对照；
4. **最后才动容量**：`--jb-capacity` 是延迟与内存的主刻度，改它会同时改变结构上限与整组水位带。

### 9.1 按网络环境的推荐起点

**默认值是按"家用 Wi-Fi + 同链路有下载"定标的**。其它环境从下表的组合起步， 跑 5~10 分钟看三个验收指标——
`underrun_ratio < 0.1%`、`drop_duty < 0.5%`、`target p95` 稳定不抽动—— 不达标再按上面四步微调。 换算基准： **默认档（48kHz /
stereo / F32）1 槽 = 2.0ms（PCM 默认，F=96）**。⚠️ **F 随打包时长变化**（PCM 2ms / Opus 5ms，显式 F 还可不同），
换格式时每槽毫秒数要按 `F / sample_rate` 重算，不要死记一个值。

**几何地板随回放设备而定，不再是固定的「4 槽」**：`几何地板 = ceil(回放 callback 帧数 / F)`
（= 一次 callback 吃掉几个包），`有效下限 = max(--jb-min-target, 几何地板 + 1)`（+1 包垫住到达相位）。
`--playback-buffer-frames` 默认 0 = 取设备的**最小**周期（`IAudioClient3::GetSharedModeEnginePeriod`
的 `min_period`），所以地板由设备决定。实测一台 Windows 机器：`default=480 fundamental=1
min=336 max=480` → 选中 **336 帧（7.0ms）** ⇒ 几何地板 2、有效下限 **3 槽 ≈ 10.9ms**。只有设备最小
周期本身就是 480 帧（10ms）时才是 4 槽 ≈ 14.6ms —— 那是**旧的默认情形**（当时 `frames_per_buffer`
硬编码 480）。实际取值会在启动日志里打 `geometric floor recalibrated from actual callback geometry`。

> **本节数据已按"发送端 pacing 修好之后"的环境更新**：现在发送端按 packet 周期摊平发包
> （见 `modules/server_audio_path.md`），稳态 J 从 3~5ms 降到 <1ms，剩下的到达异常几乎全是
> **stall（时间断流）**而不是抖动。因此无线场景的主旋钮是"盖住 stall 分位数"（`--jb-min-target`
> 按 p99 垫下限 + `--jb-stall-peak-cap` 给余量），不是放大量化系数——后者在重构中已删除。

#### 有线 LAN（同网段 / 机房直连）

```text
（全部默认，不需要任何 --jb-* 参数）
```

J < 1ms、stall ≈ 0：margin 两项都很小，target 被有效下限接住，自然贴在该下限上（本机 3 槽 ≈ 10.9ms，随设备最小周期而变；见本节换算基准）——这已经是
当前几何下的最低安全延迟，再压会被地板无条件托底（ADR-3），压不动。若 LAN 上仍见欠载，那不是 JB 参数问题： 查 NIC
中断聚合、交换机缓存或发送端调度（先看 `catchup_drains`，见
`operations_and_troubleshooting.md` 第8.2节）。想验证"地板长什么样"可以看 `floor_bind=1`
是否恒成立（抖动项 < 地板时 target 钉在地板）。

#### Wi-Fi（家用 / 办公 / 软路由无线）

```text
--jb-min-target 9          # 主旋钮：盖住实测 p99 空隙（≈29ms → 9 槽 = 32.8ms）
--jb-stall-peak-cap 12     # 配套：给孤立断流留余量（= Android「Wi-Fi 稳定优先」档）
# 记忆衰减 10ms/s（空口拥塞是瞬时的，别为一次事故挂几分钟高水位）
# 拥挤 / 常开下载 / 同频干扰再往右一档（= Android「Wi-Fi 拥挤」档）：
--jb-min-target 12 --jb-stall-peak-cap 14
```

实测样本（软路由 AP，2 分钟 149 次 stall，零丢包零乱序）：空隙 **p50 20.4ms / p90 24.5ms / p99 29.2ms / max 41.7ms**
。选档方法就一句话—— **用 p99 定 `--jb-min-target`，不要用 max**：

```text
槽数 = 想覆盖的空隙时长 / (F / sample_rate)
例：p99 = 29.2ms、packet = 3.646ms → 9 槽 = 32.8ms
```

| 目标                 | `--jb-min-target` | 代价 / 收益                             |
|----------------------|-------------------|-----------------------------------------|
| 低延迟极限           | 6（21.9ms）       | 覆盖 p50；p90+ 的空隙会变成 concealment |
| **稳定优先（推荐）** | **9（32.8ms）**   | 覆盖 p99，欠载接近零                    |
| 恶劣环境             | 12（43.8ms）      | 覆盖更差的分位，固定延迟明显增加        |

Android 高级页的四档与上表对齐：**「LAN」= 5 槽**（有线 stall ≈ 0，只比 core 默认多一层保险）、
**「Wi-Fi」（默认）= 7 槽（+ 断流应对余量 10 槽）**（落在上表"低延迟极限 6"与"稳定优先 9"之间：
盖 p90、不盖 p99）、**「Wi-Fi 稳定优先」= 9 槽（+ 断流应对余量 12 槽）**、
**「Wi-Fi 拥挤」= 12 槽（+ 断流应对余量 14 槽）**——从左到右依次覆盖更好的分位，
代价是网络好转时水位下探的空间逐档收窄。
（「断流应对余量」即 `--jb-stall-peak-cap`，stall 峰值项的上限；不要与容量决定的结构上限
`2/3 × 容量` 混淆——后者在 App 的 hint 里写作「上限」。）

> **Wi-Fi 档与公网档的分界不在"下限"，而在"上限 + 记忆"**：两档下限同为 12 槽（44ms），
> 但 Wi-Fi 拥挤保持容量 30（结构上限 20 槽）与 10ms/s 的记忆衰减，公网抬到容量 60
> （结构上限 40 槽）并把衰减放慢到 5ms/s（= 全局默认）。理由是事故性质不同：**空口拥塞是瞬时的**
> （重传、AP 排队，一次几十毫秒），不该换来几分钟的高水位；**公网 / VPN / 蜂窝的断流是稀疏但反复的**，
> 值得记住更久、并给持续抖动留更大的上限。拥挤档的余量因此只比稳定优先高 2 槽，而不取公网档的 16
> ——那是"记住更久"才配得上的余量。

> **选档前先离线验证**：`aqua_jitter_buffer_tests --gtest_filter=*ScenarioTable*`（见
> `testing.md` 第4.1节）按真实控制律给出该链路下 target 的落点、静音占比与最长连续断流，
> 比现场试错快得多；投产前再用 `--jb-trace` + `--log-file` 采一份现场到达节奏回来重放。
> 注意 p99 是**滑窗分位数**：一次 2s 断流会以 stall 峰值项（封顶）的形式挂住约 370s
> （见 `testing.md` 第4.2节），此时 target 不代表链路常态。

只靠 stall 峰值项（`--jb-stall-peak-cap`）也能把 target 抬到 11~12 槽（= 默认 cap），但那是"事后补课"： stall 先发生、target 才涨、中间那几次就是欠载与
concealment。 **直接抬 `--jb-min-target`
是把下限预先垫到位**，这才是无线链路上欠载归零的原因。Android 对应 `WIFI_SMOOTH` 档。

#### 公网 / 跨地域（WAN、VPN、4G/5G）

```text
--jb-capacity 60 --jb-min-target 12 --jb-stall-peak-cap 16 --jb-stall-decay 5
```

逐参数作用：

- `--jb-capacity 60`（默认 30）：公网抖动峰峰值大，先买够吸收余量——结构上限随之为 `2/3×60` = 40 槽（146ms），是给 target
  留的上升空间；内存代价 ≈ 86KB，可忽略。
- `--jb-min-target 12`（出厂默认 3；有效下限 = max(12, 地板+1) = 12 ≈ 43.8ms）：WiFi 日常 20~50ms 断流下几何地板（2~4 槽）太薄， 与其每次欠载后靠
  penalty 一槽一槽补，不如直接把地板抬到位——它只抬下限，不影响上限。
- `--jb-stall-peak-cap 16`（全局默认已上调到 12 = 44ms）：公网 50~60ms 档的到达间隙是常态而非事故，cap 16 ≈ 58ms 让
  峰值项对这档继续线性响应，而不是饱和后全推给反馈闭环。
- `--jb-stall-decay 5`（**现已是全局默认**，此处保留是为说明公网为什么需要它）：stall 稀疏、间隔大，衰减更慢才能在两次 stall 之间仍"记得"
  上次的教训，避免每次回落到底再重新交学费。
- concealment 保持开（默认）：公网必有真丢包，repeat-last + 淡出比硬静音耐听得多。

#### 高丢包 / 弱网（移动网络边缘、拥塞 AP）

```text
--jb-capacity 80 --jb-min-target 8 --jb-stall-peak-cap 16 --jb-stall-decay 5 --jb-underrun-penalty 2
```

在公网组合的基础上：

- `--jb-underrun-penalty 2`（默认 1）：单包丢失只把到达间隔拉到 ~2 个包周期，远低于 stall 门（5），
  峰值项对散点丢包基本失明——只能靠欠载反馈闭环补偿；步长翻倍让下限抬升跟得上丢包率，累计上限 6 槽 封顶，不会失控。
- `--jb-capacity 80` / `--jb-min-target 8`：loss 与 reorder 都需要更深的环来吸收；若日志里 `cap_bind=1`
  成为常态，说明 target 长期贴结构上限，继续加 `--jb-capacity`。

#### 低延迟优先（游戏语音、实时连麦）

方向相反：先 `--jb-capacity 16`（结构上限压到 10 槽 ≈ 36.5ms），`--jb-min-target` 保持默认让 target 有 下探空间，
`--jb-stall-peak-cap 4`（15ms，stall 尾部只买最小保险）。这是 **用抗抖动换延迟**——
`underrun_ratio` 上升到 0.5% 以内、靠 concealment 兜住听感即达标；超过则说明该链路配不上这个延迟目标， 回到上一档。

#### 回补 burst 型风暴（hold storm：黑洞后几十包一起到）

症状与上面几档都不同：`gap=0`（零丢失）、`stall` 刷屏、`busy` 拒绝暴涨、短时间内几十次
reanchor——包没丢，全在黑洞结束后背靠背涌到，ring 装不下。2026-09 WLAN 拔线风暴实测：
~250ms 黑洞（≈68 包）每 ~0.45s 一次，30 槽 ring 上 REANC=51、busy≈850。

```text
--jb-capacity 120     # 主旋钮：装下整个回补 burst（68 包 < 120 槽）
# --jb-min-target 不用动：target 是 penalty 地板驱动的（≈10 槽），与容量无关
```

离线证据（`StormCapacitySweep`，kStormBurst 行）：cap30 → REANC 26、BUSY 595、und 53.7%；
cap120 → REANC/BUSY 归零（burst 被 DROP 修剪吸收）、und 46.3%，而 target 全程钉在
penalty 地板 10（36.5ms）——**大 ring 在这里只买 headroom 不买延迟**，因为 target
是地板驱动的。这与"纯丢失型风暴加容量逐字无效"（同表 kStorm 三行相同）是同一结论的两面：
容量只决定"装不装得下"，不决定"想要多少水"。

 判读要点：先分清风暴的性质——`gap>0` 是丢失型（调 margin/penalty），`gap=0` + `busy`
 涨是回补型（加容量）。回补型也可用 `--jb-trace` 采一份现场到达节奏，用
 `AQUA_JB_TRACE` 环境变量喂回放 harness（`SameTraceBoundsHold`）做同 trace 验证。

## 10. 实验复现矩阵

每一行是一个可独立复现的 CLI 组合，用于分离控制律各项的贡献或复现已知症状。全部以双机直连 + `--log-level debug`

+ 两个调试宏开启的 debug 构建为基线，观察对象是 `TargetController` / `JitterEstimator` 日志与 1s diag 行。

| #   | 目的                         | CLI 组合                                        | 预期与判读                                                               |
|-----|------------------------------|-------------------------------------------------|--------------------------------------------------------------------------|
| E0  | 基线                         | （默认参数）                                    | target 在 4~7 槽区间随 tail/stall 浮动，`busy = 0`，`underrun_ratio < 0.1%` |
| E1  | 关自适应（固定模式对照）     | `--jb-fixed-target`                             | controller 不创建，无 `TargetController` 日志；target 恒为构造比例值     |
| E2  | 只要预测项                   | `--jb-stall-peak-cap 0 --jb-underrun-penalty 0` | `src=tail_p99` 恒成立；stall 后 target 不再被峰值项抬起                  |
| E3  | 只要峰值项（观察项，无需 CLI） | 干净链路 + 一次孤立 stall                     | 干净时 `floor_bind=1`；stall 后 `src=stall_peak`（尾部项不够高时峰值接管） |
| E4  | 只要反馈项                   | `--jb-stall-peak-cap 0`                         | 欠载前 target 贴地板，欠载后按 `penalty` 逐步抬升（只抬可闻欠载）        |
| E5  | 关 stall 剔除（裸 RFC 3550） | `--jb-stall-threshold 0`                        | 每次断流的间隔都进 J，J 与 target 被历史事故抬高后缓慢回落               |
| E6  | 峰值永久保持                 | `--jb-stall-decay 0`                            | 一次大 stall 后 target 长期钉在高位（复现"钉高位"症状）                  |
| E7  | 峰值为"历史最坏"             | `--jb-stall-peak-cap 100 --jb-stall-decay 0`    | 极值：target 直接被推到结构上限，观察 `cap_bind=1` 与 `busy`             |
| E8  | 峰值项不设上限               | `--jb-stall-peak-cap 100`                       | 孤立大 stall 买入大额延迟债务 → 随后 DROP 还债（`drop_duty` 冲高）       |
| E9  | 关掩盖（听感对照）           | `--jb-no-conceal`                               | 缺帧直接静音；A/B 判断 repeat-last 是否盖过静音（同时把 penalty 口径切回旧行为） |
| E10 | 更保守（抬地板）             | `--jb-min-target 9`                             | target 钉 9（32.8ms），DROP 抖动归零；干净链路欠载仍为 0                |
| E11 | 更激进（压地板）             | `--jb-min-target 3`（默认）                     | target 贴有效下限（随设备 2~4 槽）；DROP 抖动被 conceal/crossfade 吸收   |
| E12 | 结构性上限的实测证据链       | `--jb-min-target 25 --jb-capacity 30`           | 下限被结构上限夹到 20（`cap_bind=1`）；继续抬 min-target 不再涨          |

## 11. 设计决策记录（ADR）

每条只写"为什么这么定、否决了什么、有没有实测证据"。

**ADR-1：base_delay 不进控制律。**
estimator 的 base 是 anchor 相对的 transit 累积最小值，构造上恒 ≤ 0（首包 anchor 使 transit 起点为 0，只取 min）， burst
发包下实测 -6 ~ -15ms，正贡献路径是死代码。target 的物理意义是"该持有多少已到达的数据"，不是网络单程延迟， 把底噪算进 buffer
budget 是概念错误。base / transit 保留在诊断输出（观察路径漂移仍有价值）。

**ADR-2：目标上限是 `2/3 × capacity` 而不是 capacity 本身。**
水位带随 target 等比放大（`warning_high ≈ 1.5 × target`）。target 顶到 capacity 时整条高水位带落到 ring 之外、 DROP
机制失效；consumer 把 lead 顶满 ring 后新到的包全部撞上未消费槽位被 slot-busy 拒收——人为造洞，consumer 再在洞上欠载。
**实测（极端 gain）：`busy ≈ 25% rx`、`underrun ≈ 30%`，UDP 零丢包但声音全破。** 上 1/3 留给 抖动吸收，与固定模式的 0.6
target / 0.9 ceiling 是同一结构。

**ADR-3：几何地板无条件托底，`--jb-min-target` 只能抬高。**
一次 playback callback 消耗 `ceil(callback_frames / F)` 个包；`target ≤ 地板` 意味着"每个 callback 必然把 JB
抽空"，这是结构性不可能，与抖动无关。 **实测：2 槽在 F=175（3.646ms）链路上正好落在欠载悬崖之下（16.6% 欠载 + 25% 丢帧），3
槽归零。**
因此有效下限 = `max(--jb-min-target, 地板 + 1)`，旋钮压不下去。

**ADR-4：死区恒为 0。**
死区与"跌侧不限死区、一路 grind 到底"叠加会产生 **永久偏移**：跌到 desired 后，desired 回升量 ≤ deadband 被吞掉， target
永远停在 desired−1（实测 target 卡 2 而 desired = 3，对应 16.6% 欠载 + 25% 丢帧）。阻尼由跌侧限速提供， 不在这里加死区。

**ADR-5：stall 峰值项加 cap（soft/hard 两区制），而不是只靠衰减。**
stall 是"已经发生的恢复风险信号"，不是新的 steady-state 延迟要求——一次 60ms+ 的孤立 stall 不该买入十几槽的 延迟债务。
**实测：59.6ms stall → target 7→17，随后 17 次 DROP / 49 skip_slots 的还债风暴。** 加上限后
`min(峰值/包周期 + 余量, cap)` 线性增长再饱和，本身就是 soft/hard 两区制，不需要第二个显式阈值；
衰减速率决定"封顶后的高位挂多久"，cap 决定"最多推多高"，两者分工不重叠。

**ADR-6：stall 门阈值取 5 个包周期。**
burst 发包的正常串间间隔约 2.7 个包周期，留近一倍余量；35ms 级及以上的真 stall（双机实测 35~170ms）稳稳落在
线外。阈值必须严格大于串间间隔，否则会把正常发包误判为 stall。`≤ 0` = 关检测，作为"stall 剔除到底有没有用"的 唯一 A/B 手段保留。

**ADR-7：欠载反馈抬下限，不加到 margin 上。**
尾部分位数覆盖不了随机尾部与丢包；反馈项补这个洞。抬下限而非加 margin 的理由：尾部项已经很高时
不重复放大；而预测项失算时下限才真正起作用。它是安全网不是主力，干净链路上恒为 0。
**ADR-8：可闻才计罚。**见 第5.3节（select_penalty_events）：concealment 能盖住的孤立短缺口不买延迟，只有掩盖封顶溢出才抬地板。

**ADR-9：concealment 只做"整包重复 + 增益表淡出 + 只衰减能量匹配 + 静音封顶"，不做 late 插入。**
连续掩盖上限 5 包（≈18.2ms @F=175/48kHz）。**上限与淡出速率是成对改的**（2026-10）：
`JB_CONCEAL_FADE_CURVE = 0` 已由每槽 -6dB 放慢到 -3dB，所以 5 包增益是 1.0 / 0.71 / 0.50 / 0.35 / 0.25，
总衰减仍是 -12dB（= 旧版"3 包 × 每槽 -6dB"的结尾响度）——**同样的结尾响度，多出两包可闻的淡出**。
两条必须一起动：旧曲线下第 4、5 包只剩 -18dB / -24dB，只抬上限等于买了两包听不见的尾巴；
只减速不抬上限，第 4 包又会被硬切回静音（那正是旧版听感"卡碟"的来源）。
淡出速率刻意不做成参数（区间窄，暴露出去只会制造误调）：本阶段只提供曲线**选择**
（指数 / 等功率余弦），要换速率就改 `buffer_config.h` 的公式，并用耳朵验收。
注意本值同时是 penalty 的可闻口径（ADR-8）：抬高它 = 同长度缺口少计罚 = target 抬升更慢。late 包继续 drop，只记
`late_useful_packets` 潜力（落后播放头不超过 conceal 窗口 = 到达时对应槽还在被掩盖，插入即有用）——本阶段不改变
播放时间线，把"要不要接 late"留给数据决定。

**ADR-10：controller 事件驱动，不加 timer。**
见第 2 节推论 1：真断流期间没有可控对象，冻结的状态是对网络的最后可用估计；按墙钟继续衰减会丢掉这份信息。 恢复后第一个包立即刷新。

**ADR-11：诊断必须能回答"target 为什么不动"。**
只打"变化量"的日志无法区分"desired 真的等于 current"与"被 dwell/限速按住"，7↔8 抽动类问题就卡在这里。 因此 controller 结算
`path` 与 `last_desired()` 并做 **事件驱动 + 稳态节流**双档日志；实现与点位见
`modules/observability.md`。

## 12. 已验证的边界与已知限制

**已验证（有实测证据）**：

- 干净有线链路：`J` 收敛后 target 落到地板附近，`underrun_ratio` 归零；
- 下载拥塞（周期性中小 stall ≈2.7 次/s）：峰值项保持反应，target 稳定在 6~8 槽，`underrun_ratio ≈ 0.001`；
- 单次大 stall：峰值项经 cap 限幅，target 上冲有界，欠载由 penalty + concealment + reanchor 分段接管；
- 极端 gain：被 `2/3 × capacity` 接住，`cap_bind = 1`，不失控（但此配置本身是病态，见 ADR-2）。

**已知限制**：

- `underrun_ratio < 0.1%` 的预算只对无损无 stall 稳态成立；有丢包/断流时它是链路度量，不是控制器缺陷；
- `capacity = 4` 时整除后 `warning_low == normal_low`，阶梯填充带消失，`decide` 退化为更积极的 hold-fill （行为安全，但不是设计意图）；
- 断流期间 controller 状态冻结（ADR-9 的推论）：若断流长到绕过 concealment 与 reanchor 的兜底能力， 短暂静音是预期行为；
- AAudio 后端无 `frames_per_burst` 语义，几何地板依赖 `pull_playback` 的实际 callback 观测校正， 首回调到达前的起步窗口用的是请求值口径。

## 低 target 的高侧绝对余量（2026-11-09 实测后补）

四个水位带是**相对 target 的比例带**：`normal_high = target × (0.80/0.60) ≈ 1.33 × target`。
target 大时没问题；target=3 时它只有 **4 槽**，比 target 高 1 槽。而服务端的 capture block
是 10ms 一个批次（≈2.7 个包），接收端 lead 天然以这个步长起伏——于是一次突发就跨过
`normal_high`，控制器进入 DROP，且因为 lead 被突发顶回原处而**反复进入**：

```text
实测（同机环回，target=3，25s）：
  86 次 DROP 决策，95 槽音频被跳过（≈1.3%），随后 9 次欠载
  日志形状：DROP enter lead=5 normal_high=4 target=3 step=1  ×86
```

修正：高侧带取 `max(比例带, target + 2)`（`warning_high` 再 +1），但只在容量装得下时
生效（`target + 余量 + 1 <= capacity`，小容量保持原行为）。这样控制器容忍 block 级
突发，而不是追着突发裁剪。

```text
同一测试条件（25s，PCM）：
  修正前：DROP 7 次 / 跳过 95–102 槽 / 欠载 9
  修正后：DROP 1–2 次 / 跳过 8–18 槽 / 欠载 3–4
```

这不是终点：根因是**服务端的 pacing 在队列排空时重置时刻表**，导致 block 内被摊平、
block 之间仍成串到达（`arr≈3–4.5 包周期`）。真正的修法是按媒体时间排程（S4/S5 之后）。

## 观测链必须从每一条传输进来

`JitterEstimator` 的输入是"RTP 头 + 到达时刻"。它天然住在传输层到 JB 的那条边界上，
所以**每新增一条传输都必须接这条链**——漏接的后果不是"估计略差"，而是自适应控制器
整个不工作（`p99=-1`、`desired=0`、target 冻结在地板），并且从诊断上看不出来：

```text
TCP 媒体通道首版：tsamp=0  p99=-1  target=3(地板)  12s 内 302 次欠载 / 6.2% 掩盖帧
接上观测链后：    tsamp=2048 p99=2.0ms desired=4   自适应回路恢复
```

实现上 `ClientRuntime` 持有 observer，各传输各持一份（互斥使用，不共享可变状态）。
## 结构下限必须同时覆盖"消费粒度"和"生产粒度"

`geometric_floor_slots` 原来只算 `ceil(pull_frames / F)`：一次 callback 要吃几槽。
这个口径缺了一半——真正的约束是：

```text
缓冲 >= 一次消费（pull）  +  一批生产（采集块）
```

实测（48k / F=175 / pull=336 / 10ms 采集块）：只算 pull 得 2 槽，硬下限 3 槽（10.9ms），
结果 DROP 59 次/s 把水位按住，播放头消费比生产快 ~20%，每 40ms 饿死一次，6.2% 输出是
掩盖帧。把采集块算进来（2 + 3 - 1 = 4，硬下限 5 槽 = 18.2ms）后，TCP/UDP 两侧欠载与
掩盖**同时归零**。

诊断上的教训：1Hz 的水位快照会说谎。`lead=6` 是采样瞬间，掩盖发生在 `lead=0` 的拍上。
逐 pull 的 JBP trace 才是判定依据——"有数据却短读"这种结论必须先看那一拍的 lead。
