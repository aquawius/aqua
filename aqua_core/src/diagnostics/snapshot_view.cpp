#include "aqua/diagnostics/snapshot_view.h"

#include "aqua/audio/audio_error.h"
#include "aqua/audio/audio_switch_result.h"
#include "aqua/audio/buffer/rate_actuator.h" // RateLoopState 名字渲染（TGT_APPLY）
#include "aqua/audio/capture/audio_capture.h"
#include "aqua/audio/capture/capture_state.h"
#include "aqua/audio/devices/route_policy.h"
#include "aqua/audio/playback/audio_playback.h"
#include "aqua/audio/playback/playback_state.h"
#include "aqua/audio/playback/playout_controller.h" // PlayoutState/DropReason 名字渲染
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
        // 时间线空洞：CaptureTimeline 按 QPC 补进时间戳的空洞时长与跳过帧数。
        // 与 resume_gap_fr 不同源（那个是采集后端自报的恢复欠账），不能相加。
        .field("tgap_ms", c.last_timeline_gap_ms, 1)
        .field("tskip_fr", c.timeline_skipped_frames)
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
        .rate("unal", pktz_unaligned_, p.rejected_unaligned_blocks);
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

std::string ServerSnapshotView::render_ring(const ServerDiagnosticsSnapshot& s) const
{
    const auto& r = s.ring;
    FieldBlock b;
    // backlog_ms 放最前：它是"当下压了多少音频"的健康读数，wr/skip 是累计流量。
    b.field("backlog_ms", r.backlog_ms, 2)
        .rate("wr", ring_written_, r.written_frames)
        .rate("skip", ring_skipped_, r.skipped_frames);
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
        .rate("paced", dsp_paced_, d.paced_sends)
        // 块龄 = 采集 → 写环：引擎块大小对延迟的直接贡献。
        .field("blk_age", d.block_age_ms, 2)
        .field("blk_age_p99", d.block_age_p99_ms, 2)
        // 编码耗时（µs）：enc = 均值，enc_p99 / enc_max 看最坏。
        .field("enc_us", d.encode_mean_us, 1)
        .field("enc_p99_us", d.encode_p99_us, 1)
        .field("enc_max_us", d.encode_max_us, 1)
        // 追赶证据：catchup=补发总帧数，cu_burst=晚醒补发次数，
        // cu_maxburst=单次最大实发帧，cu_reset=超上限丢拍次数（正常 0;
        // 非零=调度抖动超出追赶能力）。
        .rate("catchup", dsp_catchup_, d.catchup_drains)
        .rate("cu_burst", dsp_cu_burst_, d.catchup_bursts)
        .field("cu_maxburst", d.max_burst)
        .field("cu_reset", d.phase_resets);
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
        .rate("est_tgap", net_est_tgap_, s.net_ex.estimator_timeline_gap_events)
        .rate("est_tslot", net_est_tslot_, s.net_ex.estimator_timeline_gap_packets)
        // 时钟 marker 佐证（并列观测，累计）：mk_rx 收到的 marker;mk_conf 启发式与
        // marker 一致判跳变;mk_heur 仅启发式判跳变（无 marker）;mk_only 仅 marker 判跳变
        // （启发式漏判）。干净链路上 mk_conf 应主导，mk_only/mk_heur 近 0。
        .field("mk_rx", s.net_ex.markers_received)
        .field("mk_conf", s.net_ex.estimator_marker_confirmed_skips)
        .field("mk_heur", s.net_ex.estimator_marker_heuristic_only_skips)
        .field("mk_only", s.net_ex.estimator_marker_only_skips)
        .field("base_set", s.net_ex.estimator_base_set)
        .field("rx_consec", s.net_ex.rx_consecutive_errors)
        .field("rx_ecode", s.net_ex.rx_last_error_code)
        .field("udp_fam", s.net_ex.udp_family)
        .field("sentinel", s.net_ex.udp_address_from_sentinel)
        .field("learned", std::string_view(s.net_ex.learned_peer_endpoint));
    // 测试注入丢弃的音频包（累计；0 = 未开启）。放末尾，不改既有字段顺序。
    b.field("dropinj", n.injected_audio_drops);
    // 到达丢包六分类分账（末尾追加，不改既有字段顺序）：lpure = 纯丢包
    // （|diff|≤2ms）；learly = 丢包恢复包早到（diff<−2ms）；ldelay = 丢包伴随
    // 亚阈延迟（2ms<diff≤stall 阈值，进 tail/J 不进 arrival）。三账之和 =
    // estimator loss_gap 总账（est_gap 是全量非 marker 缺口，含 stall 伴随丢包）。
    b.rate("est_lpure", net_est_lpure_, s.net_ex.estimator_loss_pure_events)
        .rate("est_learly", net_est_learly_, s.net_ex.estimator_loss_early_events)
        .rate("est_ldelay", net_est_ldelay_, s.net_ex.estimator_loss_delay_events);
    return b.str();
}

