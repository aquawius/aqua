#ifndef AQUA_RUNTIME_TIMELINE_JUMP_H
#define AQUA_RUNTIME_TIMELINE_JUMP_H

// 时间戳连续性观测（从 client_runtime arrival observer 抽出，便于单测）。
//
// 同一时间线内相邻 seq 的 RTP timestamp 差必须恰为 frame_count。seq 连续但
// ts 跳（delta != F）= 服务端时间线在此跳了。虚拟跳变 + 槽量化下，亚槽源跳变
// 也会满足"seq 连续、delta != F"，于是这条路径会误伤（p4b 零丢包 late_burst）。
//
// P0 阶段：检测到跳变仍请求 TimestampJump 重锚（保持现状，红测试据此成立）。
// P0.2：删除重锚动作，只保留计数——亚槽跳变交给速率环/掩盖处理。

#include "aqua/audio/playback/playout_controller.h"

#include <cstdint>

namespace aqua::runtime {

// 返回检测到的 timestamp 跳变增量（seq 连续且 delta != frame_count 时非零），
// 否则 0。检测到跳变时递增 ts_jumps 并请求 TimestampJump 重锚（P0.2 将删除动作）。
[[nodiscard]] inline std::uint32_t observe_timeline_jump(audio::PlayoutController* store,
    bool have_prev, std::uint16_t prev_seq, std::uint32_t prev_ts,
    std::uint16_t seq, std::uint32_t ts, std::uint32_t frame_count,
    std::uint64_t& ts_jumps) noexcept
{
    if (have_prev && seq == static_cast<std::uint16_t>(prev_seq + 1) && ts != prev_ts) {
        const auto delta = ts - prev_ts; // 无符号回绕即正确差值
        if (delta != frame_count) {
            ++ts_jumps;
            if (store != nullptr) {
                store->request_reanchor(seq, audio::PlayoutReanchorReason::TimestampJump);
            }
            return delta;
        }
    }
    return 0;
}

} // namespace aqua::runtime

#endif // AQUA_RUNTIME_TIMELINE_JUMP_H