#include "aqua/audio/playback/playout/source_clock_tracker.h"

#include "aqua/audio/playback/playout/playout_config.h"

#include <algorithm>
#include <cmath>

namespace aqua::audio {

SourceClockTracker::SourceClockTracker(std::uint32_t nominal_rate_hz,
    std::uint32_t /*frame_count*/) noexcept
    : nominal_rate_hz_(nominal_rate_hz)
{
    rate_anchor_.nominal_rate_hz = nominal_rate_hz;
    snapshot_slots_[0].state.store(SnapshotSlot::State::Published,
        std::memory_order_release);
}

std::uint64_t SourceClockTracker::unwrap_ts(std::uint32_t raw) noexcept
{
    constexpr std::uint64_t kPeriod = 0x1'0000'0000ull;
    constexpr std::uint32_t kHalf = 0x8000'0000u;
    if (!have_ts_ext_) {
        have_ts_ext_ = true;
        last_ts_ext_ = raw;
        return raw;
    }
    const std::uint64_t base = (last_ts_ext_ & ~(kPeriod - 1)) | raw;
    const auto last_raw = static_cast<std::uint32_t>(last_ts_ext_ & (kPeriod - 1));
    std::uint64_t ext = base;
    if (raw < last_raw && static_cast<std::uint32_t>(last_raw - raw) > kHalf) {
        ext = base + kPeriod; // 前向回绕
    } else if (raw > last_raw && static_cast<std::uint32_t>(raw - last_raw) > kHalf
               && base >= kPeriod) {
        ext = base - kPeriod; // 回绕边界附近的迟到乱序
    }
    // 基准只前进：迟到包不得把它写小（与 FrameAssembler 同纪律）。
    if (ext > last_ts_ext_) {
        last_ts_ext_ = ext;
    }
    return ext;
}

void SourceClockTracker::reset_stream_state() noexcept
{
    have_ts_ext_ = false;
    last_ts_ext_ = 0;
    have_base_ = false;
    base_ts_ext_ = 0;
    frontier_media_ = 0;
    frontier_arrival_ns_ = 0;
    exact_source_media_ = 0;
    have_prev_seq_ = false;
    prev_max_seq_ = 0;
    marker_pending_ = false;
    marker_media_ = 0;
    marker_arrival_ns_ = 0;
    source_silence_ = false;
    rate_anchor_ = RateAnchor { };
    rate_anchor_.nominal_rate_hz = nominal_rate_hz_;
    latest_gap_ = LatestGap { };
    gap_cause_ = GapCause::Unknown;
    have_drift_ = false;
    drift_ewma_ = 0.0;
    drift_ppm_ = 0.0;
    drift_valid_ = false;
    drift_last_ns_ = 0;
    drift_reseed_pending_ = false;
    for (auto& b : drift_buckets_) {
        b = DriftBucket { };
    }
}

void SourceClockTracker::reseed_drift_anchor(std::uint64_t media, std::int64_t arrival_ns) noexcept
{
    rate_anchor_ = RateAnchor { media, arrival_ns, nominal_rate_hz_, true };
    for (auto& b : drift_buckets_) {
        b = DriftBucket { };
    }
    have_drift_ = false;
    drift_ewma_ = 0.0;
    drift_ppm_ = 0.0;
    drift_valid_ = false;
    drift_last_ns_ = arrival_ns;
    drift_reseed_pending_ = false;
}

void SourceClockTracker::update_drift(std::uint64_t media, std::int64_t arrival_ns) noexcept
{
    if (arrival_ns <= 0) {
        return;
    }
    const std::int64_t prev_ns = drift_last_ns_;
    // offset = arrival − 媒体名义时刻 = 时钟偏移 + 发送晚点 + 网络 transit。
    // 后两项单边 ≥ 各自最小值 → offset 下包络是干净时钟线，斜率 = −drift。
    const double offset_ns = static_cast<double>(arrival_ns)
        - static_cast<double>(media) * 1e9 / static_cast<double>(nominal_rate_hz_);
    const auto epoch = static_cast<std::uint64_t>(arrival_ns)
        / static_cast<std::uint64_t>(config::SOURCE_CLOCK_DRIFT_BUCKET_NS);
    const auto idx = static_cast<std::size_t>(epoch % config::SOURCE_CLOCK_DRIFT_BUCKETS);
    auto& bucket = drift_buckets_[idx];
    if (bucket.count == 0 || bucket.epoch != epoch) {
        bucket.epoch = epoch;
        bucket.min_offset_ns = offset_ns;
        bucket.min_arrival_ns = static_cast<double>(arrival_ns);
        bucket.count = 1;
    } else {
        if (offset_ns < bucket.min_offset_ns) {
            bucket.min_offset_ns = offset_ns;
            bucket.min_arrival_ns = static_cast<double>(arrival_ns);
        }
        ++bucket.count;
    }

    // 滑窗内有效桶（epoch 未过期 + 样本足够）的 min 点做最小二乘。中心化避免大数相消。
    const auto bucket_valid = [&](const DriftBucket& b) noexcept {
        return b.count >= config::SOURCE_CLOCK_DRIFT_MIN_BUCKET_SAMPLES
            && b.epoch + config::SOURCE_CLOCK_DRIFT_BUCKETS > epoch;
    };
    double sum_x = 0.0;
    double sum_y = 0.0;
    double min_x = 0.0;
    double max_x = 0.0;
    std::uint32_t n = 0;
    for (const auto& b : drift_buckets_) {
        if (!bucket_valid(b)) {
            continue;
        }
        if (n == 0) {
            min_x = max_x = b.min_arrival_ns;
        } else {
            min_x = std::min(min_x, b.min_arrival_ns);
            max_x = std::max(max_x, b.min_arrival_ns);
        }
        sum_x += b.min_arrival_ns;
        sum_y += b.min_offset_ns;
        ++n;
    }
    if (n < config::SOURCE_CLOCK_DRIFT_MIN_VALID_BUCKETS) {
        drift_valid_ = false;
        drift_last_ns_ = arrival_ns;
        return;
    }
    const double mean_x = sum_x / static_cast<double>(n);
    const double mean_y = sum_y / static_cast<double>(n);
    double cov = 0.0;
    double var = 0.0;
    for (const auto& b : drift_buckets_) {
        if (!bucket_valid(b)) {
            continue;
        }
        const double dx = b.min_arrival_ns - mean_x;
        cov += dx * (b.min_offset_ns - mean_y);
        var += dx * dx;
    }
    if (var <= 0.0) {
        drift_valid_ = false;
        drift_last_ns_ = arrival_ns;
        return;
    }
    const double drift_raw = -(cov / var); // d(offset)/d(arrival) = −drift
    // 合理性护栏：真晶振到不了 ±500ppm，超界必是伪影 → 拒收、失效，不喂速率环。
    if (std::abs(drift_raw) * 1e6 > config::SOURCE_CLOCK_DRIFT_SANITY_PPM) {
        drift_valid_ = false;
        drift_last_ns_ = arrival_ns;
        return;
    }
    if (!have_drift_) {
        drift_ewma_ = drift_raw;
        have_drift_ = true;
    } else {
        const double sample_dt_ms = static_cast<double>(arrival_ns - prev_ns) / 1e6;
        const double alpha = 1.0 - std::exp(-sample_dt_ms / config::SOURCE_CLOCK_DRIFT_TAU_MS);
        drift_ewma_ += alpha * (drift_raw - drift_ewma_);
    }
    // 发布值斜率限幅：真漂移随温度慢变，快变即伪影，FF 不被一步顶死。
    const double target_ppm = drift_ewma_ * 1e6;
    const double slew_dt_s = static_cast<double>(arrival_ns - prev_ns) / 1e9;
    const double max_step = config::SOURCE_CLOCK_DRIFT_SLEW_PPM_PER_S * std::max(0.0, slew_dt_s);
    drift_ppm_ += std::clamp(target_ppm - drift_ppm_, -max_step, max_step);
    drift_valid_ = (max_x - min_x) >= static_cast<double>(config::SOURCE_CLOCK_DRIFT_VALID_SPAN_NS);
    drift_last_ns_ = arrival_ns;
}

void SourceClockTracker::observe(std::uint64_t media_sequence, std::uint32_t timestamp,
    std::uint32_t ssrc, std::int64_t arrival_ns) noexcept
{
    // SSRC 变化 = 新流：generation++、状态重置（Resync 据 generation 丢旧快照）。
    if (have_first_ && ssrc != current_ssrc_) {
        ++generation_;
        reset_stream_state();
        have_first_ = false;
    }

    const std::uint64_t ext = unwrap_ts(timestamp);
    if (!have_base_) {
        have_base_ = true;
        base_ts_ext_ = ext;
    }

    const bool advances = !have_prev_seq_ || media_sequence > prev_max_seq_;
    if (advances) {
        const bool first_advance = !have_prev_seq_;
        bool source_gap = false;
        // gap 分类（单一 GapCause）：跳变前有 marker → Source，否则 Network。
        if (have_prev_seq_ && media_sequence > prev_max_seq_ + 1) {
            const std::uint64_t seq_gap = media_sequence - prev_max_seq_;
            const GapCause cause = marker_pending_ ? GapCause::Source : GapCause::Network;
            latest_gap_ = LatestGap { prev_max_seq_, seq_gap - 1, cause, true };
            gap_cause_ = cause;
            source_gap = cause == GapCause::Source;
        } else {
            gap_cause_ = GapCause::Unknown; // 连续，无 gap
        }
        frontier_media_ = media_sequence;
        frontier_arrival_ns_ = static_cast<std::uint64_t>(arrival_ns);
        // 精确源媒体只在前沿前进时更新：late/reorder 包携带更旧的源位置，不得拉回 exact
        // （播放头 / 落点 / BL 都读它，必须单调）。
        if (ext >= base_ts_ext_) {
            exact_source_media_ = ext - base_ts_ext_;
        }
        prev_max_seq_ = media_sequence;
        have_prev_seq_ = true;
        marker_pending_ = false; // 内容消费 marker 标志
        source_silence_ = false; // 内容恢复清源静默
        // 漂移窗：首包 / 源 gap（虚拟跳变虚增 Δmedia）/ 静默恢复 → 重播种锚点；
        // 否则连续累积。网络 gap（ts/arrival 成比例跳过）不污染源率，窗保持连续。
        if (first_advance || source_gap || drift_reseed_pending_) {
            reseed_drift_anchor(exact_source_media_, arrival_ns);
        } else {
            update_drift(exact_source_media_, arrival_ns);
        }
    }

    if (!have_first_) {
        have_first_ = true;
        current_ssrc_ = ssrc;
    }
}

void SourceClockTracker::note_marker(std::uint32_t timestamp, std::uint32_t ssrc,
    std::int64_t arrival_ns) noexcept
{
    if (have_first_ && ssrc != current_ssrc_) {
        return; // 非本流 marker，忽略
    }
    marker_pending_ = true;
    source_silence_ = true;
    // 源静默暂停漂移累积（FF 立即失效），下一内容包重播种锚点（静默 span 不计入窗）。
    drift_valid_ = false;
    drift_reseed_pending_ = true;
    const std::uint64_t ext = unwrap_ts(timestamp);
    marker_media_ = have_base_ && ext >= base_ts_ext_ ? ext - base_ts_ext_ : 0;
    marker_arrival_ns_ = static_cast<std::uint64_t>(arrival_ns);
}

void SourceClockTracker::note_timeline_jump() noexcept
{
    // 源时间线跳变不是时钟漂移。下包络的 min 点也可能被跳变后的 offset 拉低，
    // 因此不能只靠“网络事件不重播种”的免疫性；这里清空桶环并让下一包重播种。
    have_drift_ = false;
    drift_ewma_ = 0.0;
    drift_ppm_ = 0.0;
    drift_valid_ = false;
    drift_last_ns_ = 0;
    drift_reseed_pending_ = true;
    for (auto& b : drift_buckets_) {
        b = DriftBucket { };
    }
}

void SourceClockTracker::publish(std::uint64_t playhead_media, std::uint32_t playhead_offset,
    std::uint64_t loss_events, std::int64_t late_deficit) noexcept
{
    SourceClockSnapshot s;
    s.generation = generation_;
    s.ssrc = current_ssrc_;
    s.valid = have_first_;
    s.frontier_media = frontier_media_;
    s.frontier_arrival_ns = frontier_arrival_ns_;
    s.exact_source_media = exact_source_media_;
    s.rate_anchor = rate_anchor_;
    s.drift_ppm = drift_ppm_;
    s.drift_valid = drift_valid_;
    s.playhead_media = playhead_media;
    s.playhead_offset = playhead_offset;
    s.marker_media = marker_media_;
    s.marker_arrival_ns = marker_arrival_ns_;
    s.gap_cause = gap_cause_;
    s.source_silence = source_silence_;
    s.loss_events = loss_events;
    s.late_deficit = late_deficit;
    s.latest_gap = latest_gap_;
    auto& current_slot = snapshot_slots_[published_slot_.load(std::memory_order_acquire)];
    auto current_state = SnapshotSlot::State::Published;
    if (!current_slot.state.compare_exchange_strong(current_state, SnapshotSlot::State::Writing,
            std::memory_order_acq_rel, std::memory_order_acquire)) {
        return; // 读者正在拷贝当前快照；本次发布跳过，观测允许落后一拍。
    }

    SnapshotSlot* selected = nullptr;
    std::uint32_t selected_index = 0;
    for (std::size_t scanned = 0; scanned < kSnapshotSlotCount; ++scanned) {
        const auto index = static_cast<std::uint32_t>(
            (next_slot_ + scanned) % kSnapshotSlotCount);
        if (&snapshot_slots_[index] == &current_slot) {
            continue;
        }
        auto& slot = snapshot_slots_[index];
        auto state = SnapshotSlot::State::Free;
        if (slot.state.compare_exchange_strong(state, SnapshotSlot::State::Writing,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            selected = &slot;
            selected_index = index;
            next_slot_ = (index + 1) % kSnapshotSlotCount;
            break;
        }
    }
    if (selected == nullptr) {
        current_slot.state.store(SnapshotSlot::State::Published, std::memory_order_release);
        return;
    }

    selected->data = s;
    selected->state.store(SnapshotSlot::State::Published, std::memory_order_release);
    published_slot_.store(selected_index, std::memory_order_release);
    current_slot.state.store(SnapshotSlot::State::Free, std::memory_order_release);
}

SourceClockSnapshot SourceClockTracker::snapshot() const noexcept
{
    for (int attempt = 0; attempt < 4; ++attempt) {
        const auto index = published_slot_.load(std::memory_order_acquire);
        auto& slot = snapshot_slots_[index];
        auto state = SnapshotSlot::State::Published;
        if (!slot.state.compare_exchange_strong(state, SnapshotSlot::State::Reading,
                std::memory_order_acquire, std::memory_order_relaxed)) {
            continue;
        }
        // 写者只有把 Published CAS 成 Writing 后才能换页；Reading 期间绝不会换页。
        const auto result = slot.data;
        slot.state.store(SnapshotSlot::State::Published, std::memory_order_release);
        return result;
    }
    // 极端并发下返回 invalid，绝不复制未认领的槽。
    return { };
}

void SourceClockTracker::reset() noexcept
{
    reset_stream_state();
    have_first_ = false;
    current_ssrc_ = 0;
    // generation 保留（身份计数单调）；发布一帧 invalid 快照供消费方立即看到重置。
    publish(0, 0, 0, 0);
}

} // namespace aqua::audio