#include "audio/capture/wasapi/wasapi_audio_capture.h"
#include "audio/public/wasapi/wasapi_audio_format.h"

#include "aqua/audio/devices/audio_device_manager.h"
#include "aqua/logger/logger.h"
#include "aqua/util/steady_time.h"
#include "audio/public/wasapi/wasapi_com.h"
#include "audio/public/wasapi/wasapi_engine_period.h"
#include "audio/public/wasapi/wasapi_error.h"
#include "audio/public/wasapi/wasapi_format.h"
#include "audio/public/wasapi/wasapi_lifecycle.h"
#include "audio/public/wasapi/wasapi_string.h"

// WASAPI / 多媒体头文件有意保持为后端私有。
// clang-format off: windows.h 必须先于 avrt.h 等 SDK 头（avrt.h 不自带
// windows.h）；顺序 load-bearing，禁止排序。
#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
// clang-format on

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

// RT（音频采集线程）诊断日志开关：默认关闭。下面的 log 位于 MMCSS 采集线程内
// （MMCSS 任务档，见 doc/devices_and_switching.md §8.2；首选 Pro Audio，失败逐级降级），spdlog 内部有锁，同步调用会
// 破坏实时契约；仅离线排查时临时置 1。
// 边界同 playback 后端：只覆盖"流已启动后"的采集循环 + 线程进出标记，流建立前
// 的设备打开 / 格式协商失败日志不设门（此时流未运行，且是唯一诊断）。
#ifndef AQUA_SERVER_RT_DEBUG_LOG
#define AQUA_SERVER_RT_DEBUG_LOG 0
#endif

namespace aqua::audio::wasapi {
namespace {

