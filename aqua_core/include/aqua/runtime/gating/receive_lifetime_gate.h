#ifndef AQUA_RUNTIME_GATING_RECEIVE_LIFETIME_GATE_H
#define AQUA_RUNTIME_GATING_RECEIVE_LIFETIME_GATE_H

// ClientRuntime 收包生命门：与 resync 的 PushGate 正交，只前进一次。
// stop_locked 成功进入 Stopping 后立即置 Stopped；frame/arrival/marker
// 三个回调入口在访问任何播放/观测依赖前检查。resync、设备切换和超时恢复均不修改本门。

#include <atomic>
#include <cstdint>

namespace aqua::runtime {

struct ReceiveLifetimeGate {
    enum class State : std::uint8_t { Running = 0,
        Stopped };

    [[nodiscard]] bool allows_receive() const noexcept
    {
        return state.load(std::memory_order_acquire) == State::Running;
    }

    void stop() noexcept
    {
        state.store(State::Stopped, std::memory_order_release);
    }

    std::atomic<State> state { State::Running };
};

} // namespace aqua::runtime

#endif // AQUA_RUNTIME_GATING_RECEIVE_LIFETIME_GATE_H
