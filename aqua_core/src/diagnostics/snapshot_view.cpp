#include "aqua/diagnostics/snapshot_view.h"

#include "aqua/audio/audio_error.h"
#include "aqua/audio/audio_switch_result.h"
#include "aqua/audio/buffer/target_controller.h"
#include "aqua/audio/capture/audio_capture.h"
#include "aqua/audio/capture/capture_state.h"
#include "aqua/audio/devices/route_policy.h"
#include "aqua/audio/playback/audio_playback.h"
#include "aqua/audio/playback/playback_state.h"
#include "aqua/runtime/runtime_state.h"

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

    const char* jb_episode(int state)
    {
        return state == 1 ? "filling" : (state == 2 ? "dropping" : "none");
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
        .field("sess", s.session.active)
        .field("udp", udp_port);
    return b.str();
}

std::string ServerSnapshotView::render_audio(const ServerDiagnosticsSnapshot& s) const
{
    const auto& cs = s.capture_switch;
    FieldBlock b;
    b.field("capture", s.capture_running)
        .field("err", std::string_view(audio::audio_error_name(s.last_audio_error)))
        .field("fmt", fmt_audio(s.audio_format))
        .field("F", s.frame_count)
        .field("src", static_cast<int>(capture_source_))
        .field("cstate", std::string_view(audio::capture_state_name(s.capture.state)))
        .field("sw", std::string_view(audio::capture_switch_state_name(cs.state)))
        .field("route", std::string_view(audio::route_intent_owner_label(cs.route)));
    // 只有 sticky 用户意图才值得显示设备：跟随系统时 requested_device_id 为空，
    // 显示出来只会让人以为路由被钉住了。
    if (cs.route == audio::RouteIntentOwner::User && !cs.requested_device_id.empty()) {
        b.field("dev", cs.requested_device_id);
    }
    b.field("ls", std::format("{}/{}ms", audio::switch_outcome_name(cs.last_outcome), cs.last_switch_duration_ms))
        .field("cf", s.capture.captured_frames)
        .field("cb", s.capture.captured_bytes)
        .field("pkt", std::format("{}/{}/{}", s.capture.packet_frames_last, s.capture.packet_frames_min, s.capture.packet_frames_max))
        .field("qst", std::format("{}/{}", s.capture.current_quiescent_ms, s.capture.max_quiescent_ms));
    return b.str();
}

std::string ServerSnapshotView::render_capture(const ServerDiagnosticsSnapshot& s) const
{
    const auto& c = s.capture;
    FieldBlock b;
    b.rate("ev", cap_audio_events_, c.audio_events)
        .rate("poll", cap_packet_queries_, c.packet_queries)
        .rate("empty", cap_packet_empty_, c.packet_empty)
        .rate("ready", cap_packets_ready_, c.packets_ready)
        .rate("getbuf", cap_get_buffer_, c.get_buffer_success)
        .rate("cbk", cap_callbacks_, c.callbacks)
        .rate("scb", cap_silent_callbacks_, c.silent_callbacks)
        .rate("qe", cap_quiescent_events_, c.quiescent_events)
        .rate("q_ms", cap_quiescent_ms_, c.quiescent_ms)
        .rate("cf", cap_captured_frames_, c.captured_frames)
        .rate("cby", cap_captured_bytes_, c.captured_bytes)
        // 端点几何：缓冲帧数 = 采集侧延迟的硬地板；stale = 事件归属契约的可观测量。
        .field("epbuf", c.endpoint_buffer_frames)
        .rate("stale", cap_stale_, c.stale_events_dropped)
        .field("stale_st", c.stale_state_events_dropped)
        // 引擎断流（切歌的典型场景、xrun 的潜在来源）：此前只有 debug 日志。
        .rate("disc_ev", cap_disc_, c.data_discontinuity_events)
        .rate("pos_invalid", cap_position_invalid_, c.position_invalid_events)
        // 时间线：最近一次恢复的墙钟欠账（采样帧）。
        .field("resume_gap_fr", c.last_resume_gap_frames)
        // WASAPI clock probe: endpoints are valid only within the same generation/epoch.
        .field("capgen", c.stream_generation)
        .field("posepoch", c.position_epoch)
        .field("posok", c.pos_valid)
        .field("posdev", std::format("{}:{}", c.first_device_position, c.last_device_position))
        .field("posqpc_ns", std::format("{}:{}", c.first_qpc_ns, c.last_qpc_ns))
        .field("posfr", std::format("{}:{}", c.first_position_captured_frames,
            c.last_position_captured_frames))
        .field("possteady_ns", std::format("{}:{}", c.first_position_steady_ns,
            c.last_position_steady_ns));
    return b.str();
}

