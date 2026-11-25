#include "aqua/audio/playback/playout/source_clock_tracker.h"

#include "aqua/audio/playback/playout/playout_config.h"

#include <cmath>

namespace aqua::audio {

SourceClockTracker::SourceClockTracker(std::uint32_t nominal_rate_hz,
    std::uint32_t /*frame_count*/) noexcept
    : nominal_rate_hz_(nominal_rate_hz)
{
    rate_anchor_.nominal_rate_hz = nominal_rate_hz;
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
    drift_sample_count_ = 0;
    drift_last_ns_ = 0;
    drift_reseed_pending_ = false;
}

void SourceClockTracker::reseed_drift_anchor(std::uint64_t media, std::int64_t arrival_ns) noexcept
{
    rate_anchor_ = RateAnchor { media, arrival_ns, nominal_rate_hz_, true };
    have_drift_ = false;
    drift_ewma_ = 0.0;
    drift_ppm_ = 0.0;
    drift_valid_ = false;
    drift_sample_count_ = 0;
    drift_last_ns_ = arrival_ns;
    drift_reseed_pending_ = false;
    have_residual_ = false;
    last_residual_ns_ = 0.0;
}

void SourceClockTracker::update_drift(std::uint64_t media, std::int64_t arrival_ns) noexcept
{
    const std::int64_t dt_ns = arrival_ns - rate_anchor_.arrival_ns;
    if (dt_ns <= 0 || media < rate_anchor_.media) {
        return; // 无时间推进 / 媒体回退（不估）
    }
    // 网络延迟阶跃检测：用当前锚点/漂移预测到达；残差相对上一拍突然跳变时，
    // 这是拓扑/排队层变化，不是源晶振漂移。重播种并让 FF 失效，避免把阶跃
    // 积成假 ppm 后送入速率环。
    const double drift_used = have_drift_ ? drift_ewma_ : 0.0;
    const double predicted_arrival = static_cast<double>(rate_anchor_.arrival_ns)
        + static_cast<double>(media - rate_anchor_.media) * 1e9
            / static_cast<double>(nominal_rate_hz_) * (1.0 + drift_used);
    const double residual = static_cast<double>(arrival_ns) - predicted_arrival;
    if (have_residual_
        && std::abs(residual - last_residual_ns_)
            > config::SOURCE_CLOCK_DRIFT_STEP_THRESHOLD_MS * 1e6) {
        reseed_drift_anchor(media, arrival_ns);
        return;
    }
    have_residual_ = true;
    last_residual_ns_ = residual;
    ++drift_sample_count_;
    // 连续窗平均源率：Δexact_media/Δarrival（帧/秒）。固定锚点 → 长基线平均，量化误差随窗衰减。
    const double source_rate = static_cast<double>(media - rate_anchor_.media)
        / static_cast<double>(dt_ns) * 1e9;
    const double window_drift = source_rate / static_cast<double>(nominal_rate_hz_) - 1.0;
    if (!have_drift_) {
        // 窗 ≥1s 才播种：此时整数量化（≤0.5 帧）相对误差可忽略，EWMA 从可信值起步，
        // 避免从 0 起步需 ~1.6τ 才收敛到 ±0.04%（60s 内达不到）。
        if (dt_ns >= config::SOURCE_CLOCK_DRIFT_SEED_WINDOW_NS) {
            drift_ewma_ = window_drift;
            have_drift_ = true;
            // 播种前的残差基线用的是 0 漂移；从下一拍开始预测已带 drift，
            // 必须重置基线，否则第一次阶跃检测会把"播种补偿"误判成阶跃。
            have_residual_ = false;
        }
    } else {
        const double sample_dt_ms = static_cast<double>(arrival_ns - drift_last_ns_) / 1e6;
        const double alpha = 1.0 - std::exp(-sample_dt_ms / config::SOURCE_CLOCK_DRIFT_TAU_MS);
        drift_ewma_ += alpha * (window_drift - drift_ewma_);
    }
    drift_last_ns_ = arrival_ns;
    drift_ppm_ = have_drift_ ? drift_ewma_ * 1e6 : 0.0;
    // valid：已播种 + 连续窗 ≥60s + 样本足够。任何源 gap/静默都重播种 → 窗重置 → 此处 false。
    drift_valid_ = have_drift_ && dt_ns >= config::SOURCE_CLOCK_DRIFT_VALID_WINDOW_NS
        && drift_sample_count_ >= config::SOURCE_CLOCK_DRIFT_MIN_SAMPLES;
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

void SourceClockTracker::publish(std::uint64_t playhead_media, std::uint32_t playhead_offset,
    std::uint64_t loss_events, std::int64_t late_deficit) noexcept
{
    const std::uint32_t inactive = 1u - published_index_.load(std::memory_order_relaxed);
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
    buffers_[inactive] = s;
    published_index_.store(inactive, std::memory_order_release);
}

SourceClockSnapshot SourceClockTracker::snapshot() const noexcept
{
    const std::uint32_t idx = published_index_.load(std::memory_order_acquire);
    return buffers_[idx];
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