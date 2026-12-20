#include "audio/capture/pipewire/pipewire_audio_capture.h"

#include "aqua/audio/devices/audio_device_manager.h"
#include "aqua/logger/logger.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/audio/raw.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <expected>
#include <mutex>
#include <string>

namespace aqua::audio::pipewire {
namespace {

std::optional<spa_audio_format> spa_format(AudioEncoding encoding)
{
    switch (encoding) {
    case AudioEncoding::PCM_U8: return SPA_AUDIO_FORMAT_U8;
    case AudioEncoding::PCM_S16LE: return SPA_AUDIO_FORMAT_S16_LE;
    case AudioEncoding::PCM_S32LE: return SPA_AUDIO_FORMAT_S32_LE;
    case AudioEncoding::PCM_F32LE: return SPA_AUDIO_FORMAT_F32_LE;
    case AudioEncoding::PCM_S24LE:
    case AudioEncoding::INVALID: return std::nullopt;
    }
    return std::nullopt;
}

} // namespace

PipeWireAudioCapture::PipeWireAudioCapture(AudioDeviceManager& device_manager) noexcept
    : device_manager_(device_manager)
{
}

PipeWireAudioCapture::~PipeWireAudioCapture()
{
    stop();
}

std::expected<void, AudioError> PipeWireAudioCapture::start(
    const AudioCaptureConfig& config, AudioCaptureCallback block_callback,
    AudioCaptureEventCallback event_callback, AudioCaptureStateCallback state_callback) noexcept
{
    if (running_.load(std::memory_order_acquire)) return std::unexpected(AudioError::AlreadyRunning);
    if (!block_callback) return std::unexpected(AudioError::InvalidArgument);
    const AudioDeviceDirection direction = config.source == AudioCaptureSource::OUTPUT_LOOPBACK
        ? AudioDeviceDirection::OUTPUT : AudioDeviceDirection::INPUT;
    AudioFormat requested = config.format.value_or(AudioFormat { AudioEncoding::PCM_F32LE, 2, 48000 });
    if (!requested.is_valid()) return std::unexpected(AudioError::InvalidArgument);
    if (!spa_format(requested.encoding)) return std::unexpected(AudioError::FormatUnsupported);
    if (config.route.is_pinned()) {
        const auto resolved = device_manager_.resolve(direction, config.route.endpoint_request());
        if (!resolved) return std::unexpected(resolved.error());
    }

    try {
        static std::once_flag init_once;
        std::call_once(init_once, [] { pw_init(nullptr, nullptr); });
        block_callback_ = std::move(block_callback);
        event_callback_ = std::move(event_callback);
        state_callback_ = std::move(state_callback);
        format_ = requested;
        frame_bytes_ = format_.frame_bytes();
        device_position_.store(0, std::memory_order_relaxed);
        last_state_ = AudioCaptureState::Quiescent;
        stopping_.store(false, std::memory_order_release);
        startup_done_ = false;
        startup_failed_ = false;

        loop_ = pw_thread_loop_new("aqua-capture", nullptr);
        if (loop_ == nullptr) { teardown(); return std::unexpected(AudioError::BackendFailed); }
        context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
        if (context_ == nullptr) { teardown(); return std::unexpected(AudioError::BackendFailed); }
        core_ = pw_context_connect(context_, nullptr, 0);
        if (core_ == nullptr) {
            const auto error = (errno == EACCES || errno == EPERM)
                ? AudioError::PermissionDenied : AudioError::BackendFailed;
            teardown();
            return std::unexpected(error);
        }
        if (pw_thread_loop_start(loop_) < 0) { teardown(); return std::unexpected(AudioError::BackendFailed); }
        loop_started_ = true;

        pw_thread_loop_lock(loop_);
        pw_properties* properties = config.route.is_pinned()
            ? pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
                PW_KEY_MEDIA_ROLE, "Production", PW_KEY_TARGET_OBJECT,
                config.route.endpoint_request()->value().c_str(), nullptr)
            : pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
                PW_KEY_MEDIA_ROLE, "Production", nullptr);
        if (config.source == AudioCaptureSource::OUTPUT_LOOPBACK && properties != nullptr) {
            pw_properties_set(properties, PW_KEY_STREAM_CAPTURE_SINK, "true");
        }
        if (properties != nullptr) stream_ = pw_stream_new(core_, "Aqua capture", properties);
        if (stream_ == nullptr) {
            pw_thread_loop_unlock(loop_); teardown(); return std::unexpected(AudioError::BackendFailed);
        }

        static const pw_stream_events events {
            .version = PW_VERSION_STREAM_EVENTS,
            .destroy = nullptr,
            .state_changed = on_state_changed,
            .control_info = nullptr,
            .io_changed = nullptr,
            .param_changed = nullptr,
            .add_buffer = nullptr,
            .remove_buffer = nullptr,
            .process = on_process,
            .drained = nullptr,
            .command = nullptr,
            .trigger_done = nullptr,
        };
        pw_stream_add_listener(stream_, &listener_, &events, this);

