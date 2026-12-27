#include "audio/capture/pipewire/pipewire_audio_capture.h"

#include "audio/devices/pipewire/pipewire_common.h"
#include "aqua/audio/devices/audio_device_manager.h"
#include "aqua/logger/logger.h"
#include "aqua/util/steady_time.h"

#include <pipewire/context.h>
#include <pipewire/data-loop.h>
#include <pipewire/loop.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/audio/raw.h>
#include <spa/support/loop.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <expected>
#include <limits>
#include <mutex>
#include <string>

namespace aqua::audio::pipewire {
namespace {

constexpr std::uint32_t kIdleTickMs = 20;
constexpr std::uint32_t kQuiescentAfterMs = 40;

std::uint64_t frames_to_ns(std::uint32_t frames, std::uint32_t rate) noexcept
{
    if (rate == 0) return 0;
    return static_cast<std::uint64_t>(std::llround(
        static_cast<double>(frames) * 1'000'000'000.0 / static_cast<double>(rate)));
}

struct IdleTimerRequest {
    pw_loop* loop = nullptr;
    PipeWireAudioCapture* owner = nullptr;
    spa_source* source = nullptr;
};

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
    AudioDeviceDirection direction = AudioDeviceDirection::NONE;
    switch (config.source) {
    case AudioCaptureSource::INPUT_DEVICE:
        direction = AudioDeviceDirection::INPUT;
        break;
    case AudioCaptureSource::OUTPUT_LOOPBACK:
        direction = AudioDeviceDirection::OUTPUT;
        break;
    default:
        return std::unexpected(AudioError::InvalidArgument);
    }
    const auto resolved = device_manager_.resolve(direction, config.route.endpoint_request());
    if (!resolved) return std::unexpected(resolved.error());
    std::optional<AudioFormat> requested = config.format;
    if (!requested) {
        const auto default_format = device_manager_.default_format(direction, resolved->id);
        if (!default_format) return std::unexpected(default_format.error());
        requested = *default_format;
    }
    if (!requested->is_valid()) return std::unexpected(AudioError::InvalidArgument);
    if (!to_spa_format(requested->encoding)) return std::unexpected(AudioError::FormatUnsupported);
    // 统一走基类能力查询，不再 dynamic_cast 到具体 PipeWireAudioDeviceManager。
    {
        const auto supported = device_manager_.supports_format(direction, resolved->id, *requested);
        if (!supported) {
            // 基类默认返回 NotSupported（后端无能力查询，例如测试 stub）：按“未知”
            // 处理并继续，保持与非 PipeWire manager 既有的放行语义；真实 PipeWire
            // 的查询失败（DeviceNotFound / BackendFailed 等）仍按错误传播。
            if (supported.error() != AudioError::NotSupported) return std::unexpected(supported.error());
            log_debug_fmt("event=capture.format_query_unavailable backend=pipewire device=\"{}\"",
                aqua::log_quote(resolved->id.value()));
        } else if (!*supported) {
            log_warn_fmt("event=capture.start_rejected backend=pipewire reason=format_unsupported device=\"{}\" encoding={} channels={} sample_rate_hz={}",
                aqua::log_quote(resolved->id.value()), static_cast<int>(requested->encoding),
                requested->channels, requested->sample_rate);
            return std::unexpected(AudioError::FormatUnsupported);
        }
    }

    try {
        ensure_pipewire_initialized();
        block_callback_ = std::move(block_callback);
        event_callback_ = std::move(event_callback);
        state_callback_ = std::move(state_callback);
        format_ = *requested;
        frame_bytes_ = format_.frame_bytes();
        const auto latency_frames = resolve_latency_frames(format_, config.frames_per_buffer);
        const auto latency = latency_fraction(latency_frames, format_.sample_rate);
        device_position_.store(0, std::memory_order_relaxed);
        audio_events_.store(0, std::memory_order_relaxed);
        callbacks_.store(0, std::memory_order_relaxed);
        captured_frames_.store(0, std::memory_order_relaxed);
        captured_bytes_.store(0, std::memory_order_relaxed);
        packet_frames_last_.store(0, std::memory_order_relaxed);
        packet_frames_min_.store(0, std::memory_order_relaxed);
        packet_frames_max_.store(0, std::memory_order_relaxed);
        position_epoch_.store(1, std::memory_order_relaxed);
        has_position_sample_.store(false, std::memory_order_release);
        position_invalid_events_.store(0, std::memory_order_relaxed);
        first_device_position_.store(0, std::memory_order_relaxed);
        last_device_position_.store(0, std::memory_order_relaxed);
        first_qpc_ns_.store(0, std::memory_order_relaxed);
        last_qpc_ns_.store(0, std::memory_order_relaxed);
        first_position_captured_frames_.store(0, std::memory_order_relaxed);
        last_position_captured_frames_.store(0, std::memory_order_relaxed);
        first_position_steady_ns_.store(0, std::memory_order_relaxed);
        last_position_steady_ns_.store(0, std::memory_order_relaxed);
        error_dispatch_pending_.store(false, std::memory_order_release);
        capture_state_.store(AudioCaptureState::Active, std::memory_order_relaxed);
        last_packet_steady_ns_.store(0, std::memory_order_relaxed);
        last_end_qpc_ns_.store(0, std::memory_order_relaxed);
        quiescent_.store(false, std::memory_order_relaxed);
        quiescent_events_.store(0, std::memory_order_relaxed);
        quiescent_ms_.store(0, std::memory_order_relaxed);
        quiescent_since_ms_.store(0, std::memory_order_relaxed);
        max_quiescent_ms_.store(0, std::memory_order_relaxed);
        last_resume_gap_frames_.store(0, std::memory_order_relaxed);
        stopping_.store(false, std::memory_order_release);
        startup_done_ = false;
        startup_failed_ = false;

        loop_ = pw_thread_loop_new("aqua-capture", nullptr);
        if (loop_ == nullptr) { stop(); return std::unexpected(AudioError::BackendFailed); }
        context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
        if (context_ == nullptr) { stop(); return std::unexpected(AudioError::BackendFailed); }
        if (auto* data_loop = pw_context_get_data_loop(context_)) {
            data_loop_handle_ = data_loop;
            data_loop_ = pw_data_loop_get_loop(data_loop);
        }
        if (data_loop_ == nullptr) { stop(); return std::unexpected(AudioError::BackendFailed); }
        IdleTimerRequest timer_request { .loop = data_loop_, .owner = this };
        const int timer_result = pw_data_loop_invoke(data_loop_handle_, create_idle_timer,
            0, nullptr, 0, true, &timer_request);
        if (timer_result < 0 || timer_request.source == nullptr) {
            stop();
            return std::unexpected(AudioError::BackendFailed);
        }
        idle_timer_ = timer_request.source;
        core_ = pw_context_connect(context_, nullptr, 0);
        if (core_ == nullptr) {
            const auto error = (errno == EACCES || errno == EPERM)
                ? AudioError::PermissionDenied : AudioError::BackendFailed;
            stop();
            return std::unexpected(error);
        }
        if (pw_thread_loop_start(loop_) < 0) { stop(); return std::unexpected(AudioError::BackendFailed); }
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
        pw_properties* properties = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio",
            PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Production", nullptr);
        if (properties == nullptr) {
            pw_thread_loop_unlock(loop_);
            stop();
            return std::unexpected(AudioError::BackendFailed);
        }
        pw_properties_set(properties, PW_KEY_NODE_LATENCY, latency.c_str());
        pw_properties_set(properties, PW_KEY_STREAM_DONT_REMIX, "true");
        // Bind the endpoint resolved at start (including a follow-system route);
        // switching/fallback later is driven by CaptureManager's candidate chain.
        pw_properties_set(properties, PW_KEY_TARGET_OBJECT, resolved->id.value().c_str());
        pw_properties_set(properties, "node.dont-fallback", "true");
        pw_properties_set(properties, PW_KEY_NODE_DONT_RECONNECT, "true");
        if (config.source == AudioCaptureSource::OUTPUT_LOOPBACK) {
            pw_properties_set(properties, PW_KEY_STREAM_CAPTURE_SINK, "true");
        }
        stream_ = pw_stream_new(core_, "Aqua capture", properties);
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
        pw_stream_add_listener(stream_, &listener_, &events, this);

        std::uint8_t pod_storage[1024] {};
        spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_storage, sizeof(pod_storage));
        spa_audio_info_raw raw {};
        raw.format = *to_spa_format(format_.encoding);
        raw.rate = format_.sample_rate;
        raw.channels = format_.channels;
        if (raw.channels == 1) raw.position[0] = SPA_AUDIO_CHANNEL_MONO;
        else if (raw.channels == 2) {
            raw.position[0] = SPA_AUDIO_CHANNEL_FL;
            raw.position[1] = SPA_AUDIO_CHANNEL_FR;
        } else raw.flags = SPA_AUDIO_FLAG_UNPOSITIONED;
        const spa_pod* params[] = { spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &raw) };
        if (params[0] == nullptr || pw_stream_connect(stream_, PW_DIRECTION_INPUT, PW_ID_ANY,
                static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS
                    | PW_STREAM_FLAG_RT_PROCESS), params, 1) < 0) {
            pw_thread_loop_unlock(loop_);
            stop();
            return std::unexpected(AudioError::BackendFailed);
        }

