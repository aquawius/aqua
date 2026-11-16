#ifndef AQUA_RUNTIME_TIMELINE_JUMP_H
#define AQUA_RUNTIME_TIMELINE_JUMP_H

// 时间戳连续性观测（从 client_runtime arrival observer 抽出，便于单测）。
//
// 同一时间线内相邻 seq 的 RTP timestamp 差必须恰为 frame_count。seq 连续但
// ts 跳（delta != F）= 服务端时间线在此跳了。虚拟跳变 + 槽量化下，亚槽源跳变
// 也会满足"seq 连续、delta != F"。
//
// P0.2：**只观测，不再请求重锚**。亚槽跳变是量化伪影，重锚它会误伤（p4b 零丢包
// late_burst）；交给速率环/掩盖处理。真正的"seq 连续但 ts 大幅跳"（设备切换）
// 由 P1 的源时钟跟踪/Resync 统一处理。这里保留计数供诊断。

#include <cstdint>

namespace aqua::runtime {

// 返回检测到的 timestamp 跳变增量（seq 连续且 delta != frame_count 时非零），
// 否则 0。检测到跳变时递增 ts_jumps（仅观测，不触发任何播放动作）。
// P1.0a：prev_seq/seq 是 u64 媒体帧序号，`seq == prev+1` 语义不变（u64 下
// 天然跨 wrap，不再需要 u16 回绕算术）。
[[nodiscard]] inline std::uint32_t observe_timeline_jump(
    bool have_prev, std::uint64_t prev_seq, std::uint32_t prev_ts,
    std::uint64_t seq, std::uint32_t ts, std::uint32_t frame_count,
    std::uint64_t& ts_jumps) noexcept
{
    if (have_prev && seq == prev_seq + 1 && ts != prev_ts) {
        const auto delta = ts - prev_ts; // 无符号回绕即正确差值
        if (delta != frame_count) {
            ++ts_jumps;
            return delta;
        }
    }
    return 0;
}

} // namespace aqua::runtime

#endif // AQUA_RUNTIME_TIMELINE_JUMP_H