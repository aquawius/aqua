#ifndef AQUA_RUNTIME_GATING_PUSH_GATE_H
#define AQUA_RUNTIME_GATING_PUSH_GATE_H

// doc/architecture.md §8.4「门与静止」之一：resync 编排的 push 静止门（纯原子）。
// 从 client_runtime.h 抽出，与 ResyncQuiescence / DeviceEventMergeWindow 同族。

#include <atomic>
#include <cstdint>

namespace aqua::runtime {

// PushGate：resync 编排的 push 静止门。
// recv strand 上的三个 tap（帧 push / arrival 观测 / marker 观测）每次入口
// 做一次 acquire load：Running 照常，Quiescing/Quiesced 整体跳过（瞬态包
// 丢弃（resync 瞬态）；不缓冲——resync 后旧窗口作废，缓冲无意义）。
// 控制线程编排写状态；shared_ptr 持有让 strand 残留任务/drain 确认不野
// （与 estimator_ 的 shared_ptr 保活同模型）。门是纯原子，无锁——RT pull
// 路径不读它，push 热路径只多一次原子 load。
// **resync 专用**：设备切换 restart 不触碰本门（doc/devices_and_switching.md §7
// 的 PushGate/Resync 行；timeline continuous 见同文档 §5.1 第 4 条）。
struct PushGate {
    enum class State : std::uint8_t { Running = 0,
        Quiescing,
        Quiesced };

    // push/观测 tap 的热路径判据：仅 Running 放行。
    [[nodiscard]] bool allows_push() const noexcept
    {
        return state.load(std::memory_order_acquire) == State::Running;
    }

    // recv strand drain 确认任务：Quiescing→Quiesced（CAS）。迟到任务
    // （超时/stop 已把 gate 还原 Running，或已是 Quiesced）CAS 失败 → no-op，
    // 不会误 gate 新一轮的 Running。成功 = 此刻无任何 push handler 在跑
    // （strand FIFO：先于 drain 入队的 handler 全部执行完；后入队的 handler
    // 读到非 Running 会跳过），控制线程可安全 reset store/estimator。
    bool try_mark_quiesced() noexcept
    {
        auto expected = State::Quiescing;
        return state.compare_exchange_strong(expected, State::Quiesced,
            std::memory_order_acq_rel, std::memory_order_acquire);
    }

    std::atomic<State> state { State::Running };
};

} // namespace aqua::runtime

#endif // AQUA_RUNTIME_GATING_PUSH_GATE_H
