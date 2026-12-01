# Aqua 诊断

本文说明 Aqua 的诊断**采什么、怎么显示、从哪里读**：聚合快照的分组与字段、CLI 的
`po{}` 等渲染键、延迟账本、C API/JNI 暴露边界、日志点位与调试开关。

数值默认值、上限和策略常量不在这里复写，统一见 [configuration.md](configuration.md)。
行为语义以 `aqua_core/include/aqua/diagnostics/` 与各组件头文件为准；本文只解释读法。

## 1. 输出面与节奏

### 1.1 CLI 每秒一行

CLI 的 server / client 各有一个独立诊断线程，每 `DIAGNOSTICS_SNAPSHOT_INTERVAL`
刷新一次快照并打一行。**这一行是 Info 级**，默认配置就能看到，不需要 `--log-level
debug`；`debug` 只额外提供启动期配置等明细，`trace` 额外提供逐包语料。

形状：

```text
Server diag: state{...} audio{...} capture{...} pktz{...} ring{...} dsp{...} net{...} sess{...} led{...}
Client diag: state{...} net{...} po{...} pb{...} stream{...} led{...}
```

- 每个块由 `SnapshotLine` 包成 `module{...}`；块内是空格分隔的 `k=v`。
- 块内容为空时不打印整个块；单个 source 抛异常时只丢该块，并在 debug 日志记一条。
- 诊断线程不占用网络 io_context：格式化与写控制台/文件发生在专用线程，
  避免同步日志在收发路径上制造周期性空隙。
- 控制面的终态裁决另有 500ms tick，与 1s 诊断节奏是两条独立节奏。

### 1.2 字段形态

- **仪表值**：直接显示，如 `capacity_slots=55`、`anchored=true`、`playout_state=drop_to_target`。
- **速率字段**：显示 `累计/窗口增量/每秒速率` 三段，如 `pull_calls=1200/60/59.8`。
  第三段才是速率；第一段是总计。首拍没有基线，显示 `T/0/0.0`；计数器回退时
  增量记 0，不出现负速率。
- 浮点默认 2 位小数，渲染点可按需指定精度（例如 `rate_ratio=1.00000`）。
- 布尔打印 `true/false`；枚举打印稳定短名（如 `playback_state=running`、`last_drop_reason=high_water`）。
- **嵌套组**：块内可以有 `name{k=v ...}` 形式的嵌套组（如
  `po{... source_clock{...} ... apply{...} hdrop{...}}`），表示"同一时刻的一组读数"；
  组内键与外层同名时（如 `target_slots`/`lead_slots`）各自独立近似，不要跨组混读。
- 数值为零不等于"没工作"：先看字段是累计量、瞬时量，还是"该机制未启用"的哨兵。

### 1.3 快照不是事务

`ClientDiagnosticsSnapshot` / `ServerDiagnosticsSnapshot` 是一次聚合读值：各字段是
独立 relaxed 原子近似值，**同一行内不保证来自同一瞬间**，也不保证彼此自洽。
它们只用于监控/显示，**不参与任何控制决策**。需要判断因果时，用同一秒内的多个
块交叉核对，或看日志点位的顺序，而不是把一行当成一次事务。

### 1.4 GUI 诊断存活

Server GUI 的运行时存活与诊断采集存活是两个标记。诊断线程异常时发布
`diagnostics_live=false` 与 `diagnostics_error`；服务可以仍在运行，但统计页、运行信息和
会话列表不得把最后一拍冻结值继续当实时读数展示。C API 的五组诊断共用 250 ms 缓存，
缓存 take + store 与 stop 清空使用同一 mutex，避免停止后旧快照重新填回缓存。

### 1.5 日志文本编码

日志 API 的输入契约统一为 **UTF-8**。Windows 平台错误不能直接记录
`std::error_code::message()` 或 `std::exception::what()`：Asio/系统错误的窄文本可能来自
ACP。调用方必须先经 `format_system_error_message()` / `format_exception_message()`
归一化，再用 `log_quote()` 写入结构化字段；前者用 `FormatMessageW` 转 UTF-8，后者对
`std::system_error` 从错误码渲染，并识别 Windows ANSI 异常文本；两者都失败时把非法字节
转义为 ASCII `\\xNN`，保证不会把乱码字节交给 UI/JNI。

GUI 的 `GuiLogSink → LogBuffer → ImGui/导出文件` 按长度透传 UTF-8 字节，不再猜编码；
JNI 返回边界用 UTF-16 显式转换后交给 `NewString`，不把 Modified UTF-8 当标准 UTF-8。
CLI 只对实际控制台设置 UTF-8 代码页；重定向到文件/管道时仍写 UTF-8 字节流。

## 2. Client 快照分组

字段契约在 `aqua_core/include/aqua/runtime/client_diagnostics_snapshot.h`，
`kDiagFormat = 2`（`state{diag_format=2}`）；Server 快照使用同一格式版本。
v2 变更：直通高水位 EWMA 接通（关环/u16 会话 `bl_ewma` 由恒 0 变活值）、服务端移除
`last_audio_error`、client net 块新增 `served=` 前导字段。下面按子结构列字段与读法。

### 2.1 生命周期与路由

| 字段 | 含义 |
|---|---|
| `state` | `RuntimeState`：Created/Starting/Running/Degraded/Stopping/Stopped |
| `playback_running` | 播放后端当前是否运行 |
| `playback_state` | `PlaybackState`：Inactive/Starting/Running/Switching/Fatal |
| `route_mode` | `RouteIntentOwner`：`follow_system`（None）/ `prefer_current`（Application）/ `preferred_device`（User） |
| `switch_result` | 最近一次切换事务的 `outcome` / `last_error` / `duration_ms` |
| `requested_device_id` | User 归属下的请求设备；空 = 无显式请求 |
| `switch_seq` | 切换事务序号，每笔事务 +1；UI 用它识别"又切了一次" |
| `stream.device_id` | 实际输出设备回读；部分平台可能为空 |

音频错误**不在快照里**（两端同一契约）：错误经 `last_audio_error()` 与
`audio_error_epoch()` 独立上报（epoch 变化检测 + 恢复清零语义），不要到快照里
找错误码。快照 = 组件状态，不承担错误传递。

### 2.2 `net`：UDP 数据面与 heartbeat

| 字段组 | 字段 |
|---|---|
| transport 计数 | `transport.rx_packets`、`rx_bytes`、`rx_errors`、`rx_unreachable`、`tx_packets`、`tx_bytes`、`tx_errors`、`tx_dropped`、`tx_enqueue_failures`、`tx_queue_depth` |
| 接收健康 | `transport.rx_consecutive_errors`、`transport.rx_last_error_code` |
| heartbeat | `heartbeat_ack_count`、`heartbeat_ack_misses`、`heartbeat_ack_age_ms`、`heartbeat_failed`、`heartbeat_handshake_send_attempts`、`heartbeat_ack_miss_events` |
| datagram 分类 | `audio_frames_accepted`、`rx_audio_sequence_gap_events`、`rx_audio_sequence_missing_frames`、`malformed_datagrams`、`unexpected_sender_datagrams`、`wrong_session_acks`、`audio_payload_mismatches`、`non_audio_datagrams` |
| estimator 观测 | `estimator_jitter_ms`、`estimator_base_delay_ms`、`estimator_transit_ms`、`estimator_transit_level_ms`、`estimator_transit_step_events`、`estimator_last_transit_step_ms`、`estimator_reordered_packets`、`estimator_duplicate_packets`、`estimator_late_packets` |
| 测试注入 | `injected_audio_drops`（仅 `--test-drop-audio-percent`，生产为 0） |

`net_ex` 追加：

| 字段 | 含义 |
|---|---|
| `net_ex.rx_consecutive_errors` / `rx_last_error_code` | 连续收包错误与原始错误码；`≥8` 且刚发生错误才表示进入退避 |
| `net_ex.estimator_packets` | estimator 观测包总数，是丢包率的分母 |
| `net_ex.estimator_gap_events` / `estimator_missing_packets` | estimator 自己的 seq 缺口事件/缺失包（与 `rx_audio_sequence_*` 是两套独立计数） |
| `net_ex.estimator_timeline_gap_events` / `_packets` | 源虚拟跳变事件/累计跳过槽，不是网络丢包 |
| `net_ex.markers_received` / `estimator_markers_noted` | 收到的时钟 marker 数 / estimator 收到的 marker 数 |
| `net_ex.estimator_marker_confirmed_skips` | marker 判跳变且影子启发式同意 |
| `net_ex.estimator_marker_heuristic_only_skips` | 无 marker、启发式会判跳变（marker 丢失信号） |
| `net_ex.estimator_marker_only_skips` | marker 判跳变但启发式漏判（非成比例） |
| `net_ex.estimator_base_set` | 底噪是否已确立；false 时 `base_delay=0` 不是"真为 0" |
| `net_ex.udp_address_from_sentinel` | 服务端通告通配地址、数据面复用控制面地址时置位 |
| `net_ex.udp_family` | 数据面实际族（0=未知，4=IPv4，6=IPv6） |
| `net_ex.learned_peer_endpoint` | 实际学到的对端 `ip:port`；空 = 还没收到回包 |
| `net_ex.estimator_loss_pure_events` | 纯丢包事件：`abs(diff) ≤ 2ms` |
| `net_ex.estimator_loss_early_events` | 丢包恢复包早到：`diff < −2ms` |
| `net_ex.estimator_loss_delay_events` | 丢包伴随亚阈延迟：`2ms < diff ≤ stall 阈值` |

三笔 loss 分账互斥，和等于 estimator 的 `loss_gap` 总账。只有 `loss_delay` 进入
tail/J 的控制相关净增量；`pure` / `early` 全排除。**这三项只进 CLI 渲染，不在
C API/JNI 字段里**（见 §7）。

### 2.3 `playout`：唯一持时窗口