    [[nodiscard]] EDataFlow to_data_flow(AudioCaptureSource source) noexcept
    {
        switch (source) {
        case AudioCaptureSource::INPUT_DEVICE:
            return eCapture;
        case AudioCaptureSource::OUTPUT_LOOPBACK:
            return eRender;
        }
        return EDataFlow(-1);
    }

} // namespace

WasapiAudioCapture::WasapiAudioCapture(AudioDeviceManager& device_manager)
    : device_manager_(device_manager)
{
    log_debug("event=capture.backend_created backend=wasapi");
}

WasapiAudioCapture::~WasapiAudioCapture()
{
    stop();
}

std::expected<void, AudioError> WasapiAudioCapture::start(
    const AudioCaptureConfig& config,
    AudioCaptureCallback frame_callback,
    AudioCaptureEventCallback event_callback,
    AudioCaptureStateCallback state_callback) noexcept
{
    // 路由请求（devices/audio_route.h）：System = 由平台解析该 source 方向的
    // 默认端点；Application = 绑定到显式 endpoint。
    const auto requested_device = config.route.endpoint_request();
    log_debug_fmt("event=capture.config backend=wasapi source={} route={} device=\"{}\" channels={} sample_rate_hz={} encoding={} format_requested={} buffer_frames={}",
        static_cast<int>(config.source),
        audio_route_authority_name(config.route.authority),
        aqua::log_quote(requested_device ? requested_device->value() : std::string("default")),
        config.format ? config.format->channels : 0,
        config.format ? config.format->sample_rate : 0,
        config.format ? static_cast<int>(config.format->encoding) : static_cast<int>(AudioEncoding::INVALID),
        config.format.has_value(),
        config.frames_per_buffer);

    if (running_.load(std::memory_order_acquire) || audio_thread_.joinable() || event_thread_.joinable()) {
        log_error("event=capture.start_rejected backend=wasapi reason=already_running");
        return std::unexpected(AudioError::AlreadyRunning);
    }

    if (!frame_callback) {
        log_error("event=capture.start_rejected backend=wasapi reason=frame_callback_empty");
        return std::unexpected(AudioError::InvalidArgument);
    }

    if (config.format && !config.format->is_valid()) {
        log_error("event=capture.start_rejected backend=wasapi reason=format_invalid");
        return std::unexpected(AudioError::InvalidArgument);
    }

    AudioDeviceDirection direction = AudioDeviceDirection::NONE;
    switch (config.source) {
    case AudioCaptureSource::INPUT_DEVICE:
        direction = AudioDeviceDirection::INPUT;
        break;
    case AudioCaptureSource::OUTPUT_LOOPBACK:
        direction = AudioDeviceDirection::OUTPUT;
        break;
    default:
        log_error_fmt("event=capture.start_rejected backend=wasapi reason=invalid_source source={}", static_cast<int>(config.source));
        return std::unexpected(AudioError::InvalidArgument);
    }

    const auto resolved = device_manager_.resolve(direction, requested_device);
    if (!resolved) {
        log_error_fmt("event=capture.start_failed backend=wasapi stage=device_resolve err={}", audio_error_name(resolved.error()));
        return std::unexpected(resolved.error());
    }
    log_debug_fmt("event=capture.device_resolved backend=wasapi id=\"{}\" name=\"{}\" direction={} default={}",
        aqua::log_quote(resolved->id.value()), aqua::log_quote(resolved->name), static_cast<int>(resolved->direction), resolved->is_default);

    ScopedHandle stop_event(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle audio_event(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
    ScopedHandle error_event(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!stop_event || !audio_event || !error_event) {
        const auto error = ::GetLastError();
        log_error_fmt("event=capture.start_failed backend=wasapi stage=sync_event_create code={} message=\"{}\"",
            error, aqua::log_quote(format_system_error_message(std::error_code(static_cast<int>(error), std::system_category()))));
        return std::unexpected(AudioError::BackendFailed);
    }

    stop_event_ = stop_event.get();
    audio_event_ = audio_event.get();
    error_event_ = error_event.get();

    // 采集后端在本实例生命周期内取得这些句柄的所有权。
    (void)stop_event.release();
    (void)audio_event.release();
    (void)error_event.release();

    frame_callback_ = std::move(frame_callback);
    event_callback_ = std::move(event_callback);
    state_callback_ = std::move(state_callback);
    pending_error_.store(AudioError::None, std::memory_order_release);
    error_dispatch_pending_.store(false, std::memory_order_release);
    // 认领新流：事件线程按值捕获这个代号，manager 据此判别事件归属。
    // 代号取自单调计数器，stop() 的归零不会让它重号（见头文件注释）。
    const StreamGeneration this_generation
        = generation_counter_.fetch_add(1, std::memory_order_acq_rel) + 1;
    generation_.store(this_generation, std::memory_order_release);
    audio_events_.store(0, std::memory_order_relaxed);
    packet_queries_.store(0, std::memory_order_relaxed);
    packet_empty_.store(0, std::memory_order_relaxed);
    packets_ready_.store(0, std::memory_order_relaxed);
    get_buffer_success_.store(0, std::memory_order_relaxed);
    callbacks_.store(0, std::memory_order_relaxed);
    silent_callbacks_.store(0, std::memory_order_relaxed);
    quiescent_events_.store(0, std::memory_order_relaxed);
    quiescent_ms_.store(0, std::memory_order_relaxed);
    last_resume_gap_frames_.store(0, std::memory_order_relaxed);
    // per-run 口径统一重置：切换复用同一 backend 实例，分母清零时分子必须同清，
    // 否则 captured_frames/callbacks 等派生口径跨流失真；min 恢复哨兵 MAX。
    captured_frames_.store(0, std::memory_order_relaxed);
    captured_bytes_.store(0, std::memory_order_relaxed);
    packet_frames_last_.store(0, std::memory_order_relaxed);
    packet_frames_min_.store((std::numeric_limits<std::uint32_t>::max)(), std::memory_order_relaxed);
    packet_frames_max_.store(0, std::memory_order_relaxed);
    quiescent_since_ms_.store(0, std::memory_order_relaxed);
    max_quiescent_ms_.store(0, std::memory_order_relaxed);
    data_discontinuity_events_.store(0, std::memory_order_relaxed);
    position_epoch_.store(1, std::memory_order_relaxed);
    has_position_sample_.store(false, std::memory_order_relaxed);
    position_invalid_events_.store(0, std::memory_order_relaxed);
    first_device_position_.store(0, std::memory_order_relaxed);
    last_device_position_.store(0, std::memory_order_relaxed);
    first_qpc_ns_.store(0, std::memory_order_relaxed);
    last_qpc_ns_.store(0, std::memory_order_relaxed);
    first_position_captured_frames_.store(0, std::memory_order_relaxed);
    last_position_captured_frames_.store(0, std::memory_order_relaxed);
    first_position_steady_ns_.store(0, std::memory_order_relaxed);
    last_position_steady_ns_.store(0, std::memory_order_relaxed);
    capture_state_.store(AudioCaptureState::Active, std::memory_order_relaxed);

    const auto start_state = std::make_shared<StreamStartState>();
    try {
        audio_thread_ = std::jthread(
            [this, device_id = resolved->id.value(), config, start_state](std::stop_token st) {
                // request_stop（stop()/析构）→ SetEvent 唤醒 WaitForMultipleObjects，
                // 否则 jthread 析构的 auto-join 会挂在事件等待上。句柄在 join 之后
                // 才关闭（见 stop()），存活的 stop_callback 不会看到已关闭句柄。
                const std::stop_callback wake_on_stop(st, [this] {
                    if (stop_event_ != nullptr) {
                        ::SetEvent(stop_event_);
                    }
                });
                audio_thread_main(std::move(device_id), config, start_state);
            });
    } catch (...) {
        stop();
        return std::unexpected(AudioError::BackendFailed);
    }

    if (!wait_for_start_state(start_state)) {
        // 超时：见 wasapi_lifecycle.h 的 kStartHandshakeTimeout 注释。采集侧的
        // 运行循环有 20ms 超时兜底，启动握手此前没有对应机制。
        log_error_fmt("event=capture.start_failed backend=wasapi stage=start_handshake timeout_ms={} device=\"{}\"",
            kStartHandshakeTimeout.count(), aqua::log_quote(resolved->id.value()));
        stop();
        return std::unexpected(AudioError::BackendFailed);
    }

    if (start_state->result != AudioError::None) {
        log_debug_fmt("event=capture.start_failed backend=wasapi stage=init err={}", audio_error_name(start_state->result));
        stop();
        return std::unexpected(start_state->result);
    }

    try {
        event_thread_ = std::jthread([this, this_generation](std::stop_token st) {
            const std::stop_callback wake_on_stop(st, [this] {
                if (error_event_ != nullptr) {
                    ::SetEvent(error_event_);
                }
            });
            event_thread_main(this_generation);
        });
        log_debug("event=capture.event_thread_started backend=wasapi");
    } catch (const std::system_error& e) {
        log_error_fmt("event=capture.start_failed backend=wasapi stage=event_thread_start code={} message=\"{}\"",
            e.code().value(), aqua::log_quote(format_system_error_message(e.code())));
        stop();
        return std::unexpected(AudioError::BackendFailed);
    } catch (const std::exception& e) {
        log_error_fmt("event=capture.start_failed backend=wasapi stage=event_thread_start err=\"{}\"", aqua::log_quote(format_exception_message(e)));
        stop();
        return std::unexpected(AudioError::BackendFailed);
    } catch (...) {
        log_error("event=capture.start_failed backend=wasapi stage=event_thread_start reason=unknown_exception");
        stop();
        return std::unexpected(AudioError::BackendFailed);
    }

    log_info_fmt("event=capture.backend_started backend=wasapi device=\"{}\" channels={} sample_rate_hz={} buffer_frames={}",
        aqua::log_quote(resolved->id.value()), info_.format.channels, info_.format.sample_rate,
        info_.frames_per_buffer);
    return { };
}

AudioCaptureInfo WasapiAudioCapture::info() const noexcept
{
    // 互斥快照：与音频线程启动路径的写入互斥，restart 窗口内也不会撕裂。
    // noexcept 契约优先：lock 失败（理论不可达）时返回零值快照。
    try {
        std::lock_guard lock(info_mutex_);
        return info_;
    } catch (...) {
        return AudioCaptureInfo { };
    }
}

bool WasapiAudioCapture::is_running() const noexcept
{
    return running_.load(std::memory_order_acquire);
}

AudioCaptureStats WasapiAudioCapture::stats() const noexcept
{
    // packet_frames_min 以 UINT32_MAX 表示"尚无样本"（真实 packet 帧数远低于该值），
    // 对外折叠为 0，避免诊断出现无意义的巨大下界。
    const auto packet_min = packet_frames_min_.load(std::memory_order_relaxed);
    // current quiescent 由"起点时间戳"在读取侧推导：实时循环无需每轮写原子。
    const auto quiescent_since = quiescent_since_ms_.load(std::memory_order_acquire);
    std::uint64_t current_quiescent_ms = 0;
    if (quiescent_since != 0) {
        const auto now_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
        current_quiescent_ms = now_ms > quiescent_since ? now_ms - quiescent_since : 0;
    }
    return AudioCaptureStats {
        .audio_events = audio_events_.load(std::memory_order_relaxed),
        .packet_queries = packet_queries_.load(std::memory_order_relaxed),
        .packet_empty = packet_empty_.load(std::memory_order_relaxed),
        .packets_ready = packets_ready_.load(std::memory_order_relaxed),
        .get_buffer_success = get_buffer_success_.load(std::memory_order_relaxed),
        .callbacks = callbacks_.load(std::memory_order_relaxed),
        .silent_callbacks = silent_callbacks_.load(std::memory_order_relaxed),
        .quiescent_events = quiescent_events_.load(std::memory_order_relaxed),
        .quiescent_ms = quiescent_ms_.load(std::memory_order_relaxed),
        .state = capture_state_.load(std::memory_order_relaxed),
        .last_resume_gap_frames = last_resume_gap_frames_.load(std::memory_order_relaxed),
        .captured_frames = captured_frames_.load(std::memory_order_relaxed),
        .captured_bytes = captured_bytes_.load(std::memory_order_relaxed),
        .packet_frames_last = packet_frames_last_.load(std::memory_order_relaxed),
        .packet_frames_min = packet_min == (std::numeric_limits<std::uint32_t>::max)()
            ? 0U
            : packet_min,
        .packet_frames_max = packet_frames_max_.load(std::memory_order_relaxed),
        .current_quiescent_ms = current_quiescent_ms,
        .max_quiescent_ms = max_quiescent_ms_.load(std::memory_order_relaxed),
        .data_discontinuity_events = data_discontinuity_events_.load(std::memory_order_relaxed),
        .stream_generation = generation_.load(std::memory_order_relaxed),
        .position_epoch = position_epoch_.load(std::memory_order_relaxed),
        .has_position_sample = has_position_sample_.load(std::memory_order_acquire),
        .position_invalid_events = position_invalid_events_.load(std::memory_order_relaxed),
        .first_device_position = first_device_position_.load(std::memory_order_relaxed),
        .last_device_position = last_device_position_.load(std::memory_order_relaxed),
        .first_qpc_ns = first_qpc_ns_.load(std::memory_order_relaxed),
        .last_qpc_ns = last_qpc_ns_.load(std::memory_order_relaxed),
        .first_position_captured_frames = first_position_captured_frames_.load(std::memory_order_relaxed),
        .last_position_captured_frames = last_position_captured_frames_.load(std::memory_order_relaxed),
        .first_position_steady_ns = first_position_steady_ns_.load(std::memory_order_relaxed),
        .last_position_steady_ns = last_position_steady_ns_.load(std::memory_order_relaxed),
    };
}

void WasapiAudioCapture::stop() noexcept
{
    log_debug("event=capture.stop_requested backend=wasapi");
    // 两个事件都要先置位：即使当前线程就是音频线程（公共契约禁止，代码仍需自保），
    // 另一个工作线程也必须被唤醒并 join。旧实现在自连接分支直接 return，会跳过
    // event 线程 join、三个 HANDLE 关闭与 running_ 清零——实例此后永远停在
    // AlreadyRunning 且泄漏句柄。与回放后端（wasapi_audio_playback）保持同构。
    // jthread：request_stop 同步执行线程体内注册的 stop_callback（SetEvent 唤醒
    // WaitForMultipleObjects），与原先直接 SetEvent 等价；线程未启动（start
    // 失败路径）时为空操作。两个线程各自唤醒。
    audio_thread_.request_stop();
    event_thread_.request_stop();

    // join 不能自连接（会抛 std::system_error）：跳过自身，但仍 join 另一个线程。
    const bool on_audio_thread = audio_thread_.joinable()
        && audio_thread_.get_id() == std::this_thread::get_id();
    const bool on_event_thread = event_thread_.joinable()
        && event_thread_.get_id() == std::this_thread::get_id();

    if (audio_thread_.joinable() && !on_audio_thread) {
        audio_thread_.join();
    }
    if (event_thread_.joinable() && !on_event_thread) {
        event_thread_.join();
    }

    if (on_audio_thread || on_event_thread) {
        // handle 与回调的回收推迟到后续 stop()/析构完成，避免本线程仍在
        // 使用这些 handle 时提前关闭。
        return;
    }

    frame_callback_ = nullptr;
    event_callback_ = nullptr;
    state_callback_ = nullptr;
    // 停机后不再存在"当前 quiescent episode"：累计值保留，瞬时值归零。
    quiescent_since_ms_.store(0, std::memory_order_relaxed);
    pending_error_.store(AudioError::None, std::memory_order_release);
    error_dispatch_pending_.store(false, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    // 撤销认领：此后 manager 的 provenance 过滤会丢弃本世代的任何迟到事件。
    generation_.store(kNoStreamGeneration, std::memory_order_release);

    if (stop_event_ != nullptr) {
        ::CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
    if (audio_event_ != nullptr) {
        ::CloseHandle(audio_event_);
        audio_event_ = nullptr;
    }
    if (error_event_ != nullptr) {
        ::CloseHandle(error_event_);
        error_event_ = nullptr;
    }
}

void WasapiAudioCapture::audio_thread_main(
    std::string device_id,
    AudioCaptureConfig config,
    std::shared_ptr<StreamStartState> start_state) noexcept
{
    try {
        audio_thread_main_impl(std::move(device_id), std::move(config), start_state);
    } catch (const std::exception& e) {
        log_error_fmt("event=capture.error backend=wasapi thread=audio err=\"{}\"", aqua::log_quote(format_exception_message(e)));
        bool startup_pending = false;
        {
            std::lock_guard lock(start_state->mutex);
            startup_pending = !start_state->completed;
        }
        if (startup_pending) {
            signal_start_state(start_state, AudioError::BackendFailed);
        } else {
            running_.store(false, std::memory_order_release);
            pending_error_.store(AudioError::BackendFailed, std::memory_order_release);
            if (error_event_ != nullptr) {
                ::SetEvent(error_event_);
            }
        }
    } catch (...) {
        log_error("event=capture.error backend=wasapi thread=audio reason=unknown_exception");
        bool startup_pending = false;
        {
            std::lock_guard lock(start_state->mutex);
            startup_pending = !start_state->completed;
        }
        if (startup_pending) {
            signal_start_state(start_state, AudioError::BackendFailed);
        } else {
            running_.store(false, std::memory_order_release);
            pending_error_.store(AudioError::BackendFailed, std::memory_order_release);
            if (error_event_ != nullptr) {
                ::SetEvent(error_event_);
            }
        }
    }
}

void WasapiAudioCapture::audio_thread_main_impl(
    std::string device_id,
    AudioCaptureConfig config,
    std::shared_ptr<StreamStartState> start_state)
{
    ScopedComInitialization com;
    if (!com.usable()) {
        signal_start_state(start_state, AudioError::BackendFailed);
        return;
    }

    // MMCSS 降级链（采集侧）：'Pro Audio' -> 'Capture' -> 不使用。注册失败**不改变
    // 启动结果**（MMCSS 只提升调度优先级，拿不到也照常工作），但必须留下一条**无条件**
    // 日志 —— 旧实现把它藏在 RT 调试宏里，release 下完全静默，"这条链路没有实时优先级"
    // 因此永远无从知晓。位置安全：音频线程尚未进入实时循环。
    const ScopedMmcssTask mmcss { kMmcssTaskProAudio, kMmcssTaskCapture };
    if (mmcss.outcome() == ScopedMmcssTask::Outcome::Preferred) {
        log_info("event=capture.mmscss backend=wasapi outcome=preferred task=\"Pro Audio\"");
    } else if (mmcss.outcome() == ScopedMmcssTask::Outcome::Fallback) {
        log_warn("event=capture.mmscss backend=wasapi outcome=fallback task=\"Capture\" preferred_task=\"Pro Audio\"");
    } else {
        log_warn_fmt("event=capture.mmscss backend=wasapi outcome=unavailable preferred_task=\"Pro Audio\" fallback_task=\"Capture\" code={}",
            mmcss.last_error());
    }

    ComPtr<IMMDeviceEnumerator> enumerator;
    {
        IMMDeviceEnumerator* raw = nullptr;
        const HRESULT hr = ::CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator),
            reinterpret_cast<void**>(&raw));
        if (FAILED(hr) || raw == nullptr) {
            log_error_fmt("event=capture.start_failed backend=wasapi stage=device_enumerator err={}", hresult_hex(hr));
            signal_start_state(start_state, map_start_hresult(hr));
            return;
        }
        enumerator.reset(raw);
    }

    const EDataFlow flow = to_data_flow(config.source);
    if (flow != eCapture && flow != eRender) {
        signal_start_state(start_state, AudioError::InvalidArgument);
        return;
    }

    const std::wstring wide_id = wasapi::wide_from_utf8(device_id);
    if (wide_id.empty()) {
        signal_start_state(start_state, AudioError::InvalidArgument);
        return;
    }

    ComPtr<IMMDevice> device;
    {
        IMMDevice* raw = nullptr;
        const HRESULT hr = enumerator->GetDevice(wide_id.c_str(), &raw);
        if (FAILED(hr) || raw == nullptr) {
            signal_start_state(start_state, AudioError::DeviceNotFound);
            return;
        }
        device.reset(raw);
    }

    ComPtr<IAudioClient> audio_client;
    {
        IAudioClient* raw = nullptr;
        const HRESULT hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
            reinterpret_cast<void**>(&raw));
        if (FAILED(hr) || raw == nullptr) {
            log_error_fmt("event=capture.start_failed backend=wasapi stage=activate err={}", hresult_hex(hr));
            signal_start_state(start_state, map_start_hresult(hr));
            return;
        }
        audio_client.reset(raw);
    }

    WAVEFORMATEX* raw_mix_format = nullptr;
    const HRESULT mix_hr = audio_client->GetMixFormat(&raw_mix_format);
    if (FAILED(mix_hr) || raw_mix_format == nullptr) {
        log_error_fmt("event=capture.start_failed backend=wasapi stage=mix_format err={}", hresult_hex(mix_hr));
        signal_start_state(start_state, map_start_hresult(mix_hr));
        return;
    }
    // CoTaskPtr = 无状态 deleter（8 字节、可内联），取代函数指针 deleter 版本。
    const CoTaskPtr<WAVEFORMATEX> mix_format(raw_mix_format);
    if (const auto mix_audio_format = wasapi::audio_format_from_wave_format(*mix_format)) {
        log_debug_fmt("event=capture.mix_format backend=wasapi channels={} sample_rate_hz={} encoding={} block_align={} bits_per_sample={}",
            mix_audio_format->channels, mix_audio_format->sample_rate,
            static_cast<int>(mix_audio_format->encoding), mix_format->nBlockAlign,
            mix_format->wBitsPerSample);
    } else {
        log_debug_fmt("event=capture.mix_format_unsupported backend=wasapi tag={} channels={} sample_rate_hz={} bits_per_sample={}",
            mix_format->wFormatTag, mix_format->nChannels, mix_format->nSamplesPerSec,
            mix_format->wBitsPerSample);
    }

    WAVEFORMATEX* stream_format = mix_format.get();
    std::optional<WaveFormatStorage> requested_format;
    if (config.format) {
        requested_format = make_wave_format(*config.format);
        if (!requested_format) {
            signal_start_state(start_state, AudioError::InvalidArgument);
            return;
        }
        stream_format = requested_format->get();

        WAVEFORMATEX* raw_closest = nullptr;
        const HRESULT support_hr = audio_client->IsFormatSupported(
            AUDCLNT_SHAREMODE_SHARED,
            stream_format,
            &raw_closest);
        const CoTaskPtr<WAVEFORMATEX> closest_match { raw_closest };
        // 与 playback 侧的 `FAILED(support_hr)` **有意不同**：这里连 S_FALSE 也拒绝。
        // S_FALSE = "请求格式不被原生支持，但引擎可用 closest_match 重采样"，
        // 而本项目不做重采样，采集到被系统重采样过的音频会与会话格式不符，
        // 因此视为不支持。
        // playback 侧接受 S_FALSE 是另一回事：播放端由系统音频组件完成转换，
        // 不改变会话格式语义。此差异是设计决定，不要"顺手统一"。
        if (support_hr != S_OK) {
            log_error_fmt("event=capture.start_failed backend=wasapi stage=format_check err={}", hresult_hex(support_hr));
            signal_start_state(start_state, support_hr == AUDCLNT_E_UNSUPPORTED_FORMAT ? AudioError::FormatUnsupported : map_start_hresult(support_hr));
            return;
        }
    }

    const auto actual_format = wasapi::audio_format_from_wave_format(*stream_format);
    if (actual_format) {
        log_debug_fmt("event=capture.format_selected backend=wasapi channels={} sample_rate_hz={} encoding={}",
            actual_format->channels, actual_format->sample_rate, static_cast<int>(actual_format->encoding));
    }
    if (!actual_format) {
        log_error("event=capture.start_rejected backend=wasapi reason=format_not_representable");
        signal_start_state(start_state, AudioError::FormatUnsupported);
        return;
    }
    if (config.format && *actual_format != *config.format) {
        log_error("event=capture.start_rejected backend=wasapi reason=format_mismatch");
        signal_start_state(start_state, AudioError::FormatUnsupported);
        return;
    }

    DWORD stream_flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    if (config.source == AudioCaptureSource::OUTPUT_LOOPBACK) {
        stream_flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
    }

    // ---- 共享流初始化：INPUT 取设备最小周期，loopback 只能拿引擎默认周期 ----
    // 旧式路径：共享 + 事件驱动被文档强制要求 duration/period 都为 0（caller must set both
    // to 0），此时缓冲大小按**引擎的调度周期**分配 —— 拿到的是引擎**默认**周期（本机实测
    // 480 帧 / 10ms、端点缓冲 1056 帧 / 22ms），**不是**最小周期。
    //
    // 更小的周期只能来自 `IAudioClient3::InitializeSharedAudioStream`，而它只接受
    // `AUDCLNT_STREAMFLAGS_EVENTCALLBACK`，且**被判非法的 flag 会黏在该对象上**：实测带
    // LOOPBACK 调用后返回 AUDCLNT_E_INVALID_STREAM_FLAG，随后**同一对象**用**同一批 flag**
    // 的旧式 Initialize 也一并失败。⇒ loopback 连试都不能试（它必须要 LOOPBACK），
    // INPUT 才能安全地"试了再回退"（它的 flag 只有 EVENTCALLBACK，是文档支持的唯一一个；
    // 实测该调用在 INPUT 上返回 S_OK：周期 480 → 336、端点缓冲 1056 → 738）。
    log_debug_fmt("event=capture.stream_init backend=wasapi source={} loopback={} requested_buffer_frames={} flags=0x{:08X}",
        static_cast<int>(config.source), config.source == AudioCaptureSource::OUTPUT_LOOPBACK,
        config.frames_per_buffer, static_cast<unsigned>(stream_flags));

    HRESULT init_hr = E_FAIL;
    bool low_latency_period = false;
    if (config.source == AudioCaptureSource::INPUT_DEVICE) {
        IAudioClient3* raw_client3 = nullptr;
        const HRESULT qi_hr = audio_client->QueryInterface(
            __uuidof(IAudioClient3), reinterpret_cast<void**>(&raw_client3));
        if (SUCCEEDED(qi_hr) && raw_client3 != nullptr) {
            ComPtr<IAudioClient3> client3(raw_client3);
            AudioClientProperties properties { };
            properties.cbSize = sizeof(properties);
            properties.bIsOffload = FALSE;
            properties.eCategory = AudioCategory_Media;
            // MATCH_FORMAT：采集侧本来就不接受任何隐式重采样（见上面的 S_OK-only 检查）。
            properties.Options = AUDCLNT_STREAMOPTIONS_MATCH_FORMAT;

            UINT32 default_period = 0;
            UINT32 fundamental_period = 0;
            UINT32 minimum_period = 0;
            UINT32 maximum_period = 0;
            const HRESULT props_hr = client3->SetClientProperties(&properties);
            const HRESULT period_hr = SUCCEEDED(props_hr)
                ? client3->GetSharedModeEnginePeriod(stream_format, &default_period,
                      &fundamental_period, &minimum_period, &maximum_period)
                : E_FAIL;
            if (SUCCEEDED(period_hr)) {
                // frames_per_buffer == 0（CLI 当前不暴露采集侧旋钮）⇒ 取设备最小周期。
                const UINT32 period_frames = choose_engine_period(config.frames_per_buffer,
                    fundamental_period, minimum_period, maximum_period);
                if (period_frames != 0) {
                    init_hr = client3->InitializeSharedAudioStream(
                        stream_flags, period_frames, stream_format, nullptr);
                    low_latency_period = SUCCEEDED(init_hr);
                    log_debug_fmt(
                        "event=capture.engine_period backend=wasapi default_frames={} fundamental_frames={} min_frames={} max_frames={} selected_frames={} init_hr={}",
                        default_period, fundamental_period, minimum_period, maximum_period,
                        period_frames, hresult_hex(init_hr));
                    if (!low_latency_period) {
                        log_warn_fmt(
                            "event=capture.client3_init_failed backend=wasapi err={} fallback=legacy",
                            hresult_hex(init_hr));
                    }
                } else {
                    // 该设备/格式的 [min, max] 里没有任何 fundamental 倍数：不是错误，
                    // 但回退必须留下痕迹（否则"为什么这条链路没走低延迟"无从回答）。
                    log_debug_fmt(
                        "event=capture.engine_period_unavailable backend=wasapi fundamental_frames={} min_frames={} max_frames={} fallback=default",
                        fundamental_period, minimum_period, maximum_period);
                }
            } else {
                log_debug_fmt("event=capture.client3_period_query_failed backend=wasapi props_hr={} period_hr={}",
                    hresult_hex(props_hr), hresult_hex(period_hr));
            }
        } else {
            log_debug_fmt("event=capture.client3_unavailable backend=wasapi err={}", hresult_hex(qi_hr));
        }
    }
    if (!low_latency_period) {
        init_hr = audio_client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            stream_flags,
            0,
            0,
            stream_format,
            nullptr);
    }
    if (FAILED(init_hr)) {
        log_error_fmt("event=capture.start_failed backend=wasapi stage=initialize err={}", hresult_hex(init_hr));
        signal_start_state(start_state, map_start_hresult(init_hr));
        return;
    }

    const HRESULT event_hr = audio_client->SetEventHandle(audio_event_);
    if (FAILED(event_hr)) {
        log_error_fmt("event=capture.start_failed backend=wasapi stage=set_event_handle err={}", hresult_hex(event_hr));
        signal_start_state(start_state, map_start_hresult(event_hr));
        return;
    }

    UINT32 buffer_frames = 0;
    const HRESULT buffer_hr = audio_client->GetBufferSize(&buffer_frames);
    if (FAILED(buffer_hr) || buffer_frames == 0) {
        log_error_fmt("event=capture.start_failed backend=wasapi stage=get_buffer_size err={}", hresult_hex(buffer_hr));
        signal_start_state(start_state, map_start_hresult(buffer_hr));
        return;
    }

    IAudioCaptureClient* raw_capture_client = nullptr;
    const HRESULT service_hr = audio_client->GetService(
        __uuidof(IAudioCaptureClient),
        reinterpret_cast<void**>(&raw_capture_client));
    if (FAILED(service_hr) || raw_capture_client == nullptr) {
        log_error_fmt("event=capture.start_failed backend=wasapi stage=capture_client err={}", hresult_hex(service_hr));
        signal_start_state(start_state, map_start_hresult(service_hr));
        return;
    }
    ComPtr<IAudioCaptureClient> capture_client(raw_capture_client);

    // 静音缓冲只服务 AUDCLNT_BUFFERFLAGS_SILENT packet（其 payload 内容未定义，
    // 必须由调用方提供数字静音）。它**不再**用于时间线补偿——backend 不合成样本。
    const std::size_t silence_frames = buffer_frames;
    const std::size_t silence_bytes = actual_format->bytes_for_frames(
        static_cast<std::uint32_t>(silence_frames));
    std::vector<std::byte> silence;
    try {
        silence.resize(silence_bytes, actual_format->silence_byte());
    } catch (...) {
        signal_start_state(start_state, AudioError::BackendFailed);
        return;
    }

    AudioCaptureInfo actual_info;
    actual_info.format = *actual_format;
    // 端点缓冲帧数。INPUT 走 IAudioClient3 时这是最小周期对应的缓冲，loopback 只能拿到
    // 引擎默认周期对应的缓冲（见上面初始化处的说明）。
    actual_info.frames_per_buffer = buffer_frames;

    log_debug_fmt("event=capture.stream_ready backend=wasapi channels={} sample_rate_hz={} buffer_frames={} source={} low_latency_period={} device=\"{}\"",
        actual_info.format.channels, actual_info.format.sample_rate, actual_info.frames_per_buffer,
        static_cast<int>(config.source), low_latency_period, aqua::log_quote(device_id));

    const HRESULT start_hr = audio_client->Start();
    if (FAILED(start_hr)) {
        log_error_fmt("event=capture.start_failed backend=wasapi stage=start err={}", hresult_hex(start_hr));
        signal_start_state(start_state, map_start_hresult(start_hr));
        return;
    }

    // restart 会再次走到这里：持锁重写，诊断线程的 info() 快照要么读到旧值、要么读到新值，
    // 不会撕裂。
    {
        std::lock_guard lock(info_mutex_);
        info_ = actual_info;
    }
    log_debug_fmt("event=capture.stream_starting backend=wasapi device=\"{}\" channels={} sample_rate_hz={} buffer_frames={} loopback={}",
        aqua::log_quote(device_id), actual_info.format.channels, actual_info.format.sample_rate,
        actual_info.frames_per_buffer, config.source == AudioCaptureSource::OUTPUT_LOOPBACK);
    running_.store(true, std::memory_order_release);
    signal_start_state(start_state, AudioError::None);

    HANDLE wait_handles[2] = { stop_event_, audio_event_ };
    bool stopping = false;

    // ---- 事件饥饿检测状态（仅音频线程访问）----
    // 20ms 超时只用来发现"没有真实 packet"，不产生任何样本。判定为 quiescent
    // 后上报一次状态；恢复时按 QPC 欠账算出 gap_frames 一并上报，供时间线层
    // 推进媒体时间戳（CaptureTimeline 自己也会按块级 QPC 计算，二者互为校验）。
    bool quiescent = false;
    auto last_packet_time = std::chrono::steady_clock::now();
    std::uint64_t last_end_qpc_ns = 0;

    // QPC 转 ns：先除后乘，避免 counter × 1e9 在长时间开机后溢出。
    // 频率恒定，首次调用缓存一次（magic static 线程安全），数值语义不变。
    const auto qpc_now_ns = []() noexcept -> std::uint64_t {
        static const LARGE_INTEGER frequency = [] {
            LARGE_INTEGER f { };
            ::QueryPerformanceFrequency(&f);
            return f;
        }();
        LARGE_INTEGER counter { };
        if (!::QueryPerformanceCounter(&counter) || frequency.QuadPart <= 0) {
            return 0;
        }
        const auto ticks = static_cast<std::uint64_t>(counter.QuadPart);
        const auto freq = static_cast<std::uint64_t>(frequency.QuadPart);
        return (ticks / freq) * 1000000000ULL + ((ticks % freq) * 1000000000ULL) / freq;
    };

    const auto epoch_ms = [](std::chrono::steady_clock::time_point tp) noexcept {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(tp.time_since_epoch()).count());
    };

