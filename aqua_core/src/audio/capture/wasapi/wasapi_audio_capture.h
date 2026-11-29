#ifndef AQUA_AUDIO_CAPTURE_WASAPI_WASAPI_AUDIO_CAPTURE_H
#define AQUA_AUDIO_CAPTURE_WASAPI_WASAPI_AUDIO_CAPTURE_H

#include "aqua/audio/capture/audio_capture.h"
#include "aqua/config/audio_config.h"
#include "audio/public/wasapi/wasapi_lifecycle.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace aqua::audio::wasapi {

// ---- 事件饥饿检测（只检测，不补偿）----
// loopback endpoint 在最后一个 render client 退出后可能进入 quiescence，audio event
// 不再触发；切歌等 render 流重建期间 engine 也可能反复 signal event 但不产出 packet。
// 20ms 超时是**探测器**：发现"超过阈值没有真实 packet"后只上报 Quiescent 状态，
// 绝不合成样本。时间轴推进归 CaptureTimeline，接收端欠载归播放窗口的掩盖。
// 20ms ≈ 2 个 loopback 周期（shared engine 默认 10ms），是唤醒/探测粒度；
// INPUT 采集走设备最小周期（本机 7ms）时约 3 个 period —— 只会更保守。
constexpr DWORD kCaptureEventTimeoutMs = aqua::config::WASAPI_CAPTURE_EVENT_TIMEOUT_MS;
// 连续两个探测周期没有真实 packet 才判定 quiescent：单次超时可能只是调度抖动。
constexpr std::uint32_t kQuiescentAfterMs
    = 2 * aqua::config::WASAPI_CAPTURE_EVENT_TIMEOUT_MS;

class WasapiAudioCapture final : public AudioCapture {
public:
    explicit WasapiAudioCapture(AudioDeviceManager& device_manager);
    ~WasapiAudioCapture() override;

    WasapiAudioCapture(const WasapiAudioCapture&) = delete;
    WasapiAudioCapture& operator=(const WasapiAudioCapture&) = delete;

    std::expected<void, AudioError> start(
        const AudioCaptureConfig& config,
        AudioCaptureCallback frame_callback,
        AudioCaptureEventCallback event_callback,
        AudioCaptureStateCallback state_callback) noexcept override;

    [[nodiscard]] AudioCaptureInfo info() const noexcept override;
    [[nodiscard]] bool is_running() const noexcept override;

    [[nodiscard]] bool has_pending_error() const noexcept override
    {
        return pending_error_.load(std::memory_order_acquire) != AudioError::None
            || error_dispatch_pending_.load(std::memory_order_acquire);
    }
    [[nodiscard]] AudioCaptureStats stats() const noexcept override;

    [[nodiscard]] StreamGeneration generation() const noexcept override
    {
        return generation_.load(std::memory_order_acquire);
    }

    void stop() noexcept override;

private:
    void audio_thread_main(
        std::string device_id,
        AudioCaptureConfig config,
        std::shared_ptr<StreamStartState> start_state) noexcept;

    void audio_thread_main_impl(
        std::string device_id,
        AudioCaptureConfig config,
        std::shared_ptr<StreamStartState> start_state);

    // generation 由 start() 在派生本线程时按值捕获，事件因此天然带上自己那条
    // 流的身份（对称 WasapiAudioPlayback / AAudio 的 provenance 契约）。
    void event_thread_main(StreamGeneration generation) noexcept;

#ifdef _WIN32
    HANDLE stop_event_ = nullptr;
    HANDLE audio_event_ = nullptr;
    HANDLE error_event_ = nullptr;
#endif

    AudioDeviceManager& device_manager_;
    AudioCaptureInfo info_;
    // info_ 由音频线程在启动成功路径写入（每次 restart 一次），任意线程经 info() 读取。
    // AudioCaptureInfo 是 POD（AudioFormat + uint32），但跨线程的非原子读写在 C++ 模型下
    // 仍是数据竞争。用互斥保护：写侧是启动路径（非 RT 热循环），读侧是诊断轮询，
    // 锁成本可忽略。（注：此处曾用 info_ready_ release/acquire 配对同步，但它只在
    // 读到 true 时建立 happens-before，restart 窗口内读到旧值的读者与写者依然竞争——
    // 已删除，勿加回。）
    mutable std::mutex info_mutex_;

