#ifndef AQUA_AUDIO_PLAYBACK_PLAYOUT_CLOCK_H
#define AQUA_AUDIO_PLAYBACK_PLAYOUT_CLOCK_H

// 播放头（采样级）：精确媒体位置 P（帧）+ 槽 cursor k + 当前包起点 m。
//
// P 与槽网格解耦：P 以帧为单位连续前进；k 每消费一个包 +1；m = 当前包精确媒体起点
// （= PacketStorePullResult.media_frame，由 pull 经 set_packet_start 喂入）。包内偏移 = P − m。
// 亚槽余数（m ≠ k×F）由 m 携带，不再被槽量化丢掉。
//
// 兼容层：未喂 set_packet_start 时 m 默认 k×F（对齐流），此时 sequence()=k、
// offset()=P−k×F、advance() 按 F 网格跨槽——与旧的槽量化行为一致。
// 当前 controller 的 pull 会喂入 PacketStorePullResult.media_frame 的精确 m；
// 未喂路径保留给 legacy 与直接使用 clock 的调用方。
//
// 只做换算与状态，不含策略。epoch：每次重锚 +1（诊断/对账区分时间线跳变）。

#include <cstdint>

namespace aqua::audio {

class PlayoutClock final {
public:
    // 起始锚定：播放头放到 first_sequence 包起点（默认 m = first_sequence×F）。
    void seed(std::uint64_t first_sequence, std::uint32_t frame_count) noexcept
    {
        k_ = first_sequence;
        frame_count_ = frame_count;
        media_ = first_sequence * frame_count;
        packet_start_ = media_;
        seeded_ = true;
    }

    void clear() noexcept
    {
        media_ = 0;
        k_ = 0;
        packet_start_ = 0;
        seeded_ = false;
    }

    [[nodiscard]] bool seeded() const noexcept { return seeded_; }
    // 槽 cursor（= store extended sequence）。
    [[nodiscard]] std::uint64_t sequence() const noexcept { return k_; }
    // 包内帧偏移 = P − m（P 在包起点之前时为 0，那是洞，由 pull 处理）。
    [[nodiscard]] std::uint32_t offset() const noexcept
    {
        return media_ > packet_start_ ? static_cast<std::uint32_t>(media_ - packet_start_) : 0u;
    }
    [[nodiscard]] std::uint32_t frame_count() const noexcept { return frame_count_; }
    // 精确媒体位置 P（帧）。lead/target/BL 的加减都用它。
    [[nodiscard]] std::uint64_t media_frames() const noexcept { return media_; }
    [[nodiscard]] std::uint64_t epoch() const noexcept { return epoch_; }

    // ---- 采样级接口 ----
    // 当前包精确媒体起点 m（pull 加载包时喂入 PacketStorePullResult.media_frame）。
    void set_packet_start(std::uint64_t m) noexcept { packet_start_ = m; }
    [[nodiscard]] std::uint64_t packet_start() const noexcept { return packet_start_; }
    // 当前包剩余可播帧（m+F − P）；P 已到/越包尾为 0。
    [[nodiscard]] std::uint32_t frames_remaining_in_packet() const noexcept
    {
        if (!seeded_ || frame_count_ == 0) {
            return 0;
        }
        const std::uint64_t end = packet_start_ + frame_count_;
        return media_ >= end ? 0u : static_cast<std::uint32_t>(end - media_);
    }
    // 精确媒体落点重锚（P_t = H − T，k_t = floor(P_t/F)）：保留 P_t 槽内偏移，epoch++。
    // m 默认 k_t×F，pull 加载该槽包后经 set_packet_start 喂真实 m。
    void reanchor_to_media(std::uint64_t media, std::uint64_t slot) noexcept
    {
        media_ = media;
        k_ = slot;
        packet_start_ = slot * frame_count_;
        seeded_ = true;
        ++epoch_;
    }
    // 精确媒体前跳（开播选槽，不动 epoch）。
    void jump_to_media(std::uint64_t media, std::uint64_t slot) noexcept
    {
        media_ = media;
        k_ = slot;
        packet_start_ = slot * frame_count_;
        seeded_ = true;
    }

    // 兼容：当前槽剩余帧（对齐流 = 包剩余帧）。
    [[nodiscard]] std::uint32_t frames_remaining_in_slot() const noexcept
    {
        return frames_remaining_in_packet();
    }

    // 前进 frames 帧；跨包尾（m+F）时 k++、m+=F（连续包假设；pull 加载下一包会喂真实 m）。
    // 返回跨过的包边界数。对齐流（m=k×F）下 m+=F 等价 k×F，与旧槽量化 advance 一致；
    // 亚槽流（m≠k×F）单跨不越网格（避免余数把 P 推过下一网格槽尾导致多跨）。
    [[nodiscard]] std::uint32_t advance(std::uint32_t frames) noexcept
    {
        if (!seeded_ || frame_count_ == 0) {
            return 0;
        }
        media_ += frames;
        std::uint32_t crossed = 0;
        while (media_ >= packet_start_ + frame_count_) {
            ++k_;
            packet_start_ += frame_count_;
            ++crossed;
        }
        return crossed;
    }

    // 取消锚定并推进 epoch（重锚事件）。
    void invalidate() noexcept
    {
        media_ = 0;
        k_ = 0;
        packet_start_ = 0;
        seeded_ = false;
        ++epoch_;
    }

    // 前跳（开播选槽，不动 epoch）：默认 m = sequence×F。
    void jump_to(std::uint64_t sequence) noexcept
    {
        k_ = sequence;
        media_ = sequence * frame_count_;
        packet_start_ = media_;
        seeded_ = true;
    }

    void reset_epoch() noexcept { epoch_ = 0; }

    // 重锚（槽落点，epoch++）：默认 m = sequence×F。
    void reanchor_to(std::uint64_t sequence) noexcept
    {
        jump_to(sequence);
        ++epoch_;
    }

private:
    std::uint64_t media_ = 0; // P：精确媒体位置（帧）
    std::uint64_t k_ = 0; // 槽 cursor
    std::uint64_t packet_start_ = 0; // m：当前包精确起点（默认 k×F）
    std::uint32_t frame_count_ = 0;
    std::uint64_t epoch_ = 0;
    bool seeded_ = false;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_PLAYBACK_PLAYOUT_CLOCK_H