| 字段组 | 字段 |
|---|---|
| 开关/几何 | `enabled`、`capacity_slots`、`packet_ms`、`anchored`、`play_sequence` |
| 前沿/代次 | `frontier`（已见最大扩展序号，含越窗拒绝）、`media_frontier`（已接受 u64 包最大 media_frame）、`epoch`（每次重锚 +1） |
| lead/目标 | `lead_slots`、`lead_ms`、`lead_p50_ms`、`lead_p99_ms`、`lead_over_double_target`、`target_slots`、`target_ms`、`init_target_ms`、`target_changes` |
| 开播 | `start_lead_ms`、`start_skip_ms` |
| 前向/重锚 | `forward_jumps`、`reanchor_count`、`last_reanchor_reason`、`reanchor_deficit_posts`、`reanchor_consecutive_posts`、`reanchor_fraction_posts`、`reanchor_suppressed_cooldown`、`reanchor_suppressed_gate` |
| 速率/耗时 | `rate_ratio`、`playout_age_ms`、`playout_age_p99_ms`、`playout_age_max_ms`、`e2e_ms`、`decode_mean_us`、`decode_p99_us`、`decode_max_us` |
| pull/缺失 | `pull_calls`、`pull_frames`、`pull_silence_frames`、`missing_slots`、`marker_slots`、`late`、`out_of_window`、`plc_slots`、`fill_slots`、`plc_fail_slots`、`decode_fail_slots` |
| 派生 | `underrun_ratio`、`fill_duty` |
| 设备重启 | `stream_restart_reanchors`、`render_gap_events` |
| 掩盖归属 | `conceal_source_slots`、`conceal_loss_slots` |
| 恢复状态机 | `drop_events`、`drop_frames`、`resync_events` |
| 决策输入/地板 | `arrival_gap_p99_ms`、`target_floor_ms`、`drift_ppm`、`drift_valid`、`bl_ewma_ms`、`rate_integral`、`drift_floor_ms` |
| 锁死归因 | `playout_state`、`play_floor_slot`、`arrival_ahead_slots`、`consecutive_oow`、`max_target_slots`、`target_headroom_slots`、`forward_reanchors`、`last_drop_reason` |
| 只观察 | `obs_rate_saturated`、`obs_late_deficit` |
| target trace（末尾追加） | `target_generation`、`rate_state`、`rate_saturated`、`last_drop_target_slots`、`last_drop_target_gen`、`last_drop_lead_slots` |

关键口径：

- `e2e_ms = playout_age_ms + 端点延迟`。端点延迟优先取后端自报值，没有时用输出
  缓冲帧数折算。它是"到达 → 出声"，**不含网络段**，也不是采集→出声。
- `arrival_ahead_slots` = `frontier − floor(media_frontier/F) − 1`，
  槽单位向下取整。稳态约 −1；`>0` 表示到达流领先内容前沿，是锁死最早期指标。
  仅 u64 有效；u16 冻结路径为 0 哨兵。
- `max_target_slots` 与 `target_headroom_slots` 由同一条 u64/u16
  守卫派生，不要写死某个会话的值；2ms/Opus 5ms 等不同 ptime 下它们不同。
- `play_floor_slot` 是 store 落地的 play floor，不是几何地板；
  `target_floor_ms` 是控制器持有的**几何**地板（control 线程几何校正写；不含
  `drift_floor_ms`，也不含 `--floor-target-ms` 的手工下限；手工下限仅 u64
  参与合成 `floor_ms`）。
- `conceal_source_slots` 与 `conceal_loss_slots` 是两类掩盖的归属计数；`missing_slots`
  是总缺槽。不要把 `conceal_*` 当成"恢复的样本"。PCM 的合成时长由 `pcm_fill_ms`
  （真实帧上限）决定，Opus 由 `max_plc_ms` 折槽决定；全局 `--disable-concealment`
  关闭时两路都不执行，缺槽只进 `missing_slots`/静音，不再进 `conceal_loss`
  （亚槽洞的静音兜底仍按旧口径计入 `conceal_loss`）。
- 掩盖 episode 的帧数/毫秒（`concealed_frames`/`conceal_elapsed_ms`）是 controller
  内部测试/诊断 accessor，**不是快照字段**；对外仍只有上面这些计数。

target trace（末尾追加，只观察）：

- `target_generation`：每次**实际** T 变更 +1（u64 帧级 / u16 槽级的 rise、fall，
  `--test-force-target-slots` 钉住值变化，以及 reset 把 T 重播种到不同值）。
  语义约定 **"target_generation 不变 ⇒ T 不变"**：诊断/日志用同一个
  `target_generation` 把快照、`event=playout.target_eval` 与 `event=playout.target_chg`
  串起来。构造后初始 T 不算变更（从 0 起），reset 不清零。
- `rate_state`：音频侧最近一拍速率环的控制动作（`0` normal / `1` freeze /
  `2` reset，即 `audio::RateLoopState`），由 `StorePlaybackStage` 按控制器
  Recover 状态映射；直通（rate_control=off）拍不更新，保持 `0`。
- `rate_saturated`：最近一拍速率倍率是否顶到当前路径限幅（u64 `max_ratio_u64`=±300ppm，
  u16 `max_ratio`=±1%）；是**瞬时**判据，与累计量 `obs_rate_saturated` 不是一个东西。
- `last_drop_target_slots` / `last_drop_target_gen` / `last_drop_lead_slots`：
  最近一次 DropToTarget 的动作现场——当时生效的 T 槽数、T 代次、动作**前**的
  lead（槽，与 `po.lead_slots` 同口径向上取整）；触发源仍看 `last_drop_reason`。
  只在 drop 拍更新，reset 清零（新会话）。

### 2.4 `source_clock`、`playout_decision`、`playback`、`stream`

`source_clock`（SourceClockTracker 快照，纯观测，不驱动播放）：
`valid`、`generation`、`frontier_media`、`exact_source_media`、`playhead_media`、
`gap_cause`（0 Unknown 1 Source 2 Network）、`source_silence`、`marker_media`、
`loss_events`、`late_deficit`。

`playout_decision`（回答"target 为什么是这个值"）：
`adaptive`、`fixed_target_ms`、`geometric_floor_slots`、`tail_p99_ms`、`tail_samples`、
`stall_events`、`stall_peak_ms`、`last_stall_gap_ms`、`arrival_interval_ms`。
`adaptive=false` 表示固定 target 模式（`--fixed-target-ms > 0` 或 GUI 的毫秒固定目标）；
此时 `fixed_target_ms` 是请求的毫秒值，自适应评估不运行。
**`desired` 与 `reserve` 不在快照里**：它们只出现在控制面日志
`event=playout.target_eval` / `event=playout.target_chg` 行（见 §8；
`AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG` 门控，**不需要**打开 RT 日志宏）。`playout_decision` 组本身仍不由
CLI 的 1s 行渲染；同一秒内的 `tail`/`stall` 输入以 `event=playout.target_eval` 行
（5s 网格 + stall 事件触发节奏）为准。

`playback`（ClientRuntime 自有统计）：`pull_calls`、`pull_frames`、
`pull_silence_frames`、`format_stage_overflows`。

`stream`（后端实际运行参数）：`backend`、`sample_rate`、`channels`、
`performance_mode`、`frames_per_burst`、`buffer_capacity_frames`、`callback_count`、
`current_padding_frames`、`xrun_count`、`device_id`。

`stream_ex`（引擎几何与端点时钟）：`engine_period_frames`、
`engine_period_min_frames`、`engine_period_max_frames`、
`engine_period_default_frames`、`engine_period_fundamental_frames`、
`engine_resampling`、`mix_sample_rate`、`mix_channels`、`buffer_size_frames`、
`output_buffering_frames`、`endpoint_latency_ns`、`clock_position_ticks`、
`clock_frequency_hz`。

`playback_ex`：`stale_events_dropped`、`empty_event_skips`、`catchup_frames`、
`catchup_frames_max`、`callback_frames`、`sample_rate_adjusted`、
`callback_cost_ns`、`callback_cost_max_ns`、`callback_overruns`。
`empty_event_skips` 不是 underrun（缓冲满 = 我们跑在设备前面）；
AAudio 不提供 `current_padding_frames`/`endpoint_latency_ns`，WASAPI 不统计 `xrun_count`；
App 对这些字段显示 `—`，不要显示成 0 测量值。
`catchup_frames` 远大于引擎周期才是"我们迟到了"；AAudio 的 `xrun_count` 才是
真正的欠载计数，两边语义不可互换。

`remote`（服务端通告的远端格式）：`sample_rate`、`channels`、`encoding`、
`bitrate_kbps`、`frame_count`。

### 2.5 `lead_trend`

`slope_ms_per_min`、`mean_ms`、`min_ms`、`max_ms`、`residual_std_ms`、`samples`、
`window_seconds`。采样至少间隔 500ms、窗口 180s、环容量 512；预滚期
（`play_sequence == 0`）不采样。CLI 只渲染斜率、窗口极值与样本数。正斜率 =
水位在长，负斜率 = 在缩；斜率与残差一起看，才能区分"时钟漂移"与"来回喘"。

### 2.6 Client 渲染键

```text
state:  state route switch_outcome switch_duration_ms switch_seq diag_format
net:    rx_pkts rx_bytes rx_errors rx_unreachable tx_pkts tx_bytes tx_errors
        tx_dropped_pkts tx_enqueue_failures tx_queue_depth heartbeat_ack_count
        heartbeat_ack_misses heartbeat_ack_age_ms heartbeat_failed
        heartbeat_handshake_sends heartbeat_ack_miss_events audio_frames_accepted
        audio_gap_events audio_gap_frames malformed_pkts unexpected_sender_pkts
        wrong_session_acks payload_mismatch_pkts non_audio_pkts
        estimator_jitter_ms estimator_base_delay_ms estimator_transit_ms
        estimator_transit_level_ms estimator_transit_steps
        estimator_reordered_pkts estimator_duplicate_pkts estimator_late_pkts
        estimator_pkts estimator_gap_events estimator_missing_pkts
        estimator_timeline_gap_events estimator_timeline_gap_pkts
        markers_received marker_confirmed_skips marker_heuristic_only_skips
        marker_only_skips estimator_base_set rx_consecutive_errors
        rx_last_error_code udp_family address_from_sentinel learned_peer
        injected_audio_drops estimator_loss_pure_events
        estimator_loss_early_events estimator_loss_delay_events
po:     见 §4
pb:     running playback_state err device_pull_calls device_pull_frames
        device_pull_silence_frames format_stage_overflows stale_events
        empty_event_skips catchup_frames catchup_max_frames callback_frames
        sample_rate_adjusted callback_cost_ns callback_cost_max_ns callback_overruns
stream: backend sample_rate_hz channels performance_mode frames_per_burst
        capacity_frames callback_count padding_frames xrun_count
        engine_period_frames engine_period_min_frames engine_period_max_frames
        engine_period_default_frames engine_period_fundamental_frames
        engine_resampling mix_sample_rate_hz mix_channels buffer_size_frames
        output_buffering_frames endpoint_latency_ns clock_position_ticks
        clock_frequency_hz remote_sample_rate_hz remote_channels remote_encoding
        remote_bitrate_kbps remote_frames
led:    dec_ms* store_ms ep_ms sum_ms tot_ms un_ms
```

