#ifndef AQUA_UTIL_STEADY_TIME_H
#define AQUA_UTIL_STEADY_TIME_H

// 单调时钟唯一实现；只用于测量间隔，不参与控制律。
// 取 ns 必须显式 duration_cast：MSVC 的 steady_clock period 是 100ns，裸 .count()
// 与 ns 混用会差 100×。调用方按需转成自己的结果类型（日志节流的原子是 int64，
// 播放/协商时间戳是 uint64）。

#include <chrono>
#include <cstdint>
#include <limits>

namespace aqua::util {

[[nodiscard]] inline std::uint64_t saturating_add_u64(std::uint64_t value,
    std::uint64_t delta) noexcept
{
    return std::numeric_limits<std::uint64_t>::max() - value < delta
        ? std::numeric_limits<std::uint64_t>::max()
        : value + delta;
}

[[nodiscard]] inline std::uint64_t saturating_mul_u64(std::uint64_t value,
    std::uint64_t factor) noexcept
{
    return factor != 0 && value > std::numeric_limits<std::uint64_t>::max() / factor
        ? std::numeric_limits<std::uint64_t>::max()
        : value * factor;
}

[[nodiscard]] inline std::uint64_t steady_now_ns() noexcept
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

} // namespace aqua::util

#endif // AQUA_UTIL_STEADY_TIME_H
