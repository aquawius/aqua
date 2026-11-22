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

- **仪表值**：直接显示，如 `cap=55`、`anchored=true`、`state=drop_to_target`。
- **速率字段**：显示 `累计/窗口增量/每秒速率` 三段，如 `pull=1200/60/59.8`。
  第三段才是速率；第一段是总计。首拍没有基线，显示 `T/0/0.0`；计数器回退时
  增量记 0，不出现负速率。
- 浮点默认 2 位小数，渲染点可按需指定精度（例如 `ratio=1.00000`）。
- 布尔打印 `true/false`；枚举打印稳定短名（如 `pstate=running`、`drop_r=high_water`）。
- **嵌套组**：块内可以有 `name{k=v ...}` 形式的嵌套组（如
  `po{... apply{gen=2 ...}}`），表示"同一时刻的一组读数"；组内键与外层同名时
  （如 `tgt`/`lead`）各自独立近似，不要跨组混读。
- 数值为零不等于"没工作"：先看字段是累计量、瞬时量，还是"该机制未启用"的哨兵。

### 1.3 快照不是事务

`ClientDiagnosticsSnapshot` / `ServerDiagnosticsSnapshot` 是一次聚合读值：各字段是
独立 relaxed 原子近似值，**同一行内不保证来自同一瞬间**，也不保证彼此自洽。
它们只用于监控/显示，**不参与任何控制决策**。需要判断因果时，用同一秒内的多个
块交叉核对，或看日志点位的顺序，而不是把一行当成一次事务。

## 2. Client 快照分组

字段契约在 `aqua_core/include/aqua/diagnostics/client_diagnostics_snapshot.h`，
`kDiagFormat = 3`（`state{fmt=3}`）。下面按子结构列字段与读法。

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

音频错误**不在快照里**：错误经 `last_audio_error()` 与 `audio_error_epoch()` 独立
上报（epoch 变化检测 + 恢复清零语义），不要到快照里找错误码。

### 2.2 `net`：UDP 数据面与 heartbeat

| 字段组 | 字段 |
|---|---|
| transport 计数 | `transport.rx_packets`、`rx_bytes`、`rx_errors`、`rx_unreachable`、`tx_packets`、`tx_bytes`、`tx_errors`、`tx_dropped`、`tx_enqueue_failures`、`tx_queue_depth` |
| 接收健康 | `transport.rx_consecutive_errors`、`transport.rx_last_error_code` |
| heartbeat | `heartbeat_ack_count`、`heartbeat_ack_misses`、`heartbeat_ack_age_ms`、`heartbeat_failed`、`heartbeat_handshake_send_attempts`、`heartbeat_ack_miss_events` |
| datagram 分类 | `audio_frames_accepted`、`rx_audio_sequence_gap_events`、`rx_audio_sequence_missing_frames`、`malformed_datagrams`、`unexpected_sender_datagrams`、`wrong_session_acks`、`audio_payload_mismatches`、`non_audio_datagrams` |
| estimator 观测 | `estimator_jitter_ms`、`estimator_base_delay_ms`、`estimator_transit_ms`、`estimator_transit_level_ms`、`estimator_transit_step_events`、`estimator_last_transit_step_ms`、`estimator_reordered_packets`、`estimator_duplicate_packets`、`estimator_late_packets` |
| 测试注入 | `injected_audio_drops`（仅 `--drop-audio-percent`，生产为 0） |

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
- `arrival_ahead_slots`（渲染键 `ah`）= `frontier − floor(media_frontier/F) − 1`，
  槽单位向下取整。稳态约 −1；`>0` 表示到达流领先内容前沿，是锁死最早期指标。
  仅 u64 有效；u16 冻结路径为 0 哨兵。
- `max_target_slots`（`tmax`）与 `target_headroom_slots`（`hr`）由同一条 u64/u16
  守卫派生，不要写死某个会话的值；2ms/Opus 5ms 等不同 ptime 下它们不同。
- `play_floor_slot`（`pfloor`）是 store 落地的 play floor，不是几何地板；
  `target_floor_ms`（`floor`）是控制器运行期地板（几何与漂移的合成）。
- `conceal_source_slots` 与 `conceal_loss_slots` 是两类掩盖的归属计数；`missing_slots`
  是总缺槽。不要把 `conceal_*` 当成"恢复的样本"。

target trace（末尾追加，只观察）：

- `target_generation`：每次**实际** T 变更 +1（u64 帧级 / u16 槽级的 rise、fall，
  `--playback-test-force-target-slots` 钉住值变化，以及 reset 把 T 重播种到不同值）。
  语义约定 **"gen 不变 ⇒ T 不变"**：诊断/日志用同一个 `gen` 把快照、`TGT_EVAL`
  与 `TGT_CHG` 串起来。构造后初始 T 不算变更（从 0 起），reset 不清零。