渲染键大多与快照成员同名；`po` 的完整键表在 §4。数值字段的单位只在键上
（`_ms` / `_us` / `_hz` / `_pkts` / `_frames` / `_slots` / `_ns`），值里不再带单位或括号。

## 3. Server 快照分组

字段契约在 `aqua_core/include/aqua/runtime/server_diagnostics_snapshot.h`。

### 3.1 生命周期、格式、采集

| 字段组 | 字段 |
|---|---|
| 生命周期 | `state`、`capture_running`（音频错误走独立通道，见 §2.1 末尾） |
| 会话契约 | `audio_format`（会话格式/编码器输入）、`capture_format`（采集设备实际格式）、`codec`（会话主 codec）、`frame_count`、`allow_pcm_connection`/`allow_opus_connection`（实际广告能力）、`disabled_codec_detail`（次级 codec 被关闭的原因） |
| capture 计数 | `audio_events`、`packet_queries`、`packet_empty`、`packets_ready`、`get_buffer_success`、`callbacks`、`silent_callbacks` |
| 事件饥饿 | `quiescent_events`、`quiescent_ms`、`state`、`current_quiescent_ms`、`max_quiescent_ms` |
| 时间线缺口 | `last_resume_gap_frames`、`last_timeline_gap_ms`、`timeline_skipped_frames` |
| 重采样丢弃 | `resample_dropped_frames`（采集输入帧；正常为 0，控制线程按 5 秒节流告警） |
| 吞吐 | `captured_frames`、`captured_bytes` |
| packet 形状 | `packet_frames_last`、`packet_frames_min`、`packet_frames_max` |
| 端点几何 | `endpoint_buffer_frames`、`stream_generation`、`position_epoch`、`pos_valid`、`position_invalid_events` |
| WASAPI 时钟探针 | `first_device_position`、`last_device_position`、`first_qpc_ns`、`last_qpc_ns`、`first_position_captured_frames`、`last_position_captured_frames`、`first_position_steady_ns`、`last_position_steady_ns` |
| 事件归属 | `stale_events_dropped`、`stale_state_events_dropped`、`data_discontinuity_events` |

`resume_gap_frames` 是采集后端报的"恢复欠账"，`timeline_gap_ms` 是 CaptureTimeline
按 QPC 补进时间戳的空洞，`timeline_skipped_frames` 是同一事件跳过的采样帧数；
三者不同源，不能相加解释成一次事件。
WASAPI 时钟探针只能在同一 `stream_generation` 与 `position_epoch` 内比较；
`pos_valid=false` 时 0 不代表无数据。

`audio_format` 是会话格式（PCM 时就是线上格式；Opus 时是编码器的 PCM 输入），
`capture_format` 是采集设备实际打开的格式。Opus 会话固定 48kHz，但设备可能是
44.1kHz：采集块、端点、恢复欠账与重采样丢弃按 `capture_format` 换算毫秒；
`timeline_skipped_frames` 属于重采样后的会话时间线，按 `audio_format` 换算。
把这两类帧混用会得到约 8.8% 的偏差。`codec` 是会话主 codec（服务端自己的流与未表态
客户端的默认），不是每个客户端流的最终 codec。

### 3.2 `capture_switch`

`state`、`route`、`source`、`active_device_id`、`requested_device_id`、
`last_outcome`、`last_switch_error`、`last_switch_duration_ms`。
它描述设备切换事务/路由，与流级的 `capture.state`（采集时间轴）正交。

### 3.3 packetizer / ring / dispatcher

`packetizer`：`input_blocks`、`input_bytes`、`frames_emitted`、`rejected_unaligned_blocks`。
`input_blocks`/`input_bytes` 只计**通过整帧对齐校验并写入环**的块；
`rejected_unaligned_blocks` 单独计数，不包含在 `input_blocks`/`input_bytes` 内。
因此不能用 `input_bytes` 与 `frames_emitted × F × frame_bytes` 的差值推算丢弃量。

`ring`：`written_frames`、`skipped_frames`、`backlog_ms`。
`skipped_frames` 是每流切分器因读者掉队真正跳过的帧；环的回绕量刻意不报。
`backlog_ms` 是已写入但未被最慢流取走的音频时长，稳态应近 0。

`dispatcher`：`block_age_ms`、`block_age_p99_ms`、`encode_mean_us`、
`encode_p99_us`、`encode_max_us`、`frames_encoded`、`frames_broadcast`、
`frames_without_clients`、`encode_failures`、`dispatch_failures`、
`dropped_frames`、`published_frames`、`worker_wakeups`、`paced_sends`、
`catchup_drains`、`catchup_bursts`、`max_burst`、`phase_resets`。
`block_age_*` 只统计连续真实音频块：静默块 / 时间线 tick 的 QPC 可能被引擎成簇
唤醒拖旧；停采/静默后的首个真实块（与上一个真实块间隔 >100ms 或带
`DATA_DISCONTINUITY`）只作为新的连续性基准，不计入；超过 1s 的秒级离群值直接
丢弃。否则“没有应用播放”或“静默 → 播放”切换时会出现虚假的百毫秒/秒级块龄。
`encode_mean_us` 按各流编码帧数加权；`encode_p99_us` / `encode_max_us` 是各流
对应值的最大值，不是合并样本的分位数。

`dropped_frames` 是编码→发送交接队列满丢，按流合计；`catchup_drains` 计补发
总帧数，不是 episode 数；`phase_resets` 才是晚醒超追赶上限的真丢拍证据，正常为 0。

### 3.4 `net` / `session`

`net.transport` 逐族保存 `v4` / `v6` 的 `UdpTransportStats` 与 `served_v4` / `served_v6`；
`total()` 是两族相加（队列深度取较大者，连续错误取较大者，错误码取非零者）。
客户端只绑一族，`net.transport` 是单个 `UdpTransportStats`；渲染层两端都以
`served=` 开头（服务端 `v4+v6`/`v4`/`v6`，客户端 `v4`/`v6`），随后的传输计数
字段名完全一致（`rx_pkts`/`tx_bytes`/…），便于跨端对账。
`net` 另有 `heartbeat_received` / `heartbeat_rejected`（及其逐族分项）、
`sessions_established` / `sessions_refreshed` / `heartbeat_ack_attempts`、
`malformed_datagrams`、`non_heartbeat_datagrams`。

`session`：`active`、`created`、`connected`、`refreshed`、`removed`、`expired`、
`removed_by_clear`、`activity_count`、`activity_oldest_age_ms`、
`activity_newest_age_ms`、`session_age_ms`。
`removed` 已包含 `expired` 与 `removed_by_clear`，三者不能相加求总数。
`activity_oldest_ms` 是"距上次控制面 keepalive"（1Hz 下呈锯齿），
`oldest_session_age_ms` 是"最老会话存活时长"，两个量不要混。

### 3.5 Server 渲染键

```text
state:   state sessions udp_port diag_format
audio:   capture_running err codec fmt capture_fmt frame_count allow_pcm allow_opus src capture_state switch_state route
         [dev] switch_outcome switch_duration_ms captured_frames_total
         captured_bytes_total packet_frames quiescent_window_ms
capture: audio_events packet_queries packet_empty packets_ready get_buffer_ok
         callbacks silent_callbacks quiescent_events quiescent_ms captured_frames
         captured_bytes endpoint_buffer_frames stale_events stale_state_events
         discontinuity_events position_invalid_events resume_gap_frames
         timeline_gap_ms timeline_skipped_frames resample_dropped_frames
         stream_generation position_epoch
         position_valid device_position_frames qpc_ns position_frames steady_ns
pktz:    input_blocks input_bytes frames_emitted unaligned_blocks
ring:    backlog_ms written_frames skipped_frames
dsp:     frames_encoded frames_broadcast frames_without_clients encode_failures
         dispatch_failures frames_dropped frames_published worker_wakeups paced_sends
         block_age_ms block_age_p99_ms encode_mean_us encode_p99_us encode_max_us
         catchup_frames catchup_bursts max_burst_frames phase_resets
net:     served rx_pkts rx_bytes rx_errors rx_unreachable tx_pkts tx_bytes tx_errors
         tx_dropped_pkts tx_enqueue_failures tx_queue_depth heartbeat_received
         heartbeat_rejected sessions_established sessions_refreshed
         heartbeat_ack_attempts malformed_pkts non_heartbeat_pkts
         [v4_rx_pkts v4_tx_pkts v4_heartbeat_received v6_rx_pkts v6_tx_pkts
          v6_heartbeat_received]
sess:    active created connected refreshed removed expired removed_by_clear
         activity_count activity_oldest_ms activity_newest_ms oldest_session_age_ms
led:     ep_ms blk_ms lag_ms enc_ms sum_ms tot_ms un_ms
```

`audio.captured_frames_total` 是累计采集帧（仪表），`capture.captured_frames` 是
同一计数的 `T/D/R` 视图；同源、不同显示口径，不要按名字把两个数字相加。
`packet_frames` 与 `quiescent_window_ms` 的值是 `last/min/max` 与 `now/max` 三段；
`net` 的逐族键只在两族都服务时展开。

## 4. `po{}` 渲染键

`po` 是播放窗口块。外层由 `SnapshotLine` 写成 `po{...}`，内部是空格分隔的
`k=v`。下列键按 `snapshot_view.cpp` 的**固定键序**列出；`source_clock{}` 在
中段固定槽位，`apply{}`/`hdrop{}` 固定在块尾，组内键序也固定。

