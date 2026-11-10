#ifndef AQUA_AUDIO_PLAYBACK_PLAYOUT_CLOCK_H
#define AQUA_AUDIO_PLAYBACK_PLAYOUT_CLOCK_H

// 播放头：当前正在播的包序号 + 槽内偏移（以**样本帧**计）。
//
// 只做换算与状态，不含任何策略判断——"该不该开始播、要不要重锚"在 PlayoutPolicy，
// "取哪一包"在 PlayoutController，存储在有界的 PacketStore。这条边界是 P2.1
// 接自适应 target 的前提：策略换了不能动时钟，时钟换了不能动存储。
//
// epoch：每次重锚 +1。诊断与对账都靠它区分"时间线跳变过"和"包丢了"。

#include <cstdint>

namespace aqua::audio {

class PlayoutClock final {
public:
    struct Position {
        std::uint64_t sequence = 0; // 当前包的扩展序号
        std::uint32_t offset = 0;   // 槽内已消费的样本帧数
    };

    // 起始锚定：把播放头放到 first_sequence 的第 0 帧。
    // **不得**默认从 0 开始——store 的扩展序号以首个包的 raw seq 为基准。
    void seed(std::uint64_t first_sequence, std::uint32_t frame_count) noexcept
    {
        position_ = Position { first_sequence, 0 };
        frame_count_ = frame_count;
        seeded_ = true;
    }

    void clear() noexcept
    {
        position_ = Position { };
        seeded_ = false;
    }

    [[nodiscard]] bool seeded() const noexcept { return seeded_; }
    [[nodiscard]] const Position& position() const noexcept { return position_; }
    [[nodiscard]] std::uint64_t sequence() const noexcept { return position_.sequence; }
    // 媒体时钟的绝对值（帧）：序列 × F + 槽内偏移。lead/target 的加减都用它。
    [[nodiscard]] std::uint32_t frame_count() const noexcept { return frame_count_; }
    [[nodiscard]] std::uint64_t media_frames() const noexcept
    {
        return position_.sequence * frame_count_ + position_.offset;
    }
    [[nodiscard]] std::uint32_t offset() const noexcept { return position_.offset; }
    [[nodiscard]] std::uint64_t epoch() const noexcept { return epoch_; }

    // 当前槽还剩多少帧可以播。
    [[nodiscard]] std::uint32_t frames_remaining_in_slot() const noexcept
    {
        if (!seeded_ || frame_count_ == 0) {
            return 0;
        }
        return position_.offset >= frame_count_ ? 0 : frame_count_ - position_.offset;
    }

    // 前进 frames 帧；跨槽时序号递增并把偏移归零。
    // 返回跨过了几个槽边界（用于调用方判断"下一包该取了"）。
    [[nodiscard]] std::uint32_t advance(std::uint32_t frames) noexcept
    {
        if (!seeded_ || frame_count_ == 0) {
            return 0;
        }
        std::uint32_t crossed = 0;
        position_.offset += frames;
        while (position_.offset >= frame_count_) {
            position_.offset -= frame_count_;
            ++position_.sequence;
            ++crossed;
        }
        return crossed;
    }

    // 取消锚定并推进 epoch：等下一个被接受的包重新定义时间线。
    // 与 clear() 的区别是"这是一次重锚事件"，诊断与对账要靠 epoch 区分。
    void invalidate() noexcept
    {
        position_ = Position { };
        seeded_ = false;
        ++epoch_;
    }

    // 前跳：把播放头直接放到 sequence 的第 0 帧，**不动 epoch**。
    // 用于"开播即目标深度"——那不是时间线跳变，只是选择从哪一槽开始播。
    void jump_to(std::uint64_t sequence) noexcept
    {
        position_ = Position { sequence, 0 };
        seeded_ = true;
    }

    // 新会话：连同 epoch 一起归零。
    void reset_epoch() noexcept { epoch_ = 0; }

    // 重锚：播放头跳到新序号的第 0 帧，epoch 递增。
    void reanchor_to(std::uint64_t sequence) noexcept
    {
        position_ = Position { sequence, 0 };
        seeded_ = true;
        ++epoch_;
    }


private:
    Position position_ { };
    std::uint32_t frame_count_ = 0;
    std::uint64_t epoch_ = 0;
    bool seeded_ = false;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_PLAYBACK_PLAYOUT_CLOCK_H