- `rate_state`：音频侧最近一拍速率环的控制动作（`0` normal / `1` freeze /
  `2` reset，即 `audio::RateLoopState`），由 `StorePlaybackStage` 按控制器
  Recover 状态映射；直通（rate_control=off）拍不更新，保持 `0`。
- `rate_saturated`：最近一拍速率倍率是否顶到 ±`max_ratio`；是**瞬时**判据，
  与累计量 `obs_rate_saturated` 不是一个东西。
- `last_drop_target_slots` / `last_drop_target_gen` / `last_drop_lead_slots`：
  最近一次 DropToTarget 的动作现场——当时生效的 T 槽数、T 代次、动作**前**的
  lead（槽，与 `po.lead` 同口径向上取整）；触发源仍看 `last_drop_reason`。
  只在 drop 拍更新，reset 清零（新会话）。

### 2.4 `source_clock`、`playout_decision`、`playback`、`stream`

`source_clock`（SourceClockTracker 快照，纯观测，不驱动播放）：
`valid`、`generation`、`frontier_media`、`exact_source_media`、`playhead_media`、
`gap_cause`（0 Unknown 1 Source 2 Network）、`source_silence`、`marker_media`、
`loss_events`、`late_deficit`。

`playout_decision`（回答"target 为什么是这个值"）：
`adaptive`、`geometric_floor_slots`、`tail_p99_ms`、`tail_samples`、`stall_events`、
`stall_peak_ms`、`last_stall_gap_ms`、`arrival_interval_ms`。
**`desired` 与 `reserve` 不在快照里**：它们只出现在控制面日志
`TGT_EVAL` / `TGT_CHG` 行（见 §8；`AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG`
门控，**不需要**打开 RT 日志宏）。C API 旧 `jitter_control.desired_slots`
没有数据来源，恒为 0。`playout_decision` 组本身仍不由 CLI 的 1s 行渲染；
同一秒内的 `tail`/`stall` 输入以 `TGT_EVAL` 行（5s 评估节奏）为准。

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
`catchup_frames` 远大于引擎周期才是"我们迟到了"；AAudio 的 `xrun_count` 才是
真正的欠载计数，两边语义不可互换。

`remote`（服务端通告的远端格式）：`sample_rate`、`channels`、`encoding`、
`bitrate_kbps`、`frame_count`。

### 2.5 `lead_trend`

`slope_ms_per_min`、`mean_ms`、`min_ms`、`max_ms`、`residual_std_ms`、`samples`、
`window_seconds`。采样至少间隔 500ms、窗口 180s、环容量 512；预滚期
（`play_sequence == 0`）不采样。CLI 只渲染斜率、窗口极值与样本数。正斜率 =
水位在长，负斜率 = 在缩；斜率与残差一起看，才能区分"时钟漂移"与"来回喘"。

### 2.6 Client 渲染键（短名）

```text
state:  state route ls seq fmt
net:    rx rxB rxerr rxunr tx txB txerr drop enqf q ack miss hb_age hb_fail
        hshk miss_ev af gap_ev gap_fr mal unsnd wsa plm nona jit base tr trlvl
        tstep reord dup late est_pk est_gap est_miss est_tgap est_tslot
        mk_rx mk_conf mk_heur mk_only base_set rx_consec rx_ecode udp_fam
        sentinel learned dropinj est_lpure est_learly est_ldelay
po:     见 §4
pb:     running pstate err pull pf sil fmt_ovf stale empty_skip catchup
        catchup_max cb_frames rate_adj cb_cost_ns cb_cost_max_ns cb_over
stream: backend rate ch perf fpb cap cb pad xrun ep ep_min ep_max ep_def
        ep_fund resample mix_rate mix_ch buf_size out_buf clk_lat_ns clk_pos
        clk_hz rmt_rate rmt_ch rmt_enc rmt_kbps rmt_F
led:    dec* store ep sum tot un
```

短名与快照成员的对应关系见 §2.1–§2.5；`po` 的完整键表在 §4。

## 3. Server 快照分组

字段契约在 `aqua_core/include/aqua/diagnostics/server_diagnostics_snapshot.h`。

### 3.1 生命周期、格式、采集

| 字段组 | 字段 |
|---|---|
| 生命周期 | `state`、`last_audio_error`、`capture_running` |
| 会话契约 | `audio_format`、`frame_count` |
| capture 计数 | `audio_events`、`packet_queries`、`packet_empty`、`packets_ready`、`get_buffer_success`、`callbacks`、`silent_callbacks` |
| 事件饥饿 | `quiescent_events`、`quiescent_ms`、`state`、`current_quiescent_ms`、`max_quiescent_ms` |
| 时间线缺口 | `last_resume_gap_frames`、`last_timeline_gap_ms`、`timeline_skipped_frames` |
| 吞吐 | `captured_frames`、`captured_bytes` |
| packet 形状 | `packet_frames_last`、`packet_frames_min`、`packet_frames_max` |
| 端点几何 | `endpoint_buffer_frames`、`stream_generation`、`position_epoch`、`pos_valid`、`position_invalid_events` |
| WASAPI 时钟探针 | `first_device_position`、`last_device_position`、`first_qpc_ns`、`last_qpc_ns`、`first_position_captured_frames`、`last_position_captured_frames`、`first_position_steady_ns`、`last_position_steady_ns` |
| 事件归属 | `stale_events_dropped`、`stale_state_events_dropped`、`data_discontinuity_events` |

