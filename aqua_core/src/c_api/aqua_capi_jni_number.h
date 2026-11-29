#ifndef AQUA_CAPI_JNI_NUMBER_H
#define AQUA_CAPI_JNI_NUMBER_H

#include <cstdint>
#include <limits>
#include <optional>

namespace aqua::capi::detail {

[[nodiscard]] inline constexpr std::optional<std::int64_t> scaled_i64(double value, double scale) noexcept
{
    const double scaled = value * scale;
    constexpr double kInfinity = std::numeric_limits<double>::infinity();
    constexpr double kLimit = 0x1p63;
    if (!(value > -kInfinity && value < kInfinity)
        || !(scaled > -kInfinity && scaled < kInfinity)
        || scaled < -kLimit || scaled >= kLimit) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(scaled);
}

} // namespace aqua::capi::detail

#endif // AQUA_CAPI_JNI_NUMBER_H
