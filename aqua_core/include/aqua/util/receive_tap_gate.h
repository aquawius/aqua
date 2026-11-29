#ifndef AQUA_UTIL_RECEIVE_TAP_GATE_H
#define AQUA_UTIL_RECEIVE_TAP_GATE_H

#include <atomic>
#include <cstdint>
#include <utility>

namespace aqua::util {

// 可排空的收包生命门。高位置 Stopped，低位是已通过 gate 的活跃 tap 数。
// acquire 用 CAS 同时检查/登记，避免“检查 Running 后、计数前被 stop 插入”
// 的竞态；回调只做有界原子操作，绝不等待。stop_and_wait 由控制线程调用，
// 先禁止新 tap，再等待已登记 tap 全部离开（禁止在接收回调内调用 stop）。
class ReceiveTapGate {
public:
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
        "receive tap accounting must remain lock-free on supported targets");

    class Lease {
    public:
        Lease(ReceiveTapGate* gate, bool acquired) noexcept
            : gate_(gate)
            , acquired_(acquired)
        {
        }

        ~Lease() { release(); }
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        Lease(Lease&& other) noexcept
            : gate_(std::exchange(other.gate_, nullptr))
            , acquired_(std::exchange(other.acquired_, false))
        {
        }
        Lease& operator=(Lease&&) = delete;

        explicit operator bool() const noexcept { return acquired_; }

        void release() noexcept
        {
            if (gate_ != nullptr && acquired_) {
                gate_->release();
            }
            gate_ = nullptr;
            acquired_ = false;
        }

    private:
        ReceiveTapGate* gate_;
        bool acquired_;
    };

    [[nodiscard]] Lease try_acquire() noexcept
    {
        auto current = state_.load(std::memory_order_acquire);
        for (;;) {
            if ((current & kStopped) != 0 || (current & kCountMask) == kCountMask) {
                return Lease(this, false);
            }
            if (state_.compare_exchange_weak(current, current + 1,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                return Lease(this, true);
            }
        }
    }

    [[nodiscard]] bool allows_receive() const noexcept
    {
        return (state_.load(std::memory_order_acquire) & kStopped) == 0;
    }

    void stop_and_wait() noexcept
    {
        state_.fetch_or(kStopped, std::memory_order_acq_rel);
        auto current = state_.load(std::memory_order_acquire);
        while ((current & kCountMask) != 0) {
            state_.wait(current, std::memory_order_acquire);
            current = state_.load(std::memory_order_acquire);
        }
    }

private:
    static constexpr std::uint64_t kStopped = std::uint64_t { 1 } << 63;
    static constexpr std::uint64_t kCountMask = ~kStopped;

    void release() noexcept
    {
        const auto previous = state_.fetch_sub(1, std::memory_order_acq_rel);
        // 最后一个 tap 离开时唤醒所有 stop 等待者；并发 stop 均幂等。
        if ((previous & kCountMask) == 1) {
            state_.notify_all();
        }
    }

    std::atomic<std::uint64_t> state_ { 0 };
};

} // namespace aqua::util

#endif // AQUA_UTIL_RECEIVE_TAP_GATE_H
