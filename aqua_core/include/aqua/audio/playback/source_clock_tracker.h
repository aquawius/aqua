#ifndef AQUA_AUDIO_PLAYBACK_SOURCE_CLOCK_TRACKER_H
#define AQUA_AUDIO_PLAYBACK_SOURCE_CLOCK_TRACKER_H

// SourceClockTracker（P1.0b）：源时钟观测 + gap 分类 + RT-safe 快照发布。
//
// 职责边界（playback_redesign_proposal.md §10 / playback_p1_addendum.md §1–§4）：
//   只观测源媒体时钟（内容/marker 的 (arrival, ts)）、判定源静默、分类 gap（源/网络），
//   把结果写进 double-buffer 的 SourceClockSnapshot，用原子索引发布。
//   **不拥有播放头/策略**：controller 只读快照；estimator/store 不反向写 tracker。
//   P1.0b 纯观测——controller/store/estimator 的播放决策一行不改；快照供 diag 与
//   后续 P1.1a（采样级播放头）/P1.1b（Recover）/P1.2（PI）消费。
//
// 线程契约：observe()/note_marker()/publish()/reset() 只在 push strand（UDP 收包）调用；
// snapshot() 任意线程（pull/诊断）无锁读，允许落后一拍。内部无动态分配。
//
// 身份：SSRC 变化 = 新流 → generation++、内部状态重置（P1.1b Resync 据 generation 丢旧快照）。

#include <array>
#include <atomic>
#include <cstdint>

namespace aqua::audio {

// gap 单一分类（取代 P0 的源静默/丢包双信号）。P1.0b 仅观测记录，不驱动掩盖选型。
enum class GapCause : std::uint8_t { Unknown, Source, Network };

// 漂移前馈/静默外推锚点（P1.2/P1.1b 消费）：某时刻的精确源媒体 + 到达 + 名义率。
struct RateAnchor {
    std::uint64_t media = 0; // 锚点精确源媒体（帧）
    std::int64_t arrival_ns = 0;
    std::uint32_t nominal_rate_hz = 0;
    bool valid = false;
};

// 最近一次 gap（P1.1a 洞长 / P1.1b 恢复落点）。
struct LatestGap {
    std::uint64_t start_media = 0; // gap 起点（跳变前的前沿媒体序号）
    std::uint64_t length_slots = 0; // 跳过槽数（seq_gap − 1）
    GapCause cause = GapCause::Unknown;
    bool valid = false;
};

// POD 快照（无分配）。字段一次列全（addendum §1 前向兼容）：P1.0b 填 tracker 直接观测量，
// playhead_media/offset/loss_events/late_deficit 由接线层读现有原子访问器填入。
struct SourceClockSnapshot {
    std::uint64_t generation = 0;
    std::uint32_t ssrc = 0;
    bool valid = false; // 首包建立前 false，消费方据此不喂控制
    std::uint64_t frontier_media = 0; // 已见最大媒体序号（frame_index，槽量化）
    std::uint64_t frontier_arrival_ns = 0; // 前沿到达时刻
    std::uint64_t exact_source_media = 0; // ext_ts − base（采样帧精确，余数=sub-slot）
    RateAnchor rate_anchor; // 连续漂移窗起点（首包/源 gap/静默恢复重播种）
    double drift_ppm = 0.0; // P1.2c 源时钟漂移前馈（ppm；源快于设备为正，源慢为负）
    bool drift_valid = false; // 连续无 source gap ≥60s EWMA 且样本足够；false → 消费方 FF=0
    std::uint64_t playhead_media = 0; // 接线层填：controller play_sequence × F（P1.0b 槽量化）
    std::uint32_t playhead_offset = 0; // P1.1a 发布精确亚槽偏移；P1.0b 恒 0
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
    SourceClockTracker(std::uint32_t nominal_rate_hz, std::uint32_t frame_count) noexcept;

    SourceClockTracker(const SourceClockTracker&) = delete;
    SourceClockTracker& operator=(const SourceClockTracker&) = delete;

    // push strand：观测一个内容包。media_sequence = u64 frame_index；timestamp = wire RTP ts。
    // 内部展开 ts 求 exact_source_media；SSRC 变化触 generation++ 重置。
    void observe(std::uint64_t media_sequence, std::uint32_t timestamp, std::uint32_t ssrc,
        std::int64_t arrival_ns) noexcept;

    // push strand：观测一个时钟 marker（PT=98）。置源静默 + 记 marker 媒体位置/到达。
    void note_marker(std::uint32_t timestamp, std::uint32_t ssrc, std::int64_t arrival_ns) noexcept;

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
    // P1.2c 漂移窗：重播种锚点（首包/源 gap/静默恢复），清空 EWMA 与 valid。
    void reseed_drift_anchor(std::uint64_t media, std::int64_t arrival_ns) noexcept;
    // P1.2c 漂移窗：连续累积一拍（Δexact_media/Δarrival → 60s EWMA），更新 valid。
    void update_drift(std::uint64_t media, std::int64_t arrival_ns) noexcept;

    const std::uint32_t nominal_rate_hz_;
    const std::uint32_t frame_count_;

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

    // ---- P1.2c 漂移前馈估计（push strand 独占；锚点=rate_anchor_，连续窗起点）----
    bool have_drift_ = false; // EWMA 已播种（连续窗 ≥1s 后，避开整数量化噪声）
    double drift_ewma_ = 0.0; // 漂移比例 EWMA（τ=60s；drift = source_rate/nominal − 1）
    double drift_ppm_ = 0.0; // drift_ewma_ × 1e6（未播种时 0）
    bool drift_valid_ = false; // 连续无 source gap ≥60s 且样本足够
    std::uint64_t drift_sample_count_ = 0; // 连续窗内累积样本数
    std::int64_t drift_last_ns_ = 0; // 上一累积样本到达（EWMA alpha 用相邻间隔）
    bool drift_reseed_pending_ = false; // marker 静默置位：下一内容包重播种锚点

    // ---- double buffer 发布（push 写 inactive，原子翻 index；任意线程读 active）----
    std::array<SourceClockSnapshot, 2> buffers_ { };
    std::atomic<std::uint32_t> published_index_ { 0 };
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_PLAYBACK_SOURCE_CLOCK_TRACKER_H