    // 结束一轮 quiescent：累计时长、更新 max、清 current 起点。
    const auto end_quiescence = [this](std::chrono::steady_clock::time_point end) noexcept {
        const auto since = quiescent_since_ms_.load(std::memory_order_relaxed);
        if (since == 0) {
            return std::uint64_t { 0 };
        }
        const auto end_ms = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(end.time_since_epoch()).count());
        const auto ms = end_ms > since ? end_ms - since : 0;
        quiescent_ms_.fetch_add(ms, std::memory_order_relaxed);
        auto current_max = max_quiescent_ms_.load(std::memory_order_relaxed);
        while (ms > current_max
            && !max_quiescent_ms_.compare_exchange_weak(current_max, ms,
                std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
        quiescent_since_ms_.store(0, std::memory_order_release);
        return ms;
    };

    // 状态事件只上报事实，不携带 AudioError。运行在音频线程 → 调用方必须 RT-safe。
    const auto emit_state = [this](AudioCaptureState state, std::uint64_t gap_frames) noexcept {
        if (state_callback_) {
            state_callback_(AudioCaptureStateEvent {
                state, gap_frames, generation_.load(std::memory_order_acquire) });
        }
    };

    // ---- packet 形状 / 吞吐量的每包结算（音频线程内）----
    // 只统计真实 packet（SILENT 内容是真实样本），因此 captured_frames/callbacks
    // 即平均 packet 大小，packet_frames_min/max 反映 WASAPI 变长 packet 的抖动。
    const auto record_real_packet = [this](std::uint32_t frames,
                                        std::uint32_t frame_bytes) noexcept {
        captured_frames_.fetch_add(frames, std::memory_order_relaxed);
        captured_bytes_.fetch_add(
            static_cast<std::uint64_t>(frames) * frame_bytes, std::memory_order_relaxed);
        packet_frames_last_.store(frames, std::memory_order_relaxed);
        auto current_min = packet_frames_min_.load(std::memory_order_relaxed);
        while (frames < current_min
            && !packet_frames_min_.compare_exchange_weak(current_min, frames,
                std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
        auto current_max = packet_frames_max_.load(std::memory_order_relaxed);
        while (frames > current_max
            && !packet_frames_max_.compare_exchange_weak(current_max, frames,
                std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
    };

    while (!stopping) {
        const DWORD wait_result = ::WaitForMultipleObjects(2, wait_handles, FALSE, kCaptureEventTimeoutMs);
        if (wait_result == WAIT_OBJECT_0) {
            stopping = true;
            break;
        }
        if (wait_result != WAIT_OBJECT_0 + 1 && wait_result != WAIT_TIMEOUT) {
            pending_error_.store(AudioError::BackendFailed, std::memory_order_release);
            if (error_event_ != nullptr) {
                ::SetEvent(error_event_);
            }
            break;
        }
        const bool timed_out = (wait_result == WAIT_TIMEOUT);
        if (!timed_out) {
            audio_events_.fetch_add(1, std::memory_order_relaxed);
        }

        // 一个事件可能对应多个 packet；超时探测也走同一条路径，把 client 缓冲排空。
        for (;;) {
            // 持续供包时内层排空可能一直拿不到空 packet；每轮检查 stop，避免
            // teardown/设备切换卡在 join，同时保证单次唤醒工作量有界。
            if (::WaitForSingleObject(stop_event_, 0) == WAIT_OBJECT_0) {
                stopping = true;
                break;
            }
            UINT32 packet_frames = 0;
            packet_queries_.fetch_add(1, std::memory_order_relaxed);
            HRESULT hr = capture_client->GetNextPacketSize(&packet_frames);
            if (FAILED(hr)) {
                const AudioError error = map_runtime_hresult(hr);
                pending_error_.store(error, std::memory_order_release);
                if (error_event_ != nullptr) {
                    ::SetEvent(error_event_);
                }
                stopping = true;
                break;
            }

            if (packet_frames == 0) {
                packet_empty_.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            packets_ready_.fetch_add(1, std::memory_order_relaxed);
            BYTE* data = nullptr;
            UINT32 frames_to_read = 0;
            DWORD flags = 0;
            UINT64 device_position = 0;
            UINT64 qpc_position = 0;
            hr = capture_client->GetBuffer(
                &data,
                &frames_to_read,
                &flags,
                &device_position,
                &qpc_position);
            if (FAILED(hr)) {
                const AudioError error = map_runtime_hresult(hr);
                pending_error_.store(error, std::memory_order_release);
                if (error_event_ != nullptr) {
                    ::SetEvent(error_event_);
                }
                stopping = true;
                break;
            }

            get_buffer_success_.fetch_add(1, std::memory_order_relaxed);

            if (frames_to_read == 0) {
                capture_client->ReleaseBuffer(0);
                // break 而**不是** continue：本层是无界的排空循环，循环体内不检查
                // stop_event_。GetNextPacketSize 报非零而 GetBuffer 给 0 帧是
                // 未文档化的引擎不一致，若 continue 则每轮都重新查询、永远不
                // 退出——MMCSS 线程热转，且 stop() 会永久卡在 join() 里。
                // break 回到外层 WaitForMultipleObjects，那里第一句就检查停止
                // 事件；未消费的 packet 留到下一轮，会话不受损。
                break;
            }
            record_real_packet(frames_to_read, actual_format->frame_bytes());

            const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            const bool discontinuity = (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0;
            const bool timestamp_error = (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) != 0;
            const bool timestamp_invalid = timestamp_error || qpc_position == 0;
            const bool position_invalid = timestamp_invalid;
            if (discontinuity) {
                data_discontinuity_events_.fetch_add(1, std::memory_order_relaxed);
                // RT 线程日志（见本文件顶部 AQUA_SERVER_RT_DEBUG_LOG）。
#if AQUA_SERVER_RT_DEBUG_LOG
                log_debug_fmt("event=capture.discontinuity backend=wasapi reason=engine_data_discontinuity frames={}",
                    frames_to_read);
#endif
            }
            if (position_invalid) {
                position_invalid_events_.fetch_add(1, std::memory_order_relaxed);
            }
            if (discontinuity || position_invalid) {
                // Do not derive a clock rate across an engine discontinuity or invalid
                // timestamp. A valid discontinuity packet becomes the first point in the
                // new epoch; invalid packets are excluded until a later valid one.
                position_epoch_.fetch_add(1, std::memory_order_relaxed);
                has_position_sample_.store(false, std::memory_order_release);
            }
            const std::size_t byte_count = actual_format->bytes_for_frames(frames_to_read);
            std::span<const std::byte> payload;
            if (silent) {
                if (byte_count > silence.size()) {
                    capture_client->ReleaseBuffer(frames_to_read);
                    pending_error_.store(AudioError::BackendFailed, std::memory_order_release);
                    if (error_event_ != nullptr) {
                        ::SetEvent(error_event_);
                    }
                    stopping = true;
                    break;
                }
                payload = std::span<const std::byte>(silence.data(), byte_count);
            } else {
                payload = std::span<const std::byte>(
                    reinterpret_cast<const std::byte*>(data), byte_count);
            }

            // QPC 是"该 packet 首样本"的墙钟（100ns 单位），是时间线层识别真实
            // 断流的权威依据；device_position 一并交给上层，供诊断/后续使用。
            const std::uint64_t qpc_ns = !timestamp_invalid
                ? util::saturating_mul_u64(qpc_position, 100ULL)
                : 0;
            const auto packet_now = std::chrono::steady_clock::now();

            if (!position_invalid) {
                const auto steady_ns = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        packet_now.time_since_epoch())
                        .count());
                const auto captured_total = captured_frames_.load(std::memory_order_relaxed);
                const auto captured_at_packet_start = captured_total - frames_to_read;
                if (!has_position_sample_.load(std::memory_order_relaxed)) {
                    first_device_position_.store(device_position, std::memory_order_relaxed);
                    first_qpc_ns_.store(qpc_ns, std::memory_order_relaxed);
                    first_position_captured_frames_.store(captured_at_packet_start,
                        std::memory_order_relaxed);
                    first_position_steady_ns_.store(steady_ns, std::memory_order_relaxed);
                    has_position_sample_.store(true, std::memory_order_release);
                }
                last_device_position_.store(device_position, std::memory_order_relaxed);
                last_qpc_ns_.store(qpc_ns, std::memory_order_relaxed);
                // Align the frame counter with the packet's first-sample timestamp, so
                // posfr last-first is directly comparable to Δdevice_position/ΔQPC.
                last_position_captured_frames_.store(captured_at_packet_start,
                    std::memory_order_relaxed);
                last_position_steady_ns_.store(steady_ns, std::memory_order_relaxed);
            }

            std::uint64_t resume_gap_frames = 0;
            const bool resumed = quiescent;
            if (resumed) {
                if (qpc_ns != 0 && last_end_qpc_ns != 0 && qpc_ns > last_end_qpc_ns) {
                    const auto gap_ns = qpc_ns - last_end_qpc_ns;
                    resume_gap_frames = static_cast<std::uint64_t>(std::llround(
                        static_cast<double>(gap_ns) * static_cast<double>(actual_format->sample_rate)
                        / 1'000'000'000.0));
                }
                last_resume_gap_frames_.store(resume_gap_frames, std::memory_order_relaxed);
                (void)end_quiescence(packet_now);
                quiescent = false;
                // RT 线程日志（见本文件顶部 AQUA_SERVER_RT_DEBUG_LOG）。
#if AQUA_SERVER_RT_DEBUG_LOG
                log_debug_fmt("event=capture.resumed backend=wasapi gap_frames={}", resume_gap_frames);
#endif
            }
            last_packet_time = packet_now;

            const auto block_state = silent ? AudioCaptureState::Silent : AudioCaptureState::Active;
            capture_state_.store(block_state, std::memory_order_relaxed);
            if (silent) {
                silent_callbacks_.fetch_add(1, std::memory_order_relaxed);
            }
            callbacks_.fetch_add(1, std::memory_order_relaxed);

            const std::uint32_t block_flags
                = (silent ? static_cast<std::uint32_t>(AudioBlockFlag::Silent) : 0U)
                | (discontinuity
                        ? static_cast<std::uint32_t>(AudioBlockFlag::DataDiscontinuity)
                        : 0U)
                | (timestamp_invalid
                        ? static_cast<std::uint32_t>(AudioBlockFlag::TimestampError)
                        : 0U);
            AudioBlock block { payload, device_position, qpc_ns, frames_to_read, block_flags };
            frame_callback_(block);

            if (qpc_ns != 0) {
                const auto frame_duration_ns = static_cast<std::uint64_t>(std::llround(
                    static_cast<double>(frames_to_read) * 1'000'000'000.0
                    / static_cast<double>(actual_format->sample_rate)));
                last_end_qpc_ns = util::saturating_add_u64(qpc_ns, frame_duration_ns);
            }
            if (resumed) {
                emit_state(block_state, resume_gap_frames);
            }

            hr = capture_client->ReleaseBuffer(frames_to_read);
            if (FAILED(hr)) {
                const AudioError error = map_runtime_hresult(hr);
                pending_error_.store(error, std::memory_order_release);
                if (error_event_ != nullptr) {
                    ::SetEvent(error_event_);
                }
                stopping = true;
                break;
            }
        }
        if (stopping) {
            break;
        }

        // ---- 每轮探测：只发现"没有真实 packet"，不产生样本 ----
        // 空事件（切歌时 engine 空 signal）、引擎 quiescence、驱动停滞都由这一个
        // 判据覆盖。上报后由 CaptureTimeline / 接收端各自按契约处理。
        if (!quiescent) {
            const auto now = std::chrono::steady_clock::now();
            const auto idle_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - last_packet_time)
                                     .count();
            if (idle_ms >= static_cast<std::chrono::milliseconds::rep>(kQuiescentAfterMs)) {
                quiescent = true;
                capture_state_.store(AudioCaptureState::Quiescent, std::memory_order_relaxed);
                quiescent_events_.fetch_add(1, std::memory_order_relaxed);
                quiescent_since_ms_.store(epoch_ms(now), std::memory_order_release);
                emit_state(AudioCaptureState::Quiescent, 0);
                // RT 线程日志（见本文件顶部 AQUA_SERVER_RT_DEBUG_LOG）。
#if AQUA_SERVER_RT_DEBUG_LOG
                log_debug("event=capture.quiescent backend=wasapi reason=no_real_data");
#endif
            }
        }

        // 源静默：每轮超时发一个 tick（无样本、只有 QPC）。这是"源没有产生样本"的
        // 权威信号，CaptureTimeline 据此按墙钟 skip 推进媒体时钟（只跳不写 PCM）;
        // backend 与 timeline 都不合成任何样本，掩盖完全在 playback。
        if (quiescent) {
            AudioBlock tick { };
            tick.data = { };
            tick.device_position = 0;
            tick.qpc_ns = qpc_now_ns();
            tick.frames = 0;
            tick.flags = static_cast<std::uint32_t>(AudioBlockFlag::TimelineTick);
            frame_callback_(tick);
        }
    }

    if (quiescent) {
        (void)end_quiescence(std::chrono::steady_clock::now());
    }

    (void)audio_client->Stop();
    running_.store(false, std::memory_order_release);
    // RT 线程日志（见本文件顶部 AQUA_SERVER_RT_DEBUG_LOG）。
#if AQUA_SERVER_RT_DEBUG_LOG
    log_debug("event=capture.audio_thread_exited backend=wasapi");
#endif
}

void WasapiAudioCapture::event_thread_main(StreamGeneration generation) noexcept
{
    HANDLE wait_handles[2] = { stop_event_, error_event_ };

    for (;;) {
        const DWORD wait_result = ::WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
        if (wait_result == WAIT_OBJECT_0) {
            log_debug("event=capture.event_thread_stopped backend=wasapi");
            return;
        }
        if (wait_result != WAIT_OBJECT_0 + 1) {
            log_error_fmt("event=capture.error_thread_wait_failed backend=wasapi result={}", wait_result);
            return;
        }

        error_dispatch_pending_.store(true, std::memory_order_release);
        const AudioError error = pending_error_.exchange(AudioError::None, std::memory_order_acq_rel);
        if (error == AudioError::None) {
            error_dispatch_pending_.store(false, std::memory_order_release);
            continue;
        }

        log_debug_fmt("event=capture.event backend=wasapi err={} stream_generation={}",
            audio_error_name(error), generation);
        if (event_callback_) {
            event_callback_(AudioStreamEvent { error, generation });
        } else {
            log_warn_fmt("event=capture.error backend=wasapi code={}", static_cast<int>(error));
        }
        error_dispatch_pending_.store(false, std::memory_order_release);
        return;
    }
}

} // namespace aqua::audio::wasapi