`resume_gap_fr` 是采集后端报的"恢复欠账"，`last_timeline_gap_ms`（渲染键
`tgap_ms`）是 CaptureTimeline 按 QPC 补进时间戳的空洞，`timeline_skipped_frames`
（渲染键 `tskip_fr`）是同一事件跳过的采样帧数；三者不同源，不能相加解释成一次事件。
WASAPI 时钟探针只能在同一 `stream_generation` 与 `position_epoch` 内比较；
`pos_valid=false` 时 0 不代表无数据。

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

`dropped_frames` 是编码→发送交接队列满丢，按流合计；`catchup_drains` 计补发
总帧数，不是 episode 数；`phase_resets` 才是晚醒超追赶上限的真丢拍证据，正常为 0。

### 3.4 `net` / `session`

`net.transport` 逐族保存 `v4` / `v6` 的 `UdpTransportStats` 与 `served_v4` / `served_v6`；
`total()` 是两族相加（队列深度取较大者，连续错误取较大者，错误码取非零者）。
`net` 另有 `heartbeat_received` / `heartbeat_rejected`（及其逐族分项）、
`sessions_established` / `sessions_refreshed` / `heartbeat_ack_attempts`、
`malformed_datagrams`、`non_heartbeat_datagrams`。

`session`：`active`、`created`、`connected`、`refreshed`、`removed`、`expired`、
`removed_by_clear`、`activity_count`、`activity_oldest_age_ms`、
`activity_newest_age_ms`、`session_age_ms`。
`removed` 已包含 `expired` 与 `removed_by_clear`，三者不能相加求总数。
`age_old` 是"距上次控制面 keepalive"（1Hz 下呈锯齿），`sess_ms` 是"最老会话存活
时长"，两个量不要混。

### 3.5 Server 渲染键（短名）

```text
state:   state sess udp
audio:   capture err fmt F src cstate sw route [dev] ls cf cb pkt qst
capture: ev poll empty ready getbuf cbk scb qe q_ms cf cby epbuf stale stale_st
         disc_ev pos_invalid resume_gap_fr tgap_ms tskip_fr capgen posepoch posok
         posdev posqpc_ns posfr possteady_ns
pktz:    blk by frm unal
ring:    backlog_ms wr skip
dsp:     enc bc nocl ef df drop pub wake paced blk_age blk_age_p99 enc_us
         enc_p99_us enc_max_us catchup cu_burst cu_maxburst cu_reset
net:     served rx rxB rxerr rxunr tx txB txerr drop enqf q hb_recv hb_rej
         sess_est sess_ref hb_ack mal nonhb [v4rx v4tx v4hb v6rx v6tx v6hb]
sess:    act crt con ref rem exp rmbc age_n age_old age_new sess_ms
led:     blk lag enc sum tot un
```

`audio.cf` 是累计采集帧（仪表），`capture.cf` 是同一计数的 `T/D/R` 视图；同名但
显示口径不同，不要按同名把两个数字相加。`net` 的逐族键只在两族都服务时展开。

## 4. `po{}` 渲染键

`po` 是播放窗口块。外层由 `SnapshotLine` 写成 `po{...}`，内部是空格分隔的
`k=v`；下列键按 `snapshot_view.cpp` 的渲染顺序列出（顺序可能随版本微调，语义稳定）。

