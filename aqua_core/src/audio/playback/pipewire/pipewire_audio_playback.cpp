#include "audio/playback/pipewire/pipewire_audio_playback.h"

#include "aqua/logger/logger.h"
#include <aqua/audio/devices/audio_device_manager.h>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/audio/raw.h>
#include <spa/utils/hook.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <expected>
#include <memory>
#include <string>
#include <utility>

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
    case AudioEncoding::INVALID:
        return std::nullopt;
    }
    return std::nullopt;
}

} // namespace

PipeWireAudioPlayback::PipeWireAudioPlayback(AudioDeviceManager& device_manager) noexcept
    : device_manager_(device_manager)
{
}

PipeWireAudioPlayback::~PipeWireAudioPlayback()
{
    stop();
}

std::expected<void, AudioError> PipeWireAudioPlayback::start(
    const AudioPlaybackConfig& config,
    AudioPlaybackCallback callback,
    AudioPlaybackEventCallback event_callback) noexcept
{
    if (running_.load(std::memory_order_acquire)) {
        return std::unexpected(AudioError::AlreadyRunning);
    }
    if (!callback || !config.format.is_valid()) {
        return std::unexpected(AudioError::InvalidArgument);
    }
    if (!spa_format(config.format.encoding).has_value()) {
        return std::unexpected(AudioError::FormatUnsupported);
    }

    try {
        static std::once_flag init_once;
        std::call_once(init_once, [] { pw_init(nullptr, nullptr); });
        if (config.route.is_pinned()) {
            const auto resolved = device_manager_.resolve(
                AudioDeviceDirection::OUTPUT, config.route.endpoint_request());
            if (!resolved) {
                return std::unexpected(resolved.error());
            }
        }

        callback_ = std::move(callback);
        event_callback_ = std::move(event_callback);
        format_ = config.format;
        frame_bytes_ = format_.frame_bytes();
        stopping_ = false;
        startup_done_ = false;
        startup_failed_ = false;

        loop_ = pw_thread_loop_new("aqua-playback", nullptr);
        if (loop_ == nullptr) {
            teardown();
            return std::unexpected(AudioError::BackendFailed);
        }
        context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
        if (context_ == nullptr) {
            teardown();
            return std::unexpected(AudioError::BackendFailed);
        }
        core_ = pw_context_connect(context_, nullptr, 0);
        if (core_ == nullptr) {
            const auto error = (errno == EACCES || errno == EPERM)
                ? AudioError::PermissionDenied
                : AudioError::BackendFailed;
            teardown();
            return std::unexpected(error);
        }
        if (pw_thread_loop_start(loop_) < 0) {
            teardown();
            return std::unexpected(AudioError::BackendFailed);
        }
        loop_started_ = true;

        pw_thread_loop_lock(loop_);
        pw_properties* properties = nullptr;
        if (config.route.is_pinned()) {
            const auto requested = config.route.endpoint_request();
            properties = pw_properties_new(
                PW_KEY_MEDIA_TYPE, "Audio",
                PW_KEY_MEDIA_CATEGORY, "Playback",
                PW_KEY_MEDIA_ROLE, "Music",
                PW_KEY_TARGET_OBJECT, requested->value().c_str(),
                nullptr);
        } else {
            properties = pw_properties_new(
                PW_KEY_MEDIA_TYPE, "Audio",
                PW_KEY_MEDIA_CATEGORY, "Playback",
                PW_KEY_MEDIA_ROLE, "Music",
                nullptr);
        }
        if (properties != nullptr) {
            stream_ = pw_stream_new(core_, "Aqua playback", properties);
        }
        if (stream_ == nullptr) {
            pw_thread_loop_unlock(loop_);
            teardown();
            return std::unexpected(AudioError::BackendFailed);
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
        // The hook object must outlive the stream listener.
        pw_stream_add_listener(stream_, &listener_, &events, this);

        std::uint8_t pod_storage[1024] {};
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_storage, sizeof(pod_storage));
        spa_audio_info_raw info {};
        info.format = *spa_format(config.format.encoding);
        info.rate = config.format.sample_rate;
        info.channels = config.format.channels;
        if (info.channels > 0) info.position[0] = SPA_AUDIO_CHANNEL_FL;
        if (info.channels > 1) info.position[1] = SPA_AUDIO_CHANNEL_FR;
        const spa_pod* params[] = {
            spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info),
        };
        if (params[0] == nullptr
            || pw_stream_connect(stream_, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                   static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT
                       | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS),
                   params, 1) < 0) {
            pw_thread_loop_unlock(loop_);
            teardown();
            return std::unexpected(AudioError::BackendFailed);
        }

        timespec deadline {};
        (void)pw_thread_loop_get_time(loop_, &deadline, 5'000'000'000ll);
        int wait_result = 0;
        while (!startup_done_ && wait_result >= 0) {
            wait_result = pw_thread_loop_timed_wait_full(loop_, &deadline);
        }
        const bool started = startup_done_ && !startup_failed_;
        if (!started) {
            pw_thread_loop_unlock(loop_);
            teardown();
            return std::unexpected(wait_result == -ETIMEDOUT
                    ? AudioError::DeviceUnavailable
                    : AudioError::BackendFailed);
        }

        const auto generation = generation_counter_.fetch_add(1, std::memory_order_acq_rel) + 1;
        generation_.store(generation, std::memory_order_release);
        running_.store(true, std::memory_order_release);
        {
            std::lock_guard lock(info_mutex_);
            info_ = {};
            info_.backend = AudioStreamInfo::Backend::PipeWire;
            info_.sample_rate = format_.sample_rate;
            info_.channels = format_.channels;
            info_.engine_resampling = true;
            info_.mix_sample_rate = 48000;
            info_.mix_channels = 2;
        }
        pw_thread_loop_unlock(loop_);
        log_debug_fmt("event=playback.started backend=pipewire generation={} rate={} channels={} encoding={}",
            generation, format_.sample_rate, format_.channels,
            static_cast<unsigned>(format_.encoding));
        return {};
    } catch (...) {
        teardown();
        return std::unexpected(AudioError::BackendFailed);
    }
}