std::string ServerSnapshotView::render_packetizer(const ServerDiagnosticsSnapshot& s) const
{
    const auto& p = s.packetizer;
    FieldBlock b;
    b.rate("blk", pktz_blocks_, p.input_blocks)
        .rate("by", pktz_bytes_, p.input_bytes)
        .rate("frm", pktz_frames_, p.frames_emitted)
        .rate("unal", pktz_unaligned_, p.rejected_unaligned_blocks)
        .rate("drop", pktz_discards_, p.pending_discards);
    return b.str();
}

namespace {

    // 账本渲染：`dec=0.87*` 里的 `*` 表示"参考值、不参与求和"（它包在别的段内部）；
    // 未埋点的段显示 `—`；末尾是 sum / tot / un（未归因，应接近 0）。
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
        std::snprintf(buf, sizeof(buf), " sum=%.2f tot=%.2f un=%+.2f", ledger.sum_ms(),
            ledger.total_ms(), ledger.unaccounted_ms());
        out += buf;
        return out;
    }

} // namespace

std::string ServerSnapshotView::render_ledger(const ServerDiagnosticsSnapshot& s) const
{
    return render_ledger_block(s.ledger);
}

std::string ServerSnapshotView::render_queue(const ServerDiagnosticsSnapshot& s) const
{
    const auto& q = s.queue;
    FieldBlock b;
    b.field("depth", q.depth_slots)
        .field("hwm", q.high_watermark_slots)
        .field("hwm_r", q.high_watermark_slots_recent)
        .field("backlog_ms", q.backlog_ms, 2)
        .rate("acc", queue_accepted_, q.accepted_frames)
        .rate("con", queue_consumed_, q.consumed_frames)
        .rate("drop", queue_dropped_, q.dropped_frames)
        .field("ring", q.ring_written_frames)
        .field("ring_skip", q.ring_skipped_frames);
    return b.str();
}

