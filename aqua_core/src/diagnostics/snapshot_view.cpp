#include "aqua/diagnostics/snapshot_view.h"

#include "aqua/audio/audio_error.h"
#include "aqua/audio/audio_switch_result.h"
#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/playback/playout/rate_actuator.h" // RateLoopState 名字渲染（TGT_APPLY）
#include "aqua/audio/capture/capture_state.h"
#include "aqua/audio/devices/route_policy.h"
#include "aqua/audio/playback/audio_stream_info.h"
#include "aqua/audio/playback/playback_state.h"
#include "aqua/audio/playback/playout/playout_types.h" // PlayoutState/DropReason 名字渲染
#include "aqua/runtime/runtime_state.h"

#include <cstdio>
#include <format>
#include <string>

namespace aqua::diagnostics {

namespace {

    // 紧凑音频格式：2ch/48k/enc3（Hz 整除 1000 时简写为 k）。
    std::string fmt_audio(const audio::AudioFormat& f)
    {
        std::string sr = (f.sample_rate >= 1000 && f.sample_rate % 1000 == 0)
            ? std::format("{}k", f.sample_rate / 1000)
            : std::to_string(f.sample_rate);
        return std::format("{}ch/{}/enc{}", f.channels, sr, static_cast<int>(f.encoding));
    }

} // namespace

// ============================================================
// ServerSnapshotView
// ============================================================

ServerSnapshotView::ServerSnapshotView(audio::AudioCaptureSource capture_source)
    : capture_source_(capture_source)
{
}

std::string ServerSnapshotView::render_state(const ServerDiagnosticsSnapshot& s, std::uint16_t udp_port) const
{
    FieldBlock b;
    b.field("state", std::string_view(runtime::runtime_state_name(s.state)))
        .field("sessions", s.session.active)
        .field("udp_port", udp_port)
        .field("diag_format", ServerDiagnosticsSnapshot::kDiagFormat);
    return b.str();
}

std::string ServerSnapshotView::render_audio(const ServerDiagnosticsSnapshot& s,
    std::string_view last_audio_error_name) const
{
    const auto& cs = s.capture_switch;
    FieldBlock b;
    b.field("capture_running", s.capture_running)
        .field("err", last_audio_error_name)
        .field("codec", std::string_view(audio::media_codec_kind_name(s.codec)))
        .field("fmt", fmt_audio(s.audio_format))
        .field("capture_fmt", fmt_audio(s.capture_format))
        .field("frame_count", s.frame_count)
        .field("allow_pcm", s.allow_pcm_connection)
        .field("allow_opus", s.allow_opus_connection)
        .field("src", static_cast<int>(capture_source_))
        .field("capture_state", std::string_view(audio::capture_state_name(s.capture.state)))
        .field("switch_state", std::string_view(audio::capture_switch_state_name(cs.state)))
        .field("route", std::string_view(audio::route_intent_owner_label(cs.route)));
    // 只有 sticky 用户意图才值得显示设备：跟随系统时 requested_device_id 为空，
    // 显示出来只会让人以为路由被钉住了。
    if (cs.route == audio::RouteIntentOwner::User && !cs.requested_device_id.empty()) {
        b.field("dev", cs.requested_device_id);
    }
    if (!s.disabled_codec_detail.empty()) {
        b.field("codec_disabled", s.disabled_codec_detail);
    }
    b.field("switch_outcome", std::string_view(audio::switch_outcome_name(cs.last_outcome)))
        .field("switch_duration_ms", cs.last_switch_duration_ms)
        .field("captured_frames_total", s.capture.captured_frames)
        .field("captured_bytes_total", s.capture.captured_bytes)
        .field("packet_frames", std::format("{}/{}/{}", s.capture.packet_frames_last, s.capture.packet_frames_min, s.capture.packet_frames_max))
        .field("quiescent_window_ms", std::format("{}/{}", s.capture.current_quiescent_ms, s.capture.max_quiescent_ms));
    return b.str();
}

std::string ServerSnapshotView::render_capture(const ServerDiagnosticsSnapshot& s) const
{
    const auto& c = s.capture;
    FieldBlock b;
    // 采集 SRC 未配置时群延迟是"未知"而不是 0（与账本 src 段同源）。
    const std::string resample_delay = c.resample_active
        ? std::format("{:.3f}", c.resample_group_delay_ms)
        : std::string("—");
    b.rate("audio_events", cap_audio_events_, c.audio_events)
        .rate("packet_queries", cap_packet_queries_, c.packet_queries)
        .rate("packet_empty", cap_packet_empty_, c.packet_empty)
        .rate("packets_ready", cap_packets_ready_, c.packets_ready)
        .rate("get_buffer_ok", cap_get_buffer_, c.get_buffer_success)
        .rate("callbacks", cap_callbacks_, c.callbacks)
        .rate("silent_callbacks", cap_silent_callbacks_, c.silent_callbacks)
        .rate("quiescent_events", cap_quiescent_events_, c.quiescent_events)
        .rate("quiescent_ms", cap_quiescent_ms_, c.quiescent_ms)
        .rate("captured_frames", cap_captured_frames_, c.captured_frames)
        .rate("captured_bytes", cap_captured_bytes_, c.captured_bytes)
        // 端点几何：缓冲帧数 = 采集侧延迟的硬地板；stale = 事件归属契约的可观测量。
        .field("endpoint_buffer_frames", c.endpoint_buffer_frames)
        .rate("stale_events", cap_stale_, c.stale_events_dropped)
        .field("stale_state_events", c.stale_state_events_dropped)
        // 引擎断流（切歌的典型场景、xrun 的潜在来源）：此前只有 debug 日志。
        .rate("discontinuity_events", cap_disc_, c.data_discontinuity_events)
        .rate("position_invalid_events", cap_position_invalid_, c.position_invalid_events)
        // 时间线：最近一次恢复的墙钟欠账（采样帧）。
        .field("resume_gap_frames", c.last_resume_gap_frames)
        // 时间线空洞：CaptureTimeline 按 QPC 补进时间戳的空洞时长与跳过帧数。
        // 与 resume_gap_frames 不同源（那个是采集后端自报的恢复欠账），不能相加。
        .field("timeline_gap_ms", c.last_timeline_gap_ms, 1)
        .field("timeline_skipped_frames", c.timeline_skipped_frames)
        .field("resample_dropped_frames", c.resample_dropped_frames)
        // 采集侧 SRC：group_delay 是 capture_format → audio_format 的转换群延迟。
        .field("resample_active", c.resample_active)
        .field("resample_group_delay_ms", resample_delay)
        // WASAPI clock probe: endpoints are valid only within the same generation/epoch.
        .field("stream_generation", c.stream_generation)
        .field("position_epoch", c.position_epoch)
        .field("position_valid", c.pos_valid)
        .field("device_position_frames", std::format("{}:{}", c.first_device_position, c.last_device_position))
        .field("qpc_ns", std::format("{}:{}", c.first_qpc_ns, c.last_qpc_ns))
        .field("position_frames", std::format("{}:{}", c.first_position_captured_frames, c.last_position_captured_frames))
        .field("steady_ns", std::format("{}:{}", c.first_position_steady_ns, c.last_position_steady_ns));
    return b.str();
}

std::string ServerSnapshotView::render_packetizer(const ServerDiagnosticsSnapshot& s) const
{
    const auto& p = s.packetizer;
    FieldBlock b;
    b.rate("input_blocks", pktz_blocks_, p.input_blocks)
        .rate("input_bytes", pktz_bytes_, p.input_bytes)
        .rate("frames_emitted", pktz_frames_, p.frames_emitted)
        .rate("unaligned_blocks", pktz_unaligned_, p.rejected_unaligned_blocks);
    return b.str();
}

namespace {