| 键 | 含义 / 来源 |
|---|---|
| `on` | 播放窗口已建立 |
| `anchored` | 播放头已锚定；false 时 `play_age`/`arr2spk` 为 0 是"还没有数据"，不是 0ms 延迟 |
| `cap` | 容量槽数 |
| `lead` | `槽数(毫秒)`，当前水位 |
| `tgt` | `槽数(毫秒)`，当前目标 T |
| `lead_slope` | lead 趋势斜率（ms/min） |
| `slope_n` | 趋势样本数 |
| `span` | 趋势窗口内的 lead 极值（ms） |
| `play` | 播放序列表头 |
| `epoch` | 重锚代次 |
| `reanc` | 重锚计数（`T/D/R`） |
| `restart_reanc` | 设备重启/停顿恢复触发的重锚累计 |
| `conceal_src` | 源断档静音槽 |
| `conceal_loss` | 网络丢包 PLC/fill 槽 |
| `render_gap` | 渲染断流恢复次数 |
| `gap_p99` | 实测到达间隔 P99（ms，负值 = 未建立） |
| `floor` | 运行期 target 地板（ms） |
| `ratio` | 速率执行器倍率（1.0 = 不修正） |
| `lstart` | 开播时的起始深度（ms） |
| `lskip` | 开播时跳过的槽折毫秒 |
| `lp50` / `lp99` | lead 分位数（ms） |
| `lover` | lead 超过双倍 target 的拍数 |
| `fwd` | 稳态前推次数，正常恒 0 |
| `tgt_chg` | target 变更动作计数（历史口径：升/降动作即计，含被 T_max 钳住的 rise 与 forced 重复钉住；与 `target_generation` 不保证相等，后者只计**实际**值变化） |
| `play_age` / `play_age_p99` / `play_age_max` | 到达 → 开播（ms） |
| `arr2spk` | 到达 → 出声 = `play_age` + 端点缓冲（不含网络段） |
| `dec_us` / `dec_p99_us` / `dec_max_us` | 解码耗时（µs；PCM 恒 0） |
| `pull` / `pf` / `sil` | pull 次数 / 帧 / 静音帧（`T/D/R`） |
| `miss` | 缺失槽（`T/D/R`） |
| `late` / `oow` | 迟到 / 窗外（`T/D/R`） |
| `plc` / `fill` | Opus PLC 槽 / PCM 填补槽 |
| `plc_fail` / `dec_fail` | PLC 失败 / 解码失败槽 |
| `uratio` | `missing_frames / pull_frames` |
| `fduty` | `fill_slots × F / pull_frames` |
| `frontier` | 已见最大扩展序号 |
| `media` | exact media 前沿（media_frame） |
| `reanc_src` | 后退重锚触发源 `deficit/consecutive/fraction`（u16 对账；u64 趋 0） |
| `supp` | 压制原因 `cooldown/gate` |
| `drop` / `drop_fr` | DropToTarget 次数 / 累计跳过帧 |
| `resync` | Resync 次数 |
| `drift` | 源时钟漂移前馈估计（ppm） |
| `drift_ok` | 漂移估计是否 valid |
| `bl_ewma` | 速率环滤波后水位（ms，PI 实际输入） |
| `I` | PI 积分项（相对量） |
| `dfloor` | 漂移地板项（ms） |
| `scp` | 源时钟观测：`v<valid> g<generation> f<frontier> e<exact> ph<playhead> gap<cause> sil<0/1> mk<marker>` |
| `state` | `PlayoutState` 短名（`prebuffer` / `content` / `conceal` / `starved` / `source_silence` / `drop_to_target` / `resync`） |
| `pfloor` | store 落地 play floor（槽；无 = 0 哨兵） |
| `ah` | `A−H` 槽（稳态约 −1，`>0` 表示到达领先内容前沿） |
| `oow_now` | 连续越窗瞬时值 |
| `tmax` | T_max（槽） |
| `hr` | headroom（槽） |
| `freanc` | 前向重锚计数（区别于 `fwd` 稳态前推） |
| `drop_r` | 最近一次 DropToTarget 原因短名 |
| `obs_sat` | 速率环饱和累计（只观察） |
| `obs_late` | late deficit 快照（只观察） |
| `apply{...}` | 音频侧应用组（末尾追加，与上面的同名键**分组隔离**）：`gen` = T 代次（与 `TGT_EVAL`/`TGT_CHG` 的 `gen=` 同一序列）、`tgt`/`lead` = 槽数(毫秒)、`bl` = 速率环 bl_ewma（ms）、`ratio`/`I` = 速率环输出/积分、`rate` = 最近一拍 `RateLoopState` 短名（normal/freeze/reset）、`sat` = 该拍是否顶到限幅 |
| `hdrop{...}` | 最近一次 DropToTarget 硬动作现场（末尾追加）：`r` = 原因短名（同 `drop_r`）、`tgt` = 动作时 T 槽数、`gen` = 动作时 T 代次、`lead` = 动作**前**的 lead 槽数 |

形状示例（值为占位，不要逐字对照现场）：

```text
Client diag: state{state=running route=follow_system ls=none/0ms seq=0 fmt=3}
  net{rx=... jit=0.40 ... est_lpure=... est_learly=... est_ldelay=...}
  po{on=true anchored=true cap=55 lead=6(12.0ms) tgt=6(12.0ms)
     lead_slope=+0.2ms/min slope_n=240 span=10.0..14.0ms play=1234 epoch=0
     reanc=0/0/0.0 restart_reanc=0 conceal_src=0 conceal_loss=0 render_gap=0
     gap_p99=7.9 floor=11.0 ratio=1.00000 lstart=12.0 lskip=0.0 lp50=12.0
     lp99=14.0 lover=0 fwd=0 tgt_chg=0 play_age=2.0 ... miss=0/0/0.0
     ... frontier=... media=... drop=0 drop_fr=0 resync=0 drift=0.0
     drift_ok=false bl_ewma=12.0 I=0.000000 dfloor=0.0
     scp=v0 g0 f0 e0 ph0 gap0 sil0 mk0 state=content pfloor=... ah=-1
     oow_now=0 tmax=45 hr=10 freanc=0 drop_r=none obs_sat=0 obs_late=0
     apply{gen=2 tgt=6(12.0ms) lead=8(16.0ms) bl=12.00ms ratio=1.00000 I=0.000000
       rate=normal sat=false} hdrop{r=high_water tgt=6 gen=1 lead=34}}
  pb{running=true pstate=running ...} stream{backend=wasapi ...} led{dec*=... store=... ep=... sum=... tot=... un=+...}
```

