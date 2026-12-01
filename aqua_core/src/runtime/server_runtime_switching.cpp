#include "aqua/runtime/server_runtime.h"

#include "aqua/logger/logger.h"

#include <chrono>
#include <cstdint>
#include <mutex>

namespace aqua::runtime {

void ServerRuntime::latch_audio_error(audio::AudioError error) noexcept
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

void ServerRuntime::clear_audio_error() noexcept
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

void ServerRuntime::on_capture_event(const audio::AudioStreamEvent& event) noexcept
{
    if (event.empty()) {
        return;
    }
    const auto error = event.error;
    latch_audio_error(error);

    // 切换事务进行中（Switching）：该错误是事务 stop() 阶段投递的旧流滞留
    // 错误（stop 会 SetEvent(error_event) 并 join event 线程，旧流的临终
    // DeviceDisconnected 与 join 竞态，可能恰在事务窗口内回放）。路由由事务
    // 自身的候选链负责，不再置待处理标志——否则一次 tick/错误驱动的切换
    // 会在下一 control tick 叠加一次多余的 restart_on_error（二次 restart
    // 状态机缺陷，对称 client 侧 on_playback_event 的 Switching gate，
    // 见 doc/devices_and_switching.md §5.1）。新流事务窗口内的真实错误
    // 由 silent_death 兜底（Running && !is_running -> 下一 tick 恢复）。
    // 判空与读状态必须在 lifecycle_mutex_ 内：capture_manager_ 是 start()/stop()
    // 在锁下 make_unique/reset 的 unique_ptr，事件线程锁外读它与重启并发是数据
    // 竞争（与 service_capture_switching 的锁纪律同一理由）。state() 本身是无锁
    // 原子读，锁内调用不引入新的锁序。
    bool switching = false;
    {
        std::lock_guard lock(lifecycle_mutex_);
        switching = capture_manager_ != nullptr
            && capture_manager_->state() == audio::CaptureSwitchState::Switching;
    }
    if (switching) {
        log_debug_fmt("event=server.capture_event_ignored error={} reason=switching pending=skipped",
            audio::audio_error_name(error));
        return;
    }

    // 触发源白名单（doc/devices_and_switching.md §5.3）：仅"设备丢失"类错误
    // 驱动切换——记录待处理标志，restart 由 service_capture_switching
    // （CLI 专用 control 线程）执行；本回调运行在 backend event 线程，
    // stop/join/start 不得在此执行。设备错误不再迁移 Degraded（纯 capture
    // 设备错误不误杀会话）。禁止用 silence/low energy 等音频特征推断设备
    // 失效——"活着但无声"是 loopback 合法稳态。
    //
    // 判据用 event.is_device_loss()（Disconnected / Unavailable / NotFound），
    // 与客户端 on_playback_event 同一集合：两端对"什么算设备丢失"必须一致，
    // 否则同一个后端错误在 server 走 Degraded、在 client 走恢复。
    if (event.is_device_loss()) {
        capture_device_error_pending_.store(true, std::memory_order_release);
        log_warn_fmt("event=server.capture_error error={} recovery=switch_pending",
            audio::audio_error_name(error));
        return;
    }

    // 其余错误（后端内部错误等）：保持既有 Degraded 语义（网络/分发/后端
    // 致命原因，control timer 观察到后 stop）。
    auto state = state_.load(std::memory_order_acquire);
    for (;;) {
        if (state == RuntimeState::Starting || state == RuntimeState::Running) {
            if (state_.compare_exchange_weak(state, RuntimeState::Degraded,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                log_warn_fmt("event=server.degraded err={}", audio::audio_error_name(error));
                return;
            }
            continue;
        }
        return;
    }
}

ServerRuntime::CaptureServiceAction ServerRuntime::service_capture_switching() noexcept
{
    // 快速路径：无待处理错误时仍需 tick（FollowSystem 默认跟随轮询），
    // 但 manager 未创建（未 start）时无事可做。
    //
    // 判空必须在锁内：capture_manager_ 是 start() 在 lifecycle_mutex_ 下
    // make_unique 的 unique_ptr，锁外读它与 start()/stop() 并发是数据竞争
    // （嵌入方可以在 start() 未返回时就轮询控制 tick）。空指针检查本身很便宜，
    // 不值得为它放弃锁纪律。
    std::lock_guard lock(lifecycle_mutex_);
    if (capture_manager_ == nullptr) {
        return CaptureServiceAction::None;
    }

    // 仅会话运行中服务：Stopping/Stopped/Degraded 交给既有终止路径；
    // Starting 由 start() 自身负责首次打开。
    if (state_.load(std::memory_order_acquire) != RuntimeState::Running) {
        capture_silent_death_pending_ = false;
        return CaptureServiceAction::None;
    }

    const auto resample_dropped = resample_short_consumed_.load(std::memory_order_relaxed);
    if (resample_dropped > resample_warned_frames_) {
        const auto now = std::chrono::steady_clock::now();
        if (resample_warned_frames_ == 0
            || now - last_resample_warn_at_ >= std::chrono::seconds { 5 }) {
            log_warn_fmt("event=server.resampler_underrun dropped_frames={} total_dropped_frames={}",
                resample_dropped - resample_warned_frames_, resample_dropped);
            resample_warned_frames_ = resample_dropped;
            last_resample_warn_at_ = now;
        }
    }

    // 时间线状态迁移的日志落点：backend 的 state 回调运行在实时线程，只做原子
    // 写；真正的 log 在这里（控制线程，500ms 一拍）做边沿触发。
    const bool quiescent = capture_quiescent_.load(std::memory_order_acquire);
    if (quiescent != capture_quiescent_logged_) {
        capture_quiescent_logged_ = quiescent;
        if (quiescent) {
            log_info("event=server.capture_quiescent reason=no_real_data");
        } else {
            log_info_fmt("event=server.capture_resumed gap_frames={}",
                capture_last_gap_frames_.load(std::memory_order_acquire));
        }
    }

    const auto switch_state = capture_manager_->state();
    if (switch_state == audio::CaptureSwitchState::Fatal) {
        // Fatal 语义（§5）：链耗尽/预算超限 = server 无法提供所请求的
        // 音频源，会话终止（无 capture 的会话无意义）。
        return CaptureServiceAction::Fatal;
    }

    const bool had_error = capture_device_error_pending_.exchange(false, std::memory_order_acq_rel);
    // 静默死流兜底（对称 client 侧 service_playback_recovery）：管理状态认为
    // Running 但 backend 已停止（如音频线程退出而 event 线程已结束，错误无处
    // 投递）。这种情形下没有错误事件、诊断却显示"运行中"，server 会永久静默，
    // 因此与设备错误同等对待，走同一 restart 事务（同样受重试预算约束）。
    const bool silent_death = !had_error
        && capture_manager_->state() == audio::CaptureSwitchState::Running
        && !capture_manager_->is_running()
        && !capture_manager_->has_pending_error();

    if (silent_death && !capture_silent_death_pending_) {
        // backend 先停消费、错误事件随后经 event thread -> manager -> runtime
        // 投递。首拍若立刻 restart，会在 manager 撤销 generation 后把真实错误
        // 当旧世代丢掉，再用“restart 成功”清掉错误通道。用一拍确定性握手：
        // 先只记录候选，错误到达则走 had_error/Degraded；下一拍仍死且无错误
        // 才允许 silent-death 恢复。
        capture_silent_death_pending_ = true;
        log_info("event=server.capture_recovery_deferred reason=awaiting_error_event");
        return CaptureServiceAction::None;
    }
    capture_silent_death_pending_ = false;

    if (had_error || silent_death) {
        log_info_fmt("event=server.capture_recovery_start trigger={}",
            had_error ? "device_error" : "silent_stream_death");
        const auto result = capture_manager_->restart_on_error();
        const auto after = capture_manager_->state();
        if (after == audio::CaptureSwitchState::Fatal) {
            return CaptureServiceAction::Fatal;
        }
        if (result.has_value() && after == audio::CaptureSwitchState::Running) {
            // 事务成功 = 设备错误已被此次切换处理完毕：清零锁存错误。
            // 时序安全：旧流临终错误在事务 stop() 阶段 latch（join 保证
            // 先于事务返回），清零必在其后（对称 client 侧修复，见
            // doc/devices_and_switching.md §5.1）。
            //
            // 同时吸收待处理标志：exchange(false) 到 manager 进入 Switching
            // 之间还有一个窗口（预算检查/日志/路由推导），旧流若在该窗口再
            // 投递一次 DeviceDisconnected 会把标志重新置位。不吸收的话，下一
            // control tick 会对**已经恢复健康**的流再执行一次完整 restart，
            // 既制造可闻空档，也白烧 10s/3 的重试预算。对称分支见下方 tick
            // 成功路径（capture_device_error_pending_.store(false)）。
            capture_device_error_pending_.store(false, std::memory_order_release);
            clear_audio_error();
            return CaptureServiceAction::Restarted;
        }
        return CaptureServiceAction::None;
    }

    // 无待处理错误：路由轮询（FollowSystem 跟随系统默认设备变化；
    // 决策与查询都在 CaptureManager 内）。tick 内部预算超限也会落 Fatal。
    const bool followed = capture_manager_->tick();
    const auto after_follow = capture_manager_->state();
    if (after_follow == audio::CaptureSwitchState::Fatal) {
        return CaptureServiceAction::Fatal;
    }
    if (followed && after_follow == audio::CaptureSwitchState::Running) {
        // tick 驱动的事务成功 = 同一次设备变化已被处理完毕：吸收事务
        // 前后 latch 的待处理设备错误标志，否则旧流临终错误（在事务
        // stop() 阶段、gate 尚不可见的窗口内置位）会让下一 control tick
        // 对同一事件做第二次 restart（对称 client 侧 service_devices_changed
        // 的吸收逻辑）。时序安全：旧流临终错误在事务 stop() 阶段 latch
        // （join 保证先于事务返回），清零必在其后；新流事务窗口内的真实
        // 错误被吸收的残余风险由 silent_death 兜底。
        capture_device_error_pending_.store(false, std::memory_order_release);
        clear_audio_error();
        return CaptureServiceAction::Restarted;
    }
    return CaptureServiceAction::None;
}

const char* ServerRuntime::last_terminal_error() const noexcept
{
    switch (terminal_reason_.load(std::memory_order_acquire)) {
    case TerminalReason::CaptureEventError:
        return "采集后端异常";
    case TerminalReason::CaptureFatal:
        return "采集设备异常";
    case TerminalReason::None:
        return "";
    }
    return "";
}

ServerRuntime::ControlPoll ServerRuntime::poll_control() noexcept
{
    // 对称 ClientRuntime::poll_control：先做本拍的设备事务，再统一裁决终态。
    // 裁决只给结论，不执行 stop——各前端停自己的 io_context 并退出。
    if (state_.load(std::memory_order_acquire) == RuntimeState::Degraded) {
        // 后端内部错误（非设备丢失）已由 on_capture_event 置 Degraded。
        // 这条是终态，不再跑设备事务（与旧 CLI 的先判后跑一致）。
        terminal_reason_.store(TerminalReason::CaptureEventError, std::memory_order_release);
        return ControlPoll::StopDegraded;
    }
    const auto action = service_capture_switching();
    if (action == CaptureServiceAction::Fatal) {
        terminal_reason_.store(TerminalReason::CaptureFatal, std::memory_order_release);
        return ControlPoll::StopFatal;
    }
    return ControlPoll::Continue;
}

} // namespace aqua::runtime