std::string ServerSnapshotView::render_dispatcher(const ServerDiagnosticsSnapshot& s) const
{
    const auto& d = s.dispatcher;
    FieldBlock b;
    b.rate("enc", dsp_encoded_, d.frames_encoded)
        .rate("bc", dsp_broadcast_, d.frames_broadcast)
        .rate("nocl", dsp_no_clients_, d.frames_without_clients)
        .rate("ef", dsp_encode_fail_, d.encode_failures)
        .rate("df", dsp_dispatch_fail_, d.dispatch_failures)
        .rate("drop", dsp_dropped_, d.dropped_frames)
        .rate("pub", dsp_published_, d.published_frames)
        .rate("wake", dsp_wakeups_, d.worker_wakeups)
        // pacing / 追赶：catchup_drains 是追赶模式发送的包数；catchup_active
        // 是采样瞬间状态。阈值为运行时有效值；max_catchup_sends 表示允许落后的
        // pacing interval 倍数（schedule-debt 上限），不是每拍发送包数。
        .rate("paced", dsp_paced_, d.paced_sends)
        // 入队到 dispatcher 取帧/开始处理；发生在 codec encode 和 socket send 之前。
        .field("swait", d.dispatch_wait_ms, 2)
        .field("swait_p99", d.dispatch_wait_p99_ms, 2)
        .field("swait_max", d.dispatch_wait_max_ms, 2)
        // 块龄 = 采集 → 入队：引擎块大小对延迟的直接贡献。
        .field("enq_delay", d.block_age_ms, 2)
        .field("enq_delay_p99", d.block_age_p99_ms, 2)
        // 编码耗时（µs）：enc = 均值，enc_p99 / enc_max 看最坏。
        .field("enc_us", d.encode_mean_us, 1)
        .field("enc_p99_us", d.encode_p99_us, 1)
        .field("enc_max_us", d.encode_max_us, 1)
        // Queue depths are per-window samples: enq_before/after bracket push cursors;
        // deq is the callback-before-consume snapshot and includes the in-flight frame.
        // debt is positive schedule lateness before normal paced send; catchup sends use
        // the separate catchup counter. Queue depth is backlog context, not packet age.
        .field("enq_pre_n", d.enq_samples)
        .field("enq_post_n", d.enq_samples)
        .field("enq_pre_mean", d.enq_pre_mean, 2)
        .field("enq_pre_p50", d.enq_pre_p50, 1)
        .field("enq_pre_p99", d.enq_pre_p99, 1)
        .field("enq_pre_peak", d.enq_pre_peak)
        .field("enq_post_mean", d.enq_post_mean, 2)
        .field("enq_post_p50", d.enq_post_p50, 1)
        .field("enq_post_p99", d.enq_post_p99, 1)
        .field("enq_post_peak", d.enq_post_peak)
        .field("deq_start_n", d.deq_start_samples)
        .field("deq_start_mean", d.deq_start_mean, 2)
        .field("deq_start_p50", d.deq_start_p50, 1)
        .field("deq_start_p99", d.deq_start_p99, 1)
        .field("deq_start_peak", d.deq_start_peak)
        .field("debt_n", d.debt_samples)
        .field("debt_mean_us", d.debt_mean_us, 1)
        .field("debt_p50_us", d.debt_p50_us, 0)
        .field("debt_p99_us", d.debt_p99_us, 0)
        .field("debt_max_us", d.debt_max_us, 1)
        .field("batch_max", d.batch_max)
        .field("reanchor_ev", d.reanchor_count)
        .field("debt_clamp_ev", d.debt_clamp_count)
        .field("catchup_ep_ev", d.catchup_entries)
        .field("pace_ahead", d.pace_ahead_max_ms, 2)
        .field("pace_dur", d.pace_dur_max_ms, 2)
        .field("pace_late", d.pace_late_max_ms, 2)
        .field("cv_dur", d.cv_dur_max_ms, 2)
        .field("send_max", d.send_max_ms, 2)

        .rate("catchup", dsp_catchup_, d.catchup_drains)
        // 源静默 marker（PT=98）：零负载、不走编码器，与编码产出分开看。
        .rate("sil_mk", dsp_silence_mk_, d.silence_markers)
        .field("catchup_on", d.catchup_active)
        .field("period_ns", d.pacing_interval_ns)
        .field("cu_depth", d.catchup_depth_slots)
        .field("cu_low", d.catchup_low_water_slots)
        .field("cu_speed", d.catchup_speedup)
        .field("cu_max", d.max_catchup_sends);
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
        .rate("rx", net_rx_, t.rx_packets)
        .rate("rxB", net_rx_bytes_, t.rx_bytes)
        .rate("rxerr", net_rx_err_, t.rx_errors)
        .rate("rxunr", net_rx_unr_, t.rx_unreachable)
        .rate("tx", net_tx_, t.tx_packets)
        .rate("txB", net_tx_bytes_, t.tx_bytes)
        .rate("txerr", net_tx_err_, t.tx_errors)
        .rate("drop", net_tx_drop_, t.tx_dropped)
        .rate("enqf", net_tx_enqf_, t.tx_enqueue_failures)
        .field("q", t.tx_queue_depth)
        .rate("hb_recv", net_hb_recv_, s.net.heartbeat_received)
        .rate("hb_rej", net_hb_rej_, s.net.heartbeat_rejected)
        .rate("sess_est", net_sess_est_, s.net.sessions_established)
        .rate("sess_ref", net_sess_ref_, s.net.sessions_refreshed)
        .rate("hb_ack", net_hb_ack_, s.net.heartbeat_ack_attempts)
        .rate("mal", net_mal_, s.net.malformed_datagrams)
        .rate("nonhb", net_nonhb_, s.net.non_heartbeat_datagrams);
    // 两族都在服务时才逐族展开：此时"零 rx"能定位到具体一族（v6 客户端被防火墙挡掉
    // 这类问题一眼可见）；单族实例的合计就等于那一族，展开只是噪声。
    if (pf.served_v4 && pf.served_v6) {
        b.rate("v4rx", net_v4_rx_, pf.v4.rx_packets)
            .rate("v4tx", net_v4_tx_, pf.v4.tx_packets)
            .rate("v4hb", net_v4_hb_, s.net.heartbeat_received_v4)
            .rate("v6rx", net_v6_rx_, pf.v6.rx_packets)
            .rate("v6tx", net_v6_tx_, pf.v6.tx_packets)
            .rate("v6hb", net_v6_hb_, s.net.heartbeat_received_v6);
    }
    return b.str();
}