## 5. 延迟账本（`led`）

账本把一条路径拆成可命名、可相加的段，并回答：**这些段加起来，是否等于独立测到的
总延迟？** 未归因应接近 0；持续偏大说明有环节没埋点。

```text
led{dec=0.87* store=16.3 ep=4.2 sum=21.4 tot=21.6 un=+0.2}
```

| 记号 | 含义 |
|---|---|
| `name=1.23` | 参与求和的段 |
| `name*=1.23` | **参考值**：显示但不求和（它包在别的段内部，例如解码发生在 store 等待里） |
| `name*=—` | 未埋点/本轮不适用；**不是 0**，不计入求和 |
| `sum` | 各段之和（只含参与求和的段） |
| `tot` | 独立测量的总延迟；没有独立测量时等于 `sum` |
| `un` | `tot − sum`，应接近 0；偏大 = 有环节没记账 |

- **Client**：`dec*`（解码，参考值）+ `store`（存店等待）+ `ep`（端点缓冲）= `tot`；
  `tot` 来自 `e2e_ms`，是独立测量。
- **Server**：`blk`（采集块首样本 → 写环）+ `lag`（环积压）+ `enc`（编码均耗时）。
  服务端没有独立总延迟测量，`tot = sum`，账本可读但不能当校验；端到端校验在客户端。
  `blk` 没有样本时渲染 `—`，不是 0。

## 6. 测试专用与生产路径

| 项 | 生产默认 | 说明 |
|---|---|---|
| `injected_audio_drops` / `--drop-audio-percent` | 0 | 测试注入：到达 estimator 之后按序号哈希丢包，只影响播放观察，不改变 target |
| `--playback-test-force-target-slots` | 0 | 测试钩子：强制 T 设定值，绕过 5s 评估与投票；不在快照里 |
| `jitter_control` 旧组（`desired_slots`、水位带、episode 等） | 0 | TargetController 已删除，仅保留 ABI；多数字段无来源 |
| `jitter_buffer` 旧组 | 部分映射 | 只搬有来源的计数（water/used/capacity/reanchor/pull 等）；`push_*`、`fill_episodes`、`drop_episodes`、`episode_state` 等为 0；`push_rejected_late` 实际映射 `po.late`，`fill_corrected_slots` 映射 `po.fill_slots` |
| u16 路径相关字段 | 0 哨兵 | `reanc_src` / `supp` 只在 u16 对账；`ah` 仅 u64 有效 |
| 三个 RT/决策日志宏 | OFF | Debug preset 打开；Release preset 关闭；不能作为生产基线 |

## 7. C API / JNI 暴露边界

### 7.1 只服务 client 播放侧

C API（`aqua_core/include/aqua/c_api/aqua_capi.h`）只服务 Android/JNI；
桌面 CLI/GUI 直接链接 core。server 诊断快照没有 C API。C API 的职责是
"把 ClientRuntime 的快照搬过 C 边界"，不是第二套诊断模型。

### 7.2 两套契约并存

| 契约 | 结构 | 运行期形状 |
|---|---|---|
| 扁平数组 | `aqua_client_diagnostics_t` | 字段按声明顺序；无 `field_count` 头；当前 `AQUA_DIAGNOSTICS_FIELD_COUNT = 116 + 35 = 151` |
| 模块化分组 | `aqua_client_store_diag_t` / `_jc_` / `_playback_` / `_jb_` / `_net_` / `_stream_` / `_state_` / `aqua_client_ledger_t` | 每组的 `[0]` 是 `field_count`，其后按声明顺序；JNI 返回 `LongArray(field_count)` |

模块化分组的当前字段数（含 `[0]`）：

| 分组 | 字段数 | C getter | JNI | Kotlin |
|---|---:|---|---|---|
| state | 9 | `aqua_client_get_state_diag` | `nativeGetStateDiag` | `AquaStateDiag` |
| stream | 28 | `aqua_client_get_stream_diag` | `nativeGetStreamDiag` | `AquaStreamDiag` |
| net | 43 | `aqua_client_get_net_diag` | `nativeGetNetDiag` | `AquaNetDiag` |
| jb | 62 | `aqua_client_get_jb_diag` | `nativeGetJbDiag` | `AquaJbDiag` |
| jc | 31 | `aqua_client_get_jc_diag` | `nativeGetJcDiag` | `AquaJcDiag` |
| playback | 14 | `aqua_client_get_playback_diag` | `nativeGetPlaybackDiag` | `AquaPlaybackDiag` |
| ledger | 7 | `aqua_client_get_ledger` | `nativeGetLedger` | `AquaLedger` |
| store | 40 | `aqua_client_get_store_diag` | `nativeGetStoreDiag` | `AquaStoreDiag` |

