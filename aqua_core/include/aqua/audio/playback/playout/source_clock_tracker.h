#ifndef AQUA_AUDIO_PLAYBACK_PLAYOUT_SOURCE_CLOCK_TRACKER_H
#define AQUA_AUDIO_PLAYBACK_PLAYOUT_SOURCE_CLOCK_TRACKER_H

// SourceClockTracker：源时钟观测 + gap 分类 + RT-safe 快照发布。
//
// 职责边界：
//   只观测源媒体时钟（内容/marker 的 (arrival, ts)）、判定源静默、分类 gap（源/网络），
//   把结果发布到固定快照槽；读者钉住槽，写者跳过仍有读者的槽。
//   **不拥有播放头/策略**：controller 只读快照；estimator/store 不反向写 tracker。
// 纯观测——controller/store/estimator 的播放决策一行不改；快照供 diag 与
// 后续由采样级播放头 / Recover / PI 消费。
//
// 线程契约：observe()/note_marker()/publish()/reset() 只在 push strand（UDP 收包）调用；
// snapshot() 任意线程（pull/诊断）无锁读，允许落后一拍。内部无动态分配。
//
// 身份：SSRC 变化 = 新流 → generation++、内部状态重置（Resync 据 generation 丢旧快照）。

#include "aqua/config/playout_config.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace aqua::audio {

// gap 单一分类（取代旧的源静默/丢包双信号）。仅观测记录，不驱动掩盖选型。
enum class GapCause : std::uint8_t { Unknown, Source, Network };

// 漂移前馈/静默外推锚点（PI/Recover 消费）：某时刻的精确源媒体 + 到达 + 名义率。
struct RateAnchor {
    std::uint64_t media = 0; // 锚点精确源媒体（帧）
    std::int64_t arrival_ns = 0;
    std::uint32_t nominal_rate_hz = 0;
    bool valid = false;
};

// 最近一次 gap（洞长 / 恢复落点）。
struct LatestGap {
    std::uint64_t start_media = 0; // gap 起点（跳变前的前沿媒体序号）
    std::uint64_t length_slots = 0; // 跳过槽数（seq_gap − 1）
    GapCause cause = GapCause::Unknown;
    bool valid = false;
};

// POD 快照（无分配）。字段一次列全（前向兼容）：填 tracker 直接观测量，
// playhead_media/offset/loss_events/late_deficit 由接线层读现有原子访问器填入。
struct SourceClockSnapshot {
    std::uint64_t generation = 0;
    std::uint32_t ssrc = 0;
    bool valid = false; // 首包建立前 false，消费方据此不喂控制
    std::uint64_t frontier_media = 0; // 已见最大媒体序号（frame_index，槽量化）
    std::uint64_t frontier_arrival_ns = 0; // 前沿到达时刻
    std::uint64_t exact_source_media = 0; // ext_ts − base（采样帧精确，余数=sub-slot）
    RateAnchor rate_anchor; // 连续漂移窗起点（首包/源 gap/静默恢复重播种）
    double drift_ppm = 0.0; // 源时钟漂移前馈（ppm；源快于设备为正，源慢为负）
    bool drift_valid = false; // 有效桶足够 + 跨度≥50s + 过护栏；false → 消费方 FF=0
    std::uint64_t playhead_media = 0; // 接线层填：controller play_sequence × F（槽量化）
    std::uint32_t playhead_offset = 0; // 发布精确亚槽偏移；当前恒 0
    std::uint64_t marker_media = 0; // 最近 marker 的源媒体位置
    std::uint64_t marker_arrival_ns = 0;
    GapCause gap_cause = GapCause::Unknown; // 最近 gap 分类
    bool source_silence = false; // marker 置位 / 内容清除
    std::uint64_t loss_events = 0; // 接线层填：estimator gap_events
    std::int64_t late_deficit = 0; // 接线层填：controller late deficit
    LatestGap latest_gap;
};

class SourceClockTracker final {
public:
    // frame_count 参数保留为调用方兼容（源时钟估计只用 nominal_rate_hz；槽/帧
    // 换算在策略层完成），因此不存成员，避免未使用字段。
    SourceClockTracker(std::uint32_t nominal_rate_hz, std::uint32_t /*frame_count*/) noexcept;

    SourceClockTracker(const SourceClockTracker&) = delete;
    SourceClockTracker& operator=(const SourceClockTracker&) = delete;

    // push strand：观测一个内容包。media_sequence = u64 frame_index；timestamp = wire RTP ts。
    // 内部展开 ts 求 exact_source_media；SSRC 变化触 generation++ 重置。
    void observe(std::uint64_t media_sequence, std::uint32_t timestamp, std::uint32_t ssrc,
        std::int64_t arrival_ns) noexcept;