std::string ServerSnapshotView::render_sessions(const ServerDiagnosticsSnapshot& s) const
{
    const auto& ss = s.session;
    FieldBlock b;
    b.field("act", ss.active)
        .rate("crt", sess_created_, ss.created)
        .rate("con", sess_connected_, ss.connected)
        .rate("ref", sess_refreshed_, ss.refreshed)
        .rate("rem", sess_removed_, ss.removed)
        .rate("exp", sess_expired_, ss.expired)
        .rate("rmbc", sess_rmbyclear_, ss.removed_by_clear)
        // 活跃度年龄：act 只说"有几个"，不说"它们多久没动"。oldest 大 = 那个
        // session 快被 reap 了（半死的连接在聚合计数里看不出来）。
        .field("age_n", ss.activity_count)
        .field("age_old", ss.activity_oldest_age_ms)
        .field("age_new", ss.activity_newest_age_ms)
        // 存活时长（距 created_at）：与 age_old（距上次控制面 keepalive，1Hz 下是
        // 锯齿状）是两个量——单看 age_old 容易误判成"会话在反复重建"。
        .field("sess_ms", ss.session_age_ms);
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
        .field("ls", std::format("{}/{}ms", audio::switch_outcome_name(s.switch_result.outcome), s.switch_result.duration_ms))
        .field("seq", s.switch_seq)
        .field("fmt", ClientDiagnosticsSnapshot::kDiagFormat);
    return b.str();
}

std::string ClientSnapshotView::render_net(const ClientDiagnosticsSnapshot& s) const
{
    const auto& n = s.net;
    const auto& t = n.transport;
    FieldBlock b;
    b.rate("rx", net_rx_, t.rx_packets)
        .rate("rxB", net_rx_bytes_, t.rx_bytes)
        .rate("rxerr", net_rx_err_, t.rx_errors)
        .rate("rxunr", net_rx_unr_, t.rx_unreachable)
        .rate("tx", net_tx_, t.tx_packets)
        .rate("txB", net_tx_bytes_, t.tx_bytes)
        .rate("txerr", net_tx_err_, t.tx_errors)
        .rate("drop", net_tx_drop_, t.tx_dropped)
        .rate("enqf", net_tx_enqf_, t.tx_enqueue_failures)
        .field("q", t.tx_queue_depth)
        .rate("ack", net_hb_ack_, n.heartbeat_ack_count)
        .field("miss", n.heartbeat_ack_misses)
        .field("hb_age", std::format("{}ms", n.heartbeat_ack_age_ms))
        .field("hb_fail", n.heartbeat_failed)
        .rate("hshk", net_hshk_, n.heartbeat_handshake_send_attempts)
        .rate("miss_ev", net_hb_miss_ev_, n.heartbeat_ack_miss_events)
        .rate("af", net_audio_, n.audio_frames_accepted)
        .rate("gap_ev", net_gap_, n.rx_audio_sequence_gap_events)
        .rate("gap_fr", net_gap_frames_, n.rx_audio_sequence_missing_frames)
        .rate("mal", net_mal_, n.malformed_datagrams)
        .rate("unsnd", net_unexp_, n.unexpected_sender_datagrams)
        .rate("wsa", net_wrong_ack_, n.wrong_session_acks)
        .rate("plm", net_pl_mismatch_, n.audio_payload_mismatches)
        .rate("nona", net_non_audio_, n.non_audio_datagrams)
        .field("jit", n.estimator_jitter_ms, 2)
        .field("base", n.estimator_base_delay_ms, 2)
        .field("tr", n.estimator_transit_ms, 2)
        .field("trlvl", n.estimator_transit_level_ms, 1)
        .field("tstep", n.estimator_transit_step_events)
        .field("reord", n.estimator_reordered_packets)
        .field("dup", n.estimator_duplicate_packets)
        .field("late", n.estimator_late_packets)
        // 第二轮诊断扩充（2026-10-19）：
        // · 观测分母：est_pk 是丢包率的分母（此前只有分子）
        // · base_set：消掉 "base_delay=0 是没建立还是真为 0" 的歧义
        // · rx_consec：接收路径正在退避（>0 时 5→250ms 退避生效，是直接的延迟项）
        // · rx_ecode：原始错误码——"对端发包超大 / 本地收缓冲溢出 / socket 真死"
        //   三种处置完全不同，混在一个 rxerr 里分不出来
        // · learned：实际对端（观测值），可能与通告地址不同
        .rate("est_pk", net_est_pk_, s.net_ex.estimator_packets)
        .rate("est_gap", net_est_gap_, s.net_ex.estimator_gap_events)
        .rate("est_miss", net_est_miss_, s.net_ex.estimator_missing_packets)
        .field("base_set", s.net_ex.estimator_base_set)
        .field("rx_consec", s.net_ex.rx_consecutive_errors)
        .field("rx_ecode", s.net_ex.rx_last_error_code)
        .field("udp_fam", s.net_ex.udp_family)
        .field("sentinel", s.net_ex.udp_address_from_sentinel)
        .field("learned", std::string_view(s.net_ex.learned_peer_endpoint));
    // 测试注入丢弃的音频包（累计；0 = 未开启）。放末尾，不改既有字段顺序。
    b.field("dropinj", n.injected_audio_drops);
    return b.str();
}

