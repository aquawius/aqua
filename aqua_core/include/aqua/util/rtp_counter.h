#ifndef AQUA_UTIL_RTP_COUNTER_H
#define AQUA_UTIL_RTP_COUNTER_H

#include <cstdint>
#include <optional>

namespace aqua::util {

[[nodiscard]] inline std::uint64_t extend_rtp_timestamp(
    std::optional<std::uint64_t> last_ext, std::uint32_t raw) noexcept
{
    constexpr std::uint64_t kPeriod = 0x1'0000'0000ull;
    constexpr std::uint32_t kHalf = 0x8000'0000u;
    if (!last_ext.has_value()) {
        return raw;
    }
    const std::uint64_t base = (*last_ext & ~(kPeriod - 1)) | raw;
    const auto last_raw = static_cast<std::uint32_t>(*last_ext & (kPeriod - 1));
    if (raw < last_raw && static_cast<std::uint32_t>(last_raw - raw) > kHalf) {
        return base + kPeriod;
    }
    if (raw > last_raw && static_cast<std::uint32_t>(raw - last_raw) > kHalf
        && base >= kPeriod) {
        return base - kPeriod;
    }
    return base;
}

} // namespace aqua::util

#endif // AQUA_UTIL_RTP_COUNTER_H
