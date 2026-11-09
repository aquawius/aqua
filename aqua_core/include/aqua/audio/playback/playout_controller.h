#ifndef AQUA_AUDIO_PLAYBACK_PLAYOUT_CONTROLLER_H
#define AQUA_AUDIO_PLAYBACK_PLAYOUT_CONTROLLER_H

// PacketStore 的播放侧门面：PlayoutClock（播放头）+ PlayoutPolicy（策略 v0）
// + PacketStore（唯一持时窗口）。
//
// 本组件**不做**解码、不做速率修正、不做声道映射——那些是 P2/P3 的 DecoderStage /
// RateCorrector / FormatStage。它只回答一个问题：这一拍该交出哪几帧。
//
// 关键不变量：
//   * 一次 pull 只输出调用方请求的帧数，**样本级续接**（跨槽、跨包、任意尺寸）；
//   * 播放头从不以 0 起始，而是在首个被接受的包上锚定；
//   * 存储只有一份（PacketStore），本类额外持有的仅是"正在播的那一槽"的副本；
//   * 时间线跳变由 reanchor() 显式处理，epoch 递增，绝不靠静音慢慢熬过去。

#include "aqua/audio/audio_error.h"
#include "aqua/audio/playback/playout_clock.h"
#include "aqua/audio/playback/playout_policy.h"
#include "aqua/net/packet_store.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <vector>

namespace aqua::audio {

struct PlayoutPullResult {
    // 本次实际填充的帧数（=== 输出缓冲能容纳的完整帧数）。
    std::uint32_t frames_filled = 0;
    // 其中静音帧数：缺包 + marker + 起步 holding + 尺寸不符。
    std::uint32_t silence_frames = 0;
    // 本次跨过的"从未到达"的槽数。
    std::uint32_t missing_slots = 0;
    // 本次跨过的 timeline marker 槽数。
    std::uint32_t marker_slots = 0;
    // 本次窗口内 push 的拒绝分类（由 push 累计、pull 读出后清零）。
    std::uint32_t late = 0;
    std::uint32_t out_of_window = 0;
    // 本次 pull 是否触发了重锚，以及锚定后的 epoch。
    bool reanchor = false;
    std::uint64_t epoch = 0;
    // 本次开始播的那一槽"从到达到开播"的等待（ns）。0 = 未提供 now_ns。
    std::uint64_t play_age_ns = 0;
    // 播放头之后还有多少槽可播（按已接受最高序号推算，不是精确的 store 深度）。
    std::uint32_t lead_slots = 0;
    // 播放头是否已锚定；holding = 起步 prefill 尚未攒够。
    bool seeded = false;
    bool holding = false;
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
        std::uint32_t frame_bytes, std::byte silence_byte,
        PlayoutPolicyConfig policy = { });

    // producer（接收线程）。payload 必须正好是一槽（frame_count × frame_bytes）
    // 或为空（marker）。timestamp/ssrc 原样存进 store，供 P3 的时间线判断使用。
    [[nodiscard]] net::PacketStorePushResult push(std::uint16_t raw_sequence,
        std::uint32_t timestamp, std::uint32_t ssrc, std::uint8_t payload_type,
        std::span<const std::byte> payload, std::uint64_t arrival_ns) noexcept;

    // 兼容重载：没有 timestamp/ssrc 的调用方（当前 UDP 载荷回调）。
    [[nodiscard]] net::PacketStorePushResult push(std::uint16_t raw_sequence,
        std::uint8_t payload_type, std::span<const std::byte> payload,
        std::uint64_t arrival_ns) noexcept;

    // consumer（回放线程）。样本级续接：只输出 output 能容纳的完整帧。
    // now_ns 本切片不参与决策，只用于 play_age_ns；P3 的 deadline 会落在同一位置。
    [[nodiscard]] PlayoutPullResult pull(std::span<std::byte> output,
        std::uint64_t now_ns = 0) noexcept;

    // 按序号直接取一个包（只读，不推进播放头），继续服务 --playout-store-check。
    [[nodiscard]] net::PacketStorePullResult pull_sequence(std::uint64_t expected) noexcept
    {
        return store_->pull(expected);
    }

    // 显式重锚：清空 store、取消锚定并 epoch++，等下一个被接受的包重新锚定。
    void reanchor(PlayoutReanchorReason reason) noexcept;

    // 新会话：清空所有状态（epoch 也归零）。
    void reset() noexcept;

    [[nodiscard]] std::uint64_t play_sequence() const noexcept { return clock_.sequence(); }
    [[nodiscard]] std::uint64_t epoch() const noexcept { return clock_.epoch(); }
    [[nodiscard]] bool seeded() const noexcept { return clock_.seeded(); }
    [[nodiscard]] std::uint32_t capacity_slots() const noexcept { return capacity_slots_; }
    [[nodiscard]] std::uint32_t frame_count() const noexcept { return frame_count_; }
    [[nodiscard]] std::uint32_t frame_bytes() const noexcept { return frame_bytes_; }
    [[nodiscard]] std::uint64_t reanchor_count() const noexcept { return reanchor_count_; }
    [[nodiscard]] PlayoutReanchorReason last_reanchor_reason() const noexcept
    {
        return last_reanchor_reason_;
    }
    [[nodiscard]] const PlayoutPolicy& policy() const noexcept { return policy_; }
    [[nodiscard]] PlayoutPolicy& policy() noexcept { return policy_; }

private:
    // 当前槽的来源：决定静音时该记 missing 还是 marker。
    enum class SlotKind : std::uint8_t { Valid, Missing, Marker, WrongSize };

    PlayoutController(std::unique_ptr<net::PacketStore> store,
        std::uint32_t frame_count, std::uint32_t frame_bytes, std::byte silence_byte,
        PlayoutPolicyConfig policy) noexcept;

    // 取下一槽到 current_slot_（或标记为静音槽）。
    SlotKind load_next_slot() noexcept;
    // 用静音填空，返回填了多少帧。
    std::uint32_t fill_silence(std::span<std::byte> output, std::uint32_t frames) const noexcept;

    std::unique_ptr<net::PacketStore> store_;
    PlayoutClock clock_;
    PlayoutPolicy policy_;
    const std::uint32_t capacity_slots_;
    const std::uint32_t frame_count_;
    const std::uint32_t frame_bytes_;
    const std::uint32_t slot_bytes_;
    const std::byte silence_byte_;

    // 正在播的那一槽的副本（一个槽，不是窗口）。valid=false 表示这一槽是静音槽。
    std::vector<std::byte> current_slot_;
    bool current_slot_valid_ = false;
    SlotKind current_slot_kind_ = SlotKind::Missing;
    std::uint64_t current_slot_arrival_ns_ = 0;

    // 已接受的最高扩展序号（起步 prefill 与 lead 的估算依据）。
    // 起步是否已经发生。prefill 只约束开始。
    bool started_ = false;
    std::uint64_t highest_accepted_ = 0;
    bool have_accepted_ = false;

    // 连续拒绝计数（重锚判定的输入）。
    std::uint32_t consecutive_out_of_window_ = 0;
    std::uint32_t consecutive_late_ = 0;
    // push 侧累计的拒绝分类，由 pull 读出后清零。
    std::uint32_t pending_late_ = 0;
    std::uint32_t pending_out_of_window_ = 0;
    // pull 侧最近一次重锚标记，读出后清零。
    bool pending_reanchor_ = false;

    std::uint64_t reanchor_count_ = 0;
    PlayoutReanchorReason last_reanchor_reason_ = PlayoutReanchorReason::None;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_PLAYBACK_PLAYOUT_CONTROLLER_H
