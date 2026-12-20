#ifndef AQUA_AUDIO_PLAYBACK_PIPEWIRE_PIPEWIRE_AUDIO_PLAYBACK_H
#define AQUA_AUDIO_PLAYBACK_PIPEWIRE_PIPEWIRE_AUDIO_PLAYBACK_H

#include "aqua/audio/playback/audio_playback.h"

#include <atomic>
#include <spa/utils/hook.h>
#include <pipewire/stream.h>
#include <mutex>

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
    [[nodiscard]] StreamGeneration generation() const noexcept override;
    [[nodiscard]] AudioStreamInfo stream_info() const noexcept override;
    void stop() noexcept override;

private:
    static void on_state_changed(void* data, pw_stream_state old_state,
        pw_stream_state state, const char* error);
    static void on_process(void* data) noexcept;
    void teardown() noexcept;

    AudioDeviceManager& device_manager_;
    pw_thread_loop* loop_ = nullptr;
    pw_context* context_ = nullptr;
    pw_core* core_ = nullptr;
    pw_stream* stream_ = nullptr;
    spa_hook listener_ {};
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
    mutable std::mutex info_mutex_;
    AudioStreamInfo info_ {};
};

} // namespace aqua::audio::pipewire

#endif
