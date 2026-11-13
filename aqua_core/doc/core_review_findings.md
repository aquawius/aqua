# Core 自审清单（逐模块）

本文件是本轮"逐模块自审 `aqua_core`"的**账本**：每发现一处问题就登记在这里，
修掉的写提交号，未修的写清位置与判据。目的是让这项工作不依赖会话记忆——任何人接手
都能从最后一节继续。

纪律：每个模块一轮 —— 读代码 → 登记发现（P1/P2/P3）→ 修 P1 → Windows 构建 +
全量回归 + Android native 构建。**GUI 不在本轮范围。**

## 已完成（按模块）

### audio/format — 采样率转换器

| 级别 | 问题 | 状态 |
|---|---|---|
| P1 | 调用方丢弃 `consumed_frames`，未消费输入静默消失 | `e32c4c4` 记账 + 首次告警 |
| P1 | `output_frames_for` 文档说含余数、实现是 floor（44.1k/88 → 95 而非 96） | `e32c4c4` 改正 + 回归测试 |
| P1 | 非 identity 且无句柄时**静默直通**（44.1k 当 48k 播） | `e32c4c4` 改为产出 0 帧 |
| P2 | speexdsp 返回码被 `(void)` 丢弃，失败时长度不可信 | `e32c4c4` 失败报 0/0 |
| P2 | `measure_latency()` 适用比率范围未写明（8k→48k 的 6× 不够） | 未修（注释级） |
| P2 | `channels > 8` 拒绝无依据注释 | 未修（注释级） |

### audio/buffer — 抖动缓冲与速率控制

| 级别 | 问题 | 状态 |
|---|---|---|
| P1 | `StreamResampler::push_*` 按**请求**帧数推进写游标 → 未写入的旧样本被当新音频播 | `b33f5fa` 按实际拷入整帧推进 |
| P1 | `AudioBlockRing::read` 只校验一次窗口，拷贝期间被写者绕回覆盖 → 撕块被当正常数据 | `dcbc54f` 拷后复查，冲突则丢弃 |
| P2 | `StreamResampler` 输入耗尽时**直流保持**到回调结束（"噗"声） | 未修：改淡出会动 `PlayoutBench` 偏斜基线，需单独评估 |
| P3 | `energy_silence_ms_` / `real_ms_ema_` 里 `ms` 是 **mean square** 而非毫秒 | `0919147` 改名 `msq` + 声明处注明 |
| P3 | `stall_significant_ms` 负值被映射成 0 → 门限恒真（**最激进**而非默认） | `80568be` 与相邻参数统一为"负值=默认"，NaN 也落默认 |

### audio/packetizer · audio/queue

| 级别 | 问题 | 状态 |
|---|---|---|
| P2 | `StreamPacketizer` 构造期把 0 几何替换成 1 → "每包 1 帧"（44.1k 下 4.4 万包/秒） | `120816a` 非法几何返回 0 包 |
| ✅ | `AudioPacketizer` 几何校验、`discard_pending`、`reset` | 无需改动 |
| ✅ | `StreamPacketizer::next` 掉队重对齐与读失败重试 | 无需改动 |

### audio/capture

| 级别 | 问题 | 状态 |
|---|---|---|
| P1 | 跟随默认设备失败会耗尽共享预算并置 **Fatal** → 一次插拔耳机停掉健康会话 | `b65aaf6` 拒绝跟随但不致命，窗口重置 |
| P3 | `CaptureTimeline::last_gap_ns()` 从不进诊断（换设备补的 100 ms 空洞不可见） | `4126adc` 渲染为 `capture{ tgap=… }` |
| ✅ | 空洞表达：推进 `next_timestamp_` + 丢弃 pending 半帧（`capture_timeline.h:78-89`） | 正确，非 bug |

### audio/playback

| 级别 | 问题 | 状态 |
|---|---|---|
| P1 | PCM 缺槽**首块满幅重复上一槽** → 网络抖动时"嘟" | `820dc41` 整槽淡出到静音 |
| P1 | 服务端把空洞补进时间戳、序列仍连续 ⇒ 客户端不重锚，两段相差 100 ms 的音频被拼接 | 见下"时间线跳变"三连 |
| P2 | store 路径缺少外部重锚入口，时间线跳变**无法被处理** | `f872e07` 新增 `PlayoutController::request_reanchor` |
| P3 | 速率执行器注释称"Opus 也启用"，与下方闸门（仅 PCM f32/s16）矛盾 | `3b9471d` 按代码事实改正 |

