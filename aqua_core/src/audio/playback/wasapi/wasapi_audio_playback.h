#ifndef AQUA_AUDIO_PLAYBACK_WASAPI_WASAPI_AUDIO_PLAYBACK_H
#define AQUA_AUDIO_PLAYBACK_WASAPI_WASAPI_AUDIO_PLAYBACK_H

#include "aqua/audio/playback/audio_playback.h"
#include "audio/public/wasapi/wasapi_lifecycle.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace aqua::audio::wasapi {

class WasapiAudioPlayback final : public AudioPlayback {
public:
    explicit WasapiAudioPlayback(AudioDeviceManager& device_manager);
    ~WasapiAudioPlayback() override;

    WasapiAudioPlayback(const WasapiAudioPlayback&) = delete;
    WasapiAudioPlayback& operator=(const WasapiAudioPlayback&) = delete;

    std::expected<void, AudioError> start(
        const AudioPlaybackConfig& config,
        AudioPlaybackCallback callback,
        AudioPlaybackEventCallback event_callback = { }) noexcept override;

    [[nodiscard]] bool is_running() const noexcept override;

    [[nodiscard]] bool has_pending_error() const noexcept override
    {
        return pending_error_.load(std::memory_order_acquire) != AudioError::None
            || error_dispatch_pending_.load(std::memory_order_acquire);
    }

    [[nodiscard]] AudioStreamInfo stream_info() const noexcept override;

    [[nodiscard]] StreamGeneration generation() const noexcept override
    {
        return generation_.load(std::memory_order_acquire);
    }

    void stop() noexcept override;

private:
    void audio_thread_main(
        std::string device_id,
        AudioPlaybackConfig config,
        std::shared_ptr<StreamStartState> start_state) noexcept;

    void audio_thread_main_impl(
        std::string device_id,
        AudioPlaybackConfig config,
        std::shared_ptr<StreamStartState> start_state);

    // generation 由 start() 在派生本线程时按值捕获：事件因此天然带上自己那条
    // 流的身份，与 AAudio 侧的 StreamSlot 对齐（WASAPI 的 event_thread_ 在
    // stop() 内 join，本不会跨流，但契约统一后 manager 的判别逻辑与平台无关）。
    void event_thread_main(StreamGeneration generation) noexcept;

    AudioDeviceManager& device_manager_;

    std::jthread audio_thread_;
    std::jthread event_thread_;

    AudioPlaybackCallback frame_callback_;

    AudioPlaybackEventCallback event_callback_;

    std::atomic<bool> running_ = false;
    std::atomic<AudioError> pending_error_ = AudioError::None;
    // 覆盖 pending_error_ 已被 event thread 取走、callback 尚未返回的窗口。
    // 只由 event thread 写 true/false，控制线程 acquire 读；RT 回调不碰它。
    std::atomic<bool> error_dispatch_pending_ = false;
    // 世代号必须是**单调**的：generation_counter_ 只增不减，generation_ 是
    // 「当前生效世代」（stop() 归零表示无流）。若共用一个原子并在 stop() 归零，
    // 下一次 start() 会重新发出同一个号，旧流的迟到事件就能冒充新流——正是
    // provenance 契约要防的事。
    std::atomic<StreamGeneration> generation_counter_ { kNoStreamGeneration };
    std::atomic<StreamGeneration> generation_ { kNoStreamGeneration };

