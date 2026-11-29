#ifndef AQUA_AUDIO_PLAYBACK_AAUDIO_AUDIO_PLAYBACK_H
#define AQUA_AUDIO_PLAYBACK_AAUDIO_AUDIO_PLAYBACK_H

// AAudio 回放后端（Android）。
//
// 设计决议见 doc/android.md §3：
//   - 格式协商：请求 server 契约格式；open 后回读实际配置，编码/声道必须
//     一致（字节布局硬约束），采样率允许系统 SRC（水位机制吸收漂移）；
//   - LOW_LATENCY/NONE + SHARED 由 AudioPlaybackConfig::low_latency 选择，
//     framesPerCallback 自适应（0 = 设备原生 burst）；
//   - data callback 内禁止 close（AAudio 死锁）：错误路径只返回
//     AAUDIO_CALLBACK_RESULT_STOP，close 由控制线程 stop() 执行；
//   - error callback 发布 pending error（原子，供 data callback 观察后 STOP）
//     并即时投递 event callback（与 WASAPI 事件线程对等）：运行期错误必须
//     立刻进入 ClientRuntime 的错误驱动恢复，否则流死后无人感知
//     （JB 打满、永久静音）。
//
// 流归属（generation）：本实例被 PlaybackManager 复用跨越多次 stop/start，
// 而 AAudio 的 error callback **不与 close() 同步**（close 只保证 data
// callback 已返回），所以「上一条流的迟到讣告」是真实存在的。
// data callback 的 user_data 指向 per-stream StreamSlot，close 返回后即可释放；
// error callback 的 user_data 只是 generation 整数令牌，绝不解引用 StreamSlot。
// 它用 (AAudioStream*, generation) 从注册表取 shared_ptr<StreamState>，从而
// 既不访问裸 self，也不受 slot 或播放器析构影响。注册表项在 stop 前撤销，
// 已取到状态的在线回调靠 active 门控静默丢弃。
//
// 线程模型：AAudio 内部 realtime 线程驱动 data callback（本类不创建音频
// 线程）；stop() 保证 data callback 退出后才返回。error callback 是非 RT 线程，
// 只访问 shared state，不拿播放器锁、不调用 stop/close。

#include "aqua/audio/audio_stream_event.h"
#include "aqua/audio/playback/audio_playback.h"
#include "audio/playback/aaudio/aaudio_stream_state.h"

#include <aaudio/AAudio.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace aqua::audio::aaudio {

class AAudioAudioPlayback final : public AudioPlayback {
public:
    explicit AAudioAudioPlayback(AudioDeviceManager& device_manager);
    ~AAudioAudioPlayback() override;

    AAudioAudioPlayback(const AAudioAudioPlayback&) = delete;
    AAudioAudioPlayback& operator=(const AAudioAudioPlayback&) = delete;

    std::expected<void, AudioError> start(
        const AudioPlaybackConfig& config,
        AudioPlaybackCallback callback,
        AudioPlaybackEventCallback event_callback = { }) noexcept override;

    [[nodiscard]] bool is_running() const noexcept override;

    [[nodiscard]] bool has_pending_error() const noexcept override
    {
        std::lock_guard lock(state_mutex_);
        return current_state_ != nullptr
            && (current_state_->pending_error.load(std::memory_order_acquire) != AudioError::None
                || current_state_->error_dispatch_pending.load(std::memory_order_acquire));
    }

    [[nodiscard]] bool dispatch_pending_error() noexcept override
    {
        std::shared_ptr<detail::StreamState> state;
        {
            std::lock_guard lock(state_mutex_);
            state = current_state_;
        }
        return state != nullptr && state->dispatch_pending_error();
    }

    [[nodiscard]] AudioStreamInfo stream_info() const noexcept override;

    [[nodiscard]] StreamGeneration generation() const noexcept override;

    void stop() noexcept override;

private:
    // data callback 上下文：帧几何 + 应用回调。由所属 StreamSlot 持有。
    struct CallbackContext {
        AudioPlaybackCallback callback;
        // 帧几何（open 后回读，回调内只读）
        std::uint32_t frame_bytes = 0;
        // 数字静音字节（U8=0x80，其余=0x00；config.format.silence_byte()）
        std::byte silence_byte { 0 };
    };