bool PipeWireAudioPlayback::is_running() const noexcept
{
    return running_.load(std::memory_order_acquire);
}

StreamGeneration PipeWireAudioPlayback::generation() const noexcept
{
    return generation_.load(std::memory_order_acquire);
}

AudioStreamInfo PipeWireAudioPlayback::stream_info() const noexcept
{
    std::lock_guard lock(info_mutex_);
    return info_;
}

void PipeWireAudioPlayback::stop() noexcept
{
    stopping_ = true;
    running_.store(false, std::memory_order_release);
    generation_.store(kNoStreamGeneration, std::memory_order_release);
    teardown();
    callback_ = {};
    event_callback_ = {};
    frame_bytes_ = 0;
    format_ = {};
    {
        std::lock_guard lock(info_mutex_);
        info_ = {};
    }
    stopping_ = false;
}

void PipeWireAudioPlayback::teardown() noexcept
{
    if (loop_ != nullptr && loop_started_) {
        pw_thread_loop_lock(loop_);
        if (stream_ != nullptr) {
            (void)pw_stream_disconnect(stream_);
        }
        pw_thread_loop_unlock(loop_);
        pw_thread_loop_stop(loop_);
        loop_started_ = false;
    }
    if (stream_ != nullptr) {
        pw_stream_destroy(stream_);
        stream_ = nullptr;
    }
    if (core_ != nullptr) {
        pw_core_disconnect(core_);
        core_ = nullptr;
    }
    if (context_ != nullptr) {
        pw_context_destroy(context_);
        context_ = nullptr;
    }
    if (loop_ != nullptr) {
        pw_thread_loop_destroy(loop_);
        loop_ = nullptr;
    }
}

void PipeWireAudioPlayback::on_state_changed(void* data, pw_stream_state,
    pw_stream_state state, const char*)
{
    auto& self = *static_cast<PipeWireAudioPlayback*>(data);
    if (state == PW_STREAM_STATE_STREAMING) {
        self.startup_done_ = true;
    } else if (state == PW_STREAM_STATE_ERROR) {
        self.startup_done_ = true;
        self.startup_failed_ = true;
        self.running_.store(false, std::memory_order_release);
        if (!self.stopping_ && self.generation() != kNoStreamGeneration && self.event_callback_) {
            self.event_callback_(AudioStreamEvent {
                .error = AudioError::DeviceDisconnected,
                .generation = self.generation(),
            });
        }
    }
    if (self.loop_ != nullptr) {
        pw_thread_loop_signal(self.loop_, false);
    }
}

void PipeWireAudioPlayback::on_process(void* data) noexcept
{
    auto& self = *static_cast<PipeWireAudioPlayback*>(data);
    if (self.stream_ == nullptr) return;
    pw_buffer* pw_buffer = pw_stream_dequeue_buffer(self.stream_);
    if (pw_buffer == nullptr || pw_buffer->buffer == nullptr
        || pw_buffer->buffer->n_datas == 0) {
        return;
    }
    spa_data& audio_data = pw_buffer->buffer->datas[0];
    if (audio_data.data == nullptr || audio_data.chunk == nullptr || self.frame_bytes_ == 0) {
        (void)pw_stream_queue_buffer(self.stream_, pw_buffer);
        return;
    }

    const auto capacity = static_cast<std::size_t>(audio_data.maxsize);
    const auto capacity_frames = capacity / self.frame_bytes_;
    const auto requested_frames = pw_buffer->requested == 0
        ? capacity_frames
        : std::min<std::size_t>(capacity_frames, pw_buffer->requested);
    const auto requested_bytes = requested_frames * self.frame_bytes_;
    auto* output = static_cast<std::byte*>(audio_data.data);
    std::memset(output, 0, requested_bytes);
    if (self.callback_) {
        (void)self.callback_(std::span<std::byte>(output, requested_bytes));
    }
    audio_data.chunk->offset = 0;
    audio_data.chunk->stride = static_cast<std::int32_t>(self.frame_bytes_);
    audio_data.chunk->size = static_cast<std::uint32_t>(requested_bytes);
    pw_buffer->size = requested_frames;
    (void)pw_stream_queue_buffer(self.stream_, pw_buffer);
}

} // namespace aqua::audio::pipewire