    // push strand：观测一个时钟 marker（PT=98）。置源静默 + 记 marker 媒体位置/到达。
    void note_marker(std::uint32_t timestamp, std::uint32_t ssrc, std::int64_t arrival_ns) noexcept;

    // push strand：seq 连续但 RTP timestamp 跳变（源时间线不连续）。下包络也不能把
    // 源时间线跳变当漂移；清空桶环，下一内容包重播种。
    void note_timeline_jump() noexcept;

    // push strand：把内部观测 + 外部读到的 playhead/loss/deficit 合成快照，原子发布。
    // 外部量由接线层从 controller/estimator 的原子访问器读（观测，不反写）。
    void publish(std::uint64_t playhead_media, std::uint32_t playhead_offset,
        std::uint64_t loss_events, std::int64_t late_deficit) noexcept;

    // 任意线程：无锁读已发布快照（拷贝，允许落后一拍）。
    [[nodiscard]] SourceClockSnapshot snapshot() const noexcept;

    // push strand：新会话重置（双方静止）。generation 保留递增，不清零身份计数。
    void reset() noexcept;

private:
    // 32 位 ts 半窗展开（与 FrameAssembler 同算法）；基准只前进。
    [[nodiscard]] std::uint64_t unwrap_ts(std::uint32_t raw) noexcept;
    void reset_stream_state() noexcept;
    // 漂移窗：重播种（首包/源 gap/静默恢复/SSRC 变化）——清空桶环与 EWMA、失效发布。
    // 网络丢包/抖动/延迟台阶**不**重播种（下包络天然免疫，窗保持连续）。
    void reseed_drift_anchor(std::uint64_t media, std::int64_t arrival_ns) noexcept;
    // 漂移窗：累积一拍——更新当前桶 min，对有效桶 min 回归求斜率 → EWMA → 限幅发布。
    void update_drift(std::uint64_t media, std::int64_t arrival_ns) noexcept;

    const std::uint32_t nominal_rate_hz_;

    // ---- push strand 独占 ----
    bool have_first_ = false;
    std::uint64_t generation_ = 0;
    std::uint32_t current_ssrc_ = 0;
    bool have_ts_ext_ = false;
    std::uint64_t last_ts_ext_ = 0;
    bool have_base_ = false;
    std::uint64_t base_ts_ext_ = 0;
    std::uint64_t frontier_media_ = 0;
    std::uint64_t frontier_arrival_ns_ = 0;
    std::uint64_t exact_source_media_ = 0;
    bool have_prev_seq_ = false;
    std::uint64_t prev_max_seq_ = 0;
    bool marker_pending_ = false;
    std::uint64_t marker_media_ = 0;
    std::uint64_t marker_arrival_ns_ = 0;
    bool source_silence_ = false;
    RateAnchor rate_anchor_;
    LatestGap latest_gap_;
    GapCause gap_cause_ = GapCause::Unknown;

    // ---- 漂移前馈估计：最小延迟下包络（push strand 独占）----
    // 每桶记滑窗内最小 offset 及其到达时刻；桶 min 落在干净时钟线上，回归斜率 = −drift。
    struct DriftBucket {
        std::uint64_t epoch = 0; // arrival_ns / 桶宽；滑窗过期判定
        double min_offset_ns = 0.0;
        double min_arrival_ns = 0.0;
        std::uint32_t count = 0;
    };
    std::array<DriftBucket, config::SOURCE_CLOCK_DRIFT_BUCKETS> drift_buckets_ { };
    bool have_drift_ = false; // EWMA 已播种（有效桶足够后）
    double drift_ewma_ = 0.0; // 包络斜率换算的漂移比例 EWMA（τ=60s；源快为正）
    double drift_ppm_ = 0.0; // 发布值（合理性护栏 + 斜率限幅后）；未播种时 0
    bool drift_valid_ = false; // 有效桶足够 + 跨度 ≥60s + 过护栏
    std::int64_t drift_last_ns_ = 0; // 上一拍到达（EWMA alpha / 发布斜率限幅用）
    bool drift_reseed_pending_ = false; // marker 静默置位：下一内容包重播种

    // ---- 固定槽发布（push 写空闲槽，原子翻 index；读者 pin 槽直到拷贝完成）----
    static constexpr std::size_t kSnapshotSlotCount = 4;
    struct SnapshotSlot {
        enum class State : std::uint8_t { Free, Writing, Published, Reading };
        SourceClockSnapshot data { };
        std::atomic<State> state { State::Free };
    };
    mutable std::array<SnapshotSlot, kSnapshotSlotCount> snapshot_slots_ { };
    std::atomic<std::uint32_t> published_slot_ { 0 };
    std::uint32_t next_slot_ = 0;
    static_assert(std::atomic<SnapshotSlot::State>::is_always_lock_free);
    static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_PLAYBACK_PLAYOUT_SOURCE_CLOCK_TRACKER_H