    // stream_info() 原子缓存：audio 线程在 start 完成前写入（Initialize/
    // GetBufferSize 后回读一次），stop() join 后清零；任意线程 relaxed 读。
    std::atomic<std::uint32_t> info_sample_rate_ { 0 };
    std::atomic<std::uint32_t> info_channels_ { 0 };
    std::atomic<std::int32_t> info_performance_mode_ { 0 };
    std::atomic<std::uint32_t> info_frames_per_burst_ { 0 };
    std::atomic<std::uint32_t> info_buffer_frames_ { 0 };
    // 引擎周期界 + 混音格式（start 时一次性写入，同上面的约定）。
    std::atomic<std::uint32_t> info_engine_period_frames_ { 0 };
    std::atomic<std::uint32_t> info_engine_period_min_frames_ { 0 };
    std::atomic<std::uint32_t> info_engine_period_max_frames_ { 0 };
    std::atomic<std::uint32_t> info_engine_period_default_frames_ { 0 };
    std::atomic<std::uint32_t> info_engine_period_fundamental_frames_ { 0 };
    std::atomic<bool> info_engine_resampling_ { false };
    std::atomic<std::uint32_t> info_mix_sample_rate_ { 0 };
    std::atomic<std::uint32_t> info_mix_channels_ { 0 };
    // 事件到了但端点缓冲**已满**、无事可写而跳过渲染的次数。⚠️ 这**不是**
    // underrun：缓冲满说明设备还没消费完，我们跑在设备前面。真正的"迟到了"
    // 信号是 catchup_frames 偏大（见 info_catchup_frames_）。
    std::atomic<std::uint64_t> stats_empty_event_skips_ { 0 };
    std::atomic<std::uint32_t> info_catchup_frames_ { 0 }; // 上一次事件时可写帧数
    std::atomic<std::uint32_t> info_catchup_frames_max_ { 0 };
    // 回调开销：frame_callback_ 前后两次 steady_clock，**ns** 口径。
    // overruns = cost > 引擎周期 的次数（真正的"这一拍来不及"）。
    std::atomic<std::uint64_t> stats_callback_cost_ns_ { 0 };
    std::atomic<std::uint64_t> stats_callback_cost_max_ns_ { 0 };
    std::atomic<std::uint64_t> stats_callback_overruns_ { 0 };
    // 引擎周期换算成 ns（start 时算一次；0 = 未知）。**原子**：写方是 audio
    // 线程（start）与控制线程（stop 清零，join 之后），读方是 audio 线程的渲染
    // 循环；今天两者不重叠，但它是"一个会被诊断线程读到的量"的形状，按原子写更
    // 稳妥（下面的兄弟计数都是原子）。
    std::atomic<std::uint64_t> period_ns_ { 0 };
    // 端点 padding 的目标水位（帧；start 时由 buffer/周期/endpoint_padding_periods
    // 算一次）。渲染循环每拍据此决定写多少，而不是灌满。0 = 尚未解析。
    std::atomic<std::uint32_t> padding_target_frames_ { 0 };
    // IAudioClock（端点自报时钟）：start 后取一次延迟/频率，位置每 16 拍采一次。
    std::atomic<std::uint64_t> info_clock_latency_ns_ { 0 };
    std::atomic<std::uint64_t> info_clock_position_ticks_ { 0 };
    std::atomic<std::uint64_t> info_clock_frequency_hz_ { 0 };
    // 运行期统计（audio 线程写，stream_info() relaxed 读）：
    // callback 数 = 事件驱动的渲染趟数；padding = 每次渲染前 GetCurrentPadding
    // 的缓存（诊断线程不得跨线程调 COM，缓存即为此）。
    std::atomic<std::uint64_t> stats_callback_count_ { 0 };
    std::atomic<std::uint32_t> info_padding_frames_ { 0 };

    // device_id 为字符串，不能原子化：以 mutex 保护（诊断冷路径，无实时影响）。
    // 写入 = audio 线程 start 末尾；清零 = stop() join 后；读 = stream_info()。
    mutable std::mutex info_device_mutex_;
    AudioDeviceId info_device_id_;

    void* stop_event_ = nullptr;
    void* audio_event_ = nullptr;
    void* error_event_ = nullptr;
};

} // namespace aqua::audio::wasapi

#endif // AQUA_AUDIO_PLAYBACK_WASAPI_WASAPI_AUDIO_PLAYBACK_H
