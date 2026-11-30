#include "aqua/audio/playback/playout/playout_controller.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace aqua::audio {

PlayoutController::LeadStats PlayoutController::take_lead_stats() noexcept
{
    LeadStats stats;
    stats.samples = lead_samples_.exchange(0, std::memory_order_relaxed);
    stats.over_double_target = lead_over_double_target_.exchange(0, std::memory_order_relaxed);
    std::array<std::uint32_t, kLeadBuckets> histogram { };
    for (std::size_t i = 0; i < kLeadBuckets; ++i) {
        histogram[i] = lead_hist_[i].exchange(0, std::memory_order_relaxed);
    }
    if (stats.samples == 0) {
        return stats;
    }
    const auto percentile = [&](double q) {
        const auto scaled = std::ceil(static_cast<double>(stats.samples) * q);
        const auto target = static_cast<std::uint64_t>(scaled < 1.0 ? 1.0 : scaled);
        std::uint64_t cumulative = 0;
        for (std::size_t i = 0; i < kLeadBuckets; ++i) {
            cumulative += histogram[i];
            if (cumulative >= target) {
                return static_cast<double>(i);
            }
        }
        return static_cast<double>(kLeadBuckets - 1);
    };
    // 桶宽 1 ms，桶号即毫秒；溢出并入末桶（256 ms 封顶）。
    // p50_slots / p99_slots 是派生显示值（ms / packet_ms），既有读者无需改动。
    stats.p50_ms = percentile(0.50);
    stats.p99_ms = percentile(0.99);
    const auto pm = packet_ms();
    stats.p50_slots = pm > 0.0 ? stats.p50_ms / pm : 0.0;
    stats.p99_slots = pm > 0.0 ? stats.p99_ms / pm : 0.0;
    return stats;
}

} // namespace aqua::audio
