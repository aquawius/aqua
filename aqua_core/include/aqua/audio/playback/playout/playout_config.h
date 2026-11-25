#ifndef AQUA_AUDIO_PLAYBACK_PLAYOUT_CONFIG_H
#define AQUA_AUDIO_PLAYBACK_PLAYOUT_CONFIG_H

// playout 模块的类型/工具定义。默认值/调优常量在 aqua/config/playout_config.h。
// 本文件不再定义任何默认值。

#include "aqua/config/playout_config.h"

#include <cmath>
#include <cstdint>

namespace aqua::audio {

// stall 门的来源（纯诊断：event=playout.stall 的 threshold_source 列）。
enum class EstimatorStallGateSource : std::uint8_t {
    Auto = 0, // auto = max(5 × packet_ms, 15ms)
    Exact = 1, // 显式毫秒 >0（不套 15ms 下限）
    Disabled = 2, // 显式 0 或旧包周期 0
    LegacyPackets = 3, // C ABI/GUI 旧包周期字段（>0 且非默认 5.0）
};

inline constexpr const char* estimator_stall_gate_source_name(
    EstimatorStallGateSource source) noexcept
{
    switch (source) {
    case EstimatorStallGateSource::Auto: return "auto";
    case EstimatorStallGateSource::Exact: return "exact";
    case EstimatorStallGateSource::Disabled: return "disabled";
    case EstimatorStallGateSource::LegacyPackets: return "legacy_packets";
    }
    return "auto";
}

// 毫秒 → 槽（四舍五入，至少 1）。采样率未知时返回 0，调用方退回到槽口径。
//
// 取整方向：四舍五入让 110ms 在常见 ptime 上回到整数槽（110/2=55、110/5=22），
// 向上取整会平白多一槽。用于**容量**这类"值本身是目标"的换算。
//
// 非有限值（NaN/±Inf）一律返回 0：NaN 在 `ms <= 0` 比较下为假，若不显式拦截会
// 落到 `static_cast<uint32_t>(NaN + 0.5)`（未定义、实测为 0 → 再被钳成 1 槽）；
// +Inf 则会被钳成 0xFFFFFFFF 槽。两者都是"静默的槽值"，必须在换算入口拒绝。
[[nodiscard]] constexpr std::uint32_t slots_for_ms(
    double ms, std::uint32_t frame_count, std::uint32_t sample_rate) noexcept
{
    if (!std::isfinite(ms) || ms <= 0.0 || frame_count == 0 || sample_rate == 0) {
        return 0;
    }
    const double slot_ms = 1000.0 * static_cast<double>(frame_count) / static_cast<double>(sample_rate);
    if (slot_ms <= 0.0) {
        return 0;
    }
    const double slots = ms / slot_ms;
    if (slots >= 0xFFFFFFFFu) {
        return 0xFFFFFFFFu;
    }
    // 四舍五入：默认毫秒值是按"30 槽 / 3 槽"反推的，向上取整会变成 31/4。
    const auto rounded = static_cast<std::uint32_t>(slots + 0.5);
    return rounded != 0 ? rounded : 1u;
}

// 毫秒 → 槽（向上取整，至少 1）。用于**下界**语义（如起步 target "不低于 N ms"）：
// 四舍五入可能落到请求值以下（11ms @5ms 槽 → 2 槽 = 10ms），向上取整才守得住
// "至少 N ms"。采样率未知时与 slots_for_ms 一样返回 0；非有限值的处理同
// slots_for_ms（NaN/±Inf → 0，绝不落成静默槽值）。
[[nodiscard]] constexpr std::uint32_t slots_for_ms_ceil(
    double ms, std::uint32_t frame_count, std::uint32_t sample_rate) noexcept
{
    if (!std::isfinite(ms) || ms <= 0.0 || frame_count == 0 || sample_rate == 0) {
        return 0;
    }
    const double slot_ms = 1000.0 * static_cast<double>(frame_count) / static_cast<double>(sample_rate);
    if (slot_ms <= 0.0) {
        return 0;
    }
    const double slots = ms / slot_ms;
    if (slots >= 0xFFFFFFFFu) {
        return 0xFFFFFFFFu;
    }
    auto whole = static_cast<std::uint32_t>(slots);
    if (static_cast<double>(whole) < slots) {
        ++whole; // 有小数就进一；不做 +0.5 的四舍五入
    }
    return whole != 0 ? whole : 1u;
}

} // namespace aqua::audio

#endif // AQUA_AUDIO_PLAYBACK_PLAYOUT_CONFIG_H