| 键 | 含义 / 来源 |
|---|---|
| `enabled` | 播放窗口已建立 |
| `anchored` | 播放头已锚定；false 时 `playout_age_ms`/`e2e_ms` 为 0 是"还没有数据"，不是 0ms 延迟 |
| `capacity_slots` | 容量槽数 |
| `lead_slots` / `lead_ms` | 当前水位（槽 / 毫秒） |
| `target_slots` / `target_ms` | 当前目标 T（槽 / 毫秒）；固定 target 模式下即连接期解析出的固定值（快照里的 `init_target_ms` 与之相同） |
| `lead_slope_ms_per_min` | lead 趋势斜率（ms/min，带符号） |
| `slope_samples` | 趋势样本数 |
| `lead_span_ms` | 趋势窗口内的 lead 极值（`min..max`，ms） |
| `play_sequence` | 播放序列表头 |
| `epoch` | 重锚代次 |
| `reanchors` | 重锚计数（`T/D/R`） |
| `stream_restart_reanchors` | 设备重启/停顿恢复触发的重锚累计 |
| `conceal_source_slots` | 源断档静音槽 |
| `conceal_loss_slots` | 网络丢包 PLC/fill 槽 |
| `render_gap_events` | 渲染断流恢复次数 |
| `arrival_gap_p99_ms` | 实测到达间隔 P99（ms，负值 = 未建立） |
| `target_floor_ms` | 运行期几何 target 地板（ms；不含 drift_floor 与手工下限） |
| `rate_ratio` | 速率执行器倍率（1.0 = 不修正） |
| `start_lead_ms` | 开播时的起始深度（ms） |
| `start_skip_ms` | 开播时跳过的槽折毫秒 |
| `lead_p50_ms` / `lead_p99_ms` | lead 分位数（ms） |
| `lead_over_double_target` | lead 超过双倍 target 的拍数 |
| `forward_jumps` | 稳态前推次数，正常恒 0 |
| `target_changes` | target 变更动作计数（历史口径：升/降动作即计，含被 T_max 钳住的 rise 与 forced 重复钉住；与 `target_generation` 不保证相等，后者只计**实际**值变化） |
| `playout_age_ms` / `playout_age_p99_ms` / `playout_age_max_ms` | 到达 → 开播（ms） |
| `e2e_ms` | 到达 → 出声 = `playout_age_ms` + 端点缓冲（不含网络段） |
| `decode_mean_us` / `decode_p99_us` / `decode_max_us` | 解码耗时（µs；PCM 恒 0） |
| `pull_calls` / `pull_frames` / `pull_silence_frames` | pull 次数 / 帧 / 静音帧（`T/D/R`） |
| `missing_slots` | 缺失槽（`T/D/R`） |
| `late_slots` / `out_of_window_slots` | 迟到 / 窗外（`T/D/R`） |
| `plc_slots` / `fill_slots` | Opus PLC 槽 / PCM 时间域掩盖触及的槽（cap 在槽中间截止时该槽仍计 1 次，剩余帧进 `pull_silence_frames`） |
| `plc_fail_slots` / `decode_fail_slots` | PLC 失败 / 解码失败槽 |
| `underrun_ratio` | `missing_frames / pull_frames` |
| `fill_duty` | `fill_slots × F / pull_frames` |
| `frontier` | 已见最大扩展序号 |
| `media_frontier` | exact media 前沿（media_frame） |
| `reanchor_src` | 后退重锚触发源 `deficit/consecutive/fraction`（u16 对账；u64 趋 0） |
| `reanchor_suppressed` | 压制原因 `cooldown/gate` |
| `drop_events` / `drop_frames` | DropToTarget 次数 / 累计跳过帧 |
| `resync_events` | Resync 次数 |
| `drift_ppm` | 最小延迟下包络漂移（ppm，斜率限幅后）；|raw|>500ppm 直接拒收；target 地板从不使用 raw drift |
| `drift_valid` | 有效桶 ≥24 且跨度 ≥50s；false → FF=0 |
| `bl_ewma_ms` | 速率环滤波后水位（ms，PI 实际输入） |
| `rate_integral` | PI 积分项（相对量；u64 权限 ±300ppm） |
| `drift_floor_ms` | 漂移地板项（ms） |
| `source_clock{...}` | 源时钟观测组：`valid`（true/false）、`generation`、`frontier`、`exact`、`playhead`、`gap`（0 Unknown / 1 Source / 2 Network）、`silence`（true/false）、`marker` |
| `playout_state` | `PlayoutState` 短名（`prebuffer` / `content` / `conceal` / `starved` / `source_silence` / `drop_to_target` / `resync`） |
| `play_floor_slot` | store 落地 play floor（槽；无 = 0 哨兵） |
| `arrival_ahead_slots` | `A−H` 槽（稳态约 −1，`>0` 表示到达领先内容前沿） |
| `consecutive_oow` | 连续越窗瞬时值 |
| `max_target_slots` | T_max（槽） |
| `target_headroom_slots` | headroom（槽） |
| `forward_reanchors` | 前向重锚计数（区别于 `forward_jumps` 稳态前推） |
| `last_drop_reason` | 最近一次 DropToTarget 原因短名 |
| `obs_rate_saturated` | 速率环饱和累计（只观察） |
| `obs_late_deficit` | late deficit 快照（只观察） |
| `apply{...}` | 音频侧应用组（末尾固定，与外层同名键**分组隔离**）：`target_generation` = T 代次（与 `event=playout.target_eval`/`event=playout.target_chg` 的 `target_generation=` 同一序列）、`target_slots`/`target_ms`、`lead_slots`/`lead_ms`、`bl_ewma_ms` = 速率环 bl_ewma（ms）、`rate_ratio`/`rate_integral` = 速率环输出/积分、`rate_state` = 最近一拍 `RateLoopState` 短名（normal/freeze/reset）、`rate_saturated` = 该拍是否顶到限幅 |
| `hdrop{...}` | 最近一次 DropToTarget 硬动作现场（末尾固定）：`reason` = 原因短名（同 `last_drop_reason`）、`target_slots` = 动作时 T 槽数、`target_generation` = 动作时 T 代次、`lead_slots` = 动作**前**的 lead 槽数 |

形状示例（值为占位，不要逐字对照现场）：

```text
Client diag: state{state=running route=follow_system switch_outcome=none switch_duration_ms=0 switch_seq=0 diag_format=1}
  net{rx_pkts=... estimator_jitter_ms=0.40 ... estimator_loss_pure_events=... estimator_loss_early_events=... estimator_loss_delay_events=...}
  po{enabled=true anchored=true capacity_slots=55 lead_slots=6 lead_ms=12.0 target_slots=6 target_ms=12.0
     lead_slope_ms_per_min=+0.2 slope_samples=240 lead_span_ms=10.0..14.0 play_sequence=1234 epoch=0
     reanchors=0/0/0.0 stream_restart_reanchors=0 conceal_source_slots=0 conceal_loss_slots=0 render_gap_events=0
     arrival_gap_p99_ms=7.9 target_floor_ms=11.0 rate_ratio=1.00000 start_lead_ms=12.0 start_skip_ms=0.0
     lead_p50_ms=12.0 lead_p99_ms=14.0 lead_over_double_target=0 forward_jumps=0 target_changes=0
     playout_age_ms=2.0 ... missing_slots=0/0/0.0 ... frontier=... media_frontier=...
     drop_events=0 drop_frames=0 resync_events=0 drift_ppm=0.0 drift_valid=false bl_ewma_ms=12.0
     rate_integral=0.000000 drift_floor_ms=0.0
     source_clock{valid=false generation=0 frontier=0 exact=0 playhead=0 gap=0 silence=false marker=0}
     playout_state=content play_floor_slot=... arrival_ahead_slots=-1 consecutive_oow=0 max_target_slots=45
     target_headroom_slots=10 forward_reanchors=0 last_drop_reason=none obs_rate_saturated=0 obs_late_deficit=0
     apply{target_generation=2 target_slots=6 target_ms=12.0 lead_slots=8 lead_ms=16.0 bl_ewma_ms=12.00
       rate_ratio=1.00000 rate_integral=0.000000 rate_state=normal rate_saturated=false}
     hdrop{reason=high_water target_slots=6 target_generation=1 lead_slots=34}}
  pb{running=true playback_state=running ...} stream{backend=wasapi ...}
  led{dec_ms*=... store_ms=... ep_ms=... sum_ms=... tot_ms=... un_ms=+...}
```

## 5. 延迟账本（`led`）

账本把一条路径拆成可命名、可相加的段，并回答：**这些段加起来，是否等于独立测到的
总延迟？** 只有存在独立总延迟测量时，`un_ms` 才有校验意义；没有独立测量时
`tot_ms = sum_ms`、`un_ms = 0`，但 `total_measured=false`，不能据此证明没有漏埋点。

```text
led{dec_ms*=0.87 store_ms=16.3 ep_ms=4.2 sum_ms=21.4 tot_ms=21.6 un_ms=+0.2}
```

| 记号 | 含义 |
|---|---|
| `name_ms=1.23` | 参与求和的段（段名统一带 `_ms`） |
| `name_ms*=1.23` | **参考值**：显示但不求和（它包在别的段内部，例如解码发生在 store 等待里） |
| `name_ms*=—` | 未埋点/本轮不适用；**不是 0**，不计入求和 |
| `sum_ms` | 各段之和（只含参与求和的段） |
| `tot_ms` | 独立测量的总延迟；没有独立测量时等于 `sum_ms` |
| `un_ms` | `tot_ms − sum_ms`；仅在 `total_measured=true` 时有校验意义，偏大 = 有环节没记账 |

- **Client**：`dec_ms*`（解码，参考值）+ `store_ms`（存店等待）+ `ep_ms`（端点缓冲）。
  当前 `e2e_ms` 与这些段来自同一组 age/endpoint 派生值，不是独立测量，因此
  `tot_ms = sum_ms`、`total_measured=false`；`e2e_ms` 仍单独展示，但账本不能当交叉校验。
- **Server**：`ep_ms`（采集端点缓冲，WASAPI 设备格式折算）+ `blk_ms`（采集块首样本 → 写环）+
  `lag_ms`（环积压）+ `enc_ms`（编码均耗时）。
  服务端没有独立总延迟测量，`tot_ms = sum_ms`，账本可读但不能当校验；端到端校验在客户端。
  `blk_ms` 没有样本时渲染 `—`，不是 0；采集端点缓冲不可用时 `ep_ms` 同样为 `—`。

## 6. 测试专用与生产路径

| 项 | 生产默认 | 说明 |
|---|---|---|
| `injected_audio_drops` / `--test-drop-audio-percent` | 0 | 测试注入：到达 estimator 之后按序号哈希丢包，只影响播放观察，不改变 target |
| `--test-force-target-slots` | 0 | 测试钩子：强制 T 设定值，绕过 5s 评估与投票；不在快照里 |
| u16 路径相关字段 | 0 哨兵 | `reanchor_src` / `reanchor_suppressed` 只在 u16 对账；`arrival_ahead_slots` 仅 u64 有效 |
| 三个 RT/决策日志宏 | OFF | Debug preset 打开；Release preset 关闭；不能作为生产基线 |

## 7. C API / JNI 暴露边界

### 7.1 只服务 client 播放侧

C API（`aqua_core/include/aqua/c_api/aqua_capi.h`）只服务 Android/JNI；
桌面 CLI/GUI 直接链接 core。server 诊断快照没有 C API。C API 的职责是
"把 ClientRuntime 的快照搬过 C 边界"，不是第二套诊断模型。

### 7.2 单一契约：五组模块化快照

C API v1 已删除扁平 `aqua_client_diagnostics_t`、旧的 `jc` / `playback` / `store`
冗余组，以及所有无来源字段；只保留有真实来源的 5 组：

