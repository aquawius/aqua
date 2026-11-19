#ifndef AQUA_DIAGNOSTICS_ARRIVAL_MEASURE_H
#define AQUA_DIAGNOSTICS_ARRIVAL_MEASURE_H

// WP-1.5a（#27）到达时间戳早戳测量的时延分布观测器（宏 AQUA_ARRIVAL_EARLY_MEASURE
// 门控的诊断辅助；设计稿 design/p2_wp15_arrival_timestamp_design.md §3）。
//
// 复用 CodecTiming 的范式：note() 只做原子加法与一次分桶写入（strand/收包路径
// 调用，无锁、无分配、无日志）；take() 由诊断线程调用，读出并清零（窗口统计）。
// 两个消费者：
//   - transport 侧 queue_only = strand_start_ns − early_ns（纯 strand 排队）；
//   - client 侧 arrival_noise = current_arrival_ns − 末片 early_ns（strand 排队
//     + transport 统计 + 帧组装，早戳可消除的全量自伤）。
// 只进诊断，不进控制。
//
// 桶宽 4µs，512 格 → 0..2044µs，最后一格是"≥2048µs"。门控阈值 0.5ms 落在
// 桶 125，分辨率足够；拥塞长尾（几十 ms）由 max_us 精确捕获，p99 落溢出格时
// 报最后一格中值（≥2044µs，足以判"≥0.5ms → 修代码"）。

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace aqua::diagnostics {

struct ArrivalMeasureStats {
    double mean_us = 0.0;
    double p50_us = 0.0;
    double p99_us = 0.0;
    double max_us = 0.0;
    std::uint64_t count = 0;
};

class ArrivalMeasure {
public:
    static constexpr std::size_t kBuckets = 512;
    static constexpr std::uint64_t kBucketNs = 4000;

    // 收包路径（strand）调用。duration_ns = 本次差值（纳秒）。
    void note(std::uint64_t duration_ns) noexcept
    {
        sum_ns_.fetch_add(duration_ns, std::memory_order_relaxed);
        count_.fetch_add(1, std::memory_order_relaxed);
        std::uint64_t previous = max_ns_.load(std::memory_order_relaxed);
        while (duration_ns > previous
            && !max_ns_.compare_exchange_weak(previous, duration_ns,
                std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
        const auto bucket = static_cast<std::size_t>(duration_ns / kBucketNs);
        hist_[bucket < kBuckets ? bucket : kBuckets - 1].fetch_add(
            1, std::memory_order_relaxed);
    }

    // 诊断线程调用：读出并清零（窗口统计）。
    [[nodiscard]] ArrivalMeasureStats take() const noexcept
    {
        ArrivalMeasureStats stats;
        const auto count = count_.exchange(0, std::memory_order_relaxed);
        const auto sum = sum_ns_.exchange(0, std::memory_order_relaxed);
        stats.max_us = static_cast<double>(max_ns_.exchange(0, std::memory_order_relaxed)) / 1000.0;
        if (count == 0) {
            for (auto& bucket : hist_) {
                bucket.store(0, std::memory_order_relaxed);
            }
            return stats;
        }
        stats.count = count;
        stats.mean_us = static_cast<double>(sum) / static_cast<double>(count) / 1000.0;
        stats.p50_us = percentile_locked(count, 0.50);
        stats.p99_us = percentile_locked(count, 0.99);
        for (auto& bucket : hist_) {
            bucket.store(0, std::memory_order_relaxed);
        }
        return stats;
    }

private:
    [[nodiscard]] double percentile_locked(std::uint64_t count, double q) const noexcept
    {
        // ceil 而不是截断：count=1 时 count*0.5 截断成 0，会让唯一的样本报成 0
        //（与 CodecTiming 同口径）。
        const auto scaled = std::ceil(static_cast<double>(count) * q);
        const auto target = static_cast<std::uint64_t>(scaled < 1.0 ? 1.0 : scaled);
        std::uint64_t cumulative = 0;
        for (std::size_t i = 0; i < kBuckets; ++i) {
            cumulative += hist_[i].load(std::memory_order_relaxed);
            if (cumulative >= target) {
                // 桶中值（µs）：i * 4 + 2
                return static_cast<double>(i) * 4.0 + 2.0;
            }
        }
        return static_cast<double>(kBuckets - 1) * 4.0 + 2.0;
    }

    mutable std::atomic<std::uint64_t> sum_ns_ { 0 };
    mutable std::atomic<std::uint64_t> count_ { 0 };
    mutable std::atomic<std::uint64_t> max_ns_ { 0 };
    mutable std::array<std::atomic<std::uint32_t>, kBuckets> hist_ { };
};

} // namespace aqua::diagnostics

#endif // AQUA_DIAGNOSTICS_ARRIVAL_MEASURE_H