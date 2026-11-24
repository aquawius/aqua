#ifndef AQUA_AUDIO_PLAYBACK_PLAYOUT_TYPES_H
#define AQUA_AUDIO_PLAYBACK_PLAYOUT_TYPES_H

#include <cstdint>

namespace aqua::audio {

// Recover 状态机（pull 线程独占分类，每拍 O(1)，无锁/无分配）。
// 四态骨架；SourceSilence/DropToTarget/Resync 为扩展态。
// 量纲按 has_u64_media 分支：u64 走 exact BL=H−P，u16 保持槽基（hold 仅 u64）。
enum class PlayoutState : std::uint8_t {
    Prebuffer,    // 未开播（攒够 T 前）
    Content,      // 常规播放：P 每拍按设备请求帧数前进
    Conceal,      // Content 子态：已知洞 P<m 且 H>P，帧粒度掩盖继续前进
    Starved,      // 前沿无内容 H≤P（无 marker/OOW）：hold，P 完全不动
    SourceSilence, // marker 确认源静默：P 随 marker ratchet 单调前进（不是 hold）
    DropToTarget, // 高水位/OOW/卡死/hold 超时：P=clamp(H−T,first_available,H) 淡入
    Resync,       // generation/SSRC 变化：待控制线程编排 reset→Prebuffer（pull 只输出静音）
};

// DropToTarget 触发源细分。每个 drop_beat 触发源都写 last_drop_reason_
// （Starved 三支优先级 oow > stuck > hold；high_water；前向重锚覆盖初值）。
enum class DropReason : std::uint8_t {
    None = 0,
    HighWater = 1,        // BL_ewma > T + max(10ms, gap_p99) 持续≥2 拍
    StarvedOow = 2,       // Starved + 连续越窗
    StarvedStuck = 3,     // Starved + late 分数>0.5 + fill 增长
    HoldTimeout = 4,      // Starved hold 预算耗尽（含 marker 丢失转 hold 超时）
    ForwardReanchor = 5,  // H 冻结且 A 不可达 → 落点 A−T，re-prefill
};

// 当前掩盖 episode 的生成方式。一集只可能是一种：PCM 无解码器、Opus 有解码器，
// 两条路径互斥（不叠加）。测试/诊断用，不进快照。
enum class ConcealMode : std::uint8_t {
    None = 0,
    Pcm = 1,  // PcmConcealer：最近 10ms 真实模板循环 + 时间包络
    Opus = 2, // libopus decode_plc
};

[[nodiscard]] constexpr const char* conceal_mode_name(ConcealMode mode) noexcept
{
    switch (mode) {
    case ConcealMode::None:
        return "none";
    case ConcealMode::Pcm:
        return "pcm";
    case ConcealMode::Opus:
        return "opus";
    }
    return "unknown";
}

[[nodiscard]] constexpr const char* playout_drop_reason_name(DropReason reason) noexcept
{
    switch (reason) {
    case DropReason::None:
        return "none";
    case DropReason::HighWater:
        return "high_water";
    case DropReason::StarvedOow:
        return "starved_oow";
    case DropReason::StarvedStuck:
        return "starved_stuck";
    case DropReason::HoldTimeout:
        return "hold_timeout";
    case DropReason::ForwardReanchor:
        return "forward_reanchor";
    }
    return "unknown";
}

[[nodiscard]] constexpr const char* playout_state_name(PlayoutState state) noexcept
{
    switch (state) {
    case PlayoutState::Prebuffer:
        return "prebuffer";
    case PlayoutState::Content:
        return "content";
    case PlayoutState::Conceal:
        return "conceal";
    case PlayoutState::Starved:
        return "starved";
    case PlayoutState::SourceSilence:
        return "source_silence";
    case PlayoutState::DropToTarget:
        return "drop_to_target";
    case PlayoutState::Resync:
        return "resync";
    }
    return "unknown";
}

struct PlayoutPullResult {
    std::uint32_t frames_filled = 0;
    std::uint32_t silence_frames = 0;
    std::uint32_t missing_slots = 0;
    std::uint32_t marker_slots = 0;
    // PLC：成功掩盖的槽数 / 尝试了但失败（退回静音）的槽数。
    std::uint32_t plc_slots = 0;
    // PCM 填补顶替的槽数：missing 的子集，与 plc 互斥（PCM 走 fill、Opus 走 plc）。
    std::uint32_t fill_slots = 0;
    std::uint32_t plc_fail_slots = 0;
    std::uint32_t decode_fail_slots = 0; // 注入了 decoder 但解出的尺寸不对
    // 流重启后的收敛动作（与网络缺口重锚分开计数）。
    std::uint64_t stream_restart_reanchor = 0;
    std::uint32_t late = 0;
    std::uint32_t out_of_window = 0;
    bool reanchor = false;
    std::uint64_t epoch = 0;
    std::uint64_t play_age_ns = 0;
    std::uint32_t lead_slots = 0;
    // 媒体域 lead（帧）。ms 与槽都由它派生；策略层以后只用这个和 *_ms。
    std::uint64_t lead_frames = 0;
    // 开播那一刻的深度与为此跳过的槽数（整段会话内恒定，只用于诊断）。
    // 开播深度（帧）：与 lead_frames 同口径；槽值由帧派生。
    std::uint64_t start_lead_frames = 0;
    std::uint64_t start_skip_frames = 0;
    std::uint32_t start_lead_slots = 0; // 派生：ceil(start_lead_frames / F)
    std::uint32_t start_skip_slots = 0; // 派生：ceil(start_skip_frames / F)
    bool seeded = false;
    bool holding = false;
    // 本拍的 Recover 状态（holding 仍只表 prefill；Starved hold 看 state）。
    PlayoutState state = PlayoutState::Prebuffer;
    // 本拍 DropToTarget 跳过的帧数（0=非 drop 拍）；可用内容<T 落最早可用。
    std::uint64_t drop_frames = 0;
    bool fast_start = false;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_PLAYBACK_PLAYOUT_TYPES_H
