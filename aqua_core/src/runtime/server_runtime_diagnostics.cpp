#include "aqua/runtime/server_runtime.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace aqua::runtime {

aqua::diagnostics::ServerDiagnosticsSnapshot ServerRuntime::take_diagnostics_snapshot() const noexcept
{
    // capture_manager_ 的读取必须在 lifecycle_mutex_ 内：它与 switch_to/tick/stop
    // 并发时是 optional<string>/SwitchResult 的数据竞争。Client 侧快照已持锁，
    // Server 侧对称处理；临界区只做快照拷贝，成本可忽略。
    // 本方法不被任何已持该锁的方法调用，无嵌套死锁。
    std::lock_guard lock(lifecycle_mutex_);
    aqua::diagnostics::ServerDiagnosticsSnapshot snapshot;
    snapshot.state = state_.load(std::memory_order_acquire);
    // 音频错误走 last_audio_error()/audio_error_epoch() 独立通道，不进快照
    // （与 ClientDiagnosticsSnapshot 同一契约）。
    snapshot.capture_running = capture_running();
    snapshot.audio_format = effective_format_;
    snapshot.capture_format = capture_format_;
    snapshot.codec = config_.default_codec;
    snapshot.frame_count = effective_packet_frames_;
    if (stream_table_) {
        const auto& caps = stream_table_->capabilities();
        snapshot.allow_pcm_connection = caps.allow_pcm;
        snapshot.allow_opus_connection = caps.allow_opus;
        snapshot.disabled_codec_detail = disabled_codec_detail_;
    }

    const auto cap = capture_stats();
    snapshot.capture.audio_events = cap.audio_events;
    snapshot.capture.packet_queries = cap.packet_queries;
    snapshot.capture.packet_empty = cap.packet_empty;
    snapshot.capture.packets_ready = cap.packets_ready;
    snapshot.capture.get_buffer_success = cap.get_buffer_success;
    snapshot.capture.callbacks = cap.callbacks;
    snapshot.capture.silent_callbacks = cap.silent_callbacks;
    snapshot.capture.quiescent_events = cap.quiescent_events;
    snapshot.capture.quiescent_ms = cap.quiescent_ms;
    snapshot.capture.state = cap.state;
    snapshot.capture.last_resume_gap_frames = cap.last_resume_gap_frames;
    snapshot.capture.last_timeline_gap_ms = static_cast<double>(timeline_.last_gap_ns()) / 1'000'000.0;
    snapshot.capture.captured_frames = cap.captured_frames;
    snapshot.capture.captured_bytes = cap.captured_bytes;
    snapshot.capture.packet_frames_last = cap.packet_frames_last;
    snapshot.capture.packet_frames_min = cap.packet_frames_min;
    snapshot.capture.packet_frames_max = cap.packet_frames_max;
    snapshot.capture.current_quiescent_ms = cap.current_quiescent_ms;
    snapshot.capture.max_quiescent_ms = cap.max_quiescent_ms;
    snapshot.capture.data_discontinuity_events = cap.data_discontinuity_events;
    snapshot.capture.stream_generation = cap.stream_generation;
    snapshot.capture.position_epoch = cap.position_epoch;
    snapshot.capture.pos_valid = cap.has_position_sample;
    snapshot.capture.position_invalid_events = cap.position_invalid_events;
    snapshot.capture.first_device_position = cap.first_device_position;
    snapshot.capture.last_device_position = cap.last_device_position;
    snapshot.capture.first_qpc_ns = cap.first_qpc_ns;
    snapshot.capture.last_qpc_ns = cap.last_qpc_ns;
    snapshot.capture.first_position_captured_frames = cap.first_position_captured_frames;
    snapshot.capture.last_position_captured_frames = cap.last_position_captured_frames;
    snapshot.capture.first_position_steady_ns = cap.first_position_steady_ns;
    snapshot.capture.last_position_steady_ns = cap.last_position_steady_ns;

    if (capture_manager_) {
        // 端点缓冲帧数（采集侧延迟的硬地板）+ 事件归属契约的可观测量。
        const auto cap_info = capture_manager_->info();
        snapshot.capture.endpoint_buffer_frames = cap_info.frames_per_buffer;
        snapshot.capture.stale_events_dropped = capture_manager_->stale_events_dropped();
        snapshot.capture.stale_state_events_dropped = capture_manager_->stale_state_events_dropped();

        auto& cs = snapshot.capture_switch;
        cs.state = capture_manager_->state();
        cs.route = capture_manager_->intent_owner();
        cs.source = config_.capture.source;
        const auto active = capture_manager_->active_device();
        cs.active_device_id = active ? active->value() : std::string { };
        const auto requested = capture_manager_->preferred_device();
        cs.requested_device_id = requested ? requested->value() : std::string { };
        const auto switch_result = capture_manager_->last_switch_result();
        cs.last_outcome = switch_result ? switch_result->outcome : audio::SwitchOutcome::None;
        cs.last_switch_error = switch_result ? switch_result->last_error : audio::AudioError::None;
        cs.last_switch_duration_ms = switch_result ? switch_result->duration_ms : 0;
    }

    snapshot.packetizer.input_blocks = timeline_.input_blocks();
    snapshot.packetizer.input_bytes = timeline_.input_frames() * effective_format_.frame_bytes();
    snapshot.packetizer.frames_emitted = block_ring_ ? block_ring_->written_frames() : 0;
    snapshot.packetizer.rejected_unaligned_blocks = timeline_.rejected_unaligned_blocks();
    snapshot.capture.timeline_skipped_frames = timeline_.skipped_frames();
    snapshot.capture.resample_dropped_frames
        = resample_short_consumed_.load(std::memory_order_relaxed);
    // resampler_/resample_latency_ms_ 只在 start_impl() 内写且持 lifecycle_mutex_；
    // 本方法已持同一把锁，读取安全（未 start / 无 SRC 时 resampler_ 为空）。
    snapshot.capture.resample_active = resampler_ != nullptr;
    snapshot.capture.resample_group_delay_ms = resampler_ != nullptr ? resample_latency_ms_ : 0.0;

    if (block_ring_.has_value()) {
        snapshot.ring.written_frames = block_ring_->written_frames();
        snapshot.ring.skipped_frames = dispatcher_.ring_skipped_frames();
    }
    snapshot.ring.backlog_ms = dispatcher_.ring_backlog_ms();

    snapshot.dispatcher.frames_encoded = dispatcher_.frames_encoded();
    snapshot.dispatcher.frames_broadcast = dispatcher_.frames_broadcast();
    snapshot.dispatcher.frames_without_clients = dispatcher_.frames_without_clients();
    snapshot.dispatcher.encode_failures = dispatcher_.encode_failures();
    snapshot.dispatcher.dispatch_failures = dispatcher_.dispatch_failures();
    snapshot.dispatcher.dropped_frames = dispatcher_.dropped_frames();
    snapshot.dispatcher.published_frames = dispatcher_.published_frames();
    snapshot.dispatcher.worker_wakeups = dispatcher_.worker_wakeups();
    snapshot.dispatcher.paced_sends = dispatcher_.paced_sends();
    snapshot.dispatcher.catchup_drains = dispatcher_.catchup_drains();
    snapshot.dispatcher.catchup_bursts = dispatcher_.catchup_bursts();
    snapshot.dispatcher.max_burst = dispatcher_.max_burst();
    snapshot.dispatcher.phase_resets = dispatcher_.phase_resets();
    {
        const auto age = dispatcher_.take_block_age_stats();
        snapshot.dispatcher.block_age_ms = age.mean_ms;
        snapshot.dispatcher.block_age_p99_ms = age.p99_ms;
        const auto enc = dispatcher_.take_encode_timing();
        snapshot.dispatcher.encode_mean_us = enc.mean_us;
        snapshot.dispatcher.encode_p99_us = enc.p99_us;
        snapshot.dispatcher.encode_max_us = enc.max_us;
        // ---- 延迟账本----
        // 采集端点缓冲（ep）→ 采集 SRC 群延迟（src）→ 采集块首样本 → 写环（blk）→
        // 环积压（lag）→ 编码（enc）。服务端没有独立的总延迟测量，所以 total 只是
        // 各段之和：账本可读，但不是校验。端到端的校验在客户端（e2e 是独立测量值）。
        auto& ledger = snapshot.ledger;
        ledger.clear();
        // 采集端点缓冲：WASAPI 共享模式端点里等待被读走的音频，属于采集侧
        // 延迟的硬地板（设备格式帧 → ms）。这是后端真实提供的量，不是拿块龄
        // 猜出来的；端点不提供缓冲大小时如实标未埋点。
        if (snapshot.capture.endpoint_buffer_frames > 0
            && snapshot.capture_format.sample_rate > 0) {
            ledger.add("ep", snapshot.capture.endpoint_buffer_frames * 1000.0 / snapshot.capture_format.sample_rate);
        } else {
            ledger.add_unknown("ep");
        }
        // 采集侧 SRC 群延迟：配置了转换器才计入求和；没有 SRC 时是"不适用"，
        // 不能写 0（否则 un_ms 会假性变小）。
        if (snapshot.capture.resample_active) {
            ledger.add("src", snapshot.capture.resample_group_delay_ms);
        } else {
            ledger.add_unknown("src");
        }
        // 块龄没有样本时是"不知道"，不是"零延迟"：渲染成 —，且不计入求和。
        if (age.samples > 0) {
            ledger.add("blk", snapshot.dispatcher.block_age_ms);
        } else {
            ledger.add_unknown("blk");
        }
        ledger.add("lag", snapshot.ring.backlog_ms);
        ledger.add("enc", snapshot.dispatcher.encode_mean_us / 1000.0);
    }

    // 逐族取（INV-6）：合计是渲染/C API 的既有口径，但"哪一族在收包"才是双栈
    // 之下最需要看到的诊断（one family silent 不是合计能表达的）。
    const auto served_families = udp_.served_families();
    snapshot.net.transport.served_v4 = served_families.v4;
    snapshot.net.transport.served_v6 = served_families.v6;
    snapshot.net.transport.v4 = udp_.stats(net::IpFamily::V4);
    snapshot.net.transport.v6 = udp_.stats(net::IpFamily::V6);
    snapshot.net.heartbeat_received = udp_.heartbeat_received();
    snapshot.net.heartbeat_rejected = udp_.heartbeat_rejected();
    snapshot.net.heartbeat_received_v4 = udp_.heartbeat_received(net::IpFamily::V4);
    snapshot.net.heartbeat_received_v6 = udp_.heartbeat_received(net::IpFamily::V6);
    snapshot.net.heartbeat_rejected_v4 = udp_.heartbeat_rejected(net::IpFamily::V4);
    snapshot.net.heartbeat_rejected_v6 = udp_.heartbeat_rejected(net::IpFamily::V6);
    snapshot.net.sessions_established = udp_.sessions_established();
    snapshot.net.sessions_refreshed = udp_.sessions_refreshed();
    snapshot.net.heartbeat_ack_attempts = udp_.heartbeat_ack_attempts();
    snapshot.net.malformed_datagrams = udp_.malformed_datagrams();
    snapshot.net.non_heartbeat_datagrams = udp_.non_heartbeat_datagrams();

    const auto sess = session_stats();
    snapshot.session.active = session_count();
    snapshot.session.created = sess.created;
    snapshot.session.connected = sess.connected;
    snapshot.session.refreshed = sess.refreshed;
    snapshot.session.removed = sess.removed;
    snapshot.session.expired = sess.expired;
    snapshot.session.removed_by_clear = sess.removed_by_clear;
    // 活跃度年龄：SessionManager::activity_age() 早就写好了，
    // 此前零调用点——"哪个 client 快掉了"在 server 侧无法回答。
    if (sessions_) {
        const auto age = sessions_->activity_age();
        snapshot.session.activity_count = age.count;
        snapshot.session.activity_oldest_age_ms = age.oldest_age_ms;
        snapshot.session.activity_newest_age_ms = age.newest_age_ms;
        snapshot.session.session_age_ms = age.oldest_created_age_ms;
    }
    return snapshot;
}

} // namespace aqua::runtime