    // 每条流的 data callback 上下文；error callback 不使用该槽位。
    struct StreamSlot {
        // self 只供 data callback 使用；AAudioStream_close 同步等待 data callback，
        // 因此 close 返回后释放 slot 不晚于任何 self 访问。error callback 不使用它。
        AAudioAudioPlayback* self = nullptr;
        StreamGeneration generation = kNoStreamGeneration;
        detail::StreamState* state = nullptr;
        std::shared_ptr<CallbackContext> context;
    };

    static aaudio_data_callback_result_t on_data_callback(
        AAudioStream* stream, void* user_data, void* audio_data, int32_t num_frames) noexcept;

    static void on_error_callback(
        AAudioStream* stream, void* user_data, aaudio_result_t error) noexcept;

    // data callback（RT）兜底：只操作 slot 所属 state 的原子字段，不拿锁、
    // 不分配、不派发事件。事件由 error callback 或控制线程 stop() 投递。
    void report_fatal_rt(const StreamSlot& slot, AudioError error) noexcept;

    AudioDeviceManager& device_manager_;

    AAudioStream* stream_ = nullptr;

    // ---- 流身份 ----
    // generation_counter_ 单调递增，永不回绕复用。current_state_ 由控制线程
    // 与查询线程通过 state_mutex_ 访问；RT/error callback 只持有 StreamState，
    // 不访问本播放器。stop() 先 retire + 移除注册表项，再 close data stream。
    std::atomic<StreamGeneration> generation_counter_ { kNoStreamGeneration };
    std::unique_ptr<StreamSlot> current_slot_;
    std::shared_ptr<detail::StreamState> current_state_;
    mutable std::mutex state_mutex_;

    // stream_info() 原子缓存：start() 在控制线程写入（open 后回读一次），
    // stop() 清零；任意线程 relaxed 读，近似一致性满足诊断用途。
    std::atomic<std::uint32_t> info_sample_rate_ { 0 };
    std::atomic<std::uint32_t> info_channels_ { 0 };
    std::atomic<std::int32_t> info_performance_mode_ { 0 };
    std::atomic<std::uint32_t> info_frames_per_burst_ { 0 };
    std::atomic<std::uint32_t> info_buffer_capacity_ { 0 };
    // 真实 buffer size（帧）：AAudio 的输出延迟由它决定（capacity 只是天花板）。
    std::atomic<std::uint32_t> info_buffer_size_ { 0 };
    // 累计写入帧数：与设备已播位置相减 = 输出缓冲里压了多少帧（输出侧延迟地板）。
    // AAudio 回调线程累加，诊断线程读。
    std::atomic<std::uint64_t> stats_frames_written_ { 0 };
    // 输出缓冲里压了多少帧：由 data callback 在**采样时刻就地相减**后写入
    // （写入数 − 设备已播位置）。分开相减会放大陈旧偏差，故在采样点算好再存。
    // 0 = 尚未取到。
    std::atomic<std::uint32_t> info_output_buffering_frames_ { 0 };
    // 运行期统计（data callback 线程写，stream_info() relaxed 读）：
    // callback 数每 data callback 递增；xrun 每 64 次回调采样一次
    // AAudioStream_getXRunCount（RT 上节流，避免每次回调做 native 调用）。
    std::atomic<std::uint64_t> stats_callback_count_ { 0 };
    std::atomic<std::uint64_t> stats_xrun_count_ { 0 };
    // 回调开销：frame_callback 前后两次 steady_clock，ns 口径。
    // overruns = cost > burst 时长 的次数（这一拍来不及）。
    std::atomic<std::uint64_t> stats_callback_cost_ns_ { 0 };
    std::atomic<std::uint64_t> stats_callback_cost_max_ns_ { 0 };
    std::atomic<std::uint64_t> stats_callback_overruns_ { 0 };
    std::atomic<std::uint64_t> stats_period_ns_ { 0 }; // burst 时长（start 时算一次）

    // 实际输出设备回读（"android:N"；doc/devices_and_switching.md §8.4）：
    // 字符串不能原子化，mutex 保护诊断冷路径。
    mutable std::mutex info_device_mutex_;
    std::string info_device_id_;
};

} // namespace aqua::audio::aaudio

#endif // AQUA_AUDIO_PLAYBACK_AAUDIO_AUDIO_PLAYBACK_H
