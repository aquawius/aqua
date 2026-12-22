#ifndef AQUA_AUDIO_PLAYBACK_PIPEWIRE_PIPEWIRE_AUDIO_PLAYBACK_H
#define AQUA_AUDIO_PLAYBACK_PIPEWIRE_PIPEWIRE_AUDIO_PLAYBACK_H

#include "aqua/audio/playback/audio_playback.h"

#include <atomic>
#include <mutex>
#include <pipewire/stream.h>
#include <spa/utils/hook.h>

struct pw_context;
struct pw_core;
struct pw_stream;
struct pw_thread_loop;

namespace aqua::audio::pipewire {

class PipeWireAudioPlayback final : public AudioPlayback {
public:
    explicit PipeWireAudioPlayback(AudioDeviceManager& device_manager) noexcept;
    ~PipeWireAudioPlayback() override;

    std::expected<void, AudioError> start(const AudioPlaybackConfig& config,
        AudioPlaybackCallback callback,
        AudioPlaybackEventCallback event_callback = {}) noexcept override;
    [[nodiscard]] bool is_running() const noexcept override;
    [[nodiscard]] bool has_pending_error() const noexcept override { return error_dispatch_pending_.load(std::memory_order_acquire); }
    [[nodiscard]] StreamGeneration generation() const noexcept override;
    [[nodiscard]] AudioStreamInfo stream_info() const noexcept override;
    void stop() noexcept override;

private:
    static void on_state_changed(void* data, pw_stream_state old_state,
        pw_stream_state state, const char* error);
    static void on_process(void* data) noexcept;
    static void on_core_error(void* data, uint32_t id, int seq, int res, const char* message);
    void fail_stream() noexcept;
    void teardown() noexcept;

    AudioDeviceManager& device_manager_;
    pw_thread_loop* loop_ = nullptr;
    pw_context* context_ = nullptr;
    pw_core* core_ = nullptr;
    pw_stream* stream_ = nullptr;
    spa_hook listener_ {};
    spa_hook core_listener_ {};
    bool core_listener_added_ = false;
    AudioPlaybackCallback callback_;
    AudioPlaybackEventCallback event_callback_;
    AudioFormat format_ {};
    std::uint32_t frame_bytes_ = 0;
    std::atomic<bool> running_ { false };
    std::atomic<StreamGeneration> generation_ { kNoStreamGeneration };
    std::atomic<StreamGeneration> generation_counter_ { 0 };
    bool loop_started_ = false;
    bool startup_done_ = false;
    bool startup_failed_ = false;
    std::atomic<bool> stopping_ { false };
    std::atomic<bool> error_dispatch_pending_ { false };
    std::atomic<std::uint64_t> callback_count_ { 0 };
    std::atomic<std::uint64_t> queue_errors_ { 0 };
    std::atomic<std::uint32_t> observed_frames_per_burst_ { 0 };
    std::atomic<std::uint32_t> observed_queued_frames_ { 0 };
    std::atomic<std::uint32_t> observed_catchup_frames_ { 0 };
    std::atomic<std::uint32_t> observed_catchup_frames_max_ { 0 };
    std::atomic<std::uint64_t> callback_cost_ns_ { 0 };
    std::atomic<std::uint64_t> callback_cost_max_ns_ { 0 };
    std::atomic<std::uint64_t> callback_overruns_ { 0 };
    std::atomic<std::uint64_t> observed_endpoint_latency_ns_ { 0 };
    std::atomic<std::uint64_t> observed_clock_position_ticks_ { 0 };
    std::atomic<std::uint64_t> observed_clock_frequency_hz_ { 0 };
    mutable std::mutex info_mutex_;
    AudioStreamInfo info_ {};
};

} // namespace aqua::audio::pipewire

#endif
