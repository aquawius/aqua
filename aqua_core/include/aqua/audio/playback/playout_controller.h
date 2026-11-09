#ifndef AQUA_AUDIO_PLAYBACK_PLAYOUT_CONTROLLER_H
#define AQUA_AUDIO_PLAYBACK_PLAYOUT_CONTROLLER_H

// PacketStore 的播放侧消费者：把"播放头 → 序号"映射成取包动作。
//
// 刻意只做一件事：到期取包、缺包填静音、marker 推进时间线。它**没有**水位带、
// 自适应 target、重锚、掩盖或速率控制——那些属于 P2 的 Playout，不在这一步。
// P1 的验收因此可以分开做：存储与序号正确是一件事，播放策略是另一件事。
//
// 与 JitterBuffer 的差别在存储：这里是 net::PacketStore（自有 payload、固定
// 容量、SPSC），播放侧按序号递增拉取，不重排、不重复、不跳槽。

#include "aqua/audio/audio_error.h"
#include "aqua/net/packet_store.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>

namespace aqua::audio {

struct PlayoutPullResult {
    // 本次实际填充的帧数（=== 输出缓冲能容纳的帧数）。
    std::uint32_t frames_filled = 0;
    // 其中静音帧数：缺包 + marker。
    std::uint32_t silence_frames = 0;
    // 本次跨过的"从未到达"槽数。
    std::uint32_t missing_slots = 0;
    // 本次跨过的 timeline marker 槽数（源没产生样本，时间线正常前进）。
    std::uint32_t marker_slots = 0;
};

class PlayoutController final {
public:
    PlayoutController(const PlayoutController&) = delete;
    PlayoutController& operator=(const PlayoutController&) = delete;
    PlayoutController(PlayoutController&&) = delete;
    PlayoutController& operator=(PlayoutController&&) = delete;
    ~PlayoutController();

    [[nodiscard]] static std::expected<std::unique_ptr<PlayoutController>, AudioError>
    create(std::uint32_t capacity_slots, std::uint32_t frame_count,
        std::uint32_t frame_bytes, std::byte silence_byte);

    // producer（接收线程）。payload 必须正好是一个**槽**（frame_count × frame_bytes，
    // 即 PCM identity 下一个包）或为空（marker）；其它尺寸由 store 归为 Invalid。
    [[nodiscard]] net::PacketStorePushResult push(std::uint16_t raw_sequence,
        std::uint8_t payload_type, std::span<const std::byte> payload,
        std::uint64_t arrival_ns) noexcept;

    // consumer（回放线程）。output 按 frame_bytes 对齐；不足一帧的尾巴填静音。
    // 不等待、不分配、不重锚。
    [[nodiscard]] PlayoutPullResult pull(std::span<std::byte> output) noexcept;

    // 按序号直接取一个包（只用于对账/诊断，不推进播放头，也不填输出）。
    // 序号必须单调递增：倒退会按 store 的语义返回 Missing。
    [[nodiscard]] net::PacketStorePullResult pull_sequence(std::uint64_t expected) noexcept
    {
        return store_->pull(expected);
    }

    [[nodiscard]] std::uint64_t play_sequence() const noexcept { return play_sequence_; }
    [[nodiscard]] std::uint32_t capacity_slots() const noexcept { return capacity_slots_; }
    [[nodiscard]] std::uint32_t frame_count() const noexcept { return frame_count_; }
    [[nodiscard]] std::uint32_t frame_bytes() const noexcept { return frame_bytes_; }

private:
    PlayoutController(std::unique_ptr<net::PacketStore> store,
        std::uint32_t frame_count, std::uint32_t frame_bytes, std::byte silence_byte) noexcept;

    std::unique_ptr<net::PacketStore> store_;
    std::uint32_t capacity_slots_;
    std::uint32_t frame_count_;
    std::uint32_t frame_bytes_;   // 每个采样帧的字节数（不是每槽）
    std::uint32_t slot_bytes_;    // frame_count_ × frame_bytes_
    std::byte silence_byte_;
    std::uint64_t play_sequence_ = 0;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_PLAYBACK_PLAYOUT_CONTROLLER_H
