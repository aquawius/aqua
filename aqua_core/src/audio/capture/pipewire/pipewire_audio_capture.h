#ifndef AQUA_AUDIO_CAPTURE_PIPEWIRE_PIPEWIRE_AUDIO_CAPTURE_H
#define AQUA_AUDIO_CAPTURE_PIPEWIRE_PIPEWIRE_AUDIO_CAPTURE_H

#include "aqua/audio/capture/audio_capture.h"

#include <atomic>
#include <pipewire/stream.h>
#include <spa/utils/hook.h>

struct pw_context;
struct pw_core;
struct pw_stream;
struct pw_thread_loop;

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
    [[nodiscard]] StreamGeneration generation() const noexcept override;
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
    AudioCaptureCallback block_callback_;
    AudioCaptureEventCallback event_callback_;
    AudioCaptureStateCallback state_callback_;
    AudioFormat format_ {};
    std::uint32_t frame_bytes_ = 0;
    AudioCaptureInfo info_ {};
    std::atomic<bool> running_ { false };
    std::atomic<bool> stopping_ { false };
    std::atomic<StreamGeneration> generation_ { kNoStreamGeneration };
    std::atomic<StreamGeneration> generation_counter_ { 0 };
    std::atomic<std::uint64_t> device_position_ { 0 };
    AudioCaptureState last_state_ = AudioCaptureState::Quiescent;
    bool loop_started_ = false;
    bool startup_done_ = false;
    bool startup_failed_ = false;
};

} // namespace aqua::audio::pipewire

#endif