| 分组 | 字段数（含 `[0]`） | C getter | JNI | Kotlin |
|---|---:|---|---|---|
| state | 11 | `aqua_client_get_state_snapshot` | `nativeGetStateDiag` | `AquaStateDiag` |
| stream | 24 | `aqua_client_get_stream_snapshot` | `nativeGetStreamDiag` | `AquaStreamDiag` |
| net | 36 | `aqua_client_get_net_snapshot` | `nativeGetNetDiag` | `AquaNetDiag` |
| playout | 65 | `aqua_client_get_playout_snapshot` | `nativeGetPlayoutDiag` | `AquaPlayoutDiag` |
| ledger | 7 | `aqua_client_get_ledger_snapshot` | `nativeGetLedgerDiag` | `AquaLedgerDiag` |

每组首字段 `field_count`，JNI 返回 `LongArray(field_count)`、`[0] = field_count`；
加字段只改本组四处（C 头 / capi 搬运 / JNI 写入 / Kotlin 解码），不会移动其它组。
没有扁平数组，也没有“新库 + 旧调用方缓冲区越界”的问题：快照按值输出固定结构，
库与 APK 一起重建（[decisions.md](decisions.md) §14）。

### 7.3 单位与哨兵

C API/JNI 的五个分组在一次 UI 刷新内复用同一拍快照（250ms 缓存）：
`take_diagnostics_snapshot` 会消费播放年龄窗口，如果每组各取一次，后面的 ledger
会永远读到 0。

跨 JNI 一律 `jlong`；毫秒量转**微秒**（整毫秒会截掉 0.87ms 这类关键零头），
比值放大 1e6，`drift_ppm` 用**毫 ppm**（×1000），`ns` 与计数原样传输。负数原样
保留（例如 `tail_p99_ms < 0` 表示窗口未满）。

C 结构里的时间量已经是**毫秒**；槽计数（`*Slots`、`dropFrames`）是**计数**，
不是时间——App 显示时按会话包长换算成 ms。`u16` 冻结路径的 0 哨兵没有跨过
C 边界，不要把 0 当“不适用”解释。
不要把 0 当真实测量值。

### 7.4 没有跨过 C 边界的量

- `desired`、`reserve`：只在 `event=playout.target_eval` / `event=playout.target_chg` 日志里；快照、C API、JNI 都没有。
- target trace（`target_generation`、`rate_state`、`rate_saturated`、
  `last_drop_target_slots`、`last_drop_target_gen`、`last_drop_lead_slots`）：
  内部快照与 CLI 的 `po{}` 有全量；C API 只暴露 `target_generation`，其余需要时
  按“本组四处”一起改（§7.2）。
- `loss_pure` / `loss_early` / `loss_delay`：只在 CLI 的
  `estimator_loss_pure_events` / `estimator_loss_early_events` /
  `estimator_loss_delay_events`。
- `lead_trend`、`source_clock`、`playout_decision` 的其余字段：只有 CLI/内部快照；
  C API 只暴露 playout 组声明的那些（target 的 tail/stall/adaptive 与
  `arrival_ahead_ms`）。
- `--packet-trace` 的 `event=playout.pot` / `event=playout.pof` 行只进日志，不进快照。

## 8. 日志点位与调试开关

### 8.1 级别与落盘

日志经 spdlog 同步输出，默认 Info。CLI `--log-level` 启动时一次性设定；
C API 用 `log_level`（-1 = 保持当前）或进程级 setter。`--log-file` 把同一流 tee 到
文件（启动截断、逐条 flush），控制台与文件级别一致。没有环境变量或运行期改级别入口。

### 8.2 三个编译期开关

| 宏 | 覆盖 | 默认 | 代价 |
|---|---|---|---|
| `AQUA_SERVER_RT_DEBUG_LOG` | server 采集 RT / 切分 / 发送链路 | OFF（Debug preset ON） | 同步日志进入 RT，**破坏实时契约** |
| `AQUA_CLIENT_RT_DEBUG_LOG` | client pull / 播放回调 / 重锚 / RT 侧 drop+conceal 明细 | OFF（Debug preset ON） | 同上 |
| `AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG` | estimator 观测/判定、push strand 跳变告警、target 评估与变更（`event=playout.target_eval`/`event=playout.target_chg`） | OFF（Debug preset ON） | 非 RT（push strand / 控制线程），但每包路径带锁格式化 |

这三个是**编译期**开关，改 `--log-level` 看不到；只能短时间复现问题，不能作为
生产基线。Debug preset 打开、Release preset 关闭。

### 8.3 当前日志点位