当前 Android App 的 `AquaDiagnostics` 只读模块化分组；扁平 `nativeGetDiagnostics`
仍注册/导出，但当前 Kotlin 组合视图不再消费它。加字段时若仍要维持扁平契约，
必须同时改 C 头计数、capi 搬运与 JNI 写入；模块化分组只改本组四处。

### 7.3 单位与哨兵

跨 JNI 一律 `jlong`；毫秒量转**微秒**（整毫秒会截掉 0.87ms 这类关键零头），
比值放大 1e6，`ns` 与计数原样传输。负数原样保留（例如 `tail_p99_ms < 0`
表示窗口未满）。`u16` 冻结路径的部分字段用 0 当"不适用"哨兵，
不要把 0 当真实测量值。

### 7.4 没有跨过 C 边界的量

- `desired`、`reserve`：只在 `TGT_EVAL` / `TGT_CHG` 日志里；快照、C API、JNI 都没有。
- target trace（`target_generation`、`rate_state`、`rate_saturated`、
  `last_drop_target_slots`、`last_drop_target_gen`、`last_drop_lead_slots`）：
  只在内部快照与 CLI 的 `po{}`（`apply{}`/`hdrop{}`）；模块化 C API 分组尚未追加，
  需要时按“本组四处”一起改（§7.2）。
- `loss_pure` / `loss_early` / `loss_delay`：只在 CLI 的 `est_lpure/learly/ldelay`。
- `lead_trend`、`source_clock`、`playout_decision` 的大部分字段、`scp`、`ah` 的
  完整来源链：只有 CLI/内部快照；C API 只暴露其中一部分（store/jc/net 组）。
- `--playback-trace` 的 `JBT` 行只进日志，不进快照。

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
| `AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG` | estimator 观测/判定、push strand 跳变告警、target 评估与变更（`TGT_EVAL`/`TGT_CHG`） | OFF（Debug preset ON） | 非 RT（push strand / 控制线程），但每包路径带锁格式化 |

这三个是**编译期**开关，改 `--log-level` 看不到；只能短时间复现问题，不能作为
生产基线。Debug preset 打开、Release preset 关闭。

### 8.3 当前日志点位

| 前缀 / 位置 | 级别与门控 | 何时出现 / 用途 |
|---|---|---|
| `CLI config:` | Debug，无宏 | 启动期完整生效配置（client） |
| `CLI effective JB options ...` | Debug，无宏 | 启动期 `--playback-*` 最终值与来源后缀；capacity/min-target 的来源后缀恒为 `default`（见 §9） |
| `ClientRuntime config:` | Debug | client 运行期配置（容量、min-target、心跳、播放设备） |
| `ClientRuntime playback pipeline ready:` | Debug | 会话几何、槽数、解码器建立 |
| `ClientRuntime: playback served by PacketStore ...` | Info | 播放窗口 prefill / capacity |
| `ClientRuntime: playout starts ...` | Info | 开播后一行（`start_skip==0` 也出）；`init_tgt`=策略初始目标、`tgt`=实际动态 T、`gen`=其代次 |
| `ClientRuntime: rate control ...` | Debug | 速率执行器是否启用（编码不支持时 warn 并禁用） |
| `ClientRuntime geometric floor recalibrated ...` | Info | 设备切换/callback 几何变化后地板校正 |
| `ClientRuntime network stall:` | Debug，无宏 | estimator 判定 stall 时；`not into J` 说明它没进 J；`t_ns` 与 `TGT_*`/`EST_*` 同一单调钟 |
| `ClientRuntime timeline jump:` | Warn，无宏，按 1s 节流 | 连续 seq 的 timestamp 差 ≠ F；请求重锚的第一现场；`t_ns` 与 `TGT_*`/`EST_*` 同一单调钟 |
| `JBT seq=...` | Trace，`--playback-trace` | 每包一行离线语料；需 `--log-level trace` + `--log-file` |
| `JitterEstimator ...`（anchor/milestone/transit/SSRC reset） | Debug，`AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG` | 观测/判定层里程碑 |
| `EST_STALL` / `EST_SOURCE_SKIP` / `EST_TIMELINE_GAP` | Debug，`AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG` | 稳定 `k=v`：`t_ns`（与 `TGT_EVAL`/`TGT_CHG` 同一单调钟）、seq、gap/excess/threshold、arrival/sender/diff、marker 佐证 |
| `TGT_EVAL` | Debug，`AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG`（**不需要** RT 宏） | 每次真实 5s 评估一行：`t_ns eval gen tail stall loss arrgap block floor dfloor max target_ms desired cur reserve_ms rise fall floor_driven decision` |
| `TGT_CHG` | Debug，`AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG` | 每次**实际** T 变更一行：`t_ns gen from_slots to_slots from_frames to_frames why desired reserve_ms`；`why=rise/fall_floor/fall_jitter/forced` |
| `playout reanchor applied` | Debug，`AQUA_CLIENT_RT_DEBUG_LOG` | 重锚原因、play 前后、epoch |
| `ClientRT pull:` / `ClientRT reanchor applied:` | Trace / Warn，`AQUA_CLIENT_RT_DEBUG_LOG` | 每拍 pull 摘要 / 应用重锚 |
| `ServerRuntime config:` / `packet duration requested=... actual=...` / `dispatch source = block ring` | Debug / Info | server 启动期几何与路径 |
| `ServerRuntime UDP data plane ready:` / `control server: listening on ...` / `UdpServer ... bound on ...` | Info | 绑定/数据面结果 |
| `ServerRT capture block:` / `capture written:` | Trace，`AQUA_SERVER_RT_DEBUG_LOG` | 采集块交付/写环（需宏 + trace） |
| `ServerRT capture block dropped:` | Trace，`AQUA_SERVER_RT_DEBUG_LOG` | 停止/切换窗口内采集仍交付但被丢弃 |
| `dispatcher: stream ready` / `wire encode empty` / `broadcast failed` / `clock marker send failed` | Info / Warn | 每流建立与发送异常；异常日志按 1s 节流 |
| `UDP recv error:` / `UDP recv recovered` / `UDP send ...` | Debug/Trace | 收包错误、退避恢复、发送路径 |
| `control server: session ... created` / `rejected connect` | Debug / Warn | 握手成功/拒绝（含 caps/stream/codec/F） |
| `client runtime: starting playback recovery` / `resync` / `device error` | Info / Warn | 播放恢复、resync、设备错误 |
| `server runtime: capture source quiescent/resumed` | Info | 采集源停采/恢复（源断档的第一现场） |
| `UDP receive health:` | Warn | 逐族心跳停摆告警 |
| `WASAPI playback started` / `WASAPI capture started` / `AAudio playback started` | Info | 后端实际协商结果（含格式、周期、容量） |