std::string ClientSnapshotView::render_jb(const ClientDiagnosticsSnapshot& s) const
{
    const auto& jb = s.jitter_buffer;
    FieldBlock b;
    b.field("anchored", jb.anchored)
        .field("water", jb.water_level, 2)
        .field("used", std::format("{}/{}", jb.used_slots, jb.capacity_slots))
        .field("lead", std::format("{}({:.1f}ms)", jb.lead_slots, jb.lead_ms))
        .field("tgt", std::format("{}({:.1f}ms)", jb.target_slots, jb.target_ms))
        .field("lead_slope", std::format("{:+.1f}ms/min", s.lead_trend.slope_ms_per_min))
        // 样本数与该窗口时长：斜率在窗口填满前不可信（<30 个样本时只当参考）。
        .field("slope_n", s.lead_trend.samples)
        .field("span", std::format("{:.1f}..{:.1f}ms", s.lead_trend.min_ms, s.lead_trend.max_ms))
        .field("play", jb.play_sequence)
        .field("high", jb.highest_received_sequence)
        .rate("reanc", jb_reanchor_, jb.reanchor_count)
        .rate("req", jb_reanchor_req_, jb.reanchor_requests)
        .rate("canc", jb_reanchor_cancel_, jb.reanchor_cancels)
        .rate("san", jb_reanchor_sanity_, jb.reanchor_sanity_rejections)
        .field("pend", jb.reanchor_pending)
        .field("tgtseq", jb.reanchor_target_sequence)
        .field("csil", jb.consecutive_silence_frames)
        .field("msil", jb.max_silence_run_frames)
        .field("ep", std::string_view(jb_episode(jb.episode_state)))
        .rate("push_ok", jb_push_ok_, jb.push_accepted)
        // 源帧守恒：pushed - consumed 应 ≈ lead×F，否则水位记账错了。
        .field("fpush", jb.source_frames_pushed)
        .field("fcons", jb.source_frames_consumed)
        .field("ratio", jb.rate_ratio, 5)
        // 端到端延迟（doc §7.11）：age = 到达→开播；e2e = age + 端点自报延迟。
        .field("play_age", jb.playout_age_ms, 2)
        .field("play_age_p99", jb.playout_age_p99_ms, 2)
        .field("play_age_max", jb.playout_age_max_ms, 2)
        .field("arr2spk", jb.e2e_ms, 2)
        // 解码耗时（µs）：P0 判据——p99 决定解码能否留在 callback。
        .field("dec_us", jb.decode_mean_us, 1)
        .field("dec_p99_us", jb.decode_p99_us, 1)
        .field("dec_max_us", jb.decode_max_us, 1)
        .rate("push_rej", jb_push_rej_, jb.push_rejected)
        .rate("late", jb_late_, jb.push_rejected_late)
        .rate("busy", jb_busy_, jb.push_rejected_slot_busy)
        .rate("inv", jb_invalid_, jb.push_rejected_invalid)
        .rate("sanity", jb_sanity_, jb.push_rejected_sanity)
        .rate("pull", jb_pull_, jb.pull_calls)
        .rate("pf", jb_pull_frames_, jb.pull_frames)
        .rate("sil", jb_silence_, jb.pull_silence_frames)
        .rate("fill_ep", jb_fill_ep_, jb.fill_episodes)
        .rate("fill_sl", jb_fill_sl_, jb.fill_corrected_slots)
        .rate("drop_ep", jb_drop_ep_, jb.drop_episodes)
        .rate("skip", jb_skip_, jb.drop_skipped_slots)
        .rate("splice", jb_splice_, jb.splice_events)
        .rate("und_ev", jb_und_ev_, jb.underrun_events)
        .rate("und_fr", jb_und_fr_, jb.underrun_frames)
        .field("uratio", jb.underrun_ratio, 6)
        .field("max_und_latch", jb.max_consecutive_underrun_slots)
        .rate("conceal", jb_conceal_, jb.concealed_slots)
        .rate("csat", jb_conceal_sat_, jb.concealed_saturated_slots)
        .rate("fu", jb_fu_, jb.late_useful_packets)
        .field("fduty", jb.fill_duty, 6)
        .field("dduty", jb.drop_duty, 6)
        // 第二轮诊断扩充（2026-10-19）：
        // · oldest：第三项序列。没有它分不清 "lead=40 是 40 槽真音频" 还是
        //   "40 槽里全是洞"（lead/highest 都基于播放头，occupied span 才是真实占用）
        // · conceal_on / splice_on：开关可见性——concealed=0 时分不清"没触发"
        //   还是"掩盖功能根本没开"
        .field("oldest", s.jitter_buffer_ex.oldest_received_sequence)
        // reanchor 的代价与原因（2026-10-20）：丢弃已就绪槽数此前只在 debug 宏下统计。
        .field("reanc_drop", s.jitter_buffer_ex.reanchor_dropped_slots)
        .field("reanc_drop_last", s.jitter_buffer_ex.reanchor_dropped_last)
        .field("reanc_why", s.jitter_buffer_ex.reanchor_reason)
        .field("conceal_on", s.jitter_buffer_ex.conceal_enabled)
        .field("conceal_max", s.jitter_buffer_ex.conceal_max_slots)
        .field("splice_on", s.jitter_buffer_ex.splice_enabled)
        .field("splice_xf", s.jitter_buffer_ex.splice_xfade_frames)
        .field("startup", s.jitter_buffer_ex.startup_slots)
        .field("init_tgt", s.jitter_buffer_ex.initial_target_slots);
    return b.str();
}

