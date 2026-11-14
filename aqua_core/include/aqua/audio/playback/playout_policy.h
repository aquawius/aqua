#ifndef AQUA_AUDIO_PLAYBACK_PLAYOUT_POLICY_H
#define AQUA_AUDIO_PLAYBACK_PLAYOUT_POLICY_H

// 播放策略 v0——刻意只有两个判断，且**单独成文件**。
//
// 存在理由：P2.1 要把 TargetController / JitterEstimator 接进来做自适应 target 与
// 水位带。如果这些判断今天散落在 PlayoutController 里，P2.1 就会退化成"状态机塞回
// controller"。先把边界立起来，接的时候只换实现，不动时钟与存储。
//
// 本切片只做：
//   1. 起步 prefill：攒够 initial_target_ms 才开始推进播放头；
//   2. 重锚判定：连续越窗达到阈值时给出"要重锚"。
//
// 明确不做（P2.1）：自适应 target、水位带、hold/FILL/DROP 的完整状态机。

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace aqua::audio {


// 一次 playback callback 的几何地板（槽）：callback 帧数 + 一个 10ms 采集块，
// 折成槽后向上取整。target 低于它必然每拍抽空，所以它是策略层无条件的下限。
// 粗槽 codec（包时长 ≥ 9ms，典型 Opus）再多留一槽：一次修正就是一槽，在 30ms
// 缓冲里占三分之一，任何单槽摆动都会碰到兜底线。
[[nodiscard]] constexpr std::uint32_t geometric_floor_slots(std::uint32_t pull_frames,
    std::uint32_t frame_count, std::uint32_t sample_rate) noexcept
{
    if (pull_frames == 0 || frame_count == 0) {
        return 0;
    }
    std::uint64_t block_frames = frame_count;
    if (sample_rate != 0) {
        block_frames = static_cast<std::uint64_t>(sample_rate) / 100;
        if (block_frames == 0) {
            block_frames = 1;
        }
    }
    const std::uint64_t total_frames
        = static_cast<std::uint64_t>(pull_frames) + block_frames;
    const std::uint64_t total_slots = (total_frames + frame_count - 1) / frame_count;
    const bool coarse_slot = sample_rate != 0 && frame_count * 1000 >= sample_rate * 9;
    return static_cast<std::uint32_t>(total_slots + (coarse_slot ? 1u : 0u));
}

enum class PlayoutReanchorReason : std::uint8_t {
    None = 0,
    // 连续到达被 store 判为 OutOfWindow：时间线已经跳到窗口之外。
    OutOfWindowBurst,
    // 序列连续、但 RTP timestamp 的增量不等于 frame_count：服务端在两条包之间
    // 推进了媒体时间（采集换设备时 CaptureTimeline 会把墙钟空洞补进时间戳）。
    // 这种情况**不会**被判 OutOfWindow（序列是连续的、包也是准时的），于是旧实现
    // 把空洞两侧的音频直接拼起来播——那声"咔"就是这么来的。
    TimestampJump,
    // 连续到达被 store 判为 Late：发送端的媒体时钟落在本地播放头后面。
    // 典型来源是"采集长停顿"——发送端按 architecture.md §7 冻结媒体时钟、恢复后
    // 从原处继续，而接收端在停顿期间已经按设备节奏把播放头推进过去了。
    // 恢复动作是**后退重锚**：播放头回到"最新已见 - target"处，丢掉停顿期间
    // 积压的旧音频，重新以目标深度对齐到发送端的连续时间线。
    LateBurst,
};

[[nodiscard]] constexpr const char* playout_reanchor_reason_name(
    PlayoutReanchorReason reason) noexcept
{
    switch (reason) {
    case PlayoutReanchorReason::None:
        return "none";
    case PlayoutReanchorReason::OutOfWindowBurst:
        return "out_of_window";
    case PlayoutReanchorReason::TimestampJump:
        return "timestamp_jump";
    case PlayoutReanchorReason::LateBurst:
        return "late_burst";
    }
    return "unknown";
}

struct PlayoutPolicyConfig {
    // 起步前要攒够的槽数。P2.0 由外部注入（JB 的起步 target = max(min_target,
    // 几何地板 + 1)）；P2.1 会换成自适应的值。
    // 起步门槛（毫秒）：攒够这么多音频才开始推进播放头。由 runtime 注入
    // （= JB 起步 target × packet_ms）；默认 30 ms 只服务产品装配，测试必须显式给值。
    double initial_target_ms = 30.0;
    // 连续多少个到达被判为越窗才判定"时间线跳了"。太小会被网络抖动误触发，
    // 太大会让播放器在错误的时间线上多播一段静音。
    std::uint32_t reanchor_after_rejects = 3;
    // 重锚冷却（按 pull 计）。跳变之后 arrival 流要过一段时间才在新时间线上稳定；
    // 这段时间里消费者可能又一次越过 floor，若不去抖就会连跳（实测出现过 epoch=3）。
    // 每次跳变都是一次可闻的时间线断裂，所以宁可压制、计数，也不要连跳。
    // 56 ms ≈ 8 个 336 帧 callback。**按墙钟差**计算：按"拍"计数在 100 ms
    // callback 的设备上 8 拍 = 800 ms，同一份配置语义会随设备变。
    double reanchor_cooldown_ms = 56.0;
    // 连续 PLC 上限。数据依据（60 s Opus，F=480，与无缺口参考比 SNR）：
    //   缺口 1 包 23.9 dB、2 包 15.4 dB、4 包 6.7 dB、8 包 2.4 dB（静音 = 0 dB）。
    // 拐点在 4 与 8 之间：4 包仍可用，8 包已接近静音。取 5 是"比 4 略宽松、
    // 但远未到 8 的无意义区"的折中；若要更保守可取 4。与 JB 的 concealment 上限一致。
    // 连续掩盖的**时长**上限（毫秒）。<= 0 = 关闭 PLC（缺口直接静音）。
    // 50 ms 依据：Opus 缺口 SNR（1/2/4/8 个 10 ms 包 = 23.9/15.4/6.7/2.4 dB，静音 0 dB），
    // 拐点在 4 与 8 包之间；50 ms 在 10 ms ptime 下是 5 包、5 ms 下是 10 包，与 ptime 解耦。
    double max_plc_ms = 50.0;
    // PCM 缺槽填补（无解码器时的"掩盖"）。毫秒，<= 0 = 关闭（回到静音）。
    // 与 Opus 的 max_plc_ms 是**同一语义**（最多连续掩盖多久），只是实现不同：
    // Opus 用解码器外推，PCM 用"重复上一槽 + 衰减 + 衔接淡化"。默认与 max_plc_ms 同值。
    double pcm_fill_ms = 50.0;
    // 弥合长度（毫秒）：槽缝与恢复点的淡化长度。1.33 ms ≈ 48 kHz 下 64 帧，
    // 与 JB 的 splice_xf=64 同量级（听感已被验证过的量级）。
    double pcm_fade_ms = 1.33;
    // 一批到达的粒度（毫秒）：一个采集块在 PCM 上切出 2-3 个包、Opus 上 1 个包。
    // 目标水位必须能扛过"一个块没有新包"，否则结构性欠载。
    //
    // 实测（2026-11-11，60 s，本机 WASAPI 事件驱动采集，PCM F=175）：
    //   audio{pkt=...} 在 50 个采样点里有 48 个是 336 帧 = 7.0 ms（稳态），
    //   另 2 个是启动后头两秒的 480 帧 = 10.0 ms（端点缓冲填满时），
    //   即观测到的**上界**是 10.0 ms。
    //
    // 取上界而不是众数：本字段的语义是"相邻两次推送之间最长空档"的上界。播放头前
    // 真正握着的音频是 target - packet = jitter + block；若取 7，干净链路（tail≈1 ms）
    // 只剩 8 ms 余量，而 10 ms 采集周期的设备一次空档就是 10 ms——贴边欠载。480 帧
    // 也不是噪声：设备切换/恢复时同样会出现，而那正是最需要余量的时刻。
    // 另外这个常数编译进 Windows 与 Android 的全局默认，336 是本机的低延迟周期；
    // 若要按设备取值，应由服务端把采集周期通告到控制面，而不是调低这个全局常数。
    double capture_block_ms = 10.0;
    // stall 项的上限（毫秒）。理由：stall_peak 是"恢复风险已经发生"的信号，
    // 不是稳态延迟要求——孤立的一次大停顿不该买下十几槽的长期延迟。
    // 44 ms = JB 的 12 槽 @3.65 ms，照搬它的上限而不是另造一个。
    double stall_cap_ms = 44.0;
    // 流中断判定：相邻两次 pull 间隔超过这个值就认为流停过（设备切换/重启）。
    // 100 ms 远大于正常 callback 周期（5-20 ms），又短于用户可感知的断音。
    std::uint32_t restart_gap_ms = 100;
    // 恢复时 lead 超过 target 这么多**毫秒**才动手——小超出交给速率执行器。
    // 15 ms ≈ 旧实现 4 个 3.65 ms 槽；按毫秒表达后与 codec 的 ptime 解耦。
    double restart_lead_ms = 15.0;
    // 连续 Late 持续多久才判"播放头结构性地领先于发送端"并后退重锚。
    // 必须按毫秒：它是"多久没有一包能追上播放头"的时间尺度，不能随 ptime 变。
    // 100 ms 远大于任何网络抖动批次（抖动批次里的 Late 是瞬时的），又短于用户
    // 能忍受的"恢复后还在静音"的时间。<= 0 = 关闭（测试/诊断用）。
    double late_reanchor_ms = 100.0;
    // 动态 target 的**下界**（槽）。定义：
    //   "target 只需覆盖实测抖动 + 余量"，所以稳态允许回落到与 JB 同一水平。
    //   取几何地板（ceil(一次 callback 要消耗的槽数)）：再低就必然每拍抽空。
    //   0 = 用公式下限 block_ms + packet_ms（不再回退起步值）。
    // 动态 target 的下界（毫秒）。**0 = 公式下限 block_ms + packet_ms**：
    // target 的意义是"覆盖实测抖动 + 一个到达块 + 一个包的相位余量"，不是
    // "永远不低于开播时那个值"。非 0 时按给定值兜底（例如几何地板）。
    double target_floor_ms = 0.0;
    // 实际生效的重锚冷却：去抖的目的是"让到达流在新时间线上稳定下来"，而稳定需要
    // 几个 **callback 周期**，不是几个固定毫秒。100 ms callback 的设备上一次 pull 就
    // 跨过 56 ms，固定值等于没有冷却。EWMA 未建立（第一拍）时退回固定下限。
    [[nodiscard]] double effective_cooldown_ms(double pull_interval_ewma_ms) const noexcept
    {
        if (pull_interval_ewma_ms <= 0.0) {
            return reanchor_cooldown_ms;
        }
        return std::max(reanchor_cooldown_ms, 2.0 * pull_interval_ewma_ms);
    }
    [[nodiscard]] std::uint32_t target_packets(double packet_ms) const noexcept
    {
        if (packet_ms <= 0.0) {
            return 1u;
        }
        // 0 表示"不预填充"（测试与"立即开播"的配置需要它）；正数才钳到至少 1 包。
        if (initial_target_ms <= 0.0) {
            return 0u;
        }
        const auto packets = static_cast<std::uint32_t>(std::ceil(initial_target_ms / packet_ms));
        return std::max(1u, packets);
    }
    // target 的毫秒公式（单一真相：controller 也调它）。
    //   jitter = max(tail, min(stall, stall_cap))   ← 两项取 max，相加会重复计
    //   target = jitter + block + packet，钳在 [floor, capacity/2]
    [[nodiscard]] double target_ms_for(double tail_p99_ms, double stall_peak_ms,
        double block_ms, double packet_ms, double capacity_ms) const noexcept
    {
        if (packet_ms <= 0.0) {
            return 0.0;
        }
        const auto stall_ms = std::min(stall_peak_ms, stall_cap_ms);
        const auto jitter_ms = std::max(tail_p99_ms, stall_ms);
        const auto lo_ms = target_floor_ms > 0.0 ? target_floor_ms : block_ms + packet_ms;
        // 上限只该防"设定值顶到窗口边缘"，不参与"该缓冲多深"的判断。留两包余量：
        // 让 push 的 arrival - floor >= capacity 判定不因一两个迟到包就触发 OutOfWindow——
        // 重锚是兜底，不该被设定值挤出来。stall_cap_ms 仍是绝对 44（两者语义不同）。
        const auto hi_ms = std::max(lo_ms, capacity_ms - 2.0 * packet_ms);
        return std::clamp(jitter_ms + block_ms + packet_ms, lo_ms, hi_ms);
    }
    // 允许的连续 PLC 包数。<= 0 = 关闭（不是"允许 1 包"）。
    [[nodiscard]] std::uint32_t max_plc_packets(double packet_ms) const noexcept
    {
        if (packet_ms <= 0.0 || max_plc_ms <= 0.0) {
            return 0u;
        }
        return std::max(1u,
            static_cast<std::uint32_t>(std::floor(max_plc_ms / packet_ms)));
    }
};

class PlayoutPolicy final {
public:
    explicit PlayoutPolicy(PlayoutPolicyConfig config = { }) noexcept
        : config_(config)
    {
    }

    [[nodiscard]] const PlayoutPolicyConfig& config() const noexcept { return config_; }

    void set_initial_target_ms(double ms) noexcept { config_.initial_target_ms = ms; }

    // target 的下限（毫秒）：引擎几何变化后由 runtime 校正（只影响设定值）。
    void set_target_floor_ms(double ms) noexcept
    {
        if (ms > 0.0) {
            config_.target_floor_ms = ms;
        }
    }

    // 起步判定：**只约束开始，不约束继续**。
    //
    // started=true 之后必须无条件返回 true。"highest < playhead"（播放头跑到了
    // 最高已接受序号之前）不是停止条件——那意味着此刻没有新包，应该继续输出静音
    // 并推进时间线，而不是把播放头冻住。冻住会让会话永久静音且时间线不再前进
    // （双线程测试实测：6000 次调用里 5923 次 holding）。
    [[nodiscard]] bool ready_to_play(bool seeded, bool started,
        std::uint64_t buffered_packets, std::uint64_t target_packets) const noexcept
    {
        if (!seeded) {
            return false;
        }
        if (started) {
            return true;
        }
        return buffered_packets >= target_packets;
    }

    // 连续越窗是否已经构成"时间线跳变"。只认连续计数，单次抖动不触发。
    [[nodiscard]] PlayoutReanchorReason reanchor_reason(
        std::uint32_t consecutive_out_of_window) const noexcept
    {
        if (consecutive_out_of_window >= config_.reanchor_after_rejects) {
            return PlayoutReanchorReason::OutOfWindowBurst;
        }
        return PlayoutReanchorReason::None;
    }

    // 连续 Late 是否已经说明"播放头结构性地领先于发送端"（而不是偶发乱序）。
    [[nodiscard]] std::uint32_t late_reanchor_packets(double packet_ms) const noexcept
    {
        if (packet_ms <= 0.0 || config_.late_reanchor_ms <= 0.0) {
            return 0;
        }
        return std::max(1u,
            static_cast<std::uint32_t>(std::ceil(config_.late_reanchor_ms / packet_ms)));
    }

    [[nodiscard]] PlayoutReanchorReason late_reanchor_reason(std::uint32_t consecutive_late,
        double packet_ms) const noexcept
    {
        const auto threshold = late_reanchor_packets(packet_ms);
        if (threshold != 0 && consecutive_late >= threshold) {
            return PlayoutReanchorReason::LateBurst;
        }
        return PlayoutReanchorReason::None;
    }

private:
    PlayoutPolicyConfig config_;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_PLAYBACK_PLAYOUT_POLICY_H
