#include "aqua/runtime/client_runtime.h"

#include "aqua/logger/logger.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <expected>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace aqua::runtime {

void ClientRuntime::latch_audio_error(audio::AudioError error) noexcept
{
    // 同值重复不递增 epoch（错误风暴下 UI 不重复播报同一错误）。
    // 错误值与 epoch 在同一次 CAS 中发布（见 audio_error_state_ 注释）。
    auto cur = audio_error_state_.load(std::memory_order_acquire);
    for (;;) {
        if (static_cast<audio::AudioError>(cur & kAudioErrorMask) == error) {
            return;
        }
        const std::uint64_t next
            = (static_cast<std::uint64_t>(std::to_underlying(error)) & kAudioErrorMask)
            | (((cur >> kAudioErrorEpochShift) + 1) << kAudioErrorEpochShift);
        if (audio_error_state_.compare_exchange_weak(cur, next,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            return;
        }
    }
}

void ClientRuntime::clear_audio_error() noexcept
{
    auto cur = audio_error_state_.load(std::memory_order_acquire);
    for (;;) {
        if (static_cast<audio::AudioError>(cur & kAudioErrorMask) == audio::AudioError::None) {
            return;
        }
        // 清零 = 低 8 位置 0，epoch 递增（同一次 CAS 发布）。
        const std::uint64_t next = ((cur >> kAudioErrorEpochShift) + 1) << kAudioErrorEpochShift;
        if (audio_error_state_.compare_exchange_weak(cur, next,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            return;
        }
    }
}

void ClientRuntime::on_playback_event(const audio::AudioStreamEvent& event) noexcept
{
    if (event.empty()) {
        return;
    }
    const auto error = event.error;
    latch_audio_error(error);

    // 切换事务进行中（Switching）：该错误是事务 stop() 阶段投递的旧流滞留
    // 错误（或切换窗口内旧流的临终错误）。路由由事务自身的候选链负责，
    // 不再派发恢复——否则一次手动切换会叠加一次多余的 restart_on_error，
    // 拉长静音窗口并消耗重试预算。
    if (playback_ != nullptr
        && playback_->state() == audio::PlaybackState::Switching) {
        log_debug_fmt("event=client.playback_event kind={} reason=switching recovery=skipped",
            audio::audio_error_name(error));
        return;
    }

    // 设备类错误（拔出/不可用/消失）：置标志并立即唤醒控制线程（恢复
    // 派发不再 post 到网络 ioc——restart 的 stop/join/start 是数百 ms 的阻塞
    // 事务，不得卡住收包/心跳）。§7：本回调运行在 backend event 线程，事务
    // 不得在此执行；condvar 即时唤醒保住恢复延迟（不等待控制线程的下一个
    // 500ms tick——检测延迟是设备切换静音期的大头），service_playback_recovery
    // 由控制线程在 poll_control 内就地执行（stop+start，播放窗口不清空 = 结转）。
    // 外层 callback_gate_ 已保活 runtime；此处直接唤醒，避免递归进入同一 gate。
    if (event.is_device_loss()) {
        playback_device_error_pending_.store(true, std::memory_order_release);
        log_warn_fmt("event=client.device_error error={} recovery=dispatching",
            audio::audio_error_name(error));
        try {
            wake_control();
        } catch (const std::exception& e) {
            log_warn_fmt("event=client.recovery_wake_failed err=\"{}\"",
                aqua::log_quote(format_exception_message(e)));
        } catch (...) {
            log_warn("event=client.recovery_wake_failed");
        }
        return;
    }

    // 其余错误（格式/后端内部错误等）：保持既有 Degraded 语义。
    auto state = state_.load(std::memory_order_acquire);
    for (;;) {
        if (state == RuntimeState::Starting || state == RuntimeState::Running) {
            if (state_.compare_exchange_weak(state, RuntimeState::Degraded,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                log_warn_fmt("event=client.degraded reason=playback_error error={}", audio::audio_error_name(error));
                return;
            }
            continue;
        }
        return;
    }
}

void ClientRuntime::service_playback_recovery() noexcept
{
    bool flagged = playback_device_error_pending_.load(std::memory_order_acquire);
    if (flagged
        && last_audio_error() == audio::AudioError::None) {
        // 标志已过期：切换/恢复成功时错误被 clear_audio_error() 清零，但设备
        // 错误的**回调线程**可能迟到，在事务完成之后才置位标志（AAudio 的错误
        // 回调与 switch 事务天然竞态）。错误已清零 = 这件事已经处理完了，再
        // restart 一次只会把刚恢复好的流又拆一遍（多一段静音 + 消耗预算）。
        // 真正的"设备出事"一定是先 latch 错误再置标志，顺序保证不会出现
        // "标志置位但错误为空"的真阳性被误吞。
        // CAS 而非 load+store：backend 事件线程可能在两步之间置位新的真错误，
        // 裸 store(false) 会把这次真错误一并吞掉（只能等下一拍或静默死流兜底）。
        // CAS 失败 = 期间又被置位，保留标志交给本轮后续逻辑处理。
        bool still_set = true;
        if (playback_device_error_pending_.compare_exchange_strong(still_set, false,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            log_debug("event=client.device_error_stale error=cleared");
            flagged = false;
        }
    }
    // playback_ 的读取必须在 lifecycle_mutex_ 内：它与 destroy()/stop() 并发
    // 时是 use-after-free（CallbackGate 只保护异步 post 路径，supervision tick
    // 与本方法都是直接调用）。锁是 500ms 一次的非竞争临界区，成本可忽略。
    std::lock_guard lock(lifecycle_mutex_);
    if (!playback_) {
        return;
    }
    if (state_.load(std::memory_order_acquire) == RuntimeState::Running) {
        // AAudio RT 兜底只锁存错误，平台不保证随后再发 error callback；控制线程
        // 每拍领取一次，避免 pending fence 永久阻止 silent-death/错误恢复。
        (void)playback_->dispatch_pending_error();
        flagged = flagged || playback_device_error_pending_.load(std::memory_order_acquire);
    }
    // 静默死流兜底：PlaybackState 认为 Running 但 backend 已停止消费
    // （如回调线程因未投递的错误退出）。播放窗口只进不出会被打满且永久静音，
    // 与设备错误同等对待，走同一 restart 事务（受重试预算约束）。
    const bool silent_death = !flagged
        && playback_->state() == audio::PlaybackState::Running
        && !playback_->is_running()
        && !playback_->has_pending_error();
    if (silent_death && !playback_silent_death_pending_
        && last_audio_error() == audio::AudioError::None) {
        // backend 停止消费与错误事件投递不是同一原子动作。首拍只建立握手，
        // 让当前 generation 的真实错误先进入 latch/恢复路径；下一拍仍无错误
        // 且后端没有 pending fence 时，才认定为真正的 silent death。
        playback_silent_death_pending_ = true;
        log_info("event=client.recovery_deferred reason=awaiting_error_event");
        return;
    }
    playback_silent_death_pending_ = false;
    if (!flagged && !silent_death) {
        return;
    }

    const bool had_flag = playback_device_error_pending_.exchange(false, std::memory_order_acq_rel);
    // 仅会话运行中恢复：Stopping/Stopped/Degraded 交给既有终止路径。
    if (state_.load(std::memory_order_acquire) != RuntimeState::Running) {
        playback_silent_death_pending_ = false;
        return;
    }
    if (!playback_) {
        return;
    }
    // 锁内双检查：既无标志也不再处于死流状态（可能已被并发恢复），则无事可做。
    if (!had_flag
        && (playback_->state() != audio::PlaybackState::Running
            || playback_->is_running() || playback_->has_pending_error())) {
        return;
    }
    // 旧流的迟到错误：设备错误往往由 backend 的错误线程**异步**投递，可能在我
    // 们已经完成切换/恢复之后才到（典型：手动从蓝牙切到扬声器，蓝牙流的
    // Disconnected 晚一步）。此时新流健康，再 restart 一次只会制造静音窗口、
    // 消耗 10s/3 次的重试预算，甚至把会话带进 Fatal（用户观感：换个设备结果
    // 整条连接断了）。真正的"正在用的设备出事"一定伴随后端停止消费
    // （is_running() == false），因此不会误吞真阳性。
    if (had_flag && playback_->state() == audio::PlaybackState::Running
        && playback_->is_running() && !playback_->has_pending_error()) {
        log_info_fmt("event=client.device_error_ignored reason=stale_replaced_stream trigger=device_error");
        clear_audio_error();
        return;
    }
    log_info_fmt("event=client.recovery_start trigger={}",
        had_flag ? "device_error" : "silent_stream_death");
    // 链耗尽 → PlaybackState=Fatal；supervision 下一 tick 按 Fatal 终止。
    // 链耗尽但可回滚重试 → RetryPending（state 保持 Switching）：重试由
    // PlaybackManager::tick 分次驱动（tick pacing），此处不 sleep。
    const auto result = playback_->restart_on_error();
    if (result.has_value()
        && result->outcome != audio::SwitchOutcome::RetryPending) {
        // 恢复成功（含降级成功）：错误不再是"正在发生"，清零（epoch 递增
        // 通知轮询方）；Fatal 路径保留错误供停止原因查询。
        // RetryPending 不是成功：回滚重试尚未落定，保留错误通道，终态由
        // tick 收敛（成功时 service_default_device_follow 吸收清零）。
        clear_audio_error();
    }
}

void ClientRuntime::service_playback_resync() noexcept
{
    // generation/SSRC 变化（pull 置 resync_pending_）
    // → 编排 reset+Prebuffer。**编排在控制线程就地执行**（目标态：流/设备
    // 事务全部离开网络 ioc），tick 驱动状态机（ResyncQuiescence，范式同
    // drive_pending_rollback）：不 sleep、不阻塞 ioc、不 post ioc 任务。
    // push 静止由 PushGate + recv strand drain 确认保证，
    // 替代旧"单 ioc.run() 线程与 push handler 串行"假设——control≠ioc 后
    // 该假设不再成立；drain 确认仍由 recv strand FIFO 保证。
    const auto step = resync_quiescence_.advance();
    if (step == ResyncQuiescence::Step::Timeout) {
        // 超时终态（不半活）：advance 已把 gate 还原 Running——WaitDrain 期间
        // playback 从未 stop，push 恢复流动，会话照常播放。resync_pending 保留，
        // 下一 tick 重新 begin 重试。strand 真死（ioc 停摆）时 heartbeat/控制面
        // 探活会先把会话判死（Degraded），不会无限重试下去。
        log_warn_fmt("event=client.resync_timeout timeout_ms={} reason=recv_strand_stalled gate=running retry=next_tick",
            ResyncQuiescence::kQuiesceTimeout.count());
        return;
    }
    if (step == ResyncQuiescence::Step::Execute) {
        std::lock_guard lock(lifecycle_mutex_);
        // 锁内双检（对称旧 ioc 任务）：静止等待期间状态可能已变（stop/Degraded）。
        if (state_.load(std::memory_order_acquire) != RuntimeState::Running
            || playback_ == nullptr || playout_controller_ == nullptr
            || !playout_controller_->resync_pending()) {
            resync_quiescence_.finish(); // gate 还原 Running，不留半活
            return;
        }
        log_info("event=client.resync reason=generation_ssrc_change action=reset_prebuffer");
        // pull 静止：stop 同步 join 音频回调线程（AudioPlayback::stop 契约：返回后
        // 旧回调不再访问播放窗口）。push 静止：gate 已 Quiesced（recv strand drain
        // 确认在途 handler 排空），三个 tap 见非 Running 即跳过 → store/estimator
        // 无并发访问。
        playback_->stop();
        // 双方静止 → 安全 reset 清状态 → Prebuffer（不在 pull 线程 reset）。
        playout_controller_->service_resync();
        // estimator per-stream reset：不清则新流 TargetInput
        // 新旧混合、几何地板读到的 arrival_gap_p99 被旧流污染。Quiesced 期间
        // observe/note_marker 被门跳过，控制线程直接 reset strand 封闭状态无竞争。
        if (estimator_ != nullptr) {
            estimator_->reset();
        }
        // 同设备 restart（stop 幂等 + start，复用记住的 config/callback）→ 重新攒 T。
        const auto result = playback_->restart();
        if (result.has_value()) {
            clear_audio_error();
        } else {
            // PlaybackManager::restart() 是无 fallback 的同设备事务，失败会落
            // Inactive；resync 又已清空播放窗口，runtime 若仍 Running 就同时
            // 躲过 silent-death（它只认 Running）和 Fatal 监督，形成永久 limbo。
            // 这里把失败收敛为 Degraded 终态，poll_control 同一轮即返回停止裁决。
            latch_audio_error(result.error());
            auto state = state_.load(std::memory_order_acquire);
            while (state == RuntimeState::Starting || state == RuntimeState::Running) {
                if (state_.compare_exchange_weak(state, RuntimeState::Degraded,
                        std::memory_order_acq_rel, std::memory_order_acquire)) {
                    log_warn_fmt("event=client.degraded reason=resync_restart_failed error={}",
                        audio::audio_error_name(result.error()));
                    break;
                }
            }
        }
        // 事务落定（成功 / Degraded 终态）：gate 一律还原 Running，绝不把 push 门
        // 留在静止态；终态由 supervision 停止 runtime。
        resync_quiescence_.finish();
        return;
    }
    if (step == ResyncQuiescence::Step::WaitDrain) {
        return; // drain 确认未到（drain 任务会 wake_control 即时推进），本 tick 无事
    }
    // Idle：检测新的 resync 请求。锁内读 playout_controller_（与 stop/destroy 并发安全）。
    std::lock_guard lock(lifecycle_mutex_);
    if (state_.load(std::memory_order_acquire) != RuntimeState::Running
        || playback_ == nullptr || playout_controller_ == nullptr
        || !playout_controller_->resync_pending()) {
        return;
    }
    resync_quiescence_.begin();
    // drain 确认投到 recv strand：strand FIFO 保证先于它入队的 push handler
    // 全部执行完；任务只做 CAS Quiescing→Quiesced + wake_control（经
    // callback_gate_ 保活，析构 detach 后残留任务是 no-op）。
    // 锁序：drain 任务不取 lifecycle_mutex_（gate 是原子；wake 只取
    // control_wake_mutex_ 短临界区）；控制线程等 Quiesced 期间**不持**
    // lifecycle_mutex_（tick 之间释放）→ 无锁环。迟到的上一轮 drain 任务
    // CAS 失败（gate 已 Running）→ no-op，不会误 gate 本轮。
    const bool posted = udp_.post_on_receive_strand(
        [gate = push_gate_, cb = callback_gate_]() noexcept {
            if (gate->try_mark_quiesced()) {
                cb->invoke([](ClientRuntime& owner) noexcept {
                    owner.wake_control();
                });
            }
        });
    if (!posted) {
        // 派发失败（transport 已 stop / 调度异常）：还原 gate，pending 保留下 tick 重试。
        resync_quiescence_.finish();
        log_warn("event=client.resync_dispatch_failed gate=running retry=next_tick");
    }
}

void ClientRuntime::service_default_device_follow() noexcept
{
    std::lock_guard lock(lifecycle_mutex_);
    // 仅会话运行中跟随；Stopping/Stopped/Degraded 交给既有终止路径。
    if (state_.load(std::memory_order_acquire) != RuntimeState::Running) {
        return;
    }
    if (!playback_) {
        return;
    }
    // 设备轮询与切换决策在 PlaybackManager::tick()（它持 AudioDeviceManager
    // 引用，负责 FollowSystem 的默认设备变化检测）；本方法只做生命周期门禁 +
    // lifecycle_mutex_ 串行化后转发，ClientRuntime 不感知具体设备语义。
    // 跟随事务成功且仍在运行 = 同一次设备变化已被处理完毕：吸收可能待处理的
    // 设备错误标志，否则旧流临终错误会让下一次恢复再做一次多余 restart
    // （对称 server 侧 service_capture_switching 的吸收逻辑）。
    const bool followed = playback_->tick();
    if (followed && playback_->state() == audio::PlaybackState::Running) {
        playback_device_error_pending_.store(false, std::memory_order_release);
        clear_audio_error();
    }
}

void ClientRuntime::sync_geometric_floor() noexcept
{
    // 控制线程路径：playback_ / playout_controller_ 由 start()/stop() 在
    // lifecycle_mutex_ 下创建与销毁，这里必须取同一把锁（与 start() 内部
    // 调用 _locked 版本对称；两者不可互相嵌套，锁是非递归的）。
    std::lock_guard lock(lifecycle_mutex_);
    sync_geometric_floor_locked();
}

void ClientRuntime::sync_geometric_floor_locked() noexcept
{
    if (playout_controller_ == nullptr) {
        return;
    }
    // 观测来源优先级：实际 callback 帧数 > 后端已解析的引擎周期。
    // 出厂默认 frames_per_buffer = 0（后端取最小周期），构造期地板只能按名义
    // 10 ms 估；start() 返回后引擎周期已可用，这里据实校正（回调帧数只有第一拍
    // 之后才有，所以先看引擎周期、再看回调）。
    std::uint32_t callback_frames = last_callback_frames_.load(std::memory_order_relaxed);
    const char* source = "callback";
    if (callback_frames == 0 && playback_ != nullptr) {
        const auto info = playback_->stream_info();
        const std::uint32_t burst = info.engine_period_frames != 0
            ? info.engine_period_frames
            : info.frames_per_burst;
        if (burst > 0) {
            callback_frames = burst;
            source = "engine_period";
        }
    }
    if (callback_frames == 0 || frame_count_ == 0) {
        return; // 尚无任何几何信息（playback 未起 / 后端未上报），下次 poll 再试
    }
    // 渲染断流阈值按端点几何 = endpoint_buffer + callback + slack，抓住
    // 70–85ms 设备切换空档（固定 100ms 会漏）。取 max(2×callback, 该和) 防误判。
    if (playback_ != nullptr && sample_rate_ != 0) {
        const auto info = playback_->stream_info();
        const double callback_ms = static_cast<double>(callback_frames) * 1000.0 / sample_rate_;
        const double endpoint_ms = info.output_buffering_frames != 0
            ? static_cast<double>(info.output_buffering_frames) * 1000.0 / sample_rate_
            : callback_ms;
        const double render_gap_ms = std::max(2.0 * callback_ms, endpoint_ms + 2.0 * callback_ms);
        playout_controller_->set_render_gap_threshold_ns(
            static_cast<std::uint64_t>(render_gap_ms * 1'000'000.0));
    }
    // 几何地板的采集块用实测到达节奏 P99（替代写死 10ms）；未建立时退回默认。
    std::uint32_t capture_block_frames = 0;
    if (estimator_ != nullptr && sample_rate_ != 0) {
        const auto gap_p99 = estimator_->estimates().arrival_gap_p99_ms;
        if (gap_p99 >= 0.0) {
            capture_block_frames = static_cast<std::uint32_t>(gap_p99 * sample_rate_ / 1000.0);
        }
    }
    const auto floor = audio::geometric_floor_slots(callback_frames, frame_count_, sample_rate_,
        capture_block_frames);
    const auto previous = applied_geometric_floor_slots_.load(std::memory_order_relaxed);
    if (floor == previous) {
        return;
    }
    applied_geometric_floor_slots_.store(floor, std::memory_order_relaxed);
    // target 的地板只影响"设定值的下限"；播放头与已缓冲数据不动。
    playout_controller_->set_target_floor_ms(static_cast<double>(floor) * packet_ms_);
    log_info_fmt("event=client.geometric_floor source={} callback_frames={} frame_count={} floor_slots={} previous_floor_slots={}",
        source, callback_frames, frame_count_, floor, previous);
}

ClientRuntime::ControlPoll ClientRuntime::poll_control() noexcept
{
    // 错误驱动的播放恢复（链耗尽 → Fatal）与默认设备跟随（FollowSystem），
    // 与 service_* 同控制线程串行；随后按终态裁决，stop 由调用方执行。
    service_playback_recovery();
    service_playback_resync();
    service_default_device_follow();
    // 设备快照合并窗口到期决策（notify_devices_changed 任意线程记录 +
    // 唤醒，替代旧 ioc steady_timer；到期只决策一次，最新快照胜出）。
    // 快照在 device_events_ 锁内 move 出来，决策（lifecycle_mutex_）在锁外。
    if (auto due_ids = device_events_.take_due()) {
        service_devices_changed(std::move(*due_ids));
    }
    // 设备切换事务可能改变 callback 几何：用实际值校正几何地板。
    sync_geometric_floor();
    // 心跳异步初始化可能已经失败并锁存 heartbeat_failed，但没有 liveness
    // 回调；控制轮询必须直接裁决，不能继续停留在 Running。
    if (udp_.heartbeat_failed()) {
        log_error("event=client.udp_heartbeat_failed");
        terminal_reason_.store(TerminalReason::HeartbeatFailed, std::memory_order_release);
        RuntimeState running = RuntimeState::Running;
        (void)state_.compare_exchange_strong(running, RuntimeState::Degraded,
            std::memory_order_acq_rel, std::memory_order_acquire);
    }
    if (state_.load(std::memory_order_acquire) == RuntimeState::Degraded) {
        return ControlPoll::StopDegraded;
    }
    if (playback_state() == audio::PlaybackState::Fatal) {
        terminal_reason_.store(TerminalReason::PlaybackFatal, std::memory_order_release);
        return ControlPoll::StopFatal;
    }
    return ControlPoll::Continue;
}

void ClientRuntime::wake_control() noexcept
{
    {
        std::lock_guard lock(control_wake_mutex_);
        control_wake_flag_ = true;
    }
    control_wake_cv_.notify_one();
}

bool ClientRuntime::wait_control_wake(std::chrono::milliseconds timeout) noexcept
{
    std::unique_lock lock(control_wake_mutex_);
    const bool woke = control_wake_cv_.wait_for(lock, timeout,
        [this] { return control_wake_flag_; });
    control_wake_flag_ = false;
    return woke;
}

void ClientRuntime::notify_devices_changed(
    std::vector<audio::AudioDeviceId> present_ids) noexcept
{
    // 任意线程可调用（Kotlin lifecycle executor / 平台回调线程 / GUI 枚举
    // 线程）：这里只记录快照 + 合并窗口 deadline 并唤醒控制线程，不做设备
    // 事务（决策在控制线程 poll_control 到期执行，网络 ioc 不再承载
    // 设备切换）。首份通知钉死 1s deadline，窗口内后续通知只覆盖快照、
    // 不重置 deadline（蓝牙连接风暴合并，到期只决策一次）。
    // 经 callback_gate_ 保活（析构 detach 后残留通知是 no-op，不触碰已销毁
    // runtime）；gate->invoke 内部兜住异常。派发失败时丢弃该份快照——设备
    // 快照是幂等的，后续事件或 FollowSystem 轮询会重新覆盖。
    callback_gate_->invoke(
        [ids = std::move(present_ids)](ClientRuntime& owner) mutable noexcept {
            owner.device_events_.record(std::move(ids));
            owner.wake_control();
        });
}

void ClientRuntime::service_devices_changed(
    std::vector<audio::AudioDeviceId> present_ids) noexcept
{
    std::lock_guard lock(lifecycle_mutex_);
    // 非运行期不决策（快照已被 take_due 消费；下一份事件重新进入窗口）。
    if (state_.load(std::memory_order_acquire) != RuntimeState::Running) {
        return;
    }
    if (!playback_) {
        return;
    }
    // 路由决策全部在 PlaybackManager（跟随 / eager 回退 / 自动切回）。
    // 触发了事务则吸收可能待处理的设备错误标志：notify 驱动的 eager
    // restart 与错误驱动恢复处理的是同一次设备消失，避免双重 restart。
    if (playback_->on_devices_changed(present_ids)) {
        playback_device_error_pending_.store(false, std::memory_order_release);
        // 事务完成且仍在运行 = 设备错误已被此次切换处理完毕：清零锁存
        // （epoch 递增通知轮询方）。否则"设备已断开"会作为残值永久挂在
        // 错误通道——错误驱动路径由 service_playback_recovery 成功后清零，
        // notify 驱动路径此前无人清零。时序安全：旧流临终错误在事务
        // stop() 阶段 latch（join 保证先于事务返回），此处必在其后。
        // 链耗尽 → Fatal（非 Running）：保留错误供停止原因查询。
        if (playback_->state() == audio::PlaybackState::Running) {
            clear_audio_error();
        }
    }
}

std::expected<audio::SwitchResult, audio::AudioError>
ClientRuntime::set_playback_device(std::optional<audio::AudioDeviceId> target) noexcept
{
    std::lock_guard lock(lifecycle_mutex_);
    if (state_.load(std::memory_order_acquire) != RuntimeState::Running) {
        return std::unexpected(audio::AudioError::NotRunning);
    }
    if (!playback_) {
        return std::unexpected(audio::AudioError::NotRunning);
    }
    if (config_.playback.require_endpoint_format_match) {
        if (device_mgr_ == nullptr) {
            return std::unexpected(audio::AudioError::FormatUnsupported);
        }
        try {
            const auto target_format = device_mgr_->default_format(
                audio::AudioDeviceDirection::OUTPUT, target);
            if (!target_format) {
                log_error_fmt("event=client.route_rejected reason=endpoint_format_query error={}",
                    audio::audio_error_name(target_format.error()));
                return std::unexpected(target_format.error());
            }
            if (*target_format != playback_endpoint_format_) {
                log_error_fmt("event=client.route_rejected reason=format_mismatch target_channels={} target_sample_rate_hz={} target_encoding={} configured_channels={} configured_sample_rate_hz={} configured_encoding={}",
                    target_format->channels, target_format->sample_rate,
                    static_cast<int>(target_format->encoding), playback_endpoint_format_.channels,
                    playback_endpoint_format_.sample_rate,
                    static_cast<int>(playback_endpoint_format_.encoding));
                return std::unexpected(audio::AudioError::FormatUnsupported);
            }
        } catch (...) {
            log_error("event=client.route_rejected reason=endpoint_format_query_threw");
            return std::unexpected(audio::AudioError::BackendFailed);
        }
    }
    log_info_fmt("event=client.set_playback_device device_target=\"{}\" route_mode={} active_device=\"{}\" lead_slots={} target_slots={}",
        aqua::log_quote(target ? target->value() : std::string("follow_system")),
        audio::route_intent_owner_label(playback_->intent_owner()),
        aqua::log_quote(playback_->active_device() ? playback_->active_device()->value() : std::string("unknown")),
        playout_controller_ != nullptr ? playout_controller_->lead_slots() : 0u,
        playout_controller_ != nullptr ? playout_controller_->target_slots() : 0u);
    const auto result = playback_->set_playback_device(std::move(target));
    if (!result.has_value()) {
        log_warn_fmt("event=client.set_playback_device_failed err={}",
            audio::audio_error_name(result.error()));
    } else if (result->outcome == audio::SwitchOutcome::Switched
        || result->outcome == audio::SwitchOutcome::None) {
        log_info_fmt("event=client.set_playback_device_done outcome={} duration_ms={}",
            audio::switch_outcome_name(result->outcome), result->duration_ms);
    } else {
        // RolledBack / FellBackToSystem / RetryPending / Fatal：事务没有一次成功，
        // 用 warn 暴露降级并带上原因，便于现场区分"切成了"与"回滚/重试"。
        log_warn_fmt("event=client.set_playback_device_done outcome={} duration_ms={} err={}",
            audio::switch_outcome_name(result->outcome), result->duration_ms,
            audio::audio_error_name(result->last_error));
    }
    if (result.has_value()
        && result->outcome != audio::SwitchOutcome::RetryPending) {
        // 切换成功：吸收切换事务期间（以及旧流 stop() 阶段）投递的设备错误
        // 标志——否则下一次 service_playback_recovery 会把它当成"设备出了事"，
        // 在**刚切好的新流**上再做一次多余 restart（stop+start），轻则多一段
        // 静音、重则耗尽重试预算直达 Fatal 把整条连接停掉。与自动跟随路径
        // （service_default_device_follow）的吸收语义对称。
        // RetryPending（回滚重试挂起，tick 驱动）不算落定：不清错误也不吸收
        // 标志——终态 RolledBack 时由 tick 路径吸收，Fatal 时保留错误供停止
        // 原因查询。
        playback_device_error_pending_.store(false, std::memory_order_release);
        // 用户显式切换成功（含回滚/兜底）：此前的设备错误已被手动恢复覆盖。
        clear_audio_error();
    }
    return result;
}

void ClientRuntime::on_network_liveness_failure(std::uint32_t consecutive_misses) noexcept
{
    // 存活分层、双致命：UDP liveness 在 association 未建立时致命（连不上 server 的
    // UDP 端口，重试无意义）；建立后稳态连续 HEARTBEAT_ACK_MISS_THRESHOLD 个周期
    // 无 ACK 同样致命（server 对每个 heartbeat 都回 ACK，无 ACK 即路径死亡）。
    // 任一死亡都置 Degraded，supervision 观察到后 stop + 退出，不重试。
    const bool associated = udp_.learned_peer_endpoint().has_value();
    auto state = state_.load(std::memory_order_acquire);
    for (;;) {
        if (state == RuntimeState::Starting || state == RuntimeState::Running) {
            if (state_.compare_exchange_weak(state, RuntimeState::Degraded,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                if (associated) {
                    log_warn_fmt("event=client.degraded reason=udp_path_dead misses={} association=established",
                        consecutive_misses);
                } else {
                    log_warn_fmt("event=client.degraded reason=heartbeat_ack_missing misses={} association=not_established",
                        consecutive_misses);
                }
                return;
            }
            continue;
        }
        return;
    }
}

void ClientRuntime::on_control_plane_dead(net::ControlClient::KeepaliveStatus status) noexcept
{
    // 控制面死亡即 Degraded（supervision 观察到后 stop + 退出），不重试：
    // TCP 断了 ping 救不回来，会话没了重 ping 也没用。幂等 latch。
    control_plane_dead_.store(true, std::memory_order_release);
    terminal_reason_.store(
        status == net::ControlClient::KeepaliveStatus::SessionGone
            ? TerminalReason::ControlSessionGone
            : TerminalReason::ControlTransportDead,
        std::memory_order_release);
    auto state = state_.load(std::memory_order_acquire);
    for (;;) {
        if (state == RuntimeState::Starting || state == RuntimeState::Running) {
            if (state_.compare_exchange_weak(state, RuntimeState::Degraded,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                log_warn_fmt("event=client.degraded reason=control_plane_dead cause={}",
                    status == net::ControlClient::KeepaliveStatus::SessionGone
                        ? "session_gone"
                        : "transport_dead");
                return;
            }
            continue;
        }
        return;
    }
}

} // namespace aqua::runtime
