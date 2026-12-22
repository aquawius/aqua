#include "audio/playback/pipewire/pipewire_audio_playback.h"

#include "audio/devices/pipewire/pipewire_common.h"
#include "aqua/logger/logger.h"
#include "aqua/util/steady_time.h"
#include <aqua/audio/devices/audio_device_manager.h>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/audio/raw.h>
#include <spa/utils/hook.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <expected>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace aqua::audio::pipewire {

namespace {

std::uint64_t pw_delay_to_ns(std::int64_t delay, spa_fraction rate) noexcept
{
    if (delay <= 0 || rate.num == 0 || rate.denom == 0) return 0;
    const long double ns = static_cast<long double>(delay)
        * static_cast<long double>(rate.num) * 1'000'000'000.0L
        / static_cast<long double>(rate.denom);
    if (!(ns > 0.0L)) return 0;
    constexpr auto kMax = static_cast<long double>(
        (std::numeric_limits<std::uint64_t>::max)());
    if (ns >= kMax) return (std::numeric_limits<std::uint64_t>::max)();
    return static_cast<std::uint64_t>(ns);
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
    if (!to_spa_format(config.format.encoding).has_value()) {
        return std::unexpected(AudioError::FormatUnsupported);
    }

    try {
        ensure_pipewire_initialized();
        const auto resolved = device_manager_.resolve(
            AudioDeviceDirection::OUTPUT, config.route.endpoint_request());
        if (!resolved) return std::unexpected(resolved.error());

        const auto latency_frames = resolve_latency_frames(config.format, config.frames_per_buffer);
        const auto latency = latency_fraction(latency_frames, config.format.sample_rate);
        callback_ = std::move(callback);
        event_callback_ = std::move(event_callback);
        format_ = config.format;
        frame_bytes_ = format_.frame_bytes();
        stopping_ = false;
        error_dispatch_pending_.store(false, std::memory_order_release);
        callback_count_.store(0, std::memory_order_relaxed);
        queue_errors_.store(0, std::memory_order_relaxed);
        observed_frames_per_burst_.store(0, std::memory_order_relaxed);
        observed_queued_frames_.store(0, std::memory_order_relaxed);
        observed_catchup_frames_.store(0, std::memory_order_relaxed);
        observed_catchup_frames_max_.store(0, std::memory_order_relaxed);
        callback_cost_ns_.store(0, std::memory_order_relaxed);
        callback_cost_max_ns_.store(0, std::memory_order_relaxed);
        callback_overruns_.store(0, std::memory_order_relaxed);
        observed_endpoint_latency_ns_.store(0, std::memory_order_relaxed);
        observed_clock_position_ticks_.store(0, std::memory_order_relaxed);
        observed_clock_frequency_hz_.store(0, std::memory_order_relaxed);
        startup_done_ = false;
        startup_failed_ = false;

        loop_ = pw_thread_loop_new("aqua-playback", nullptr);
        if (loop_ == nullptr) {
            stop();
            return std::unexpected(AudioError::BackendFailed);
        }
        context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
        if (context_ == nullptr) {
            stop();
            return std::unexpected(AudioError::BackendFailed);
        }
        core_ = pw_context_connect(context_, nullptr, 0);
        if (core_ == nullptr) {
            const auto error = (errno == EACCES || errno == EPERM)
                ? AudioError::PermissionDenied
                : AudioError::BackendFailed;
            stop();
            return std::unexpected(error);
        }
        if (pw_thread_loop_start(loop_) < 0) {
            stop();
            return std::unexpected(AudioError::BackendFailed);
        }
        loop_started_ = true;

        pw_thread_loop_lock(loop_);
        static const pw_core_events core_events = [] {
            pw_core_events events {};
            events.version = PW_VERSION_CORE_EVENTS;
            events.error = on_core_error;
            return events;
        }();
        pw_core_add_listener(core_, &core_listener_, &core_events, this);
        core_listener_added_ = true;
        pw_properties* properties = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio",
            PW_KEY_MEDIA_CATEGORY, "Playback",
            PW_KEY_MEDIA_ROLE, "Music",
            nullptr);
        if (properties == nullptr) {
            pw_thread_loop_unlock(loop_);
            stop();
            return std::unexpected(AudioError::BackendFailed);
        }
        pw_properties_set(properties, PW_KEY_NODE_LATENCY, latency.c_str());
        // Bind the endpoint resolved at start even for follow-system routes;
        // the manager owns later default changes via restart. This mirrors the
        // resolved endpoint reported in stream_info().device_id.
        pw_properties_set(properties, PW_KEY_TARGET_OBJECT, resolved->id.value().c_str());
        pw_properties_set(properties, "node.dont-fallback", "true");
        pw_properties_set(properties, PW_KEY_NODE_DONT_RECONNECT, "true");
        stream_ = pw_stream_new(core_, "Aqua playback", properties);
        if (stream_ == nullptr) {
            pw_thread_loop_unlock(loop_);
            stop();
            return std::unexpected(AudioError::BackendFailed);
        }

        static const pw_stream_events events = [] {
            pw_stream_events value {};
            value.version = PW_VERSION_STREAM_EVENTS;
            value.state_changed = on_state_changed;
            value.process = on_process;
            return value;
        }();
        // The hook object must outlive the stream listener.
        pw_stream_add_listener(stream_, &listener_, &events, this);

        std::uint8_t pod_storage[1024] {};
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_storage, sizeof(pod_storage));
        spa_audio_info_raw info {};
        info.format = *to_spa_format(config.format.encoding);
        info.rate = config.format.sample_rate;
        info.channels = config.format.channels;
        if (info.channels == 1) info.position[0] = SPA_AUDIO_CHANNEL_MONO;
        else if (info.channels == 2) {
            info.position[0] = SPA_AUDIO_CHANNEL_FL;
            info.position[1] = SPA_AUDIO_CHANNEL_FR;
        } else info.flags = SPA_AUDIO_FLAG_UNPOSITIONED;
        const spa_pod* params[] = {
            spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info),
        };
        if (params[0] == nullptr
            || pw_stream_connect(stream_, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                   static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT
                       | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS),
                   params, 1) < 0) {
            pw_thread_loop_unlock(loop_);
            stop();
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
            stop();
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
            info_.performance_mode = AudioStreamInfo::kPerformanceNone;
            info_.frames_per_burst = latency_frames;
            info_.engine_period_frames = latency_frames;
            // Snapshot the selected endpoint so the manager can follow changes
            // to the system default. PipeWire does not expose the mix format here.
            info_.device_id = resolved->id;
        }
        pw_thread_loop_unlock(loop_);
        log_debug_fmt("event=playback.started backend=pipewire generation={} rate={} channels={} encoding={} latency_frames={}",
            generation, format_.sample_rate, format_.channels,
            static_cast<unsigned>(format_.encoding), latency_frames);
        return {};
    } catch (...) {
        stop();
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
    AudioStreamInfo info {};
    try {
        std::lock_guard lock(info_mutex_);
        info = info_;
    } catch (...) {
        return { };
    }
    const auto burst = observed_frames_per_burst_.load(std::memory_order_relaxed);
    if (burst != 0) {
        info.frames_per_burst = burst;
        info.engine_period_frames = burst;
    }
    info.output_buffering_frames = observed_queued_frames_.load(std::memory_order_relaxed);
    info.current_padding_frames = info.output_buffering_frames;
    info.callback_count = callback_count_.load(std::memory_order_relaxed);
    info.xrun_count = queue_errors_.load(std::memory_order_relaxed);
    info.empty_event_skips = 0;
    info.catchup_frames = observed_catchup_frames_.load(std::memory_order_relaxed);
    info.catchup_frames_max = observed_catchup_frames_max_.load(std::memory_order_relaxed);
    info.callback_cost_ns = callback_cost_ns_.load(std::memory_order_relaxed);
    info.callback_cost_max_ns = callback_cost_max_ns_.load(std::memory_order_relaxed);
    info.callback_overruns = callback_overruns_.load(std::memory_order_relaxed);
    info.endpoint_latency_ns = observed_endpoint_latency_ns_.load(std::memory_order_relaxed);
    info.clock_position_ticks = observed_clock_position_ticks_.load(std::memory_order_relaxed);
    info.clock_frequency_hz = observed_clock_frequency_hz_.load(std::memory_order_relaxed);
    return info;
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
    callback_count_.store(0, std::memory_order_relaxed);
    queue_errors_.store(0, std::memory_order_relaxed);
    observed_frames_per_burst_.store(0, std::memory_order_relaxed);
    observed_queued_frames_.store(0, std::memory_order_relaxed);
    observed_catchup_frames_.store(0, std::memory_order_relaxed);
    observed_catchup_frames_max_.store(0, std::memory_order_relaxed);
    callback_cost_ns_.store(0, std::memory_order_relaxed);
    callback_cost_max_ns_.store(0, std::memory_order_relaxed);
    callback_overruns_.store(0, std::memory_order_relaxed);
    observed_endpoint_latency_ns_.store(0, std::memory_order_relaxed);
    observed_clock_position_ticks_.store(0, std::memory_order_relaxed);
    observed_clock_frequency_hz_.store(0, std::memory_order_relaxed);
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
    if (core_listener_added_) {
        spa_hook_remove(&core_listener_);
        core_listener_added_ = false;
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

void PipeWireAudioPlayback::on_state_changed(void* data, pw_stream_state old_state,
    pw_stream_state state, const char*)
{
    auto& self = *static_cast<PipeWireAudioPlayback*>(data);
    if (state == PW_STREAM_STATE_STREAMING) {
        self.startup_done_ = true;
    } else if (state == PW_STREAM_STATE_ERROR
        || (state == PW_STREAM_STATE_UNCONNECTED && old_state != PW_STREAM_STATE_UNCONNECTED
            && !self.stopping_.load(std::memory_order_acquire))) {
        self.startup_done_ = true;
        self.startup_failed_ = true;
        self.fail_stream();
    }
    if (self.loop_ != nullptr) {
        pw_thread_loop_signal(self.loop_, false);
    }
}

void PipeWireAudioPlayback::on_core_error(void* data, uint32_t, int, int, const char*)
{
    auto& self = *static_cast<PipeWireAudioPlayback*>(data);
    self.startup_done_ = true;
    self.startup_failed_ = true;
    self.fail_stream();
    if (self.loop_ != nullptr) pw_thread_loop_signal(self.loop_, false);
}

void PipeWireAudioPlayback::fail_stream() noexcept
{
    const auto current = generation();
    const bool notify = running_.load(std::memory_order_acquire)
        && !stopping_.load(std::memory_order_acquire) && current != kNoStreamGeneration;
    if (notify) error_dispatch_pending_.store(true, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    if (notify && event_callback_) {
        event_callback_(AudioStreamEvent { .error = AudioError::DeviceDisconnected, .generation = current });
    }
    if (notify) error_dispatch_pending_.store(false, std::memory_order_release);
}

void PipeWireAudioPlayback::on_process(void* data) noexcept
{
    auto& self = *static_cast<PipeWireAudioPlayback*>(data);
    if (self.stream_ == nullptr) return;
    pw_buffer* pw_buffer = pw_stream_dequeue_buffer(self.stream_);
    if (pw_buffer == nullptr) return;
    if (pw_buffer->buffer == nullptr || pw_buffer->buffer->n_datas == 0) {
        (void)pw_stream_queue_buffer(self.stream_, pw_buffer);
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
    const auto burst = requested_frames <= (std::numeric_limits<std::uint32_t>::max)()
        ? static_cast<std::uint32_t>(requested_frames)
        : 0u;
    self.observed_frames_per_burst_.store(burst, std::memory_order_relaxed);
    if (burst != 0) {
        self.observed_catchup_frames_.store(burst, std::memory_order_relaxed);
        auto current_max = self.observed_catchup_frames_max_.load(std::memory_order_relaxed);
        while (burst > current_max
            && !self.observed_catchup_frames_max_.compare_exchange_weak(current_max, burst,
                std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
    }
    auto* output = static_cast<std::byte*>(audio_data.data);
    const bool active = self.is_running() && !self.stopping_.load(std::memory_order_acquire);
    std::size_t produced = 0;
    if (active && self.callback_) {
        self.callback_count_.fetch_add(1, std::memory_order_relaxed);
        const auto callback_started = util::steady_now_ns();
        produced = std::min<std::size_t>(requested_frames,
            self.callback_(std::span<std::byte>(output, requested_bytes)));
        const auto callback_ended = util::steady_now_ns();
        const auto callback_cost = callback_ended >= callback_started
            ? callback_ended - callback_started : 0;
        self.callback_cost_ns_.store(callback_cost, std::memory_order_relaxed);
        auto current_max = self.callback_cost_max_ns_.load(std::memory_order_relaxed);
        while (callback_cost > current_max
            && !self.callback_cost_max_ns_.compare_exchange_weak(current_max, callback_cost,
                std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
        if (requested_frames != 0 && self.format_.sample_rate != 0) {
            const auto period_ns = static_cast<std::uint64_t>(std::llround(
                static_cast<double>(requested_frames) * 1'000'000'000.0
                / static_cast<double>(self.format_.sample_rate)));
            if (period_ns != 0 && callback_cost > period_ns) {
                self.callback_overruns_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    const auto produced_bytes = produced * self.frame_bytes_;
    std::memset(output + produced_bytes, static_cast<int>(self.format_.silence_byte()),
        requested_bytes - produced_bytes);
    audio_data.chunk->offset = 0;
    audio_data.chunk->stride = static_cast<std::int32_t>(self.frame_bytes_);
    audio_data.chunk->size = static_cast<std::uint32_t>(requested_bytes);
    audio_data.chunk->flags = 0;
    pw_buffer->size = requested_frames;
    if (pw_stream_queue_buffer(self.stream_, pw_buffer) < 0) {
        self.queue_errors_.fetch_add(1, std::memory_order_relaxed);
    }
    pw_time stream_time {};
    if (pw_stream_get_time_n(self.stream_, &stream_time, sizeof(stream_time)) >= 0) {
        if (stream_time.queued <= (std::numeric_limits<std::uint32_t>::max)()) {
            self.observed_queued_frames_.store(
                static_cast<std::uint32_t>(stream_time.queued), std::memory_order_relaxed);
        }
        if (stream_time.ticks != 0) {
            self.observed_clock_position_ticks_.store(
                stream_time.ticks, std::memory_order_relaxed);
        }
        if (stream_time.rate.num != 0 && stream_time.rate.denom != 0) {
            self.observed_clock_frequency_hz_.store(
                stream_time.rate.denom / stream_time.rate.num, std::memory_order_relaxed);
            const auto latency_ns = pw_delay_to_ns(stream_time.delay, stream_time.rate);
            if (latency_ns != 0) {
                self.observed_endpoint_latency_ns_.store(
                    latency_ns, std::memory_order_relaxed);
            }
        }
    }
}

} // namespace aqua::audio::pipewire