    std::atomic<bool> running_ { false };
    std::atomic<AudioError> pending_error_ { AudioError::None };
    std::atomic<bool> error_dispatch_pending_ { false };
    // 世代号必须单调：generation_counter_ 只增不减，generation_ 是「当前生效
    // 世代」（stop() 归零表示无流）。共用一个原子会让 stop/start 循环重新发出
    // 同一个号，旧流的迟到事件即可冒充新流（见 WasapiAudioPlayback 同名注释）。
    std::atomic<StreamGeneration> generation_counter_ { kNoStreamGeneration };
    std::atomic<StreamGeneration> generation_ { kNoStreamGeneration };

    std::atomic<std::uint64_t> audio_events_ { 0 };
    std::atomic<std::uint64_t> packet_queries_ { 0 };
    std::atomic<std::uint64_t> packet_empty_ { 0 };
    std::atomic<std::uint64_t> packets_ready_ { 0 };
    std::atomic<std::uint64_t> get_buffer_success_ { 0 };
    std::atomic<std::uint64_t> callbacks_ { 0 };
    std::atomic<std::uint64_t> silent_callbacks_ { 0 };
    // 事件饥饿检测（仅音频线程写，stats() 跨线程读，relaxed）：只记录"没有真实
    // 数据"的事实，不记录任何合成输出（backend 不制造样本）。
    std::atomic<std::uint64_t> quiescent_events_ { 0 };
    std::atomic<std::uint64_t> quiescent_ms_ { 0 };
    std::atomic<std::uint64_t> last_resume_gap_frames_ { 0 };
    std::atomic<AudioCaptureState> capture_state_ { AudioCaptureState::Active };

    // ---- 吞吐量 / packet 形状（仅音频线程写，stats() 跨线程 relaxed 读）----
    std::atomic<std::uint64_t> captured_frames_ { 0 };
    std::atomic<std::uint64_t> captured_bytes_ { 0 };
    std::atomic<std::uint32_t> packet_frames_last_ { 0 };
    // 最小值以 UINT32_MAX 作为"无样本"哨兵：真实 packet 帧数不可能达到该值。
    std::atomic<std::uint32_t> packet_frames_min_ { (std::numeric_limits<std::uint32_t>::max)() };
    std::atomic<std::uint32_t> packet_frames_max_ { 0 };

    // ---- quiescence 形状 ----
    // quiescent_since_ms_：当前这一轮的起点（steady_clock epoch ms）；0 = 当前
    // 未处于 quiescent。stats() 据此推导 current_quiescent_ms，无需在实时循环里
    // 每轮写原子。max_quiescent_ms_ 在每轮结束时更新。
    std::atomic<std::uint64_t> quiescent_since_ms_ { 0 };
    std::atomic<std::uint64_t> max_quiescent_ms_ { 0 };

    // ---- 引擎断流信号 ----
    // AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY：引擎重建渲染流、后续音频与之前不
    // 连续（切歌的典型场景，xrun 的潜在来源）。成簇触发，单行日志数不出次数，
    // 因此进原子计数与诊断快照。
    std::atomic<std::uint64_t> data_discontinuity_events_ { 0 };

    // First/last valid timestamp pair in the current capture-position epoch. The audio
    // thread is the sole writer; snapshots read relaxed atomics. A boundary clears the
    // validity bit before the next valid packet establishes a new pair. Explicit validity
    // is required because device_position == 0 can be a real first sample position.
    std::atomic<std::uint64_t> position_epoch_ { 0 };
    std::atomic<bool> has_position_sample_ { false };
    std::atomic<std::uint64_t> position_invalid_events_ { 0 };
    std::atomic<std::uint64_t> first_device_position_ { 0 };
    std::atomic<std::uint64_t> last_device_position_ { 0 };
    std::atomic<std::uint64_t> first_qpc_ns_ { 0 };
    std::atomic<std::uint64_t> last_qpc_ns_ { 0 };
    std::atomic<std::uint64_t> first_position_captured_frames_ { 0 };
    std::atomic<std::uint64_t> last_position_captured_frames_ { 0 };
    std::atomic<std::uint64_t> first_position_steady_ns_ { 0 };
    std::atomic<std::uint64_t> last_position_steady_ns_ { 0 };

    AudioCaptureCallback frame_callback_;
    AudioCaptureEventCallback event_callback_;
    AudioCaptureStateCallback state_callback_;

    std::jthread audio_thread_;
    std::jthread event_thread_;
};

} // namespace aqua::audio::wasapi

#endif // AQUA_AUDIO_CAPTURE_WASAPI_WASAPI_AUDIO_CAPTURE_H
