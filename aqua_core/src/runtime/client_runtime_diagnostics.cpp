#include "aqua/runtime/client_runtime.h"

#include "aqua/logger/logger.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <format>
#include <mutex>
#include <string>

namespace aqua::runtime {

namespace {

    // 本文件的快照函数声明了 noexcept，但内部会打诊断日志（std::format + spdlog 会
    // 分配）。在 noexcept 里抛出就是 std::terminate——"查诊断把进程查死"是绝不能
    // 接受的失败模式。这里就地兜住：宁可少打一行诊断，也不让日志把调用方带走。
    template <typename Fn>
    void log_within_noexcept(Fn&& fn) noexcept
    {
        try {
            fn();
        } catch (...) {
            // 诊断日志失败不影响快照内容本身，静默降级。
        }
    }

    // 已知残余：requested_device_id / stream.device_id 的字符串拷贝仍然可能 terminate，
    // 但抛出点在 PlaybackManager 自己的 noexcept 按值访问器里（preferred_or_active_device /
    // stream_info），调用点外层兜不住。要收口得改这两个访问器的签名并连带两个后端，
    // 属于 known_issues.md §3 #13 接受的"OOM 打穿 noexcept"一类，不在本文件处理。

} // namespace

aqua::diagnostics::ClientDiagnosticsSnapshot ClientRuntime::take_diagnostics_snapshot() const noexcept
{
    // playback_ 的读取必须在 lifecycle_mutex_ 内：它与 destroy()/stop() 并发时
    // 是 use-after-free（CallbackGate 只保护异步 post 路径，而本方法由 C API /
    // JNI 轮询线程直接调用，不走 post）。临界区只做快照拷贝。
    std::lock_guard lock(lifecycle_mutex_);
    aqua::diagnostics::ClientDiagnosticsSnapshot snapshot;
    snapshot.state = state_.load(std::memory_order_acquire);
    snapshot.playback_running = playback_running();
    snapshot.playback_state = playback_state();
    if (playback_ != nullptr) {
        snapshot.route_mode = playback_->intent_owner();
        snapshot.switch_result = playback_->last_switch_result().value_or(
            audio::SwitchResult { });
        snapshot.requested_device_id = playback_->preferred_or_active_device().value_or(
            audio::AudioDeviceId { });
        snapshot.switch_seq = playback_->switch_seq();
    }

    snapshot.net.injected_audio_drops = injected_drops_->load(std::memory_order_relaxed);
    snapshot.net.heartbeat_ack_count = udp_.heartbeat_ack_count();
    snapshot.net.heartbeat_ack_misses = udp_.consecutive_heartbeat_ack_misses();
    snapshot.net.heartbeat_ack_age_ms = udp_.heartbeat_ack_age_ms();
    snapshot.net.heartbeat_failed = udp_.heartbeat_failed();
    snapshot.net.heartbeat_handshake_send_attempts = udp_.heartbeat_handshake_send_attempts();
    snapshot.net.heartbeat_ack_miss_events = udp_.heartbeat_ack_miss_events();
    if (estimator_ != nullptr) {
        const auto estimates = estimator_->estimates();
        snapshot.net.estimator_jitter_ms = estimates.jitter_ms;
        snapshot.net.estimator_base_delay_ms = estimates.base_delay_ms;
        snapshot.net.estimator_transit_ms = estimates.transit_ms;
        snapshot.net.estimator_transit_level_ms = estimates.transit_level_ms;
        snapshot.net.estimator_transit_step_events = estimates.transit_step_events;
        snapshot.net.estimator_last_transit_step_ms = estimates.last_transit_step_ms;
        snapshot.net.estimator_reordered_packets = estimates.reordered;
        snapshot.net.estimator_duplicate_packets = estimates.duplicates;
        snapshot.net.estimator_late_packets = estimates.late;
        auto& ne = snapshot.net_ex;
        ne.estimator_packets = estimates.packets;
        ne.estimator_gap_events = estimates.gap_events;
        ne.estimator_missing_packets = estimates.missing_packets;
        ne.estimator_timeline_gap_events = estimates.timeline_gap_events;
        ne.estimator_timeline_gap_packets = estimates.timeline_gap_packets;
        ne.markers_received = udp_.markers_received();
        ne.estimator_markers_noted = estimates.markers_noted;
        ne.estimator_marker_confirmed_skips = estimates.marker_confirmed_skips;
        ne.estimator_marker_heuristic_only_skips = estimates.marker_heuristic_only_skips;
        ne.estimator_marker_only_skips = estimates.marker_only_skips;
        ne.estimator_base_set = estimates.base_set;
        // 到达丢包六分类分账（只进诊断，不进控制；总账 loss_gap 口径不变）。
        ne.estimator_loss_pure_events = estimates.loss_pure_events;
        ne.estimator_loss_early_events = estimates.loss_early_events;
        ne.estimator_loss_delay_events = estimates.loss_delay_events;
    }
    snapshot.net.transport = udp_.stats();
    snapshot.net.audio_frames_accepted = udp_.audio_frames_accepted();
    snapshot.net.rx_audio_sequence_gap_events = udp_.rx_audio_sequence_gap_events();
    snapshot.net.rx_audio_sequence_missing_frames = udp_.rx_audio_sequence_missing_frames();
    snapshot.net.malformed_datagrams = udp_.malformed_datagrams();
    snapshot.net.unexpected_sender_datagrams = udp_.unexpected_sender_datagrams();
    snapshot.net.wrong_session_acks = udp_.wrong_session_acks();
    snapshot.net.audio_payload_mismatches = udp_.audio_payload_mismatches();
    snapshot.net.non_audio_datagrams = udp_.non_audio_datagrams();

    // ---- 播放窗口（PacketStore + PlayoutController，唯一持时窗口）----
    auto& po = snapshot.playout;
    const auto sample_rate = connect_result_.audio_format.sample_rate;
    const double packet_ms = sample_rate > 0 && frame_count_ > 0
        ? static_cast<double>(frame_count_) * 1000.0 / static_cast<double>(sample_rate)
        : 0.0;
    // 端到端（客户端侧）：到达 → 出声。端点延迟优先用 GetStreamLatency；
    // 共享模式下不少驱动返回 0，此时退化为"端点里还压着的帧 + 一个周期"。
    double endpoint_ms = 0.0;
    if (playback_ != nullptr) {
        const auto& si = playback_->stream_info();
        endpoint_ms = static_cast<double>(si.endpoint_latency_ns) / 1.0e6;
        if (endpoint_ms <= 0.0 && si.sample_rate != 0) {
            const auto queued = static_cast<double>(si.output_buffering_frames
                + si.engine_period_frames);
            endpoint_ms = queued * 1000.0 / static_cast<double>(si.sample_rate);
        }
    }
    if (playout_controller_ != nullptr) {
        po.enabled = true;
        po.capacity_slots = playout_capacity_slots_;
        po.packet_ms = packet_ms;
        po.anchored = playout_controller_->seeded();
        po.play_sequence = playout_controller_->play_sequence();
        po.frontier = playout_controller_->frontier();
        po.media_frontier = playout_controller_->media_frontier();
        po.epoch = playout_controller_->epoch();
        po.lead_slots = playout_controller_->lead_slots();
        po.lead_ms = static_cast<double>(playout_controller_->lead_frames()) * 1000.0
            / (sample_rate != 0 ? static_cast<double>(sample_rate) : 1.0);
        const auto lead = playout_controller_->take_lead_stats();
        po.lead_p50_ms = lead.p50_ms;
        po.lead_p99_ms = lead.p99_ms;
        po.lead_over_double_target = lead.over_double_target;
        po.target_slots = playout_controller_->target_slots();
        po.target_ms = static_cast<double>(po.target_slots) * packet_ms;
        po.init_target_ms = static_cast<double>(
                                playout_controller_->policy().config().initial_target_slots(packet_ms))
            * packet_ms;
        po.target_changes = playout_controller_->target_changes();
        po.start_lead_ms = static_cast<double>(playout_controller_->start_lead_frames()) * packet_ms
            / static_cast<double>(frame_count_);
        po.start_skip_ms = static_cast<double>(playout_controller_->start_skip_frames()) * packet_ms
            / static_cast<double>(frame_count_);
        po.forward_jumps = playout_controller_->forward_jumps();
        po.reanchor_count = playout_controller_->reanchor_count();
        po.reanchor_deficit_posts = playout_controller_->reanchor_deficit_posts();
        po.reanchor_consecutive_posts = playout_controller_->reanchor_consecutive_posts();
        po.reanchor_fraction_posts = playout_controller_->reanchor_fraction_posts();
        po.reanchor_suppressed_cooldown = playout_controller_->reanchor_suppressed_cooldown();
        po.reanchor_suppressed_gate = playout_controller_->reanchor_suppressed_gate();
        // 源时钟观测快照（纯观测，读 tracker 发布的固定槽快照）。
        if (source_clock_ != nullptr) {
            const auto sc = source_clock_->snapshot();
            auto& dsc = snapshot.source_clock;
            dsc.valid = sc.valid;
            dsc.generation = sc.generation;
            dsc.frontier_media = sc.frontier_media;
            dsc.exact_source_media = sc.exact_source_media;
            dsc.playhead_media = sc.playhead_media;
            dsc.gap_cause = static_cast<std::int32_t>(sc.gap_cause);
            dsc.source_silence = sc.source_silence;
            dsc.marker_media = sc.marker_media;
            dsc.loss_events = sc.loss_events;
            dsc.late_deficit = sc.late_deficit;
            // 漂移前馈观测进 po{}（与 scp 同源快照）。
            po.drift_ppm = sc.drift_ppm;
            po.drift_valid = sc.drift_valid;
        }
        po.stream_restart_reanchors = playout_controller_->stream_restart_reanchor_count();
        po.conceal_source_slots = playout_controller_->conceal_source_slots();
        po.conceal_loss_slots = playout_controller_->conceal_loss_slots();
        po.render_gap_events = playout_controller_->render_gap_events();
        // 状态机恢复计数（u64 恢复信号，与 reanchor_count 分开）。
        po.drop_events = playout_controller_->drop_events();
        po.drop_frames = playout_controller_->drop_frames();
        po.resync_events = playout_controller_->resync_events();
        po.target_floor_ms = playout_controller_->target_floor_ms();
        po.drift_floor_ms = playout_controller_->drift_floor_ms();
        // 锁死归因观测（tmax/hr 与 max_target_ms 同一 has_u64_media
        // 守卫派生；play_floor 未落地取 0 哨兵，have_play_floor 内部区分）。
        po.playout_state = static_cast<std::uint32_t>(playout_controller_->state());
        po.play_floor_slot = playout_controller_->have_play_floor() ? playout_controller_->play_floor() : 0ull;
        // ah 口径：ah = A − H_slot = frontier − floor(media_frontier/F) − 1
        // （槽单位、向下取整；H 含亚槽余数，槽化有 <1 槽量化误差）。仅 u64 有效：
        // u16 路径 media_frontier≡0，ah 无意义 → 0 哨兵。正常稳态（前沿槽==已接受槽）
        // = −1；>0 = 到达领先内容前沿（锁死最早期指标）。纯诊断，控制律不消费。
        po.arrival_ahead_slots = playout_controller_->has_u64_media()
            ? static_cast<std::int64_t>(playout_controller_->frontier())
                - static_cast<std::int64_t>(playout_controller_->media_frontier()
                    / (frame_count_ != 0 ? frame_count_ : 1u))
                - 1
            : 0;
        po.consecutive_oow = playout_controller_->consecutive_out_of_window();
        po.max_target_slots = playout_controller_->max_target_slots();
        po.target_headroom_slots = playout_controller_->target_headroom_slots();
        po.forward_reanchors = playout_controller_->forward_reanchors();
        po.last_drop_reason = static_cast<std::uint32_t>(playout_controller_->last_drop_reason());
        // observe-only：经 atomic 访问器读（push strand 写、诊断线程跨读）。
        // lead/conceal 复用上面的 lead_ms/conceal_loss_slots，不重复发布。
        po.obs_rate_saturated = playout_controller_->obs_rate_saturated();
        po.obs_late_deficit = playout_controller_->obs_late_deficit();
        if (estimator_ != nullptr) {
            po.arrival_gap_p99_ms = estimator_->estimates().arrival_gap_p99_ms;
        }
        // 重锚"该发生却没发生"只有这两个计数能解释：冷却/闸门压制 vs 已有挂起
        // 请求被丢弃。变化时打一行（冷路径、至多 1/s），避免把原因埋进计数器。
        {
            const auto suppressed = playout_controller_->reanchor_suppressed();
            const auto dropped = playout_controller_->dropped_reanchor_requests();
            if (suppressed != last_reanchor_suppressed_ || dropped != last_reanchor_dropped_) {
                log_within_noexcept([&] {
                    log_debug_fmt("event=client.reanchor_requests suppressed={} suppressed_added={} dropped={} dropped_added={}",
                        suppressed, suppressed - last_reanchor_suppressed_, dropped,
                        dropped - last_reanchor_dropped_);
                });
                last_reanchor_suppressed_ = suppressed;
                last_reanchor_dropped_ = dropped;
            }
        }
        po.last_reanchor_reason = static_cast<std::int32_t>(playout_controller_->last_reanchor_reason());
        po.rate_ratio = store_stage_.last_ratio();
        po.bl_ewma_ms = store_stage_.bl_ewma();
        po.rate_integral = store_stage_.integral();
        // target trace（只读）：T 代次把 1s 快照与 TGT_EVAL/TGT_CHG 串起来；
        // rate_state/rate_saturated 是音频侧速率环最近一拍的执行状态。
        po.target_generation = playout_controller_->target_generation();
        po.rate_state = static_cast<std::uint32_t>(store_stage_.rate_state());
        po.rate_saturated = store_stage_.rate_saturated();
        // 最近一次硬动作（DropToTarget）现场：reason/gen/T/lead 同一组读。
        po.last_drop_target_slots = playout_controller_->last_drop_target_slots();
        po.last_drop_target_gen = playout_controller_->last_drop_target_gen();
        po.last_drop_lead_slots = playout_controller_->last_drop_lead_slots();
        po.pull_calls = playback_pull_calls();
        po.pull_frames = playback_pull_frames();
        po.pull_silence_frames = playback_pull_silence_frames();
        po.missing_slots = psv_missing_.load(std::memory_order_relaxed);
        po.marker_slots = psv_marker_.load(std::memory_order_relaxed);
        po.late = psv_late_.load(std::memory_order_relaxed);
        po.out_of_window = psv_oow_.load(std::memory_order_relaxed);
        po.plc_slots = psv_plc_.load(std::memory_order_relaxed);
        po.fill_slots = psv_fill_.load(std::memory_order_relaxed);
        po.plc_fail_slots = psv_plc_fail_.load(std::memory_order_relaxed);
        po.decode_fail_slots = psv_decode_fail_.load(std::memory_order_relaxed);
        po.underrun_ratio = po.pull_frames > 0
            ? static_cast<double>(po.missing_slots
                  * static_cast<std::uint64_t>(frame_count_))
                / static_cast<double>(po.pull_frames)
            : 0.0;
        po.fill_duty = po.pull_frames > 0
            ? static_cast<double>(po.fill_slots
                  * static_cast<std::uint64_t>(frame_count_))
                / static_cast<double>(po.pull_frames)
            : 0.0;
        {
            const auto dec = decoder_ != nullptr
                ? decoder_->take_decode_timing()
                : audio::CodecTimingStats { };
            po.decode_mean_us = dec.mean_us;
            po.decode_p99_us = dec.p99_us;
            po.decode_max_us = dec.max_us;
        }
        // 开播行：**无论是否发生过跳槽**都要出一次。start_lead 在控制器第一次 ready
        // 的 pull（!started_ → started_）时锁存，start_skip 只有"开播即目标深度"需要
        // 前跳时才非 0——正常几何下 skip==0，旧条件 (skip>0) 会把这条行整个吞掉。
        if (!start_skip_logged_ && (po.start_skip_ms > 0.0 || po.start_lead_ms > 0.0)) {
            start_skip_logged_ = true;
            // tgt= 是**开播时实际生效**的动态 T（不是策略初始值）；gen= 是它的代次
            // （可能为 0/初始——尚未发生过实际变更）。init_tgt= 仍保留策略初始目标。
            log_within_noexcept([&] {
                log_info_fmt("event=client.playout_start play_slot={} skipped_slots={} skipped_ms={:.1f} init_target_slots={} target_slots={} target_generation={}",
                    playout_controller_->play_sequence(), playout_controller_->start_skip_slots(),
                    static_cast<double>(playout_controller_->start_skip_slots()) * packet_ms,
                    playout_controller_->policy().config().initial_target_slots(packet_ms),
                    playout_controller_->target_slots(), playout_controller_->target_generation());
            });
        }
        // lead 趋势：锚定后先预热 10 s（启动段从 0 爬到 target，不是漂移）。
        if (playout_controller_->seeded()) {
            const auto now_tp = std::chrono::steady_clock::now();
            if (anchor_at_ == std::chrono::steady_clock::time_point { }) {
                anchor_at_ = now_tp;
            }
            if (now_tp - anchor_at_ >= std::chrono::seconds(10)) {
                lead_trend_.sample(now_tp, po.lead_ms);
            }
        }
    }
    snapshot.lead_trend = lead_trend_.stats();
    const auto age_count = age_count_.load(std::memory_order_relaxed);
    const auto age_sum_ns = age_sum_ns_.load(std::memory_order_relaxed);
    po.playout_age_ms = age_count == 0
        ? 0.0
        : static_cast<double>(age_sum_ns) / static_cast<double>(age_count) / 1.0e6;
    po.playout_age_max_ms = static_cast<double>(age_max_ns_.load(std::memory_order_relaxed)) / 1.0e6;
    po.playout_age_p99_ms = playout_age_p99_ms();
    po.e2e_ms = po.anchored ? po.playout_age_ms + endpoint_ms : 0.0;
    age_sum_ns_.store(0, std::memory_order_relaxed);
    age_count_.store(0, std::memory_order_relaxed);
    age_max_ns_.store(0, std::memory_order_relaxed);
    for (auto& bucket : age_hist_) {
        bucket.store(0, std::memory_order_relaxed);
    }

    // ---- 目标水位的决策输入 ----
    auto& pd = snapshot.playout_decision;
    {
        const auto target_mode = resolve_playout_target_mode(config_);
        pd.adaptive = !target_mode.fixed;
        pd.fixed_target_ms = target_mode.fixed_ms;
    }
    pd.geometric_floor_slots = applied_geometric_floor_slots_.load(std::memory_order_relaxed);
    if (estimator_ != nullptr) {
        const auto estimates = estimator_->estimates();
        pd.tail_p99_ms = estimates.tail_p99_ms;
        pd.tail_samples = estimates.tail_samples;
        pd.stall_events = estimates.stall_events;
        pd.stall_peak_ms = estimates.stall_peak_ms;
        pd.last_stall_gap_ms = estimates.last_stall_gap_ms;
        pd.arrival_interval_ms = estimates.arrival_interval_ms;
    }

    snapshot.playback.pull_calls = playback_pull_calls();
    snapshot.playback.pull_frames = playback_pull_frames();
    snapshot.playback.pull_silence_frames = playback_pull_silence_frames();
    snapshot.playback.format_stage_overflows = playback_format_overflow_.load(std::memory_order_relaxed);

    snapshot.stream = playback_ ? playback_->stream_info() : audio::AudioStreamInfo { };

    {
        const audio::AudioStreamInfo& si = snapshot.stream;
        auto& se = snapshot.stream_ex;
        se.engine_period_frames = si.engine_period_frames;
        se.engine_period_min_frames = si.engine_period_min_frames;
        se.engine_period_max_frames = si.engine_period_max_frames;
        se.engine_period_default_frames = si.engine_period_default_frames;
        se.engine_period_fundamental_frames = si.engine_period_fundamental_frames;
        se.engine_resampling = si.engine_resampling;
        se.mix_sample_rate = si.mix_sample_rate;
        se.mix_channels = si.mix_channels;
        se.endpoint_latency_ns = si.endpoint_latency_ns;

        // ---- 延迟账本：解码 / 存店等待 / 端点缓冲互不重叠 ----
        {
            auto& ledger = snapshot.ledger;
            ledger.clear();
            const double decode_ms = po.decode_mean_us / 1000.0;
            ledger.add_info("dec", decode_ms);
            const double age_ms = po.playout_age_ms;
            ledger.add("store", std::max(0.0, age_ms - decode_ms));
            ledger.add("ep", endpoint_ms);
            // 端点混音格式与请求格式不同 ⇒ 引擎/系统 SRC 在线路里，但它的群延迟
            // 无法从后端测到：显式标未知段（渲染 —，不参与求和；未知不能当 0）。
            if (se.engine_resampling) {
                ledger.add_unknown("os_src");
            }
            // e2e 与这些段来自同一组派生值，不是独立总延迟测量；保留默认
            // total_measured=false，让 tot=sum，避免恒成立的“校验”掩盖漏埋点。
        }
        se.clock_position_ticks = si.clock_position_ticks;
        se.clock_frequency_hz = si.clock_frequency_hz;
        se.buffer_size_frames = si.buffer_size_frames;
        se.output_buffering_frames = si.output_buffering_frames;

        auto& pe = snapshot.playback_ex;
        pe.stale_events_dropped = playback_ != nullptr ? playback_->stale_events_dropped() : 0;
        pe.empty_event_skips = si.empty_event_skips;
        pe.catchup_frames = si.catchup_frames;
        pe.catchup_frames_max = si.catchup_frames_max;
        pe.callback_frames = last_callback_frames_.load(std::memory_order_relaxed);
        pe.sample_rate_adjusted = si.sample_rate != 0
            && connect_result_.audio_format.sample_rate != 0
            && si.sample_rate != connect_result_.audio_format.sample_rate;
        pe.callback_cost_ns = si.callback_cost_ns;
        pe.callback_cost_max_ns = si.callback_cost_max_ns;
        pe.callback_overruns = si.callback_overruns;

        auto& ne = snapshot.net_ex;
        ne.rx_consecutive_errors = snapshot.net.transport.rx_consecutive_errors;
        ne.rx_last_error_code = snapshot.net.transport.rx_last_error_code;
        ne.udp_address_from_sentinel = false;
        ne.udp_family = static_cast<std::int32_t>(connect_result_.udp_family);
        ne.learned_peer_endpoint.clear();
        if (const auto learned = learned_peer_endpoint()) {
            // 拼接会分配（asio to_string、std::to_string、两次 operator+），与上面两处
            // 日志同属"noexcept 边界内的分配"。失败时字段保持已清空的空串：少一个
            // 字符串字段可以接受，快照把进程带走不行。
            try {
                ne.learned_peer_endpoint = learned->address().to_string() + ":"
                    + std::to_string(learned->port());
            } catch (...) {
            }
        }

        auto& rf = snapshot.remote;
        rf.sample_rate = connect_result_.audio_format.sample_rate;
        rf.channels = connect_result_.audio_format.channels;
        rf.encoding = static_cast<std::int32_t>(connect_result_.audio_format.encoding);
        const auto& fmt = connect_result_.audio_format;
        // PCM 的线上码率 = 字节率 × 8；Opus 只有服务端回传的编码码率是真值
        // （用 PCM 等价字节率展示会给出一个实际没在用的数字）。
        if (connect_result_.codec == audio::MediaCodecKind::Opus) {
            rf.bitrate_kbps = connect_result_.opus_bitrate_kbps;
        } else {
            rf.bitrate_kbps = fmt.sample_rate != 0
                ? static_cast<std::uint32_t>(fmt.bytes_per_sample() * fmt.channels
                      * fmt.sample_rate * 8 / 1000)
                : 0;
        }
        rf.frame_count = connect_result_.frame_count;
    }
    return snapshot;
}

} // namespace aqua::runtime
