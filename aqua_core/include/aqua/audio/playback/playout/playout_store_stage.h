// store 播放分支：把"从 PlayoutController 取帧 →（可选）速率修正 → 交给设备"
// 抽成一个**可单测**的组件。
//
// 为什么要抽出来：这段代码跑在音频线程上，却因为 ClientRuntime 没有可注入的
// 播放后端而完全没有测试能碰到它。抽出来之后，identity 字节一致性、速率路径的
// 帧数、scratch 不足的回退、回退时的诊断累计，都可以在单测里直接构造。
//
// 语义约定（两条路径必须一致或明确不同）：
//   · rate_control = false：**逐字节直通**，frames_filled 就是 controller 报的值；
//   · rate_control = true ：每拍交付恰好 k 帧（重采样器补齐），frames_filled = k；
//   · 若源帧需求超出 scratch（不应发生的契约违例）：退回直通，记 overflow，
//     frames_filled 回到 controller 的值，且**所有诊断计数照常累计**。

#ifndef AQUA_AUDIO_PLAYBACK_PLAYOUT_STORE_STAGE_H
#define AQUA_AUDIO_PLAYBACK_PLAYOUT_STORE_STAGE_H

#include "aqua/audio/playback/playout/rate_actuator.h"
#include "aqua/audio/playback/playout/stream_resampler.h"
#include "aqua/config/audio_config.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace aqua::audio {

class PlayoutController;

struct StorePlaybackConfig {
    std::uint32_t frame_bytes = 0;
    std::uint32_t channels = 1;
    AudioEncoding encoding = AudioEncoding::PCM_F32LE;
    double packet_ms = 0.0; // 一槽多少毫秒（F / 采样率）
    std::uint32_t sample_rate = config::DEFAULT_AUDIO_SAMPLE_RATE; // lead_frames → ms 的换算
    bool rate_control = false;
    // 执行器配置整包透传（唯一真相来源 = ClientRuntime 的 config_.playout_rate_actuator）。
    // 只传 max_ratio 会让 store 路径静默忽略将来新增的调节项。
    RateActuatorConfig actuator { };
    std::uint32_t max_frames = 0; // 单拍最多多少帧（后端决定）
};

struct StorePlaybackResult {
    std::uint32_t frames_filled = 0;
    std::uint32_t silence_frames = 0;
    std::uint64_t missing_slots = 0;
    std::uint64_t marker_slots = 0;
    std::uint64_t late = 0;
    std::uint64_t out_of_window = 0;
    std::uint32_t plc_slots = 0;
    // PCM 时间域掩盖触及的槽数：missing 的子集，与 plc 互斥。cap 在槽中间截止时
    // 该槽仍计 1（剩余帧进 silence）。
    std::uint32_t fill_slots = 0;
    std::uint32_t plc_fail_slots = 0;
    std::uint32_t decode_fail_slots = 0;
    bool reanchor = false;
    std::uint64_t play_age_ns = 0;
};

class StorePlaybackStage final {
public:
    // controller 必须比本对象活得久（ClientRuntime 持有两者）。
    bool configure(PlayoutController& controller, const StorePlaybackConfig& config) noexcept;

    StorePlaybackResult pull(std::span<std::byte> output, std::uint64_t now_ns) noexcept;

    [[nodiscard]] bool configured() const noexcept { return controller_ != nullptr; }
    [[nodiscard]] std::uint64_t scratch_overflows() const noexcept { return overflows_; }
    [[nodiscard]] std::uint64_t saturated_pulls() const noexcept { return saturated_; }
    [[nodiscard]] double last_ratio() const noexcept
    {
        return last_ratio_.load(std::memory_order_relaxed);
    }
    // 诊断观测：速率环滤波水位与积分项（pull 线程写、诊断线程近似读）。
    [[nodiscard]] double bl_ewma() const noexcept
    {
        return diag_bl_ewma_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] double integral() const noexcept
    {
        return diag_integral_.load(std::memory_order_relaxed);
    }
    // 最近一拍速率环的控制动作（RateLoopState；passthrough 拍不更新）与
    // 该拍是否顶到限幅。RT 写、诊断线程 relaxed 近似读（同 last_ratio_ 口径），
    // 只用于 1s 快照的 TGT_APPLY 组，不反馈进控制。
    [[nodiscard]] RateLoopState rate_state() const noexcept
    {
        return static_cast<RateLoopState>(rate_state_.load(std::memory_order_relaxed));
    }
    [[nodiscard]] bool rate_saturated() const noexcept
    {
        return rate_saturated_.load(std::memory_order_relaxed);
    }
    // 最近一次速率路径 pull 实际使用的 dt（ms）。观测/单测用（虚拟钟 dt 断言）；
    // 直通/overflow 回退拍不更新。
    [[nodiscard]] double last_dt_ms() const noexcept { return last_dt_ms_; }
    // 单测用来构造"k×1.01 > scratch"那个真实会踩的场景。
    [[nodiscard]] std::size_t scratch_capacity_frames() const noexcept { return scratch_frames_; }

private:
    StorePlaybackResult passthrough(std::span<std::byte> output, std::uint64_t now_ns,
        bool feed_bl, RateLoopState loop_state) noexcept;

    PlayoutController* controller_ = nullptr;
    StorePlaybackConfig config_;
    RateActuator actuator_;
    StreamResampler resampler_;
    std::vector<std::byte> scratch_;
    std::size_t scratch_frames_ = 0;
    double accum_ = 0.0;
    // PI dt 时钟域 = 传入 now_ns；0 = 未播种哨兵，下一拍回标称 dt。
    std::uint64_t last_pull_ns_ = 0;
    double last_dt_ms_ = 0.0;
    std::uint64_t overflows_ = 0;
    std::uint64_t saturated_ = 0;
    static_assert(std::atomic<double>::is_always_lock_free,
        "playback diagnostic doubles must stay lock-free on the audio thread");
    std::atomic<double> last_ratio_ { 1.0 };
    std::atomic<double> diag_bl_ewma_ { 0.0 };
    std::atomic<double> diag_integral_ { 0.0 };
    // 最近一拍速率环动作与该拍饱和标志（RT 写、诊断读 → relaxed 原子）。
    std::atomic<std::uint8_t> rate_state_ { 0 }; // RateLoopState
    std::atomic<bool> rate_saturated_ { false };
    // 上一拍是否无内容态。进出该态时重置重采样器/预算/时钟，避免恢复首拍
    // 播出静默前残留的重采样器样本。
    bool was_no_content_ = false;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_PLAYBACK_PLAYOUT_STORE_STAGE_H