| 前缀 / 位置 | 级别与门控 | 何时出现 / 用途 |
|---|---|---|
| `event=cli.logging` / `event=cli.config` / `event=cli.playback_options` | Info / Debug，无宏 | client 启动期落盘路径、完整生效配置（含 `fixed_target_ms`/`adaptive`）、播放参数最终值与 `startup_target_explicit`；stall 门行为 `stall_threshold_ms`（毫秒权威值/auto 哨兵）+ `stall_gate_source`（`auto`\|`exact`\|`legacy_packets`\|`disabled`） |
| `event=client.config` | Debug | client 运行期配置（容量、startup-target、心跳、播放设备） |
| `event=client.playback_ready` | Debug | 会话几何、槽数、解码器建立 |
| `event=client.playout_store` | Info | 播放窗口 prefill / capacity |
| `event=client.playout_start` | Info | 开播后一行（`start_skip==0` 也出）；`init_target_slots`=策略初始目标、`target_slots`=实际动态 T、`target_generation`=其代次 |
| `event=client.rate_control` / `event=client.rate_control_disabled` | Debug / Warn | 速率执行器是否启用（编码不支持时 warn 并禁用） |
| `event=client.geometric_floor` | Info | 设备切换/callback 几何变化后地板校正 |
| `event=client.network_stall` | Debug，无宏 | estimator 判定 stall 时；`gap_ms`/`packet_ms`/`stall_peak_ms` 等稳定键；`t_ns` 与 `event=playout.*` 行同一单调钟 |
| `event=client.timeline_jump` | Warn，无宏，按 1s 节流 | 连续 seq 的 timestamp 差 ≠ F；请求重锚的第一现场；`t_ns` 与 `event=playout.*` 行同一单调钟 |
| `event=client.created` / `event=client.state` / `event=client.started` / `event=client.stopped` | Debug / Info | 生命周期：`from`/`to`、`session`/`codec`/`frames`/`capacity_slots` |
| `event=client.start_failed` / `event=client.playback_setup_failed` / `event=client.control_connect_failed` / `event=client.stream_rejected` | Error | 启动失败的第一现场；共同键 `reason=`，异常文本在 `err="..."` |
| `event=client.playback_event` / `event=client.device_error` / `event=client.recovery_start` / `event=client.resync` / `event=client.route_rejected` / `event=client.degraded` | Info / Warn | 运行期播放事件、设备错误、恢复/resync、路由拒绝、降级（`reason=` 区分 udp_path_dead/heartbeat_ack_missing/control_plane_dead） |
| `event=client.set_playback_device` / `_done` / `_failed` | Info / Warn | 显式设备切换的请求现场（`device_target`/`lead_slots`/`target_slots`）与结果（`outcome=`/`duration_ms=`/`err=`；非一次成功的结果降为 Warn） |
| `event=client.disconnect` / `event=client.disconnect_failed` | Debug | 退出时控制面 Disconnect 的结果 |
| `event=client.playback_format` / `event=client.device_mix` / `event=client.playback_device_fallback` | Info / Warn | 会话→端点格式映射、设备混音几何、钉住设备起步失败回退 |
| `event=client.playout_floor_target` | Info，无宏 | 仅 `--floor-target-ms > 0` 时连接期打一行（u64 生产路径）：`floor_target_ms`、按会话几何算出的 `t_max_ms`/`max_target_slots`、抬升后的 `initial_target_slots` |
| `event=client.playout_fixed_target` | Info，无宏 | 固定 target 模式连接期打一行：`source=ms`、`fixed_target_ms`、解析后的 `fixed_target_slots`、`t_max_ms`/`max_target_slots`/`initial_target_slots` |
| `event=client.fixed_target_below_floor` | Warn，无宏，每会话最多一次 | 固定槽数低于会话几何地板时打一行：`fixed_target_ms`/`fixed_target_slots`/`geometric_floor_slots`。**不拒绝、不抬升**（固定就是固定，欠载是预期代价） |
| `event=client.fixed_target_startup_ignored` / `event=client.fixed_target_force_hook_ignored` | Warn，无宏，启动期各至多一次 | 固定 target 模式下显式配置了 `--startup-target-ms` / test-only `--test-force-target-slots`：它们不会生效（startup 只服务自适应起步；强制槽钩子位于 `update_target()` 内），只 warn 不拒绝 |
| `event=client.stall_gate_below_floor` | Warn，无宏，每会话最多一次 | 显式 `--stall-threshold-ms` 在 `(0, 15ms)` 时打一行：`threshold_ms`/`floor_ms`/`threshold_source=exact`。值**不拒绝、不钳制**；提示正常采集块成串间隔约 7–11ms，稳态发送可能被判成 stall |
| `event=playout.floor_target_ignored` | Info，无宏，每会话最多一次 | `--floor-target-ms > 0` 但会话被确认是 u16 legacy 冻结路径时打一次：`reason=u16_legacy`、`floor_target_ms`。不会拒绝该选项，也不改变 u16 轨迹 |
| `event=playout.conceal_history_alloc_failed` | Error，无宏 | `set_sample_rate` 把 PCM 40ms 历史容量扩到新采样率时分配失败（OOM）：保留旧容量，窗口会短于 40ms。正常路径不会触发 |
| `event=client.audio_drops_injected` / `event=client.reanchor_requests` | Info / Debug | **仅测试**丢包注入比例 / 重锚被压制与丢弃计数变化 |
| `event=playout.pot ...` | Trace，`--packet-trace` | 每包一行离线语料；需 `--log-level trace` + `--log-file` |
| `event=playout.pof ...` | Trace，`--packet-trace` | 同包号/帧号/时间戳/SSRC 伴生行（POT 不带 `media_frame`） |
| `event=playout.estimator_*`（anchor/anchor_rebuilt/milestone/transit/reset） | Debug，`AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG` | 观测/判定层里程碑 |
| `event=playout.stall` / `event=playout.source_skip` / `event=playout.timeline_gap` | Debug，`AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG` | 稳定 `k=v`：`t_ns`（与 `event=playout.target_eval`/`event=playout.target_chg` 同一单调钟）、`seq`、`gap_ms`/`excess_ms`/`threshold_ms`、`arrival_ms`/`sender_ms`/`diff_ms`、marker 佐证。stall 行另有 `threshold_packets`（**纯展示**，按本流 packet_ms 现算，不再是配置口径）与 `threshold_source`（`auto`\|`exact`\|`legacy_packets`\|`disabled`） |
| `event=playout.target_eval` | Debug，`AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG`（**不需要** RT 宏） | 每次真实评估一行：`t_ns eval trigger event_eval_count target_generation tail_p99_ms stall_peak_ms loss_events arrival_gap_p99_ms block_ms floor_ms drift_floor_ms max_target_ms target_ms desired_slots current_slots reserve_ms rise_votes fall_votes floor_driven decision`；`trigger=periodic/event` |
| `event=playout.target_chg` | Debug，`AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG` | 每次**实际** T 变更一行：`t_ns target_generation from_slots to_slots from_frames to_frames reason desired_slots reserve_ms`；`reason=rise/fall_floor/fall_jitter/forced` |
| `event=playout.reanchor` | Debug，`AQUA_CLIENT_RT_DEBUG_LOG` | 重锚原因、play 前后、epoch |
| `event=playout.reanchor_posted` / `event=playout.drift_floor_capped` | Debug，`AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG` | push strand 侧的后退重锚请求与漂移地板钳制 |
| `event=client.playback_pull` / `event=client.reanchor` | Trace / Warn，`AQUA_CLIENT_RT_DEBUG_LOG` | 每拍 pull 摘要 / 应用重锚 |
| `event=cli.logging` / `event=cli.config` | Info / Debug，无宏 | server 启动期落盘路径与完整生效配置（`bind_v4`/`bind_v6`/`tcp_port`/`udp_port`/`channels`/`sample_rate_hz`/`encoding`/`frame_count`/`capture_source`/`capture_device`） |
| `event=server.created` / `event=server.state` / `event=server.startup_completed` / `event=server.started` | Debug / Info | server 生命周期与启动行；`server.started` 带 `bind_v4`/`bind_v6`/`tcp_port`/`udp_port`/`served`/`codec`/`channels`/`sample_rate_hz`/`frame_count`/`packet_ms` |
| `event=server.config` / `event=server.packet_duration` / `event=server.dispatch_source` / `event=server.resampler_config` / `event=server.capture_manager_created` / `event=server.capture_started` / `event=server.control_ready` | Debug / Info | 启动期几何与路径：`config` 带 `default_codec`/`default_pcm_ms`/`default_opus_ms`/`allow_pcm`/`allow_opus`；`packet_duration.requested` 是默认时长数值或 `frame_override`；其余为 `block_ring` 分发源、重采样器组延迟与账本段、采集/控制面装配 |
| `event=server.config_rejected` / `event=server.start_failed` | Error / Warn | 配置/启动失败的第一现场；共同键 `reason=`，异常文本在 `err="..."`（族/端口/超时/格式/几何，以及 `default_packet_duration_invalid`、`default_opus_packet_duration_not_product`、`no_codec_connection_allowed`、`default_codec_disallowed`、`default_packet_duration_not_expressible`） |
| `event=server.codec_connection_disabled` | Warn | 次级 codec 的默认流在当前会话几何下不可表达，因此关闭其连接能力（如 44.1kHz 会话上的 Opus）：`reason=default_packet_duration_not_expressible`、`codec`、`duration_ms`、`detail`、`action=allow_disabled`；主 codec 失败走 `server.config_rejected` |
| `event=server.udp_bind_failed` / `event=server.family_degraded` / `event=server.udp_start_failed` / `event=server.udp_ready` | Error / Warn / Info | 逐族绑定结果：pin 地址失败致命、通配族失败降级；`udp_ready`=数据面就绪（`served`/`port`/`v4_bind`/`v6_bind`） |
| `event=server.control_start_failed` / `event=server.control_thread_start_failed` / `event=server.session_reap_failed` | Error | 控制面启动、worker 线程与会话 reaper 装配失败 |
| `event=server.capture_start_failed` / `event=server.capture_format_mismatch` / `event=server.capture_error` / `event=server.capture_event_ignored` / `event=server.degraded` | Error / Warn / Debug | 采集启动失败、后端自选格式与期望不符、设备错误（`recovery=switch_pending`）、Switching 事务窗口内忽略的事件（`reason=switching`）、非设备类错误 → Degraded（`err=`） |
| `event=server.capture_quiescent` / `event=server.capture_resumed` / `event=server.capture_recovery_start` / `event=server.resampler_underrun` | Info / Warn | 采集源停采（`reason=no_real_data`）/恢复（`gap_frames`）/恢复事务起点（`trigger`）/重采样器未整块消费（`dropped_frames`/`total_dropped_frames`，控制线程 5 秒节流） |
| `event=capture.block` / `event=capture.written` / `event=capture.block_dropped` | Trace，`AQUA_SERVER_RT_DEBUG_LOG` | 采集块交付/写环/停止切换窗口内仍交付但被丢弃（需宏 + trace） |
| `event=capture.discontinuity` / `event=capture.quiescent` | Debug，`AQUA_SERVER_RT_DEBUG_LOG` | `CaptureTimeline` 补时间线缺口 / 停采跳帧：`gap_ms`、`skipped_frames`（`reason=timeline_gap`） |
| `event=server.dispatch_config` / `event=server.dispatch_started` / `event=server.dispatch_start_rejected` / `event=server.dispatch_start_failed` / `event=server.dispatch_stopped` / `event=server.dispatch_worker` / `event=server.dispatch_pacing` | Debug / Info / Warn / Error | dispatcher 编/发线程生命周期与 pacing 模式（`thread=encode/send`、`state=entered/exited`、`mode=high_res_timer/time_begin_period/sleep_until_default`） |
| `event=server.stream_ready` / `event=server.clock_marker_send_failed` / `event=server.wire_encode_failed` / `event=server.broadcast_failed` | Info / Warn | 每流建立（`id`/`codec`/`frames`/`ssrc`）与发送异常（`stream`/`occurrences`）；异常日志按 1s 节流 |
| `event=server.udp_health` | Info（恢复）/ Warn（停摆） | 逐族心跳健康：`state=recovered` 或 `state=degraded`，`family`/`silent_ticks`/`heartbeat_received`/`served`/`rx_packets_v4`/`rx_packets_v6`/`waiting_v4`/`waiting_v6`；“族未定”桶在 `detail="..."` |
| `event=server.dispatch_stop` / `event=server.udp_stop` / `event=server.capture_stop` / `event=server.control_shutdown` / `event=server.stop_requested` / `event=server.stopped` | Debug / Info | 停止顺序（控制面 → 发送侧 → 采集）与停止完成 |
| `event=cli.diag_tick` / `event=cli.control_poll_tick` / `event=cli.control_poll_terminal` / `event=cli.control_poll_config` | Debug / Trace | diag 线程与 500ms 控制 tick |
| `event=cli.capture_switch_fatal` / `event=cli.start_failed` / `event=cli.fatal` | Error / Fatal | 采集切换链耗尽（`reason=fallback_chain_exhausted`）、启动失败、未捕获异常（`err="..."`） |
| `event=cli.shutdown` / `event=cli.shutdown_force_hint` / `event=cli.shutdown_forced` / `event=cli.stopped` | Info / Error | 两段式关闭信号与退出统计（`frames_encoded`/`frames_broadcast`/`sessions`） |
| `event=udp.created` / `event=udp.bind` / `event=udp.bind_failed` / `event=udp.send_queued` / `event=udp.send_failed` / `event=udp.recv_error` / `event=udp.recv_recovered` | Debug / Info / Error（逐包/逐发送行 Trace） | UDP 传输：创建（transport=`udp.created`，server/client=`udp.server_created`/`udp.client_created`；`stop_requested` 用 `component=` 区分）、逐族绑定、发送入队/失败、收包错误与退避恢复；`local`/`peer`/`bytes`/`queue_depth`/`err="..."` |
| `event=udp.heartbeat` / `event=udp.heartbeat_ack` / `event=udp.heartbeat_miss` / `event=udp.heartbeat_rejected` / `event=udp.session_established` / `event=udp.association_established` | Trace / Debug / Info | UDP 心跳与 association：会话建立、ACK、拒绝、miss 阈值；`session=0x...`/`sender`/`peer`/`family`/`consecutive`/`threshold` |
| `event=udp.datagram` / `event=udp.malformed_dropped` / `event=udp.non_heartbeat_ignored` / `event=udp.audio_ignored` / `event=udp.queue_overflow` / `event=udp.broadcast*` | Trace / Debug / Warn | 逐包收发、坏包/非心跳/异常来源丢弃、发送队列溢出与广播路径；`reason`/`policy`/`dropped_total` |
| `event=control.listening` / `event=control.accept` / `event=control.accept_failed` / `event=control.connection_closed` / `event=control.connected` / `event=control.connect_failed` / `event=control.connect_rejected` / `event=control.session_created` / `event=control.session_ready` / `event=control.keepalive_*` / `event=control.message_received` / `event=control.unexpected_message` / `event=control.disconnect_failed` / `event=control.disconnect_unknown` / `event=control.invalid_address` / `event=control.listen_failed` / `event=control.bind_failed` / `event=control.config_rejected` / `event=control.handshake_failed` / `event=control.io_stopped` | Info / Debug / Warn / Error | 控制面：监听地址（`address`）、握手会话（`session`/`family`/`name`/`caps`/`stream`/`codec`/`frame_count`）、拒绝（`peer`/`reason`/`detail`/`server_can`）、keepalive 存活/失联、启动期配置拒绝、坏握手与消息类型异常 |
| `event=client.recovery_start` / `event=client.resync` / `event=client.device_error` | Info / Warn | 播放恢复、resync、设备错误 |
| `event=playback.backend_created` / `event=playback.backend_started` / `event=playback.stream_ready` / `event=playback.config` / `event=playback.device_resolved` / `event=playback.error` / `event=playback.error_callback` / `event=playback.mmscss` / `event=playback.start_rejected` / `event=playback.start_failed` | Debug / Info / Warn / Error | WASAPI 与 AAudio 播放后端：`backend=` 区分 wasapi/aaudio；启动协商结果（`device`/`performance`/`frames_per_burst`/`capacity_frames`/`channels`/`sample_rate_hz`）、流就绪几何、MMCSS 注册结果、拒绝/失败原因（`reason=`/`stage=`/`err=`） |
| `event=capture.backend_created` / `event=capture.backend_started` / `event=capture.stream_ready` / `event=capture.config` / `event=capture.device_resolved` / `event=capture.error` / `event=capture.mmscss` / `event=capture.discontinuity` / `event=capture.quiescent` / `event=capture.resumed` / `event=capture.start_rejected` / `event=capture.start_failed` | Debug / Info / Warn / Error（discontinuity/quiescent/resumed 需 `AQUA_SERVER_RT_DEBUG_LOG`） | WASAPI 采集后端（`backend=wasapi`）：启动/停采/恢复、引擎数据不连续、MMCSS 注册结果、拒绝/失败原因（`reason=`/`stage=`/`err=`） |
| `event=device.enumerated` / `event=device.enumerate_completed` / `event=device.default_resolved` / `event=device.resolved` / `event=device.default_format` / `event=device.enumerate_failed` / `event=device.resolve_failed` / `event=device.default_resolve_failed` / `event=device.poll_failed` / `event=device.backend_selected` | Trace / Debug | WASAPI 设备枚举与默认设备/格式解析（成功枚举走 trace，避免 500ms 轮询刷屏）、`DeviceSetPoller` 枚举异常、AAudio 设备解析失败与工厂选择；`backend=` 区分 wasapi/aaudio（poller 用 `component=poller`） |
| `event=playback.manager_started` / `event=playback.manager_unavailable` / `event=playback.format_check_failed` / `event=playback.route_candidate_rejected` / `event=playback.switch_begin` / `event=playback.switch_completed` / `event=playback.switch_candidate_failed` / `event=playback.switch_exhausted` / `event=playback.switch_retry_*` / `event=playback.restart_rejected` / `event=playback.restart_failed` / `event=playback.restarted` / `event=playback.restart_budget_exhausted` / `event=playback.restart_on_error_rejected` / `event=playback.set_device_rejected` / `event=playback.user_device_selection` / `event=playback.settle_restart` / `event=playback.settle_budget_exhausted` / `event=playback.error_restart` / `event=playback.auto_follow` / `event=playback.follow_rejected` / `event=playback.follow_suppressed` / `event=playback.follow_default` / `event=playback.default_changed` / `event=playback.pinned_device_returned` / `event=playback.device_poll` / `event=playback.device_baseline` / `event=playback.active_device_gone` / `event=playback.stop_requested` | Debug / Info / Warn / Error | `PlaybackManager` 的路由编排：启动决策（`route`/`on_loss`/`device`/`channels`/`sample_rate_hz`/`encoding`）、切换事务（`target`/`previous`/`outcome`/`candidates`/`duration_ms`）、候选失败/链耗尽/回滚重试、同设备 rebuild、默认设备跟随与抑制、设备基线/轮询/回归切回 |
| `event=capture.manager_started` / `event=capture.manager_unavailable` / `event=capture.candidate_resolve_failed` / `event=capture.backend_format_mismatch` / `event=capture.switch_begin` / `event=capture.switch_completed` / `event=capture.switch_candidate_failed` / `event=capture.switch_exhausted` / `event=capture.restart_rejected` / `event=capture.restart_budget_exhausted` / `event=capture.error_restart` / `event=capture.default_changed` / `event=capture.follow_rate_limited` / `event=capture.active_device_gone` / `event=capture.device_poll` / `event=capture.producer_gap_hook_failed` / `event=capture.stop_requested` | Debug / Info / Warn / Error | `CaptureManager` 的候选解析/切换/重试预算/默认设备跟随；`backend_format_mismatch` 区分实际与会话 `channels`/`sample_rate_hz`/`encoding`；`producer_gap_hook_failed` 记录切换空档钩子异常 |
| `event=session.manager_created` / `event=session.manager_destroyed` / `event=session.created` / `event=session.created_internal` / `event=session.removed` / `event=session.removed_internal` / `event=session.remove_ignored` / `event=session.established` / `event=session.endpoint_changed` / `event=session.refreshed` / `event=session.expired` / `event=session.cleared` / `event=session.heartbeat_rejected` / `event=session.create_failed` / `event=session.republish_failed` | Info / Debug / Trace / Warn / Error | 会话生命周期与 UDP 握手：`session=0x...`/`endpoint`/`from`/`to`/`total`/`remaining`；`heartbeat_rejected` 用 `reason=family_undetermined|invalid_endpoint|not_found|family_pinned` |
| `event=capi.handle_created` / `event=capi.config_rejected` / `event=capi.handle_destroyed` / `event=capi.start_rejected` / `event=capi.start_failed` / `event=capi.stop_failed` / `event=capi.destroy_rejected` / `event=capi.supervision_terminal` / `event=capi.set_playback_device` / `event=capi.set_playback_device_failed` / `event=capi.diagnostics_failed` / `event=capi.get_connect_result_failed` | Debug / Error / Info | C API 边界：句柄生命周期、create 拒绝（`reason=null_config|struct_size|server_ip|request_codec`）、start/stop 结果、配置校验失败（`reason=validation` + `err`）、监督线程终态（`state`/`heartbeat_failed`/`playback_state`）、`set_playback_device` 请求（`device`）、异常兜底（`reason=exception`） |
| `event=codec.encoder_created` / `event=codec.decoder_created` / `event=codec.encoder_rejected` / `event=codec.decoder_rejected` / `event=codec.create_failed` | Debug / Error | 编解码器工厂：`kind=pcm|opus`、`channels`/`sample_rate_hz`/`encoding`/`frame_count`/`frame_bytes`/`bitrate_kbps`；拒绝原因 `reason=channels_unsupported|format_unsupported`，创建失败 `err="..."` |
| `event=log.file_open_failed` | Warn | `--log-file` 打不开时退回纯控制台（`file="..."`/`err="..."`），日志系统不阻断启动 |
| `event=diag.line_created` / `event=diag.source_registered` / `event=diag.assembled` / `event=diag.source_failed` | Debug / Trace | 快照行装配器自身的元日志（`component`/`source`/`sources`）；每秒快照正文仍是 `Client diag:`/`Server diag:` 行，不属于自由文本 schema |
| `event=gui.started` / `event=gui.form_rejected` / `event=gui.start_requested` / `event=gui.stop_requested` / `event=gui.data_plane` / `event=gui.connect_failed` / `event=gui.session_start_failed` / `event=gui.session_thread_failed` / `event=gui.diagnostics_thread_failed` / `event=gui.worker_failed` / `event=gui.reconnect_exhausted` | Info / Warn / Error | GUI 会话层（domain 固定 `gui.`）：启动模式（`mode=demo|waiting|server`）、表单拒绝（`err`）、启停请求、数据面地址（`plane`）、连接/线程失败（`peer`/`err`/`reason`）与重连耗尽（`attempts`） |