要点：

- 每秒诊断行本身是 **Info**；`--log-level debug` 增加启动配置与判定明细，
  `trace` 才包含逐包 `JBT` 和底层收发。
- `ClientRuntime network stall` 与 `timeline jump` 不在编译期宏里（Release 也能看到），
  但前者是 Debug 级，后者是 Warn 级。
- `TGT_EVAL` 字段口径：`eval` 是真实 5s 评估序号（reset 不清）；`gen` 是评估后生效的
  T 代次（本拍没有实际变更时就是上一行的值）；`cur` 是**评估前**的槽数（与
  `TGT_CHG.from_slots` 对齐，"这一拍变没变"看 `cur` 与 `to_slots`/`gen` 的组合）；
  `dfloor` 是钳到 T_max 后的漂移地板项（u16 恒 0）；`max` 是 T_max（ms）；
  `rise`/`fall` 是评估结束时的涨跌票数。一次实际变更在同一 `t_ns`/`eval` 下先出
  `TGT_CHG`、再出 `TGT_EVAL`。
- `TGT_CHG` 的 `from_frames`/`to_frames` 在 u16 与 forced 路径由槽视图 × F 派生，
  只有 u64 控制律路径是精确帧值；`why=forced` 表示测试钩子钉住值变化，不是控制律动作。
- `TGT_EVAL` / `TGT_CHG` 是 `desired`/`reserve` 的唯一文本来源；两者在
  `AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG`（Debug preset + Debug 级别）下出现，
  **不需要打开任何 RT 日志宏**。Release 快照里没有 `desired`，不要去找。
- `--playback-trace` 打开但日志级别不到 trace 时会打一条 warn，避免"开了没输出"。

### 8.4 节流

热路径错误日志首条即时，之后按 `LOG_THROTTLE_INTERVAL_NS`（1s）汇总；
`--playback-trace` 不受节流（它本身就是语料）。push 拒绝汇总用
`LOG_REJECT_INTERVAL_MS`。节流只影响日志密度，不影响计数。

## 9. 判读顺序与常见误读

**Client**：`state`（活着吗/路由）→ `net`（链路通不通、丢/错/退避）→ `po`
（水位、目标、重锚、缺失、掩盖）→ `pb`/`stream`（真的在出声吗、有没有 xrun）。

**Server**：`state`（活着吗/会话数）→ `audio`（格式/采集源/切换）→ `capture`
（采集回调与时间线）→ `pktz`/`ring`（切包与积压）→ `dsp`（编码/发送/pacing）→
`net`（逐族收发/心跳）→ `sess`（会话）。

常见误读：