        std::uint8_t pod_storage[1024] {};
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_storage, sizeof(pod_storage));
        spa_audio_info_raw raw {};
        raw.format = *spa_format(format_.encoding);
        raw.rate = format_.sample_rate;
        raw.channels = format_.channels;
        if (raw.channels > 0) raw.position[0] = SPA_AUDIO_CHANNEL_FL;
        if (raw.channels > 1) raw.position[1] = SPA_AUDIO_CHANNEL_FR;
        const spa_pod* params[] = { spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &raw) };
        if (params[0] == nullptr || pw_stream_connect(stream_, PW_DIRECTION_INPUT, PW_ID_ANY,
                static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS
                    | PW_STREAM_FLAG_RT_PROCESS), params, 1) < 0) {
            pw_thread_loop_unlock(loop_); teardown(); return std::unexpected(AudioError::BackendFailed);
        }

        timespec deadline {};
        (void)pw_thread_loop_get_time(loop_, &deadline, 5'000'000'000ll);
        int wait_result = 0;
        while (!startup_done_ && wait_result >= 0) wait_result = pw_thread_loop_timed_wait_full(loop_, &deadline);
        if (!startup_done_ || startup_failed_) {
            pw_thread_loop_unlock(loop_); teardown();
            return std::unexpected(wait_result == -ETIMEDOUT ? AudioError::DeviceUnavailable : AudioError::BackendFailed);
        }

        const auto generation = generation_counter_.fetch_add(1, std::memory_order_acq_rel) + 1;
        generation_.store(generation, std::memory_order_release);
        info_ = AudioCaptureInfo { format_, 0 };
        running_.store(true, std::memory_order_release);
        pw_thread_loop_unlock(loop_);
        log_debug_fmt("event=capture.started backend=pipewire generation={} source={} rate={} channels={}",
            generation, config.source == AudioCaptureSource::OUTPUT_LOOPBACK ? "loopback" : "input",
            format_.sample_rate, format_.channels);
        return {};
    } catch (...) {
        teardown();
        return std::unexpected(AudioError::BackendFailed);
    }
}

AudioCaptureInfo PipeWireAudioCapture::info() const noexcept { return info_; }
bool PipeWireAudioCapture::is_running() const noexcept { return running_.load(std::memory_order_acquire); }
StreamGeneration PipeWireAudioCapture::generation() const noexcept { return generation_.load(std::memory_order_acquire); }

void PipeWireAudioCapture::stop() noexcept
{
    stopping_.store(true, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    generation_.store(kNoStreamGeneration, std::memory_order_release);
    teardown();
    block_callback_ = {};
    event_callback_ = {};
    state_callback_ = {};
    frame_bytes_ = 0;
    format_ = {};
    info_ = {};
    stopping_.store(false, std::memory_order_release);
}

void PipeWireAudioCapture::teardown() noexcept
{
    if (loop_ != nullptr && loop_started_) {
        pw_thread_loop_lock(loop_);
        if (stream_ != nullptr) (void)pw_stream_disconnect(stream_);
        pw_thread_loop_unlock(loop_);
        pw_thread_loop_stop(loop_);
        loop_started_ = false;
    }
    if (stream_ != nullptr) { pw_stream_destroy(stream_); stream_ = nullptr; }
    if (core_ != nullptr) { pw_core_disconnect(core_); core_ = nullptr; }
    if (context_ != nullptr) { pw_context_destroy(context_); context_ = nullptr; }
    if (loop_ != nullptr) { pw_thread_loop_destroy(loop_); loop_ = nullptr; }
}

void PipeWireAudioCapture::on_state_changed(void* data, pw_stream_state, pw_stream_state state, const char*)
{
    auto& self = *static_cast<PipeWireAudioCapture*>(data);
    if (state == PW_STREAM_STATE_STREAMING) {
        self.startup_done_ = true;
    } else if (state == PW_STREAM_STATE_ERROR) {
        self.startup_done_ = true;
        self.startup_failed_ = true;
        self.running_.store(false, std::memory_order_release);
        if (!self.stopping_.load(std::memory_order_acquire)
            && self.generation() != kNoStreamGeneration && self.event_callback_) {
            self.event_callback_(AudioStreamEvent { .error = AudioError::DeviceDisconnected,
                .generation = self.generation() });
        }
    }
    if (self.loop_ != nullptr) pw_thread_loop_signal(self.loop_, false);
}

void PipeWireAudioCapture::on_process(void* data) noexcept
{
    auto& self = *static_cast<PipeWireAudioCapture*>(data);
    pw_buffer* buffer = self.stream_ != nullptr ? pw_stream_dequeue_buffer(self.stream_) : nullptr;
    if (buffer == nullptr || buffer->buffer == nullptr || buffer->buffer->n_datas == 0) return;
    spa_data& audio = buffer->buffer->datas[0];
    if (audio.data != nullptr && audio.chunk != nullptr && self.frame_bytes_ != 0
        && audio.chunk->stride == static_cast<std::int32_t>(self.frame_bytes_)
        && audio.chunk->offset <= audio.maxsize) {
        const auto bytes = std::min<std::size_t>(audio.chunk->size,
            audio.maxsize - audio.chunk->offset);
        const auto frames = bytes / self.frame_bytes_;
        const auto aligned_bytes = frames * self.frame_bytes_;
        if (frames != 0 && self.block_callback_) {
            const auto position = self.device_position_.fetch_add(frames, std::memory_order_relaxed);
            const AudioBlock block {
                .data = std::span<const std::byte>(static_cast<const std::byte*>(audio.data) + audio.chunk->offset,
                    aligned_bytes),
                .device_position = position,
                .qpc_ns = 0,
                .frames = static_cast<std::uint32_t>(frames),
                .flags = 0,
            };
            self.block_callback_(block);
            if (self.last_state_ != AudioCaptureState::Active) {
                self.last_state_ = AudioCaptureState::Active;
                if (self.state_callback_) self.state_callback_(AudioCaptureStateEvent {
                    .state = AudioCaptureState::Active, .gap_frames = 0, .generation = self.generation() });
            }
        }
    }
    (void)pw_stream_queue_buffer(self.stream_, buffer);
}

} // namespace aqua::audio::pipewire