时间线跳变三连（同一 P1 的三步，便于分步验证）：
`e3362b2` 观测（序列连续但 Δts ≠ frame_count）→ `03a92ee` 枚举 `TimestampJump`
→ `f872e07` 接线并推动播放头；测试 `65d7924`（含冷却）。

### audio/devices

| 级别 | 问题 | 状态 |
|---|---|---|
| ✅ | "无信息"（Android 合成条目）vs "真零设备"的区分、排序去抖、无信息时不清基线 | 质量高，无需改动 |

### net/control

| 级别 | 问题 | 状态 |
|---|---|---|
| P2 | TCP 媒体通道：能力位仍在 `kKnownMask` 里宣称支持 | `d529969` 位号退休（保留不复用） |
| P2 | `MediaSubscribe` 仍**真的进入推送模式**并返回 OK（对端等永远不会来的帧） | `4a84959` 明确拒绝并说明原因 |
| P3 | `StatusCode::UnsupportedVersion` 声明了但**从未发出**（版本不匹配直接关连接） | `2cdf742` 在声明处注明 |
| ✅ | `Reader` 越界防护、定长 body 缓冲（抗长度前缀攻击）、单一在途写、帧头 magic/版本/长度校验 | 无需改动 |

### net/udp

| 级别 | 问题 | 状态 |
|---|---|---|
| ✅ | `FrameAssembler` 槽生命周期：完成后**不能**清槽（payload 指向槽内缓冲），刻意保留 | 设计正确 |
| P3 | `evicted_` 可能回收**已交付**帧的槽 → 计数上升 ≠ 丢帧 | `80e6bfe` 在计数点注明 |
| P2 | `rx_audio_missing_frames` 实际统计 **datagram** 缺口（分片下一帧占 N 个 seq） | `3d3dacf` 注明口径；**重命名待办** |

### runtime

| 级别 | 问题 | 状态 |
|---|---|---|
| P3 | `take_diagnostics_snapshot` 的锁注释用"调用方只有 C API 两处"做安全论证，实际已有约 10 处（每个分组 getter 一次） | `09950bd` 改为陈述真正的不变量 |
| ✅ | 该函数持 `lifecycle_mutex_` 保护 `playback_` 与设备 id 字符串；临界区只拷贝、不回调、不嵌套 | 正确 |

> 待查：同一临界区内跨字段一致性（`lead_slots` 与 `target_slots` 来自不同原子，
> 是否可能出现"lead > capacity"这类物理上不可能的组合）。

## 未修（按优先级）

1. **`rx_audio_missing_frames` 重命名/改按帧统计**（`udp_client.cpp:276`）
   —— 四层联动（snapshot / 渲染 / JNI / Kotlin），建议改为按 `frame_index` 缺口统计。
2. **`StreamResampler` 输入耗尽时的直流保持**（`stream_resampler.cpp:136`）
   —— 改淡出会改变 `PlayoutBenchTest.SkewIsCorrectedByTheRateActuator` 的收敛曲线，
   需先决定"基准是否应该随行为更新"。
3. **`UnsupportedVersion` 真正可发** —— 需要 `parse_header` 区分 magic / version / length
   三种拒绝，上层才能在版本错时回 `Error` 再关连接。
4. **三个退休消息的编解码死码**（`MediaSubscribe`/`MediaReady`/`Media`）
   —— 编号必须保留；删除时按"编号保留 + 明确拒绝"处理，**不要**从枚举里抹掉。
5. `measure_latency()` 适用比率范围、`channels > 8` 的依据（注释级）。

## 未审模块

`runtime`（`server_runtime` 1535 行 / `client_runtime` 2319 行 / dispatcher）·
`session` · `diagnostics` · `c_api`（capi + jni）· `logger` ·
`net/udp` 其余（`network_frame` / `udp_client` 其余 / `udp_server` / `udp_transport`）·
`net/address` · `audio/public`。

## 方法教训

- **每步构建 + 全量回归**。有一次跨 4 文件连改 4 步才跑回归，结果 251 项失败、无法定位，
  只能整体回退（详见 `4a84959` 的由来）。此后改为"小步 + 立刻验证"。
- **退休协议的编号不可复用**：能力位、消息号一旦被旧对端使用过，就永久保留。
- **"未知"与"零"必须可区分**：诊断里的 `—`、`estimatorBaseSet`、`tgap` 都是同一个原则。
- **名字会骗人**：`ms`（毫秒 vs 均方）、`missing_frames`（帧 vs datagram）、
  "elided/evicted"（回收 vs 丢弃）都实际误导过判断。
