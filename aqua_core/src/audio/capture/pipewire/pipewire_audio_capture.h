#ifndef AQUA_AUDIO_CAPTURE_PIPEWIRE_PIPEWIRE_AUDIO_CAPTURE_H
#define AQUA_AUDIO_CAPTURE_PIPEWIRE_PIPEWIRE_AUDIO_CAPTURE_H

#include "aqua/audio/capture/audio_capture.h"

#include <atomic>
#include <cstddef>
#include <mutex>
#include <pipewire/stream.h>
#include <spa/utils/hook.h>

struct pw_context;
struct pw_core;
struct pw_data_loop;
struct pw_loop;
struct pw_stream;
struct pw_thread_loop;
struct spa_loop;
struct spa_source;

namespace aqua::audio::pipewire {

class PipeWireAudioCapture final : public AudioCapture {
public:
    explicit PipeWireAudioCapture(AudioDeviceManager& device_manager) noexcept;
    ~PipeWireAudioCapture() override;

    std::expected<void, AudioError> start(const AudioCaptureConfig& config,
        AudioCaptureCallback block_callback,
        AudioCaptureEventCallback event_callback = {},
        AudioCaptureStateCallback state_callback = {}) noexcept override;
    [[nodiscard]] AudioCaptureInfo info() const noexcept override;
    [[nodiscard]] bool is_running() const noexcept override;
    [[nodiscard]] bool has_pending_error() const noexcept override { return error_dispatch_pending_.load(std::memory_order_acquire); }
    [[nodiscard]] AudioCaptureStats stats() const noexcept override;
    [[nodiscard]] StreamGeneration generation() const noexcept override;
    void stop() noexcept override;

private:
    static void on_state_changed(void* data, pw_stream_state old_state,
        pw_stream_state state, const char* error);
    static void on_process(void* data) noexcept;
    static void on_core_error(void* data, uint32_t id, int seq, int res, const char* message);
    static void on_idle_timer(void* data, uint64_t expirations) noexcept;
    static int create_idle_timer(spa_loop* loop, bool async, uint32_t seq,
        const void* data, std::size_t size, void* user_data) noexcept;
    static int destroy_idle_timer(spa_loop* loop, bool async, uint32_t seq,
        const void* data, std::size_t size, void* user_data) noexcept;
    void handle_idle_tick() noexcept;
    void finish_quiescent_episode(std::uint64_t now_ns) noexcept;
    void fail_stream() noexcept;
    void teardown() noexcept;

    AudioDeviceManager& device_manager_;
    pw_thread_loop* loop_ = nullptr;
    pw_context* context_ = nullptr;
    pw_core* core_ = nullptr;
    pw_stream* stream_ = nullptr;
    pw_data_loop* data_loop_handle_ = nullptr;
    pw_loop* data_loop_ = nullptr;
    spa_source* idle_timer_ = nullptr;
    spa_hook listener_ {};
    spa_hook core_listener_ {};
    bool core_listener_added_ = false;
    AudioCaptureCallback block_callback_;
    AudioCaptureEventCallback event_callback_;
    AudioCaptureStateCallback state_callback_;
    AudioFormat format_ {};
    std::uint32_t frame_bytes_ = 0;
    mutable std::mutex info_mutex_;
    AudioCaptureInfo info_ {};
    std::atomic<bool> running_ { false };
    std::atomic<bool> stopping_ { false };
    std::atomic<bool> error_dispatch_pending_ { false };
    std::atomic<std::uint64_t> audio_events_ { 0 };
    std::atomic<std::uint64_t> callbacks_ { 0 };
    std::atomic<std::uint64_t> captured_frames_ { 0 };
    std::atomic<std::uint64_t> captured_bytes_ { 0 };
    std::atomic<std::uint32_t> packet_frames_last_ { 0 };
    std::atomic<std::uint32_t> packet_frames_min_ { 0 };
    std::atomic<std::uint32_t> packet_frames_max_ { 0 };
    std::atomic<StreamGeneration> generation_ { kNoStreamGeneration };
    std::atomic<StreamGeneration> generation_counter_ { 0 };
    std::atomic<std::uint64_t> device_position_ { 0 };
    std::atomic<std::uint64_t> position_epoch_ { 1 };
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
    // Idle/timer state is owned by the stream data loop (process + timer callbacks
    // run on the same loop thread), kept atomic for diagnostics reads.
    std::atomic<AudioCaptureState> capture_state_ { AudioCaptureState::Active };
    std::atomic<std::uint64_t> last_packet_steady_ns_ { 0 };
    std::atomic<std::uint64_t> last_end_qpc_ns_ { 0 };
    std::atomic<bool> quiescent_ { false };
    std::atomic<std::uint64_t> quiescent_events_ { 0 };
    std::atomic<std::uint64_t> quiescent_ms_ { 0 };
    std::atomic<std::uint64_t> quiescent_since_ms_ { 0 };
    std::atomic<std::uint64_t> max_quiescent_ms_ { 0 };
    std::atomic<std::uint64_t> last_resume_gap_frames_ { 0 };
    bool loop_started_ = false;
    bool startup_done_ = false;
    bool startup_failed_ = false;
};

} // namespace aqua::audio::pipewire

#endif
