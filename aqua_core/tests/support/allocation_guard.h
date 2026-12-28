#pragma once

// 实时音频路径分配守卫（仅测试使用）：替换全局 operator new/delete，
// 只在线程局部开关打开时计数，不影响其他测试线程/用例。

#include <cstddef>

namespace aqua::test {

void begin_allocation_capture() noexcept;
std::size_t end_allocation_capture() noexcept;
[[nodiscard]] std::size_t current_allocation_count() noexcept;

class ScopedAllocationCounter {
public:
    ScopedAllocationCounter() noexcept { begin_allocation_capture(); }
    ~ScopedAllocationCounter() noexcept
    {
        if (active_) {
            active_ = false;
            count_ = end_allocation_capture();
        }
    }

    ScopedAllocationCounter(const ScopedAllocationCounter&) = delete;
    ScopedAllocationCounter& operator=(const ScopedAllocationCounter&) = delete;

    [[nodiscard]] std::size_t allocations() const noexcept
    {
        return active_ ? current_allocation_count() : count_;
    }

    // 提前结束捕获并返回最终计数（作用域结束时的析构不会重复结算）。
    [[nodiscard]] std::size_t stop() noexcept
    {
        if (active_) {
            active_ = false;
            count_ = end_allocation_capture();
        }
        return count_;
    }

private:
    bool active_ = true;
    std::size_t count_ = 0;
};

} // namespace aqua::test