要点：

- 每秒诊断行本身是 **Info**；`--log-level debug` 增加启动配置与判定明细，
  `trace` 才包含逐包 `event=playout.pot`/`event=playout.pof` 和底层收发。
- 自由文本行统一 `event=<domain>.<action>` 开头（`event=` 必须是第一个 token、每行
  恰好一次）；键 `snake_case`，单位只在键上（`_ns/_ms/_slots/_frames/_bytes/...`），
  含空格的值用双引号。client 侧 domain 是 `client.`（runtime）与 `cli.`（CLI main），
  server 侧是 `server.`（runtime/dispatcher）与 `cli.`（CLI main），采集时间线以及
  server 转发的采集事实是 `capture.`，UDP 传输/客户端/服务端是 `udp.`；播放/采集
  后端分别是 `playback.`/`capture.`（`backend=wasapi|aaudio`），设备枚举/默认设备/
  轮询是 `device.`（`backend=` 同，poller 用 `component=poller`）；控制面是
  `control.`，会话表是 `session.`，C API 是 `capi.`，编解码器工厂是 `codec.`，
  日志系统自身是 `log.`，快照行装配器是 `diag.`，GUI 会话层是 `gui.`。错误行的 action
  自带 `_failed/_rejected/_exhausted/_unavailable`，异常文本进 `err="..."`。本表的
  「前缀 / 位置」列即按此写法。
- `event=client.network_stall` 与 `event=client.timeline_jump` 不在编译期宏里（Release
  也能看到），但前者是 Debug 级，后者是 Warn 级。
- `event=playout.target_eval` 字段口径：`eval` 是真实评估序号（评估门之后才递增，reset 不清）；
  `trigger` 是**稳定 token**：`periodic` = 5s 网格触发，`event` = stall 事件触发；两者同拍时
  合并为一次评估并记 `periodic`（事件不额外计费）。同一 `now_ns` 的重复 push 不会产生新的
  评估行（相等时间戳合并）；`now_ns` 回退按 reset 语义到期并产生评估行。`event_eval_count`
  是累计事件触发评估次数（同拍合并也计一次，因为该次评估同时满足了事件条件；reset 不清）。
  `target_generation` 是评估后生效的 T 代次（本拍没有实际变更时就是上一行的值）；
  `current_slots` 是**评估前**的槽数（与 `event=playout.target_chg` 的 `from_slots`
  对齐，"这一拍变没变"看 `current_slots` 与 `to_slots`/`target_generation` 的组合）；
  `drift_floor_ms` 是钳到 T_max 后的漂移地板项（u16 恒 0）；`floor_ms` 是本次评估的
  **合成**地板 = `min(max(几何地板, drift_floor, 手工下限), T_max)`（手工下限默认 0 = off，
  **仅 u64**；u16 冻结路径只取几何地板。它不改 `drift_floor_ms` 本身）；`max_target_ms` 是 T_max
  （ms）；`rise_votes`/`fall_votes` 是评估结束时的涨跌票数。一次实际变更在同一
  `t_ns`/`eval` 下先出 `event=playout.target_chg`、再出 `event=playout.target_eval`。
- `event=playout.target_chg` 的 `from_frames`/`to_frames` 在 u16 与 forced 路径由槽视图
  × F 派生，只有 u64 控制律路径是精确帧值；`reason=forced` 表示测试钩子钉住值变化，
  不是控制律动作。
- `event=playout.target_eval` / `event=playout.target_chg` 是 `desired`/`reserve` 的唯一
  文本来源；两者在
  `AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG`（Debug preset + Debug 级别）下出现，
  **不需要打开任何 RT 日志宏**。Release 快照里没有 `desired`，不要去找。
- `--packet-trace` 打开但日志级别不到 trace 时会打一条 warn，避免"开了没输出"。

### 8.4 事件词汇表

原始日志是**机器/grep 口径**：一行一条事实、`event=` 必须是第一个 token；
人读汇总直接筛选 `event=<domain>.<action>` 行与 `Client diag:` / `Server diag:` 快照行；
仓库不提供日志分析脚本。
由引号包起来的自由文本值（`err=`/`message=`/`detail=`/`file=`/`name=`/`device=` 等）
一律先过 `aqua::log_quote()`：它把 `\` 与 `"` 转义成 `\\` / `\"`，值内出现引号也不会
提前终止 k=v 解析。每域的主要 action 与键：