        timespec deadline {};
        (void)pw_thread_loop_get_time(loop_, &deadline, 5'000'000'000ll);
        int wait_result = 0;
        while (!startup_done_ && wait_result >= 0) wait_result = pw_thread_loop_timed_wait_full(loop_, &deadline);
        if (!startup_done_ || startup_failed_) {
            pw_thread_loop_unlock(loop_);
            stop();
            return std::unexpected(wait_result == -ETIMEDOUT ? AudioError::DeviceUnavailable : AudioError::BackendFailed);
        }

        const auto generation = generation_counter_.fetch_add(1, std::memory_order_acq_rel) + 1;
        generation_.store(generation, std::memory_order_release);
        {
            std::lock_guard lock(info_mutex_);
            info_ = AudioCaptureInfo { format_, latency_frames };
        }
        last_packet_steady_ns_.store(util::steady_now_ns(), std::memory_order_relaxed);
        running_.store(true, std::memory_order_release);
        pw_thread_loop_unlock(loop_);
        log_debug_fmt("event=capture.started backend=pipewire generation={} source={} rate={} channels={} latency_frames={}",
            generation, config.source == AudioCaptureSource::OUTPUT_LOOPBACK ? "loopback" : "input",
            format_.sample_rate, format_.channels, latency_frames);
        return {};
    } catch (...) {
        stop();
        return std::unexpected(AudioError::BackendFailed);
    }
}

AudioCaptureInfo PipeWireAudioCapture::info() const noexcept
{
    try {
        std::lock_guard lock(info_mutex_);
        return info_;
    } catch (...) {
        return AudioCaptureInfo { };
    }
}

bool PipeWireAudioCapture::is_running() const noexcept { return running_.load(std::memory_order_acquire); }
StreamGeneration PipeWireAudioCapture::generation() const noexcept { return generation_.load(std::memory_order_acquire); }

AudioCaptureStats PipeWireAudioCapture::stats() const noexcept
{
    AudioCaptureStats result {};
    result.audio_events = audio_events_.load(std::memory_order_relaxed);
    result.packet_queries = result.audio_events;
    result.callbacks = callbacks_.load(std::memory_order_relaxed);
    result.packets_ready = result.callbacks;
    result.get_buffer_success = result.callbacks;
    result.quiescent_events = quiescent_events_.load(std::memory_order_relaxed);
    result.quiescent_ms = quiescent_ms_.load(std::memory_order_relaxed);
    result.state = capture_state_.load(std::memory_order_relaxed);
    result.last_resume_gap_frames = last_resume_gap_frames_.load(std::memory_order_relaxed);
    const auto quiescent_since = quiescent_since_ms_.load(std::memory_order_acquire);
    if (quiescent_since != 0) {
        const auto now_ms = util::steady_now_ns() / 1'000'000;
        result.current_quiescent_ms = now_ms > quiescent_since ? now_ms - quiescent_since : 0;
    }
    result.max_quiescent_ms = max_quiescent_ms_.load(std::memory_order_relaxed);
    result.captured_frames = captured_frames_.load(std::memory_order_relaxed);
    result.captured_bytes = captured_bytes_.load(std::memory_order_relaxed);
    result.packet_frames_last = packet_frames_last_.load(std::memory_order_relaxed);
    result.packet_frames_min = packet_frames_min_.load(std::memory_order_relaxed);
    result.packet_frames_max = packet_frames_max_.load(std::memory_order_relaxed);
    result.stream_generation = generation();
    result.position_epoch = position_epoch_.load(std::memory_order_relaxed);
    result.has_position_sample = has_position_sample_.load(std::memory_order_acquire);
    result.position_invalid_events = position_invalid_events_.load(std::memory_order_relaxed);
    result.first_device_position = first_device_position_.load(std::memory_order_relaxed);
    result.last_device_position = last_device_position_.load(std::memory_order_relaxed);
    result.first_qpc_ns = first_qpc_ns_.load(std::memory_order_relaxed);
    result.last_qpc_ns = last_qpc_ns_.load(std::memory_order_relaxed);
    result.first_position_captured_frames = first_position_captured_frames_.load(std::memory_order_relaxed);
    result.last_position_captured_frames = last_position_captured_frames_.load(std::memory_order_relaxed);
    result.first_position_steady_ns = first_position_steady_ns_.load(std::memory_order_relaxed);
    result.last_position_steady_ns = last_position_steady_ns_.load(std::memory_order_relaxed);
    return result;
}

void PipeWireAudioCapture::stop() noexcept
{
    stopping_.store(true, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    generation_.store(kNoStreamGeneration, std::memory_order_release);
    teardown();
    finish_quiescent_episode(util::steady_now_ns());
    quiescent_.store(false, std::memory_order_relaxed);
    block_callback_ = {};
    event_callback_ = {};
    state_callback_ = {};
    frame_bytes_ = 0;
    format_ = {};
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
    if (idle_timer_ != nullptr) {
        if (data_loop_handle_ != nullptr && data_loop_ != nullptr) {
            // The data loop is already running (pw_context_new starts it), so
            // source removal must happen on that loop rather than cross-thread.
            IdleTimerRequest timer_request { .loop = data_loop_, .source = idle_timer_ };
            (void)pw_data_loop_invoke(data_loop_handle_, destroy_idle_timer,
                0, nullptr, 0, true, &timer_request);
        }
        idle_timer_ = nullptr;
    }
    data_loop_handle_ = nullptr;
    data_loop_ = nullptr;
    if (stream_ != nullptr) { pw_stream_destroy(stream_); stream_ = nullptr; }
    if (core_listener_added_) { spa_hook_remove(&core_listener_); core_listener_added_ = false; }
    if (core_ != nullptr) { pw_core_disconnect(core_); core_ = nullptr; }
    if (context_ != nullptr) { pw_context_destroy(context_); context_ = nullptr; }
    if (loop_ != nullptr) { pw_thread_loop_destroy(loop_); loop_ = nullptr; }
}

void PipeWireAudioCapture::on_state_changed(void* data, pw_stream_state old_state,
    pw_stream_state state, const char*)
{
    auto& self = *static_cast<PipeWireAudioCapture*>(data);
    if (state == PW_STREAM_STATE_STREAMING) {
        self.startup_done_ = true;
    } else if (state == PW_STREAM_STATE_ERROR
        || (state == PW_STREAM_STATE_UNCONNECTED && old_state != PW_STREAM_STATE_UNCONNECTED
            && !self.stopping_.load(std::memory_order_acquire))) {
        self.startup_done_ = true;
        self.startup_failed_ = true;
        self.fail_stream();
    }
    if (self.loop_ != nullptr) pw_thread_loop_signal(self.loop_, false);
}

void PipeWireAudioCapture::on_core_error(void* data, uint32_t, int, int, const char*)
{
    auto& self = *static_cast<PipeWireAudioCapture*>(data);
    self.startup_done_ = true;
    self.startup_failed_ = true;
    self.fail_stream();
    if (self.loop_ != nullptr) pw_thread_loop_signal(self.loop_, false);
}

void PipeWireAudioCapture::fail_stream() noexcept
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

void PipeWireAudioCapture::finish_quiescent_episode(std::uint64_t now_ns) noexcept
{
    const auto since_ms = quiescent_since_ms_.exchange(0, std::memory_order_acq_rel);
    if (since_ms == 0) return;
    const auto end_ms = now_ns / 1'000'000;
    const auto ms = end_ms > since_ms ? end_ms - since_ms : 0;
    quiescent_ms_.fetch_add(ms, std::memory_order_relaxed);
    auto current_max = max_quiescent_ms_.load(std::memory_order_relaxed);
    while (ms > current_max
        && !max_quiescent_ms_.compare_exchange_weak(current_max, ms,
            std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
}

void PipeWireAudioCapture::on_idle_timer(void* data, uint64_t) noexcept
{
    static_cast<PipeWireAudioCapture*>(data)->handle_idle_tick();
}

int PipeWireAudioCapture::create_idle_timer(spa_loop*, bool, std::uint32_t,
    const void*, std::size_t, void* user_data) noexcept
{
    auto& request = *static_cast<IdleTimerRequest*>(user_data);
    auto& self = *request.owner;
    timespec tick { };
    tick.tv_sec = 0;
    tick.tv_nsec = static_cast<long>(kIdleTickMs) * 1'000'000L;
    auto* source = pw_loop_add_timer(request.loop, on_idle_timer, &self);
    if (source == nullptr) return -ENOMEM;
    if (pw_loop_update_timer(request.loop, source, &tick, &tick, false) < 0) {
        pw_loop_destroy_source(request.loop, source);
        return -EIO;
    }
    request.source = source;
    return 0;
}

int PipeWireAudioCapture::destroy_idle_timer(spa_loop*, bool, std::uint32_t,
    const void*, std::size_t, void* user_data) noexcept
{
    auto& request = *static_cast<IdleTimerRequest*>(user_data);
    if (request.source != nullptr) {
        pw_loop_destroy_source(request.loop, request.source);
        request.source = nullptr;
    }
    return 0;
}

void PipeWireAudioCapture::handle_idle_tick() noexcept
{
    if (!is_running() || stopping_.load(std::memory_order_acquire)) return;
    const auto now_ns = util::steady_now_ns();
    const auto last_packet = last_packet_steady_ns_.load(std::memory_order_relaxed);
    if (last_packet == 0) {
        // No stream baseline yet (defensive; start seeds it before running).
        last_packet_steady_ns_.store(now_ns, std::memory_order_relaxed);
        return;
    }
    if (now_ns <= last_packet) return;
    if (now_ns - last_packet < static_cast<std::uint64_t>(kQuiescentAfterMs) * 1'000'000ULL) return;
    if (!quiescent_.exchange(true, std::memory_order_acq_rel)) {
        quiescent_events_.fetch_add(1, std::memory_order_relaxed);
        quiescent_since_ms_.store(now_ns / 1'000'000, std::memory_order_release);
        capture_state_.store(AudioCaptureState::Quiescent, std::memory_order_relaxed);
        if (state_callback_) {
            state_callback_(AudioCaptureStateEvent { .state = AudioCaptureState::Quiescent,
                .gap_frames = 0, .generation = generation() });
        }
    }
    if (block_callback_) {
        // pipewire's graph clock is CLOCK_MONOTONIC on Linux, the same domain
        // as steady_now_ns. Using the wall clock keeps ticks advancing even
        // when the graph stops cycling during a quiescent interval.
        block_callback_(AudioBlock { .data = {}, .qpc_ns = now_ns,
            .flags = static_cast<std::uint32_t>(AudioBlockFlag::TimelineTick) });
    }
}

void PipeWireAudioCapture::on_process(void* data) noexcept
{
    auto& self = *static_cast<PipeWireAudioCapture*>(data);
    self.audio_events_.fetch_add(1, std::memory_order_relaxed);
    pw_buffer* buffer = self.stream_ != nullptr ? pw_stream_dequeue_buffer(self.stream_) : nullptr;
    if (buffer == nullptr) return;
    if (buffer->buffer == nullptr || buffer->buffer->n_datas == 0) {
        (void)pw_stream_queue_buffer(self.stream_, buffer);
        return;
    }
    spa_data& audio = buffer->buffer->datas[0];
    const auto data_size = static_cast<std::size_t>(audio.maxsize);
    const bool stride_ok = audio.chunk != nullptr
        && (audio.chunk->stride == 0
            || audio.chunk->stride == static_cast<std::int32_t>(self.frame_bytes_));
    if (audio.data != nullptr && audio.chunk != nullptr && self.frame_bytes_ != 0
        && data_size != 0 && stride_ok) {
        const auto offset = static_cast<std::size_t>(audio.chunk->offset) % data_size;
        const auto bytes = std::min<std::size_t>(audio.chunk->size, data_size - offset);
        const auto frames = bytes / self.frame_bytes_;
        const auto aligned_bytes = frames * self.frame_bytes_;
        if (frames != 0 && self.is_running()
            && !self.stopping_.load(std::memory_order_acquire)) {
            const auto now_steady = util::steady_now_ns();
            self.last_packet_steady_ns_.store(now_steady, std::memory_order_relaxed);
            pw_time stream_time {};
            const bool have_time = pw_stream_get_time_n(self.stream_, &stream_time, sizeof(stream_time)) >= 0
                && stream_time.now > 0;
            const std::uint64_t qpc_ns = have_time
                ? static_cast<std::uint64_t>(stream_time.now)
                : 0;
            const bool position_invalid = !have_time;
            if (position_invalid) {
                self.position_invalid_events_.fetch_add(1, std::memory_order_relaxed);
                self.position_epoch_.fetch_add(1, std::memory_order_relaxed);
                self.has_position_sample_.store(false, std::memory_order_release);
            }
            const bool resumed = self.quiescent_.exchange(false, std::memory_order_acq_rel);
            std::uint64_t resume_gap_frames = 0;
            if (resumed) {
                self.finish_quiescent_episode(now_steady);
                const auto last_end_qpc = self.last_end_qpc_ns_.load(std::memory_order_relaxed);
                if (last_end_qpc != 0 && qpc_ns > last_end_qpc) {
                    const auto gap_ns = qpc_ns - last_end_qpc;
                    resume_gap_frames = static_cast<std::uint64_t>(std::llround(
                        static_cast<double>(gap_ns) * static_cast<double>(self.format_.sample_rate)
                        / 1'000'000'000.0));
                }
                self.last_resume_gap_frames_.store(resume_gap_frames, std::memory_order_relaxed);
            }
            const auto position = self.device_position_.fetch_add(frames, std::memory_order_relaxed);
            const auto captured_at_packet_start
                = self.captured_frames_.load(std::memory_order_relaxed);
            const auto count = static_cast<std::uint32_t>(frames);
            self.callbacks_.fetch_add(1, std::memory_order_relaxed);
            self.captured_frames_.fetch_add(frames, std::memory_order_relaxed);
            self.captured_bytes_.fetch_add(aligned_bytes, std::memory_order_relaxed);
            self.packet_frames_last_.store(count, std::memory_order_relaxed);
            const auto minimum = self.packet_frames_min_.load(std::memory_order_relaxed);
            if (minimum == 0 || count < minimum) self.packet_frames_min_.store(count, std::memory_order_relaxed);
            if (count > self.packet_frames_max_.load(std::memory_order_relaxed)) {
                self.packet_frames_max_.store(count, std::memory_order_relaxed);
            }
            if (!position_invalid) {
                if (!self.has_position_sample_.load(std::memory_order_relaxed)) {
                    self.first_device_position_.store(position, std::memory_order_relaxed);
                    self.first_qpc_ns_.store(qpc_ns, std::memory_order_relaxed);
                    self.first_position_captured_frames_.store(captured_at_packet_start,
                        std::memory_order_relaxed);
                    self.first_position_steady_ns_.store(now_steady, std::memory_order_relaxed);
                    self.has_position_sample_.store(true, std::memory_order_release);
                }
                self.last_device_position_.store(position, std::memory_order_relaxed);
                self.last_qpc_ns_.store(qpc_ns, std::memory_order_relaxed);
                self.last_position_captured_frames_.store(captured_at_packet_start,
                    std::memory_order_relaxed);
                self.last_position_steady_ns_.store(now_steady, std::memory_order_relaxed);
            }
            self.capture_state_.store(AudioCaptureState::Active, std::memory_order_relaxed);
            const std::uint32_t block_flags = position_invalid
                ? static_cast<std::uint32_t>(AudioBlockFlag::TimestampError) : 0U;
            const AudioBlock block {
                .data = std::span<const std::byte>(static_cast<const std::byte*>(audio.data) + offset,
                    aligned_bytes),
                .device_position = position,
                .qpc_ns = qpc_ns,
                .frames = count,
                .flags = block_flags,
            };
            self.block_callback_(block);
            if (qpc_ns != 0) {
                self.last_end_qpc_ns_.store(util::saturating_add_u64(qpc_ns,
                    frames_to_ns(count, self.format_.sample_rate)), std::memory_order_relaxed);
            }
            if (resumed && self.state_callback_) {
                self.state_callback_(AudioCaptureStateEvent {
                    .state = AudioCaptureState::Active,
                    .gap_frames = resume_gap_frames,
                    .generation = self.generation() });
            }
        }
    }
    (void)pw_stream_queue_buffer(self.stream_, buffer);
}

} // namespace aqua::audio::pipewire