std::string ClientSnapshotView::render_psa(const ClientDiagnosticsSnapshot& s) const
{
    // 未开启时返回空串：默认输出不增加任何行。
    if (!s.packet_store_audit.enabled) {
        return { };
    }
    const auto& psa = s.packet_store_audit;
    FieldBlock b;
    b.field("push", psa.pushes)
        // ok = 逐字节比对通过的包数；mis 必须恒为 0，否则 store 交付的内容不对。
        .field("ok", psa.verified)
        .field("mis", psa.mismatch)
        // hole = 期望序号向前推进时跨过的空洞；extmis = store 扩展与传输层扩展不一致。
        .field("hole", psa.holes)
        .field("extmis", psa.extension_mismatch)
        .field("late", psa.late)
        .field("oow", psa.out_of_window)
        .field("mk", psa.markers_verified)
        .field("kind", psa.kind_mismatch);
    return b.str();
}

std::string ClientSnapshotView::render_psc(const ClientDiagnosticsSnapshot& s) const
{
    // 未开启时返回空串：默认输出不增加任何行。
    const auto& psc = s.playout_store_check;
    if (!psc.enabled) {
        return { };
    }
    FieldBlock b;
    b.field("slot", psc.slots)
        // same 应等于 slot - absent；diff 必须恒为 0，否则 store 的包与 JB 播出不符。
        .field("same", psc.same)
        .field("diff", psc.diff)
        .field("absent", psc.absent);
    return b.str();
}

std::string ClientSnapshotView::render_psv(const ClientDiagnosticsSnapshot& s) const
{
    // --playout-store 专用；未开启时返回空串。
    const auto& psv = s.playout_store;
    if (!psv.enabled) {
        return { };
    }
    FieldBlock b;
    // 9 个计数是**自本次 store 创建起的累计值**（结构体注释里有声明），
    // 用 T/D/R 渲染：总计 / 每秒增量 / 每秒速率。取最后一行就是整段累计，
    // 不需要跨行求和——那是上一版窗口值逼出来的易错动作。
    b.field("play", psv.play_sequence)
        .field("epoch", psv.epoch)
        .rate("sil_fr", psv_sil_, psv.silence_frames)
        .rate("miss", psv_miss_, psv.missing_slots)
        .rate("mk", psv_mk_, psv.marker_slots)
        .rate("late", psv_late_, psv.late)
        .rate("oow", psv_oow_, psv.out_of_window)
        .rate("reanc", psv_reanc_, psv.reanchors)
        // 开播深度（lstart/lskip）与 lead 分布（lp50/lp99/lover）。
        .field("lstart", psv.start_lead_ms, 1)
        .field("lskip", psv.start_skip_ms, 1)
        .field("lp50", psv.lead_p50_ms, 1)
        .field("lp99", psv.lead_p99_ms, 1)
        .field("lover", psv.lead_over_double)
        .field("fwd", psv.forward_jumps)
        // 归因：store 冻结的 target 与 JB 此刻的 target。
        .field("init_tgt", psv.init_target_ms, 1)
        .field("tgt_now", psv.target_now_ms, 1)
        .field("tgt_chg", psv.target_changes)
        .rate("plc", psv_plc_, psv.plc_slots)
        .rate("fill", psv_fill_, psv.fill_slots)
        .rate("plc_fail", psv_plc_fail_, psv.plc_fail_slots)
        .rate("dec_fail", psv_dec_fail_, psv.decode_fail_slots)
        .field("dec_p99", psv.decode_p99_us, 1);
    return b.str();
}