std::string ClientSnapshotView::render_playout(const ClientDiagnosticsSnapshot& s) const
{
    const auto& po = s.playout;
    FieldBlock b;
    b.field("on", po.enabled)
        .field("anchored", po.anchored)
        .field("cap", po.capacity_slots)
        .field("lead", std::format("{}({:.1f}ms)", po.lead_slots, po.lead_ms))
        .field("tgt", std::format("{}({:.1f}ms)", po.target_slots, po.target_ms))
        .field("lead_slope", std::format("{:+.1f}ms/min", s.lead_trend.slope_ms_per_min))
        .field("slope_n", s.lead_trend.samples)
        .field("span", std::format("{:.1f}..{:.1f}ms", s.lead_trend.min_ms, s.lead_trend.max_ms))
        .field("play", po.play_sequence)
        .field("epoch", po.epoch)
        .rate("reanc", po_reanchor_, po.reanchor_count)
        .field("restart_reanc", po.stream_restart_reanchors)
        .field("conceal_src", po.conceal_source_slots)
        .field("conceal_loss", po.conceal_loss_slots)
        .field("render_gap", po.render_gap_events)
        .field("gap_p99", po.arrival_gap_p99_ms, 1)
        .field("floor", po.target_floor_ms, 1)
        .field("ratio", po.rate_ratio, 5)
        // 开播深度与 lead 分布（毫秒口径）。
        .field("lstart", po.start_lead_ms, 1)
        .field("lskip", po.start_skip_ms, 1)
        .field("lp50", po.lead_p50_ms, 1)
        .field("lp99", po.lead_p99_ms, 1)
        .field("lover", po.lead_over_double_target)
        .field("fwd", po.forward_jumps)
        .field("tgt_chg", po.target_changes)
        // 到达 → 开播；e2e = age + 端点自报延迟。
        .field("play_age", po.playout_age_ms, 2)
        .field("play_age_p99", po.playout_age_p99_ms, 2)
        .field("play_age_max", po.playout_age_max_ms, 2)
        .field("arr2spk", po.e2e_ms, 2)
        .field("dec_us", po.decode_mean_us, 1)
        .field("dec_p99_us", po.decode_p99_us, 1)
        .field("dec_max_us", po.decode_max_us, 1)
        .rate("pull", po_pull_, po.pull_calls)
        .rate("pf", po_frames_, po.pull_frames)
        .rate("sil", po_silence_, po.pull_silence_frames)
        .rate("miss", po_missing_, po.missing_slots)
        .rate("late", po_late_, po.late)
        .rate("oow", po_oow_, po.out_of_window)
        .rate("plc", po_plc_, po.plc_slots)
        .rate("fill", po_fill_, po.fill_slots)
        .rate("plc_fail", po_plc_fail_, po.plc_fail_slots)
        .rate("dec_fail", po_dec_fail_, po.decode_fail_slots)
        .field("uratio", po.underrun_ratio, 6)
        .field("fduty", po.fill_duty, 6)
        // 到达前沿与 exact media 前沿（media/F == frontier 对账）。放末尾。
        .field("frontier", po.frontier)
        .field("media", po.media_frontier)
        // 后退重锚触发源 deficit/consecutive/fraction 与压制原因 cooldown/gate。
        .field("reanc_src", std::format("{}/{}/{}", po.reanchor_deficit_posts,
            po.reanchor_consecutive_posts, po.reanchor_fraction_posts))
        .field("supp", std::format("{}/{}", po.reanchor_suppressed_cooldown,
            po.reanchor_suppressed_gate))
        // 状态机恢复计数（u64 走 DropToTarget/Resync，reanc/reanc_src 趋零）。
        .field("drop", po.drop_events)
        .field("drop_fr", po.drop_frames)
        .field("resync", po.resync_events)
        // 速率环 PI/FF + 漂移地板观测（u64；u16 I=0/dfloor=0）。
        .field("drift", po.drift_ppm, 1)
        .field("drift_ok", po.drift_valid)
        .field("bl_ewma", po.bl_ewma_ms, 2)
        .field("I", po.rate_integral, 6)
        .field("dfloor", po.drift_floor_ms, 1)
        // 源时钟观测（valid/generation/frontier/exact/playhead/gap_cause/silence）。
        .field("scp", std::format("v{} g{} f{} e{} ph{} gap{} sil{} mk{}",
            s.source_clock.valid ? 1 : 0, s.source_clock.generation,
            s.source_clock.frontier_media, s.source_clock.exact_source_media,
            s.source_clock.playhead_media, s.source_clock.gap_cause,
            s.source_clock.source_silence ? 1 : 0, s.source_clock.marker_media))
        // 锁死归因观测。freanc=前向重锚（区别于 fwd 稳态前推）；
        // pfloor=store 落地 play floor（区别于 floor 几何地板）；ah=A−H_slot=
        // frontier−floor(media_frontier/F)−1（槽单位、向下取整，<1 槽量化误差；
        // 仅 u64 有效，u16=0 哨兵；稳态 −1，>0=到达领先内容前沿，锁死最早期指标）。
        .field("state", std::string_view(audio::playout_state_name(
            static_cast<audio::PlayoutState>(po.playout_state))))
        .field("pfloor", po.play_floor_slot)
        .field("ah", po.arrival_ahead_slots)
        .field("oow_now", po.consecutive_oow)
        .field("tmax", po.max_target_slots)
        .field("hr", po.target_headroom_slots)
        .field("freanc", po.forward_reanchors)
        .field("drop_r", std::string_view(audio::playout_drop_reason_name(
            static_cast<audio::DropReason>(po.last_drop_reason))))
        // observe-only（只记录不进 T）：饱和累计 / late deficit 快照。
        .field("obs_sat", po.obs_rate_saturated)
        .field("obs_late", po.obs_late_deficit);
    // target trace / audio-side application（末尾追加两个紧凑组，既有键顺序不动）：
    //   apply{...} 音频侧这一秒实际应用的 T 与速率环执行状态；gen 是 T 代次，
    //              与 TGT_EVAL/TGT_CHG 的 gen= 同一序列（"gen 不变 ⇒ T 不变"）。
    //   hdrop{...} 最近一次 DropToTarget 硬动作：r=触发源名（同 drop_r），
    //              tgt/gen 是动作时生效的 T 与代次，lead 是动作**前**的水位（槽）。
    // 用花括号而不是平铺键：这两组是"同一时刻的一组读数"，不能与上面同名的
    // tgt/lead/bl_ewma/ratio/I 混读（它们在快照边界各自近似）。
    std::string out = b.str();
    out += std::format(
        " apply{{gen={} tgt={}({:.1f}ms) lead={}({:.1f}ms) bl={:.2f}ms ratio={:.5f} "
        "I={:.6f} rate={} sat={}}}",
        po.target_generation, po.target_slots, po.target_ms, po.lead_slots, po.lead_ms,
        po.bl_ewma_ms, po.rate_ratio, po.rate_integral,
        audio::rate_loop_state_name(static_cast<audio::RateLoopState>(po.rate_state)),
        po.rate_saturated);
    out += std::format(" hdrop{{r={} tgt={} gen={} lead={}}}",
        audio::playout_drop_reason_name(static_cast<audio::DropReason>(po.last_drop_reason)),
        po.last_drop_target_slots, po.last_drop_target_gen, po.last_drop_lead_slots);
    return out;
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