    // 账本渲染：`dec_ms*=0.87` 里的 `*` 表示"参考值、不参与求和"（它包在别的段内部）；
    // 未埋点的段显示 `—`；末尾是 sum_ms / tot_ms / un_ms（未归因，应接近 0）。
    std::string render_ledger_block(const aqua::diagnostics::LatencyLedger& ledger)
    {
        std::string out;
        char buf[64];
        for (std::size_t i = 0; i < ledger.count(); ++i) {
            const auto& stage = ledger.stages()[i];
            if (!out.empty()) {
                out += ' ';
            }
            out += stage.name;
            out += "_ms";
            if (!stage.counted) {
                out += '*';
            }
            out += '=';
            if (!stage.known) {
                out += "—";
                continue;
            }
            std::snprintf(buf, sizeof(buf), "%.2f", stage.ms);
            out += buf;
        }
        std::snprintf(buf, sizeof(buf), " sum_ms=%.2f tot_ms=%.2f un_ms=%+.2f", ledger.sum_ms(),
            ledger.total_ms(), ledger.unaccounted_ms());
        out += buf;
        return out;
    }

} // namespace

std::string ServerSnapshotView::render_ledger(const ServerDiagnosticsSnapshot& s) const
{
    return render_ledger_block(s.ledger);
}

std::string ServerSnapshotView::render_ring(const ServerDiagnosticsSnapshot& s) const
{
    const auto& r = s.ring;
    FieldBlock b;
    // backlog_ms 放最前：它是"当下压了多少音频"的健康读数，wr/skip 是累计流量。
    b.field("backlog_ms", r.backlog_ms, 2)
        .rate("written_frames", ring_written_, r.written_frames)
        .rate("skipped_frames", ring_skipped_, r.skipped_frames);
    return b.str();
}

std::string ServerSnapshotView::render_dispatcher(const ServerDiagnosticsSnapshot& s) const
{
    const auto& d = s.dispatcher;
    FieldBlock b;
    b.rate("frames_encoded", dsp_encoded_, d.frames_encoded)
        .rate("frames_broadcast", dsp_broadcast_, d.frames_broadcast)
        .rate("frames_without_clients", dsp_no_clients_, d.frames_without_clients)
        .rate("encode_failures", dsp_encode_fail_, d.encode_failures)
        .rate("dispatch_failures", dsp_dispatch_fail_, d.dispatch_failures)
        .rate("frames_dropped", dsp_dropped_, d.dropped_frames)
        .rate("frames_published", dsp_published_, d.published_frames)
        .rate("worker_wakeups", dsp_wakeups_, d.worker_wakeups)
        .rate("paced_sends", dsp_paced_, d.paced_sends)
        // 块龄 = 采集 → 写环：引擎块大小对延迟的直接贡献。
        .field("block_age_ms", d.block_age_ms, 2)
        .field("block_age_p99_ms", d.block_age_p99_ms, 2)
        // 编码耗时（µs）：encode_mean_us = 均值，encode_p99_us / encode_max_us 看最坏。
        .field("encode_mean_us", d.encode_mean_us, 1)
        .field("encode_p99_us", d.encode_p99_us, 1)
        .field("encode_max_us", d.encode_max_us, 1)
        // 追赶证据：catchup_frames=补发总帧数，catchup_bursts=晚醒补发次数，
        // max_burst_frames=单次最大实发帧，phase_resets=超上限丢拍次数（正常 0;
        // 非零=调度抖动超出追赶能力）。
        .rate("catchup_frames", dsp_catchup_, d.catchup_drains)
        .rate("catchup_bursts", dsp_cu_burst_, d.catchup_bursts)
        .field("max_burst_frames", d.max_burst)
        .field("phase_resets", d.phase_resets);
    return b.str();
}

std::string ServerSnapshotView::render_net(const ServerDiagnosticsSnapshot& s) const
{
    // 合计口径与两族合计一致（见 snapshot.net.transport.total()）；served 直接回答
    // "这个实例在服务哪几族"——默认启动下应为 v4+v6。
    const auto& pf = s.net.transport;
    const auto t = pf.total();
    FieldBlock b;
    b.field("served", pf.served().to_string())
        .rate("rx_pkts", net_rx_, t.rx_packets)
        .rate("rx_bytes", net_rx_bytes_, t.rx_bytes)
        .rate("rx_errors", net_rx_err_, t.rx_errors)
        .rate("rx_unreachable", net_rx_unr_, t.rx_unreachable)
        .rate("tx_pkts", net_tx_, t.tx_packets)
        .rate("tx_bytes", net_tx_bytes_, t.tx_bytes)
        .rate("tx_errors", net_tx_err_, t.tx_errors)
        .rate("tx_dropped_pkts", net_tx_drop_, t.tx_dropped)
        .rate("tx_enqueue_failures", net_tx_enqf_, t.tx_enqueue_failures)
        .field("tx_queue_depth", t.tx_queue_depth)
        .rate("heartbeat_received", net_hb_recv_, s.net.heartbeat_received)
        .rate("heartbeat_rejected", net_hb_rej_, s.net.heartbeat_rejected)
        .rate("sessions_established", net_sess_est_, s.net.sessions_established)
        .rate("sessions_refreshed", net_sess_ref_, s.net.sessions_refreshed)
        .rate("heartbeat_ack_attempts", net_hb_ack_, s.net.heartbeat_ack_attempts)
        .rate("malformed_pkts", net_mal_, s.net.malformed_datagrams)
        .rate("non_heartbeat_pkts", net_nonhb_, s.net.non_heartbeat_datagrams);
    // 两族都在服务时才逐族展开：此时"零 rx"能定位到具体一族（v6 客户端被防火墙挡掉
    // 这类问题一眼可见）；单族实例的合计就等于那一族，展开只是噪声。
    if (pf.served_v4 && pf.served_v6) {
        b.rate("v4_rx_pkts", net_v4_rx_, pf.v4.rx_packets)
            .rate("v4_tx_pkts", net_v4_tx_, pf.v4.tx_packets)
            .rate("v4_heartbeat_received", net_v4_hb_, s.net.heartbeat_received_v4)
            .rate("v6_rx_pkts", net_v6_rx_, pf.v6.rx_packets)
            .rate("v6_tx_pkts", net_v6_tx_, pf.v6.tx_packets)
            .rate("v6_heartbeat_received", net_v6_hb_, s.net.heartbeat_received_v6);
    }
    return b.str();
}

std::string ServerSnapshotView::render_sessions(const ServerDiagnosticsSnapshot& s) const
{
    const auto& ss = s.session;
    FieldBlock b;
    b.field("active", ss.active)
        .rate("created", sess_created_, ss.created)
        .rate("connected", sess_connected_, ss.connected)
        .rate("refreshed", sess_refreshed_, ss.refreshed)
        .rate("removed", sess_removed_, ss.removed)
        .rate("expired", sess_expired_, ss.expired)
        .rate("removed_by_clear", sess_rmbyclear_, ss.removed_by_clear)
        // 活跃度年龄：active 只说"有几个"，不说"它们多久没动"。oldest 大 = 那个
        // session 快被 reap 了（半死的连接在聚合计数里看不出来）。
        .field("activity_count", ss.activity_count)
        .field("activity_oldest_ms", ss.activity_oldest_age_ms)
        .field("activity_newest_ms", ss.activity_newest_age_ms)
        // 存活时长（距 created_at）：与 activity_oldest_ms（距上次控制面 keepalive，1Hz 下是
        // 锯齿状）是两个量——单看 activity_oldest_ms 容易误判成"会话在反复重建"。
        .field("oldest_session_age_ms", ss.session_age_ms);
    return b.str();
}

// ============================================================
// ClientSnapshotView
// ============================================================

std::string ClientSnapshotView::render_state(const ClientDiagnosticsSnapshot& s) const
{
    FieldBlock b;
    b.field("state", std::string_view(runtime::runtime_state_name(s.state)))
        .field("route", audio::route_intent_owner_label(s.route_mode))
        .field("switch_outcome", std::string_view(audio::switch_outcome_name(s.switch_result.outcome)))
        .field("switch_duration_ms", s.switch_result.duration_ms)
        .field("switch_seq", s.switch_seq)
        .field("diag_format", ClientDiagnosticsSnapshot::kDiagFormat);
    return b.str();
}

std::string ClientSnapshotView::render_net(const ClientDiagnosticsSnapshot& s) const
{
    const auto& n = s.net;
    const auto& t = n.transport;
    FieldBlock b;
    // 与 ServerSnapshotView::render_net 同一首字段：先说清在服务哪一族。
    // 客户端只绑一族，udp_family 0=未知 4=IPv4 6=IPv6。
    const char* served = "none";
    if (s.net_ex.udp_family == 4) {
        served = "v4";
    } else if (s.net_ex.udp_family == 6) {
        served = "v6";
    }
    b.field("served", std::string_view(served))
        .rate("rx_pkts", net_rx_, t.rx_packets)
        .rate("rx_bytes", net_rx_bytes_, t.rx_bytes)
        .rate("rx_errors", net_rx_err_, t.rx_errors)
        .rate("rx_unreachable", net_rx_unr_, t.rx_unreachable)
        .rate("tx_pkts", net_tx_, t.tx_packets)
        .rate("tx_bytes", net_tx_bytes_, t.tx_bytes)
        .rate("tx_errors", net_tx_err_, t.tx_errors)
        .rate("tx_dropped_pkts", net_tx_drop_, t.tx_dropped)
        .rate("tx_enqueue_failures", net_tx_enqf_, t.tx_enqueue_failures)
        .field("tx_queue_depth", t.tx_queue_depth)
        .rate("heartbeat_ack_count", net_hb_ack_, n.heartbeat_ack_count)
        .field("heartbeat_ack_misses", n.heartbeat_ack_misses)
        .field("heartbeat_ack_age_ms", n.heartbeat_ack_age_ms)
        .field("heartbeat_failed", n.heartbeat_failed)
        .rate("heartbeat_handshake_sends", net_hshk_, n.heartbeat_handshake_send_attempts)
        .rate("heartbeat_ack_miss_events", net_hb_miss_ev_, n.heartbeat_ack_miss_events)
        .rate("audio_frames_accepted", net_audio_, n.audio_frames_accepted)
        .rate("audio_gap_events", net_gap_, n.rx_audio_sequence_gap_events)
        .rate("audio_gap_frames", net_gap_frames_, n.rx_audio_sequence_missing_frames)
        .rate("malformed_pkts", net_mal_, n.malformed_datagrams)
        .rate("unexpected_sender_pkts", net_unexp_, n.unexpected_sender_datagrams)
        .rate("wrong_session_acks", net_wrong_ack_, n.wrong_session_acks)
        .rate("payload_mismatch_pkts", net_pl_mismatch_, n.audio_payload_mismatches)
        .rate("non_audio_pkts", net_non_audio_, n.non_audio_datagrams)
        .field("estimator_jitter_ms", n.estimator_jitter_ms, 2)
        .field("estimator_base_delay_ms", n.estimator_base_delay_ms, 2)
        .field("estimator_transit_ms", n.estimator_transit_ms, 2)
        .field("estimator_transit_level_ms", n.estimator_transit_level_ms, 1)
        .field("estimator_transit_steps", n.estimator_transit_step_events)
        .field("estimator_reordered_pkts", n.estimator_reordered_packets)
        .field("estimator_duplicate_pkts", n.estimator_duplicate_packets)
        .field("estimator_late_pkts", n.estimator_late_packets)
        // · 观测分母：estimator_pkts 是丢包率的分母（此前只有分子）
        // · estimator_base_set：消掉 "base_delay=0 是没建立还是真为 0" 的歧义
        // · rx_consecutive_errors：接收路径正在退避（>0 时 5→250ms 退避生效，是直接的延迟项）
        // · rx_last_error_code：原始错误码——"对端发包超大 / 本地收缓冲溢出 / socket 真死"
        //   三种处置完全不同，混在一个 rx_errors 里分不出来
        // · learned_peer：实际对端（观测值），可能与通告地址不同
        .rate("estimator_pkts", net_est_pk_, s.net_ex.estimator_packets)
        .rate("estimator_gap_events", net_est_gap_, s.net_ex.estimator_gap_events)
        .rate("estimator_missing_pkts", net_est_miss_, s.net_ex.estimator_missing_packets)
        .rate("estimator_timeline_gap_events", net_est_tgap_, s.net_ex.estimator_timeline_gap_events)
        .rate("estimator_timeline_gap_pkts", net_est_tslot_, s.net_ex.estimator_timeline_gap_packets)
        // 时钟 marker 佐证（并列观测，累计）：markers_received 收到的 marker;
        // marker_confirmed_skips 启发式与 marker 一致判跳变;
        // marker_heuristic_only_skips 仅启发式判跳变（无 marker）;
        // marker_only_skips 仅 marker 判跳变（启发式漏判）。干净链路上
        // marker_confirmed_skips 应主导，marker_only_skips/marker_heuristic_only_skips 近 0。
        .field("markers_received", s.net_ex.markers_received)
        .field("marker_confirmed_skips", s.net_ex.estimator_marker_confirmed_skips)
        .field("marker_heuristic_only_skips", s.net_ex.estimator_marker_heuristic_only_skips)
        .field("marker_only_skips", s.net_ex.estimator_marker_only_skips)
        .field("estimator_base_set", s.net_ex.estimator_base_set)
        .field("rx_consecutive_errors", s.net_ex.rx_consecutive_errors)
        .field("rx_last_error_code", s.net_ex.rx_last_error_code)
        .field("udp_family", s.net_ex.udp_family)
        .field("address_from_sentinel", s.net_ex.udp_address_from_sentinel)
        .field("learned_peer", std::string_view(s.net_ex.learned_peer_endpoint));
    // 测试注入丢弃的音频包（累计；0 = 未开启）。放末尾，不改既有字段顺序。
    b.field("injected_audio_drops", n.injected_audio_drops);
    // 到达丢包六分类分账（末尾追加，不改既有字段顺序）：loss_pure = 纯丢包
    // （|diff|≤2ms）；loss_early = 丢包恢复包早到（diff<−2ms）；loss_delay = 丢包伴随
    // 亚阈延迟（2ms<diff≤stall 阈值，进 tail/J 不进 arrival）。三账之和 =
    // estimator loss_gap 总账（estimator_gap_events 是全量非 marker 缺口，含 stall 伴随丢包）。
    b.rate("estimator_loss_pure_events", net_est_lpure_, s.net_ex.estimator_loss_pure_events)
        .rate("estimator_loss_early_events", net_est_learly_, s.net_ex.estimator_loss_early_events)
        .rate("estimator_loss_delay_events", net_est_ldelay_, s.net_ex.estimator_loss_delay_events);
    return b.str();
}

std::string ClientSnapshotView::render_playout(const ClientDiagnosticsSnapshot& s) const
{
    const auto& po = s.playout;
    FieldBlock b;
    b.field("enabled", po.enabled)
        .field("anchored", po.anchored)
        .field("capacity_slots", po.capacity_slots)
        .field("lead_slots", po.lead_slots)
        .field("lead_ms", po.lead_ms, 1)
        .field("target_slots", po.target_slots)
        .field("target_ms", po.target_ms, 1)
        .field("lead_slope_ms_per_min", std::format("{:+.1f}", s.lead_trend.slope_ms_per_min))
        .field("slope_samples", s.lead_trend.samples)
        .field("lead_span_ms", std::format("{:.1f}..{:.1f}", s.lead_trend.min_ms, s.lead_trend.max_ms))
        .field("play_sequence", po.play_sequence)
        .field("epoch", po.epoch)
        .rate("reanchors", po_reanchor_, po.reanchor_count)
        .field("stream_restart_reanchors", po.stream_restart_reanchors)
        .field("conceal_source_slots", po.conceal_source_slots)
        .field("conceal_loss_slots", po.conceal_loss_slots)
        .field("render_gap_events", po.render_gap_events)
        .field("arrival_gap_p99_ms", po.arrival_gap_p99_ms, 1)
        .field("target_floor_ms", po.target_floor_ms, 1)
        .field("rate_ratio", po.rate_ratio, 5)
        // 开播深度与 lead 分布（毫秒口径）。
        .field("start_lead_ms", po.start_lead_ms, 1)
        .field("start_skip_ms", po.start_skip_ms, 1)
        .field("lead_p50_ms", po.lead_p50_ms, 1)
        .field("lead_p99_ms", po.lead_p99_ms, 1)
        .field("lead_over_double_target", po.lead_over_double_target)
        .field("forward_jumps", po.forward_jumps)
        .field("target_changes", po.target_changes)
        // 到达 → 开播；e2e_ms = age + 端点自报延迟。
        .field("playout_age_ms", po.playout_age_ms, 2)
        .field("playout_age_p99_ms", po.playout_age_p99_ms, 2)
        .field("playout_age_max_ms", po.playout_age_max_ms, 2)
        .field("e2e_ms", po.e2e_ms, 2)
        .field("decode_mean_us", po.decode_mean_us, 1)
        .field("decode_p99_us", po.decode_p99_us, 1)
        .field("decode_max_us", po.decode_max_us, 1)
        .rate("pull_calls", po_pull_, po.pull_calls)
        .rate("pull_frames", po_frames_, po.pull_frames)
        .rate("pull_silence_frames", po_silence_, po.pull_silence_frames)
        .rate("missing_slots", po_missing_, po.missing_slots)
        .rate("late_slots", po_late_, po.late)
        .rate("out_of_window_slots", po_oow_, po.out_of_window)
        .rate("plc_slots", po_plc_, po.plc_slots)
        .rate("fill_slots", po_fill_, po.fill_slots)
        .rate("plc_fail_slots", po_plc_fail_, po.plc_fail_slots)
        .rate("decode_fail_slots", po_dec_fail_, po.decode_fail_slots)
        .field("underrun_ratio", po.underrun_ratio, 6)
        .field("fill_duty", po.fill_duty, 6)
        // 到达前沿与 exact media 前沿（media_frontier/F == frontier 对账）。
        .field("frontier", po.frontier)
        .field("media_frontier", po.media_frontier)
        // 后退重锚触发源 deficit/consecutive/fraction 与压制原因 cooldown/gate。
        .field("reanchor_src", std::format("{}/{}/{}", po.reanchor_deficit_posts, po.reanchor_consecutive_posts, po.reanchor_fraction_posts))
        .field("reanchor_suppressed", std::format("{}/{}", po.reanchor_suppressed_cooldown, po.reanchor_suppressed_gate))
        // 状态机恢复计数（u64 走 DropToTarget/Resync，reanchors/reanchor_src 趋零）。
        .field("drop_events", po.drop_events)
        .field("drop_frames", po.drop_frames)
        .field("resync_events", po.resync_events)
        // 速率环 PI/FF + 漂移地板观测（u64；u16 rate_integral=0/drift_floor_ms=0）。
        .field("drift_ppm", po.drift_ppm, 1)
        .field("drift_valid", po.drift_valid)
        .field("bl_ewma_ms", po.bl_ewma_ms, 2)
        .field("rate_integral", po.rate_integral, 6)
        .field("drift_floor_ms", po.drift_floor_ms, 1);
    std::string out = b.str();
    // 源时钟观测：固定槽位的嵌套组（先切块、再切组；组内键与外层同名是允许的）。
    out += std::format(
        " source_clock{{valid={} generation={} frontier={} exact={} playhead={} gap={} "
        "silence={} marker={}}}",
        s.source_clock.valid, s.source_clock.generation, s.source_clock.frontier_media,
        s.source_clock.exact_source_media, s.source_clock.playhead_media,
        s.source_clock.gap_cause, s.source_clock.source_silence, s.source_clock.marker_media);
    // 锁死归因观测。forward_reanchors=前向重锚（区别于 forward_jumps 稳态前推）；
    // play_floor_slot=store 落地 play floor（区别于 target_floor_ms 几何地板）；
    // arrival_ahead_slots=A−H_slot=frontier−floor(media_frontier/F)−1（槽单位、向下取整，
    // <1 槽量化误差；仅 u64 有效，u16=0 哨兵；稳态 −1，>0=到达领先内容前沿，
    // 锁死最早期指标）。
    FieldBlock tail;
    tail.field("playout_state", std::string_view(audio::playout_state_name(static_cast<audio::PlayoutState>(po.playout_state))))
        .field("play_floor_slot", po.play_floor_slot)
        .field("arrival_ahead_slots", po.arrival_ahead_slots)
        .field("consecutive_oow", po.consecutive_oow)
        .field("max_target_slots", po.max_target_slots)
        .field("target_headroom_slots", po.target_headroom_slots)
        .field("forward_reanchors", po.forward_reanchors)
        .field("last_drop_reason", std::string_view(audio::playout_drop_reason_name(static_cast<audio::DropReason>(po.last_drop_reason))))
        // observe-only（只记录不进 T）：饱和累计 / late deficit 快照。
        .field("obs_rate_saturated", po.obs_rate_saturated)
        .field("obs_late_deficit", po.obs_late_deficit);
    out += ' ';
    out += tail.str();
    // target trace / audio-side application（末尾固定两个紧凑组，组内键序固定）：
    //   apply{...} 音频侧这一秒实际应用的 T 与速率环执行状态；target_generation 是
    //              T 代次，与 TGT_EVAL/TGT_CHG 的 gen= 同一序列（"gen 不变 ⇒ T 不变"）。
    //   hdrop{...} 最近一次 DropToTarget 硬动作：reason=触发源名（同 last_drop_reason），
    //              target_slots/target_generation 是动作时生效的 T 与代次，lead_slots 是
    //              动作**前**的水位（槽）。
    // 用花括号而不是平铺键：这两组是"同一时刻的一组读数"，不能与上面同名的
    // target_*/lead_*/bl_ewma_ms/rate_ratio/rate_integral 混读（它们在快照边界各自近似）。
    out += std::format(
        " apply{{target_generation={} target_slots={} target_ms={:.1f} lead_slots={} "
        "lead_ms={:.1f} bl_ewma_ms={:.2f} rate_ratio={:.5f} rate_integral={:.6f} "
        "rate_state={} rate_saturated={}}}",
        po.target_generation, po.target_slots, po.target_ms, po.lead_slots, po.lead_ms,
        po.bl_ewma_ms, po.rate_ratio, po.rate_integral,
        audio::rate_loop_state_name(static_cast<audio::RateLoopState>(po.rate_state)),
        po.rate_saturated);
    out += std::format(" hdrop{{reason={} target_slots={} target_generation={} lead_slots={}}}",
        audio::playout_drop_reason_name(static_cast<audio::DropReason>(po.last_drop_reason)),
        po.last_drop_target_slots, po.last_drop_target_gen, po.last_drop_lead_slots);
    return out;
}

std::string ClientSnapshotView::render_playback(const ClientDiagnosticsSnapshot& s,
    std::string_view last_audio_error_name) const
{
    FieldBlock b;
    b.field("running", s.playback_running)
        .field("playback_state", std::string_view(audio::playback_state_name(s.playback_state)))
        .field("err", last_audio_error_name)
        .rate("device_pull_calls", pb_pull_, s.playback.pull_calls)
        .rate("device_pull_frames", pb_frames_, s.playback.pull_frames)
        .rate("device_pull_silence_frames", pb_silence_, s.playback.pull_silence_frames)
        .field("format_stage_overflows", s.playback.format_stage_overflows)
        // · stale_events：事件归属契约的"唯一可观测量"（文档钦定，此前两个快照里都没有）
        // · empty_event_skips：WASAPI 事件到达时端点缓冲已满、无事可写而跳过渲染（不是 underrun）
        // · catchup_frames：上次事件时可写帧数，远大于引擎周期即"迟到了多少帧"
        // · callback_frames：几何地板的权威输入（stream 的回退值只是启动期近似）
        .rate("stale_events", pb_stale_, s.playback_ex.stale_events_dropped)
        .rate("empty_event_skips", pb_empty_skip_, s.playback_ex.empty_event_skips)
        .field("catchup_frames", s.playback_ex.catchup_frames)
        .field("catchup_max_frames", s.playback_ex.catchup_frames_max)
        .field("callback_frames", s.playback_ex.callback_frames)
        .field("sample_rate_adjusted", s.playback_ex.sample_rate_adjusted)
        // 回调开销：ns 口径；callback_cost_ns 与 ep 的比值才是判据，
        // callback_overruns 才是"这一拍来不及"的次数。
        .field("callback_cost_ns", s.playback_ex.callback_cost_ns)
        .field("callback_cost_max_ns", s.playback_ex.callback_cost_max_ns)
        .field("callback_overruns", s.playback_ex.callback_overruns);
    return b.str();
}

std::string ClientSnapshotView::render_ledger(const ClientDiagnosticsSnapshot& s) const
{
    return render_ledger_block(s.ledger);
}

std::string ClientSnapshotView::render_stream(const ClientDiagnosticsSnapshot& s) const
{
    const auto& st = s.stream;
    FieldBlock b;
    b.field("backend", audio::audio_stream_backend_name(st.backend))
        .field("sample_rate_hz", st.sample_rate)
        .field("channels", st.channels)
        .field("performance_mode", audio::audio_stream_performance_name(st.performance_mode))
        .field("frames_per_burst", st.frames_per_burst)
        .field("capacity_frames", st.buffer_capacity_frames)
        .field("callback_count", st.callback_count)
        .field("padding_frames", st.current_padding_frames)
        .rate("xrun_count", stream_xrun_, st.xrun_count)
        // · engine_period_*：引擎周期四界。frames_per_burst 现在报的是**选定周期**
        //   （历史报 fundamental，与真正传给 InitializeSharedAudioStream 的周期可能
        //   差数倍——几何地板因此算错）。engine_period_fundamental_frames 是它的
        //   "粒度单位"（选定周期必是它的整数倍），两个都报才解释得了"周期为什么是
        //   336 而最小是 48"
        // · engine_resampling：端点混音格式 ≠ 请求格式 ⇒ OS SRC 在线路里（Windows 上
        //   音频发飘/发晚的头号原因）
        // · mix_*：端点混音格式
        .field("engine_period_frames", st.engine_period_frames)
        .field("engine_period_min_frames", st.engine_period_min_frames)
        .field("engine_period_max_frames", st.engine_period_max_frames)
        .field("engine_period_default_frames", st.engine_period_default_frames)
        .field("engine_period_fundamental_frames", st.engine_period_fundamental_frames)
        .field("engine_resampling", st.engine_resampling)
        .field("mix_sample_rate_hz", st.mix_sample_rate)
        .field("mix_channels", st.mix_channels)
        // 输出侧延迟：buffer_size_frames = 后端实际缓冲（AAudio 决定输出延迟的是它，
        // 不是 capacity_frames）；output_buffering_frames = 此刻压在输出设备缓冲里的帧数。
        .field("buffer_size_frames", st.buffer_size_frames)
        .field("output_buffering_frames", st.output_buffering_frames)
        // IAudioClock / 端点自报延迟：与 output_buffering_frames（我们的记账差）
        // 是两条独立证据。0 = 该后端没有这个接口（AAudio）。
        .field("endpoint_latency_ns", s.stream_ex.endpoint_latency_ns)
        .field("clock_position_ticks", s.stream_ex.clock_position_ticks)
        .field("clock_frequency_hz", s.stream_ex.clock_frequency_hz)
        // 远端协商格式（与本机播放流的实际参数对照）
        .field("remote_sample_rate_hz", s.remote.sample_rate)
        .field("remote_channels", s.remote.channels)
        .field("remote_encoding", s.remote.encoding)
        .field("remote_bitrate_kbps", s.remote.bitrate_kbps)
        .field("remote_frames", s.remote.frame_count);
    return b.str();
}

} // namespace aqua::diagnostics
