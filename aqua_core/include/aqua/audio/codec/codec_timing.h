#ifndef AQUA_AUDIO_CODEC_CODEC_TIMING_H
#define AQUA_AUDIO_CODEC_CODEC_TIMING_H

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace aqua::audio {

// 编解码耗时的分布（微秒）。
//
// 为什么需要它：把解码放在设备 callback 里，还是放到 worker，这是解码架构
// 分叉——判据只能是"解码的最坏耗时 vs callback 预算"。没有这个分布，
// 就只能凭感觉选，而且选了以后无法回归。
//
// 采集方式必须是 RT 安全的：调用方在一次 encode/decode 前后各取一次
// steady_clock，把差值交给 note()。note() 只做加法与一次分桶写入，
// 不分配、不加锁、不做除法以外的开销（分桶用移位）。
struct CodecTimingStats {
    double mean_us = 0.0;
    double p50_us = 0.0;
    double p99_us = 0.0;
    double max_us = 0.0;
    std::uint64_t count = 0;
};

class CodecTiming {
public:
    // 桶宽 4µs，128 格 → 0..508µs，最后一格是"≥508µs"。
    // Opus 48k 的 encode/decode 实测都在几百µs 内；超出的一律落在最后一格。
    static constexpr std::size_t kBuckets = 128;
    static constexpr std::uint64_t kBucketNs = 4000;

    // RT 线程调用。duration_ns = 本次编/解码调用的耗时（纳秒）。
    void note(std::uint64_t duration_ns) noexcept
    {
        if (duration_ns == 0) {
            return;
        }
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
    [[nodiscard]] CodecTimingStats take() const noexcept
    {
        CodecTimingStats stats;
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
        // ceil 而不是截断：count=1 时 count*0.5 截断成 0，会让唯一的样本报成 0。
        // dispatcher 那份直方图用的是 ceil，两边必须一致。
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
        return static_cast<double>(kBuckets - 1) * 4.0;
    }

    mutable std::atomic<std::uint64_t> sum_ns_ { 0 };
    mutable std::atomic<std::uint64_t> count_ { 0 };
    mutable std::atomic<std::uint64_t> max_ns_ { 0 };
    mutable std::array<std::atomic<std::uint32_t>, kBuckets> hist_ { };
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_CODEC_CODEC_TIMING_H