std::string ClientSnapshotView::render_jc(const ClientDiagnosticsSnapshot& s) const
{
    const auto& jc = s.jitter_control;
    const auto& jb = s.jitter_buffer;
    // packet_ms 由快照边界给出（单一真相）；不再用 target_ms / target_slots 反推——
    // target_slots == 0（固定模式 / holding 早期）时那会退化成 0.0。
    const double packet_ms = jb.packet_ms;
    FieldBlock b;
    b.field("adaptive", jc.adaptive)
        .field("desired", jc.desired_slots)
        .field("tailm", jc.tail_margin_slots, 2)
        .field("p99", jc.tail_p99_ms, 1)
        .field("tsamp", jc.tail_samples)
        .field("min", std::format("{}({:.1f}ms)", jc.min_slots, static_cast<double>(jc.min_slots) * packet_ms))
        .field("max", jc.max_slots)
        .field("geo", std::format("{}({:.1f}ms)", jc.geometric_floor_slots, static_cast<double>(jc.geometric_floor_slots) * packet_ms))
        // string_view 显式包裹：const char* 会因模板约束（仅算术/枚举）掉进
        // bool 重载，把名字打成 true（实测 src=/path= 恒为 true）。
        .field("src", std::string_view(audio::target_margin_source_name(static_cast<audio::TargetMarginSource>(jc.margin_source))))
        .field("path", std::string_view(audio::target_path_name(static_cast<audio::TargetPath>(jc.path))))
        .field("fl_b", jc.floor_bound)
        .field("cap_b", jc.cap_bound)
        .field("pen", jc.underrun_penalty, 2)
        .field("dwell", jc.dwell_remaining_ms, 0)
        .field("fall", jc.fall_room_slots, 2)
        .field("stall", jc.stall_events)
        .field("peak", jc.stall_peak_ms, 1)
        .field("lastgap", jc.last_stall_gap_ms, 1)
        .field("arr", jc.arrival_interval_ms, 3)
        .field("bw_lo", jc.band_warning_low)
        .field("bn_lo", jc.band_normal_low)
        .field("bn_hi", jc.band_normal_high)
        .field("bw_hi", jc.band_warning_high)
        .field("crun", jc.conceal_run_slots)
        .field("urun", jc.underrun_run_slots)
        // 第二轮诊断扩充（2026-10-19）：拆解"target 为什么是这个值"���最后几项。
        // · eff_min：真正生效的下限 = min_target + trunc(underrun_penalty)。
        //   没有它，"target=7" 无法拆解成"配置写 3 + 欠载惩罚 4"
        // · in_storm：风暴保持态（逐拍量，1Hz 采样抓不到瞬态，path=6 撞不上）
        // · stall_m：峰值项本轮给了几槽（margin_source 只说谁赢，输的那项不可见）
        // · fall_rate：跌侧限速速率（解释"这一拍为什么只降一格"）
        .field("eff_min", s.jitter_control_ex.effective_min_slots)
        .field("storm", s.jitter_control_ex.in_storm)
        .field("stall_m", s.jitter_control_ex.last_stall_margin_slots, 2)
        .field("stall_cap", s.jitter_control_ex.stall_peak_cap_slots, 2)
        .field("fall_rate", s.jitter_control_ex.fall_rate_slots_per_sec, 2);
    return b.str();
}

