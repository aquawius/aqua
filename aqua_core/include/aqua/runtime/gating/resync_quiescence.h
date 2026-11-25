#ifndef AQUA_RUNTIME_GATING_RESYNC_QUIESCENCE_H
#define AQUA_RUNTIME_GATING_RESYNC_QUIESCENCE_H

// doc/architecture.md §8.4「门与静止」之一：resync 静止协议的控制线程状态机。
// 从 client_runtime.h 抽出，配 PushGate 使用；范式同 DeviceEventMergeWindow。

#include "aqua/config/runtime_config.h"
#include "aqua/runtime/gating/push_gate.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

namespace aqua::runtime {

// Resync 静止协议的控制线程状态机（tick pacing
// 范式同 PlaybackManager::drive_pending_rollback / DeviceEventMergeWindow）：
// poll_control 每 tick advance()，不 sleep、不阻塞 ioc、不等 condvar。
//   Idle ──begin()──> WaitDrain ──gate Quiesced──> Execute（调用方执行事务）
//                        │                            │ finish()
//                        └──deadline 到期──> Timeout ─┴──> Idle（gate 还原 Running）
// 超时/取消一律还原 gate=Running（不半活：WaitDrain 期间 playback 从未 stop，
// push 恢复流动；resync_pending 保留，下一 tick 重试）。now 缺省取真实
// steady_clock，测试注入假时钟确定性覆盖超时分支。
class ResyncQuiescence {
public:
    // 静止确认超时。取值理由：须 > 单 push handler 最坏执行时间（组装 +
    // Opus 解码 + store push，正常几十 µs，病态抢占下也 ≪100ms）+ strand
    // 积压排空（274 包/s 下 socket 缓冲积压也在百 ms 量级）；2s 覆盖两个
    // 数量级余量，且与既有事务尺度（回滚 2s pacing）一致。
    // 必须 > GUI 的 500ms control tick（GUI control==ioc：drain 任务排在
    // 两次 tick 之间执行，超时窗口内必然有机会运行）。
    static constexpr auto kQuiesceTimeout = config::RESYNC_QUIESCE_TIMEOUT;

    // advance() 的返回：调用方（service_playback_resync）据此分派。
    enum class Step : std::uint8_t {
        Idle, // 无进行中事务（调用方检测 resync_pending 决定是否 begin）
        WaitDrain, // 已置 Quiescing，等 recv strand drain 确认（本 tick 无事）
        Execute, // gate 已 Quiesced：执行 stop→reset→estimator reset→restart→finish
        Timeout, // 超时：gate 已还原 Running，事务放弃（pending 保留下 tick 重试）
    };

    explicit ResyncQuiescence(std::shared_ptr<PushGate> gate) noexcept
        : gate_(std::move(gate))
    {
    }

    // 控制线程：开启一轮静止（仅在 Idle 且锁内确认 resync_pending 后调用）。
    // 置 Quiescing 后调用方须向 recv strand 投递 drain 确认（try_mark_quiesced）。
    void begin(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) noexcept
    {
        std::lock_guard lock(mutex_);
        phase_ = Phase::WaitDrain;
        deadline_ = now + kQuiesceTimeout;
        gate_->state.store(PushGate::State::Quiescing, std::memory_order_release);
    }

    // 控制线程每 tick：推进状态机。Execute 不改 phase——事务完成（或锁内
    // 双检失败）后由调用方 finish() 收尾；Timeout 内部已还原 gate 并回 Idle。
    [[nodiscard]] Step advance(
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now()) noexcept
    {
        std::lock_guard lock(mutex_);
        if (phase_ == Phase::Idle) {
            return Step::Idle;
        }
        if (gate_->state.load(std::memory_order_acquire) == PushGate::State::Quiesced) {
            return Step::Execute;
        }
        if (now >= deadline_) {
            gate_->state.store(PushGate::State::Running, std::memory_order_release);
            phase_ = Phase::Idle;
            return Step::Timeout;
        }
        return Step::WaitDrain;
    }

    // 控制线程：事务完成 / 双检失败 / stop 取消 → 还原 Running、回 Idle。
    // 幂等；迟到的 drain 确认因 CAS 失败而 no-op（见 PushGate::try_mark_quiesced）。
    // stop 线程可并发调用（stop_locked 内）：phase/deadline 由 mutex_ 守护
    // （范式同 DeviceEventMergeWindow；临界区只有标量读写，不做事务）。
    // 锁序：lifecycle_mutex_ → mutex_（begin/finish 都在 lifecycle 内或
    // advance 单独取）；反向不存在，drain 任务只碰 gate 原子不取本锁。
    void finish() noexcept
    {
        std::lock_guard lock(mutex_);
        gate_->state.store(PushGate::State::Running, std::memory_order_release);
        phase_ = Phase::Idle;
    }

private:
    enum class Phase : std::uint8_t { Idle,
        WaitDrain };

    std::shared_ptr<PushGate> gate_;
    std::mutex mutex_;
    Phase phase_ = Phase::Idle;
    std::chrono::steady_clock::time_point deadline_ { };
};

} // namespace aqua::runtime

#endif // AQUA_RUNTIME_GATING_RESYNC_QUIESCENCE_H
