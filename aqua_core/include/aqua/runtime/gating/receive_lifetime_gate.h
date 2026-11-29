#ifndef AQUA_RUNTIME_GATING_RECEIVE_LIFETIME_GATE_H
#define AQUA_RUNTIME_GATING_RECEIVE_LIFETIME_GATE_H

// ClientRuntime 收包生命门：与 resync 的 PushGate 正交，只前进一次。
// stop_locked 成功进入 Stopping 后立即禁止新 tap 并排空已过门 tap；frame/
// arrival/marker 三个回调入口在访问任何播放/观测依赖前登记 RAII lease。
// resync、设备切换和超时恢复均不修改本门。

#include "aqua/util/receive_tap_gate.h"

namespace aqua::runtime {

// 一次性关闭并排空已过门的 tap。控制线程调 stop() 等待；frame/arrival/
// marker 三个入口必须用 try_acquire() 的 RAII Lease 包住完整 tap，离开时
// 自动释放。回调内不等待、不加锁；stop 返回后 estimator/tracker/store 静止。
struct ReceiveLifetimeGate {
    [[nodiscard]] util::ReceiveTapGate::Lease try_acquire() noexcept
    {
        return gate_.try_acquire();
    }

    [[nodiscard]] bool allows_receive() const noexcept
    {
        return gate_.allows_receive();
    }

    void stop() noexcept { gate_.stop_and_wait(); }

private:
    util::ReceiveTapGate gate_;
};

} // namespace aqua::runtime

#endif // AQUA_RUNTIME_GATING_RECEIVE_LIFETIME_GATE_H