std::string ClientSnapshotView::render_playback(const ClientDiagnosticsSnapshot& s,
    std::string_view last_audio_error_name) const
{
    FieldBlock b;
    b.field("running", s.playback_running)
        .field("pstate", std::string_view(audio::playback_state_name(s.playback_state)))
        .field("err", last_audio_error_name)
        .rate("pull", pb_pull_, s.playback.pull_calls)
        .rate("pf", pb_frames_, s.playback.pull_frames)
        .rate("sil", pb_silence_, s.playback.pull_silence_frames)
        .field("fmt_ovf", s.playback.format_stage_overflows)
        // 第二轮诊断扩充（2026-10-19）：
        // · stale：事件归属契约的"唯一可观测量"（文档钦定，此前两个快照里都没有）
        // · empty_skip：WASAPI 侧唯一的 underrun 信号（AAudio 有 xRun，Windows 没有）
        // · catchup：上次事件时可写帧数，远大于引擎周期即"迟到了多少帧"
        // · cb_frames：几何地板的权威输入（stream 的回退值只是启动期近似）
        .rate("stale", pb_stale_, s.playback_ex.stale_events_dropped)
        .rate("empty_skip", pb_empty_skip_, s.playback_ex.empty_event_skips)
        .field("catchup", s.playback_ex.catchup_frames)
        .field("catchup_max", s.playback_ex.catchup_frames_max)
        .field("cb_frames", s.playback_ex.callback_frames)
        .field("rate_adj", s.playback_ex.sample_rate_adjusted)
        // 回调开销（2026-10-20）：ns 口径；cb_cost 与 ep 的比值才是判据，
        // cb_over 才是"这一拍来不及"的次数。
        .field("cb_cost_ns", s.playback_ex.callback_cost_ns)
        .field("cb_cost_max_ns", s.playback_ex.callback_cost_max_ns)
        .field("cb_over", s.playback_ex.callback_overruns);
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
        .field("rate", st.sample_rate)
        .field("ch", st.channels)
        .field("perf", audio::audio_stream_performance_name(st.performance_mode))
        .field("fpb", st.frames_per_burst)
        .field("cap", st.buffer_capacity_frames)
        .field("cb", st.callback_count)
        .field("pad", st.current_padding_frames)
        .rate("xrun", stream_xrun_, st.xrun_count)
        // 第二轮诊断扩充（2026-10-19）：
        // · ep_*：引擎周期四界。fpb 现在报的是**选定周期**（历史报 fundamental，
        //   与真正传给 InitializeSharedAudioStream 的周期可能差数倍——几何地板
        //   因此算错，2026-10-19 已修）。ep_fund 是它的"粒度单位"（选定周期必是
        //   它的整数倍），两个都报才解释得了"周期为什么是 336 而最小是 48"
        // · resample：端点混音格式 ≠ 请求格式 ⇒ OS SRC 在线路里（Windows 上
        //   音频发飘/发晚的头号原因）
        // · mix_*：端点混音格式
        .field("ep", st.engine_period_frames)
        .field("ep_min", st.engine_period_min_frames)
        .field("ep_max", st.engine_period_max_frames)
        .field("ep_def", st.engine_period_default_frames)
        .field("ep_fund", st.engine_period_fundamental_frames)
        .field("resample", st.engine_resampling)
        .field("mix_rate", st.mix_sample_rate)
        .field("mix_ch", st.mix_channels)
        // 输出侧延迟：buffer_size = 后端实际缓冲（AAudio 决定输出延迟的是它，
        // 不是 capacity）；out_buf = 此刻压在输出设备缓冲里的帧数。
        .field("buf_size", st.buffer_size_frames)
        .field("out_buf", st.output_buffering_frames)
        // IAudioClock / 端点自报延迟（2026-10-20）：与 out_buf（我们的记账差）
        // 是两条独立证据。0 = 该后端没有这个接口（AAudio）。
        .field("clk_lat_ns", s.stream_ex.endpoint_latency_ns)
        .field("clk_pos", s.stream_ex.clock_position_ticks)
        .field("clk_hz", s.stream_ex.clock_frequency_hz)
        // 远端协商格式（与本机播放流的实际参数对照）
        .field("rmt_rate", s.remote.sample_rate)
        .field("rmt_ch", s.remote.channels)
        .field("rmt_enc", s.remote.encoding)
        .field("rmt_kbps", s.remote.bitrate_kbps)
        .field("rmt_F", s.remote.frame_count);
    return b.str();
}

} // namespace aqua::diagnostics