1. **`po.anchored=false` 时的 `play_age=0`** 是"还没有数据"，不是 0ms 延迟。
2. **`lead` 是水位，不是延迟**；`tgt` 是设定值，不是实际 lead。
3. **`tgt` 与 `desired` 不是一回事**；快照只有 `tgt`（及其在 `apply{gen=}` 里的
   代次标签），`desired` 只在 `TGT_EVAL` 日志行。
4. **`reanc` 在 u64 路径趋零**；恢复看 `drop`/`drop_fr`/`resync`，不要拿
   `reanc_src`/`supp` 解释生产恢复。
5. **`conceal_src`/`conceal_loss` 不是丢包计数**；它们是播放侧掩盖槽的归属。
   `miss = conceal_src + conceal_loss` 只在播放侧成立。
6. **`empty_skip` 不是 underrun**；`catchup` 偏大才是"我们迟到了"。
7. **`served` 与 `rx` 合计口径**：单族实例合计等于该族；两族都在服务时才展开
   逐族明细。`v4hb`/`v6hb` 冻结而 `v4rx`/`v6rx` 有流量，说明该族收包路径死了。
8. **`rem` 包含 `exp` 与 `rmbc`**，不能相加。
9. **`stale` 是事件归属过滤的可观测量**；非零说明 provenance 过滤拦下了东西，
   不是"采集丢了这么多"。
10. **`arr2spk` 不含网络段**，也不是采集→出声；系统端点 SRC 的延迟也不在账本里。
11. **`pktz.blk/by` 不含 `unal`**：`input_blocks`/`input_bytes` 只计写入环的块，
    未对齐块由 `unal` 单独计数；不要用 `by` 与 `frm × 槽字节` 的差推算丢弃量。
12. **`ring.backlog_ms` 与 `ring.written/skip` 是两种维度**：前者是此刻积压时长，
    后者是累计流量；积压持续增长才是编码侧跟不上。

## 10. 字段与点位的验证入口

| 内容 | 权威位置 |
|---|---|
| Client 快照字段 | `aqua_core/include/aqua/diagnostics/client_diagnostics_snapshot.h` |
| Server 快照字段 | `aqua_core/include/aqua/diagnostics/server_diagnostics_snapshot.h` |
| 渲染键/精度/块名 | `aqua_core/src/diagnostics/snapshot_view.cpp`、`snapshot_view.h` |
| `k=v` 与 `T/D/R` | `aqua_core/include/aqua/diagnostics/field_block.h`、`src/diagnostics/field_block.cpp` |
| 一行组装与块过滤 | `aqua_core/src/diagnostics/snapshot_line.cpp` |
| 账本语义 | `aqua_core/include/aqua/diagnostics/latency_ledger.h` |
| 趋势观测 | `aqua_core/include/aqua/diagnostics/lead_trend.h` |
| 节奏常量 | `aqua_core/include/aqua/diagnostics/diagnostics_config.h`、`runtime/runtime_state.h` |
| C API 字段清单 | `aqua_core/include/aqua/c_api/aqua_capi.h`、`src/c_api/aqua_capi.cpp` |
| JNI 写入序 | `aqua_core/src/c_api/android/jni/aqua_jni.cpp` |
| Android 解码 | `aqua_app/aqua_android/app/src/main/java/com/aquawius/aqua/native/` |
| 日志初始化与级别 | `aqua_core/include/aqua/logger/logger.h` |

## 11. 已知的显示层偏差（按行为记录，不改代码）

1. **扁平 JNI 注释的字段数过期**：`aqua_jni.cpp` 顶部仍写 `LongArray(157)`、
   `fromArray` 校验 `166`，而当前实际是 `AQUA_DIAGNOSTICS_FIELD_COUNT = 151`
   （116 基础 + 35 尾部）。当前 Android 只消费模块化分组，扁平数组仅保留导出；
   不要按注释里的 157/166 做长度判断。
2. **`CLI effective JB options` 的来源后缀不完整**：`prov.capacity` /
   `prov.min_target` 没有赋值点（跟踪它们的是已删除的槽覆盖参数），所以即使用户
   显式传 `--playback-capacity-ms` / `--playback-min-target-ms`，后缀也打印 `default`。
   行为以数值为准，不看后缀。
3. **`jitter_control.desired_slots` 无来源**：TargetController 已删除，该字段恒 0；
   真正的 desired 只在 `TGT_EVAL` 行。
4. **`control_protocol.h` 的能力位注释过期**：注释称源静默改为静音样本、线上不再
   有零负载 marker；当前代码仍发送 PT=98 时钟 marker（零负载、不占内容 seq）。
   行为以 `network_frame.h` 和 dispatcher 为准。
5. **`stream.view` 里 `fpb` 的历史口径**：WASAPI 侧现在报**选定引擎周期**，
   不是 fundamental；`ep_fund` 才是 fundamental。两列一起看才解释得了周期为何
   是某个值。