| domain | 主要 action | 主要键 / 说明 |
|---|---|---|
| `client.` | created, state, config, started, control_connect(_failed), stream_negotiated, playback_*, timeline_jump, network_stall, stall_gate_below_floor, degraded, resync, disconnect, set_playback_device(_done/_failed) | `session`/`codec`/`channels`/`sample_rate_hz`/`reason`/`err`/`threshold_ms`；runtime 与 CLI 的边界事实 |
| `cli.` | logging, config, playback_options, trace_filtered, started, diag_tick, control_poll_config, control_poll_*(_slow/_terminal), shutdown*, start_failed, fatal, degraded, playback_fatal, capture_fatal, stopped | CLI 入口自己的事实；`file`/`flag`/`signal`/`reason`/`err`/`packet_ms`；`reason` 取 runtime 的终态短文案 |
| `server.` | created, state, config, started, udp_ready, capture_*, dispatch_*, stream_ready, udp_health, degraded, stop* | `bind_v4`/`bind_v6`/`tcp_port`/`udp_port`/`served`/`family`/`silent_ticks` |
| `udp.` | created, bind(_failed), bind_outcome, send_*, recv_*, heartbeat*, session_established, association_established, datagram, malformed_dropped, audio_ignored, broadcast* | `local`/`peer`/`sender`/`bytes`/`queue_depth`/`consecutive`/`threshold` |
| `control.` | listening, connected, accept(_failed), connect_rejected, session_created, session_ready, keepalive_*, config_rejected, handshake_failed, disconnect_*, io_stopped | `peer`/`address`/`session`/`family`/`reason`/`detail`/`server_can`/`misses` |
| `session.` | created, removed, established, refreshed, endpoint_changed, expired, cleared, heartbeat_rejected, create_failed, republish_failed | `session=0x...`/`endpoint`/`from`/`to`/`total`/`remaining`/`reason` |
| `playback.` | backend_created, manager_started, backend_started, config, stream_*, switch_*, restart*, follow_*, device_poll, error*, mmscss | `backend=wasapi|aaudio`/`device`/`route`/`on_loss`/`outcome`/`err` |
| `capture.` | backend_created, manager_started, backend_started, config, switch_*, restart*, block*, discontinuity, quiescent, resumed, default_changed | `backend=wasapi`/`device`/`route`/`channels`/`sample_rate_hz`/`gap_frames` |
| `device.` | enumerated, enumerate_completed, default_resolved, resolved, default_format, *_failed, poll_failed, backend_selected | `backend=`（poller 用 `component=poller`）/`direction`/`id`/`name`/`default` |
| `playout.` | target_eval, target_chg, pot, pof, reanchor(_posted), stall, source_skip, timeline_gap, drop, conceal_*, estimator_* | `t_ns`/`seq`/`target_generation`/`*_slots`/`*_ms`/`threshold_source`/`reason` |
| `diag.` | line_created, source_registered, assembled, source_failed | `component`/`source`/`sources`；快照正文行（`Client diag:`/`Server diag:`）不在自由文本 schema 内 |
| `capi.` | handle_created, config_rejected, handle_destroyed, start, start_rejected, start_failed, stop, stop_failed, destroy_rejected, set_playback_device(_failed), diagnostics_failed, get_connect_result_failed | `device`/`reason`/`err`/`struct_size`；单一代际 v1，无旧结构体或 present 日志 |
| `codec.` | encoder_created, decoder_created, encoder_rejected, decoder_rejected, create_failed | `kind=pcm|opus`/`channels`/`sample_rate_hz`/`encoding`/`frame_count`/`bitrate_kbps`/`err` |
| `log.` | init, file_open_failed, level_set | `file`/`err`；日志系统自身，初始化前的引导行不套 schema |
| `gui.` | started, form_rejected, start_requested, stop_requested, data_plane, connect_failed, session_*_failed, diagnostics_thread_failed, worker_failed, reconnect_exhausted | `mode=demo|waiting|server`/`plane`/`peer`/`attempts`/`err` |

### 8.5 节流

热路径错误日志首条即时，之后按 `LOG_THROTTLE_INTERVAL_NS`（1s）汇总；
`--packet-trace` 不受节流（它本身就是语料）。push 拒绝汇总用
`LOG_REJECT_INTERVAL_MS`。节流只影响日志密度，不影响计数。

## 9. 判读顺序与常见误读

**Client**：`state`（活着吗/路由）→ `net`（链路通不通、丢/错/退避）→ `po`
（水位、目标、重锚、缺失、掩盖）→ `pb`/`stream`（真的在出声吗、有没有 xrun）。

**Server**：`state`（活着吗/会话数）→ `audio`（格式/采集源/切换）→ `capture`
（采集回调与时间线）→ `pktz`/`ring`（切包与积压）→ `dsp`（编码/发送/pacing）→
`net`（逐族收发/心跳）→ `sess`（会话）。

常见误读：

1. **`po.anchored=false` 时的 `playout_age_ms=0`** 是"还没有数据"，不是 0ms 延迟。
2. **`lead_slots`/`lead_ms` 是水位，不是延迟**；`target_slots`/`target_ms` 是设定值，
   不是实际 lead。
3. **`target_slots` 与 `desired` 不是一回事**；快照只有 `target_slots`（及其在
   `apply{target_generation=}` 里的代次标签），`desired` 只在 `event=playout.target_eval` 日志行。
4. **`reanchors` 在 u64 路径趋零**；恢复看 `drop_events`/`drop_frames`/`resync_events`，
   不要拿 `reanchor_src`/`reanchor_suppressed` 解释生产恢复。
5. **`conceal_source_slots`/`conceal_loss_slots` 不是丢包计数**；它们是播放侧掩盖槽的
   归属。`missing_slots = conceal_source_slots + conceal_loss_slots` 只在播放侧成立。
6. **`empty_event_skips` 不是 underrun**；`catchup_frames` 偏大才是"我们迟到了"。
7. **`served` 与 `rx_pkts` 合计口径**：单族实例合计等于该族；两族都在服务时才展开
   逐族明细。`v4_heartbeat_received`/`v6_heartbeat_received` 冻结而
   `v4_rx_pkts`/`v6_rx_pkts` 有流量，说明该族收包路径死了。
8. **`removed` 包含 `expired` 与 `removed_by_clear`**，不能相加。
9. **`stale_events` 是事件归属过滤的可观测量**；非零说明 provenance 过滤拦下了东西，
   不是"采集丢了这么多"。
10. **`e2e_ms` 不含网络段**，也不是采集→出声；系统端点 SRC 的延迟也不在账本里。
11. **`pktz.input_blocks`/`input_bytes` 不含 `unaligned_blocks`**：只计写入环的块，
    未对齐块由 `unaligned_blocks` 单独计数；不要用 `input_bytes` 与
    `frames_emitted × 槽字节` 的差推算丢弃量。
12. **`ring.backlog_ms` 与 `ring.written_frames`/`skipped_frames` 是两种维度**：
    前者是此刻积压时长，后者是累计流量；积压持续增长才是编码侧跟不上。
13. **`event=<domain>.<action>` 行不是快照**：`event=client.*` / `event=server.*` /
    `event=cli.*` / `event=capture.*` / `event=udp.*` 是自由文本，键不进 1s 快照，也不进 C API/JNI；
    `err="..."` 里的引号是 schema 的一部分（值含空格必须引用），不要按空格硬切字段，
    也不要拿它当快照键去 grep。
14. **`event=server.udp_health state=degraded` 不是 runtime Degraded**：它是逐族收包
    健康告警（`family`/`silent_ticks`），只说明该族此刻没有心跳；runtime 是否降级看
    `state{state}` 与 `event=server.degraded`。同理 `event=server.family_degraded` 是
    绑定期的族降级，不是会话终态。

## 10. 字段与点位的验证入口

| 内容 | 权威位置 |
|---|---|
| Client 快照字段 | `aqua_core/include/aqua/runtime/client_diagnostics_snapshot.h` |
| Server 快照字段 | `aqua_core/include/aqua/runtime/server_diagnostics_snapshot.h` |
| 渲染键/精度/块名 | `aqua_core/src/diagnostics/snapshot_view.cpp`、`snapshot_view.h` |
| `k=v` 与 `T/D/R` | `aqua_core/include/aqua/diagnostics/field_block.h`、`src/diagnostics/field_block.cpp` |
| 一行组装与块过滤 | `aqua_core/src/diagnostics/snapshot_line.cpp` |
| 账本语义 | `aqua_core/include/aqua/runtime/latency_ledger.h` |
| 趋势观测 | `aqua_core/include/aqua/runtime/lead_trend.h` |
| 节奏常量 | `../aqua_core/include/aqua/config/diagnostics_config.h`、`runtime/runtime_state.h` |
| C API 字段清单 | `aqua_core/include/aqua/c_api/aqua_capi.h`、`src/c_api/aqua_capi.cpp` |
| JNI 写入序 | `aqua_core/src/c_api/android/jni/aqua_jni.cpp` |
| Android 解码 | `aqua_app/aqua_android/app/src/main/java/com/aquawius/aqua/native/` |
| 日志初始化与级别 | `aqua_core/include/aqua/logger/logger.h` |

## 11. 已知的显示层偏差（按行为记录，不改代码）

1. **（已删除）扁平 JNI 数组**：C API v1 只有 5 组模块化快照，不再有
   `aqua_client_diagnostics_t` / `AQUA_DIAGNOSTICS_FIELD_COUNT` 或扁平数组下标契约。
2. **（已修正）`event=cli.playback_options` 的来源后缀**：parser 现在为
   `prov.capacity` / `prov.startup_target` 显式赋值，显式传 `--capacity-ms` /
   `--startup-target-ms` 时后缀为 `cli`。
3. **（已删除）旧 `jitter_control` 组**：TargetController 已删除，该组多数字段无来源；
   已整体删除，不再输出 `desired_slots` / 上下限 / 水位带 / 欠载补偿 / 收敛路径。
   真正的 desired 只在 `event=playout.target_eval` 行；快照只保留有来源的
   adaptive / tail / stall / 实际 target 与真实 T_max。
4. **`control_protocol.h` 的能力位注释过期**：注释称源静默改为静音样本、线上不再
   有零负载 marker；当前代码仍发送 PT=98 时钟 marker（零负载、不占内容 seq）。
   行为以 `network_frame.h` 和 dispatcher 为准。
5. **`stream` 块里 `frames_per_burst` 的历史口径**：WASAPI 侧现在报**选定引擎周期**，
   不是 fundamental；`engine_period_fundamental_frames` 才是 fundamental。两列一起看
   才解释得了周期为何是某个值。
