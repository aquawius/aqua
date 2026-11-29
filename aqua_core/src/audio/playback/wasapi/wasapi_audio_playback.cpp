#include "audio/playback/wasapi/wasapi_audio_playback.h"

#include "aqua/audio/playback/fill_silence.h"
#include "aqua/audio/devices/audio_device_manager.h"
#include "aqua/logger/logger.h"
#include "audio/public/wasapi/wasapi_com.h"
#include "audio/public/wasapi/wasapi_engine_period.h"
#include "audio/public/wasapi/wasapi_endpoint_padding.h"
#include "audio/public/wasapi/wasapi_error.h"
#include "audio/public/wasapi/wasapi_format.h"
#include "audio/public/wasapi/wasapi_lifecycle.h"
#include "audio/public/wasapi/wasapi_string.h"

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
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

// RT（音频渲染线程）诊断日志开关：默认关闭。下面的 log 位于 MMCSS 渲染线程内
// （MMCSS 任务档，见 doc/devices_and_switching.md §8.3；首选 Pro Audio，失败逐级降级），spdlog 内部有锁，同步调用会
// 破坏实时契约；仅离线排查时临时置 1。
// 边界：只覆盖"流已启动后"的渲染循环 + 线程进出标记。流建立前的设备打开 /
// 格式协商失败日志不设门——此时 start() 仍阻塞在 start_state 上、流尚未运行，
// 不存在音频故障风险，而它们正是"设备打不开"的唯一诊断。
#ifndef AQUA_CLIENT_RT_DEBUG_LOG
#define AQUA_CLIENT_RT_DEBUG_LOG 0
#endif

namespace aqua::audio::wasapi {

WasapiAudioPlayback::WasapiAudioPlayback(AudioDeviceManager& device_manager)
    : device_manager_(device_manager)
{
    log_debug("event=playback.backend_created backend=wasapi");
}

WasapiAudioPlayback::~WasapiAudioPlayback()
{
    stop();
}

std::expected<void, AudioError> WasapiAudioPlayback::start(
    const AudioPlaybackConfig& config,
    AudioPlaybackCallback callback,
    AudioPlaybackEventCallback event_callback) noexcept
{
    // 路由请求（devices/audio_route.h）：System = 由平台解析默认端点；
    // Application = 绑定到显式 endpoint。
    const auto requested_device = config.route.endpoint_request();
    log_debug_fmt("event=playback.config backend=wasapi route={} device=\"{}\" channels={} sample_rate_hz={} encoding={} buffer_frames={}",
        audio_route_authority_name(config.route.authority),
        aqua::log_quote(requested_device ? requested_device->value() : std::string("default")),
        config.format.channels, config.format.sample_rate, static_cast<int>(config.format.encoding),
        config.frames_per_buffer);

    if (running_.load(std::memory_order_acquire) || audio_thread_.joinable() || event_thread_.joinable()) {
        log_error("event=playback.start_rejected backend=wasapi reason=already_running");
        return std::unexpected(AudioError::AlreadyRunning);
    }

    if (!callback) {
        log_error("event=playback.start_rejected backend=wasapi reason=callback_empty");
        return std::unexpected(AudioError::InvalidArgument);
    }
    if (!config.format.is_valid()) {
        log_error("event=playback.start_rejected backend=wasapi reason=format_invalid");
        return std::unexpected(AudioError::InvalidArgument);
    }

    const auto resolved = device_manager_.resolve(AudioDeviceDirection::OUTPUT, requested_device);
    if (!resolved) {
        log_error_fmt("event=playback.start_failed backend=wasapi stage=device_resolve err={}", audio_error_name(resolved.error()));
        return std::unexpected(resolved.error());
    }
    log_debug_fmt("event=playback.device_resolved backend=wasapi id=\"{}\" name=\"{}\" default={}",
        aqua::log_quote(resolved->id.value()), aqua::log_quote(resolved->name), resolved->is_default);

    ScopedHandle stop_event(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
    ScopedHandle audio_event(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
    ScopedHandle error_event(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!stop_event || !audio_event || !error_event) {
        const auto error = ::GetLastError();
        log_error_fmt("event=playback.start_failed backend=wasapi stage=sync_event_create code={} message=\"{}\"",
            error, aqua::log_quote(format_system_error_message(std::error_code(static_cast<int>(error), std::system_category()))));
        return std::unexpected(AudioError::BackendFailed);
    }

    stop_event_ = stop_event.release();
    audio_event_ = audio_event.release();
    error_event_ = error_event.release();

    frame_callback_ = std::move(callback);
    event_callback_ = std::move(event_callback);
    pending_error_.store(AudioError::None, std::memory_order_release);
    error_dispatch_pending_.store(false, std::memory_order_release);
    // 认领新流：事件线程按值捕获这个代号，manager 据此判别事件归属。
    // 代号取自单调计数器，stop() 的归零不会让它重号（见头文件注释）。
    const StreamGeneration this_generation
        = generation_counter_.fetch_add(1, std::memory_order_acq_rel) + 1;
    generation_.store(this_generation, std::memory_order_release);

    const auto start_state = std::make_shared<StreamStartState>();
    try {
        audio_thread_ = std::jthread(
            [this, device_id = resolved->id.value(), config, start_state](std::stop_token st) {
                // request_stop（stop()/析构）→ SetEvent 唤醒 WaitForMultipleObjects，
                // 否则 jthread 析构的 auto-join 会挂在事件等待上。句柄在 join 之后
                // 才关闭（见 stop()），存活的 stop_callback 不会看到已关闭句柄。
                const std::stop_callback wake_on_stop(st, [this] {
                    if (stop_event_ != nullptr) {
                        ::SetEvent(static_cast<HANDLE>(stop_event_));
                    }
                });
                audio_thread_main(std::move(device_id), config, start_state);
            });
    } catch (...) {
        stop();
        return std::unexpected(AudioError::BackendFailed);
    }

    if (!wait_for_start_state(start_state)) {
        // 超时：音频线程仍卡在启动期的 COM 调用里（坏驱动 / 设备被拔）。
        // stop() 会 request_stop + join——若COM 真的永久阻塞，join 也会随之等待，
        // 但至少这里留下一条 Error 级现场，而不是一个永不返回的 start()。
        log_error_fmt("event=playback.start_failed backend=wasapi stage=start_handshake timeout_ms={} device=\"{}\"",
            kStartHandshakeTimeout.count(), aqua::log_quote(resolved->id.value()));
        stop();
        return std::unexpected(AudioError::BackendFailed);
    }

    if (start_state->result != AudioError::None) {
        log_debug_fmt("event=playback.start_failed backend=wasapi stage=init err={}", audio_error_name(start_state->result));
        stop();
        return std::unexpected(start_state->result);
    }

    try {
        event_thread_ = std::jthread([this, this_generation](std::stop_token st) {
            const std::stop_callback wake_on_stop(st, [this] {
                if (error_event_ != nullptr) {
                    ::SetEvent(static_cast<HANDLE>(error_event_));
                }
            });
            event_thread_main(this_generation);
        });
        log_debug("event=playback.event_thread_started backend=wasapi");
    } catch (const std::system_error& e) {
        log_error_fmt("event=playback.start_failed backend=wasapi stage=event_thread_start code={} message=\"{}\"",
            e.code().value(), aqua::log_quote(format_system_error_message(e.code())));
        stop();
        return std::unexpected(AudioError::BackendFailed);
    } catch (const std::exception& e) {
        log_error_fmt("event=playback.start_failed backend=wasapi stage=event_thread_start err=\"{}\"", aqua::log_quote(format_exception_message(e)));
        stop();
        return std::unexpected(AudioError::BackendFailed);
    } catch (...) {
        log_error("event=playback.start_failed backend=wasapi stage=event_thread_start reason=unknown_exception");
        stop();
        return std::unexpected(AudioError::BackendFailed);
    }

    log_info_fmt("event=playback.backend_started backend=wasapi device=\"{}\" performance={} frames_per_burst={} capacity_frames={} channels={} sample_rate_hz={}",
        aqua::log_quote(resolved->id.value()),
        audio_stream_performance_name(info_performance_mode_.load(std::memory_order_relaxed)),
        info_frames_per_burst_.load(std::memory_order_relaxed),
        info_buffer_frames_.load(std::memory_order_relaxed),
        config.format.channels, config.format.sample_rate);
    return { };
}

bool WasapiAudioPlayback::is_running() const noexcept
{
    return running_.load(std::memory_order_acquire);
}

AudioStreamInfo WasapiAudioPlayback::stream_info() const noexcept
{
    // sample_rate=0 表示尚未 start（或已 stop 清零）→ backend=None。
    if (info_sample_rate_.load(std::memory_order_relaxed) == 0) {
        return { };
    }
    AudioStreamInfo info;
    info.backend = AudioStreamInfo::Backend::Wasapi;
    info.sample_rate = info_sample_rate_.load(std::memory_order_relaxed);
    info.channels = info_channels_.load(std::memory_order_relaxed);
    info.performance_mode = info_performance_mode_.load(std::memory_order_relaxed);
    info.frames_per_burst = info_frames_per_burst_.load(std::memory_order_relaxed);
    info.engine_period_frames = info_engine_period_frames_.load(std::memory_order_relaxed);
    info.engine_period_min_frames = info_engine_period_min_frames_.load(std::memory_order_relaxed);
    info.engine_period_max_frames = info_engine_period_max_frames_.load(std::memory_order_relaxed);
    info.engine_period_default_frames = info_engine_period_default_frames_.load(std::memory_order_relaxed);
    info.engine_period_fundamental_frames = info_engine_period_fundamental_frames_.load(std::memory_order_relaxed);
    info.engine_resampling = info_engine_resampling_.load(std::memory_order_relaxed);
    info.mix_sample_rate = info_mix_sample_rate_.load(std::memory_order_relaxed);
    info.mix_channels = info_mix_channels_.load(std::memory_order_relaxed);
    // shared mode 事件缓冲：端点缓冲即容量（策略 = 永远填满设备缓冲）。
    info.buffer_capacity_frames = info_buffer_frames_.load(std::memory_order_relaxed);
    // WASAPI 的端点缓冲**就是**实际 buffer size（与 capacity 同值）；输出侧当前
    // 压了多少帧 = GetCurrentPadding（端点缓冲里还没被设备消费的帧数）——它在
    // 渲染趟开始前缓存（诊断线程不得跨线程调 COM），故此处用缓存值。
    info.buffer_size_frames = info.buffer_capacity_frames;
    info.output_buffering_frames = info_padding_frames_.load(std::memory_order_relaxed);
    // 运行期统计（Gauge）：实际渲染趟数 + 端点缓冲当前填充（GetCurrentPadding 缓存）。
    info.callback_count = stats_callback_count_.load(std::memory_order_relaxed);
    info.current_padding_frames = info_padding_frames_.load(std::memory_order_relaxed);
    info.empty_event_skips = stats_empty_event_skips_.load(std::memory_order_relaxed);
    info.catchup_frames = info_catchup_frames_.load(std::memory_order_relaxed);
    info.catchup_frames_max = info_catchup_frames_max_.load(std::memory_order_relaxed);
    info.callback_cost_ns = stats_callback_cost_ns_.load(std::memory_order_relaxed);
    info.callback_cost_max_ns = stats_callback_cost_max_ns_.load(std::memory_order_relaxed);
    info.callback_overruns = stats_callback_overruns_.load(std::memory_order_relaxed);
    info.endpoint_latency_ns = info_clock_latency_ns_.load(std::memory_order_relaxed);
    info.clock_position_ticks = info_clock_position_ticks_.load(std::memory_order_relaxed);
    info.clock_frequency_hz = info_clock_frequency_hz_.load(std::memory_order_relaxed);
    // 激活的 endpoint 即所请求设备（doc/devices_and_switching.md §8.3）。
    try {
        std::lock_guard lock(info_device_mutex_);
        info.device_id = info_device_id_;
    } catch (...) {
        // lock 失败理论上不可达；device_id 留空即可（noexcept 契约优先）。
    }
    return info;
}

void WasapiAudioPlayback::stop() noexcept
{
    log_debug("event=playback.stop_requested backend=wasapi");
    // 先同时置位两个事件：无论 stop() 从哪个线程调用，audio/event 两个工作
    // 线程都会被唤醒并退出（自连接场景下当前线程在返回后由自身循环体退出）。
    // jthread：request_stop 同步执行线程体内注册的 stop_callback（SetEvent 唤醒
    // WaitForMultipleObjects），与原先直接 SetEvent 等价；线程未启动（start
    // 失败路径）时为空操作。两个线程各自唤醒。
    audio_thread_.request_stop();
    event_thread_.request_stop();

    // join 不能自连接（会抛 std::system_error）。自连接时跳过对自身的 join，
    // 但仍 join 另一工作线程；handle 与回调的回收推迟到后续 stop()/析构完成，
    // 避免在本线程仍在使用这些 handle 时提前关闭。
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
        return;
    }

    frame_callback_ = nullptr;
    event_callback_ = nullptr;
    pending_error_.store(AudioError::None, std::memory_order_release);
    error_dispatch_pending_.store(false, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    // 撤销认领：此后 manager 的 provenance 过滤会丢弃本世代的任何迟到事件。
    generation_.store(kNoStreamGeneration, std::memory_order_release);

    // 诊断缓存清零（线程已 join，无并发写）：stream_info() 回到 backend=None。
    info_sample_rate_.store(0, std::memory_order_relaxed);
    info_channels_.store(0, std::memory_order_relaxed);
    info_performance_mode_.store(0, std::memory_order_relaxed);
    info_frames_per_burst_.store(0, std::memory_order_relaxed);
    info_buffer_frames_.store(0, std::memory_order_relaxed);
    info_engine_period_frames_.store(0, std::memory_order_relaxed);
    info_engine_period_min_frames_.store(0, std::memory_order_relaxed);
    info_engine_period_max_frames_.store(0, std::memory_order_relaxed);
    info_engine_period_default_frames_.store(0, std::memory_order_relaxed);
    info_engine_period_fundamental_frames_.store(0, std::memory_order_relaxed);
    info_engine_resampling_.store(false, std::memory_order_relaxed);
    info_mix_sample_rate_.store(0, std::memory_order_relaxed);
    info_mix_channels_.store(0, std::memory_order_relaxed);
    stats_empty_event_skips_.store(0, std::memory_order_relaxed);
    info_catchup_frames_.store(0, std::memory_order_relaxed);
    info_catchup_frames_max_.store(0, std::memory_order_relaxed);
    stats_callback_cost_ns_.store(0, std::memory_order_relaxed);
    stats_callback_cost_max_ns_.store(0, std::memory_order_relaxed);
    stats_callback_overruns_.store(0, std::memory_order_relaxed);
    info_clock_latency_ns_.store(0, std::memory_order_relaxed);
    info_clock_position_ticks_.store(0, std::memory_order_relaxed);
    info_clock_frequency_hz_.store(0, std::memory_order_relaxed);
    period_ns_.store(0, std::memory_order_relaxed);
    padding_target_frames_.store(0, std::memory_order_relaxed);
    stats_callback_count_.store(0, std::memory_order_relaxed);
    info_padding_frames_.store(0, std::memory_order_relaxed);
    {
        std::lock_guard lock(info_device_mutex_);
        info_device_id_ = AudioDeviceId { };
    }

    if (stop_event_ != nullptr) {
        ::CloseHandle(static_cast<HANDLE>(stop_event_));
        stop_event_ = nullptr;
    }
    if (audio_event_ != nullptr) {
        ::CloseHandle(static_cast<HANDLE>(audio_event_));
        audio_event_ = nullptr;
    }
    if (error_event_ != nullptr) {
        ::CloseHandle(static_cast<HANDLE>(error_event_));
        error_event_ = nullptr;
    }
}

void WasapiAudioPlayback::audio_thread_main(
    std::string device_id,
    AudioPlaybackConfig config,
    std::shared_ptr<StreamStartState> start_state) noexcept
{
    try {
        audio_thread_main_impl(std::move(device_id), std::move(config), start_state);
    } catch (const std::exception& e) {
        log_error_fmt("event=playback.error backend=wasapi thread=audio err=\"{}\"", aqua::log_quote(format_exception_message(e)));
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
                ::SetEvent(static_cast<HANDLE>(error_event_));
            }
        }
    } catch (...) {
        log_error("event=playback.error backend=wasapi thread=audio reason=unknown_exception");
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
                ::SetEvent(static_cast<HANDLE>(error_event_));
            }
        }
    }
}

void WasapiAudioPlayback::audio_thread_main_impl(
    std::string device_id,
    AudioPlaybackConfig config,
    std::shared_ptr<StreamStartState> start_state)
{
    ScopedComInitialization com;
    if (!com.usable()) {
        signal_start_state(start_state, AudioError::BackendFailed);
        return;
    }

    // MMCSS 降级链（回放侧）：'Pro Audio' -> 'Playback' -> 不使用。注册失败**不改变
    // 启动结果**（MMCSS 只提升调度优先级，拿不到也照常工作），但必须留下一条**无条件**
    // 日志 —— 旧实现把它藏在 RT 调试宏里，release 下完全静默，"这条链路没有实时优先级"
    // 因此永远无从知晓。位置安全：音频线程尚未进入实时循环。
    const ScopedMmcssTask mmcss { kMmcssTaskProAudio, kMmcssTaskPlayback };
    if (mmcss.outcome() == ScopedMmcssTask::Outcome::Preferred) {
        log_info("event=playback.mmscss backend=wasapi outcome=preferred task=\"Pro Audio\"");
    } else if (mmcss.outcome() == ScopedMmcssTask::Outcome::Fallback) {
        log_warn("event=playback.mmscss backend=wasapi outcome=fallback task=\"Playback\" preferred_task=\"Pro Audio\"");
    } else {
        log_warn_fmt("event=playback.mmscss backend=wasapi outcome=unavailable preferred_task=\"Pro Audio\" fallback_task=\"Playback\" code={}",
            mmcss.last_error());
    }

    IMMDeviceEnumerator* raw_enumerator = nullptr;
    HRESULT hr = ::CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator),
        reinterpret_cast<void**>(&raw_enumerator));
    if (FAILED(hr) || raw_enumerator == nullptr) {
        log_error_fmt("event=playback.start_failed backend=wasapi stage=device_enumerator err={}",
            hresult_hex(hr));
        signal_start_state(start_state, map_start_hresult(hr));
        return;
    }
    ComPtr<IMMDeviceEnumerator> enumerator(raw_enumerator);

    std::wstring wide_id = wasapi::wide_from_utf8(device_id);
    if (wide_id.empty()) {
        signal_start_state(start_state, AudioError::InvalidArgument);
        return;
    }

    IMMDevice* raw_device = nullptr;
    hr = enumerator->GetDevice(wide_id.c_str(), &raw_device);
    if (FAILED(hr) || raw_device == nullptr) {
        signal_start_state(start_state, AudioError::DeviceNotFound);
        return;
    }
    ComPtr<IMMDevice> device(raw_device);

    IAudioClient* raw_audio_client = nullptr;
    hr = device->Activate(
        __uuidof(IAudioClient),
        CLSCTX_ALL,
        nullptr,
        reinterpret_cast<void**>(&raw_audio_client));
    if (FAILED(hr) || raw_audio_client == nullptr) {
        log_error_fmt("event=playback.start_failed backend=wasapi stage=activate err={}", hresult_hex(hr));
        signal_start_state(start_state, map_start_hresult(hr));
        return;
    }
    ComPtr<IAudioClient> audio_client(raw_audio_client);

    WAVEFORMATEX* raw_mix_format = nullptr;
    hr = audio_client->GetMixFormat(&raw_mix_format);
    if (FAILED(hr) || raw_mix_format == nullptr) {
        log_error_fmt("event=playback.start_failed backend=wasapi stage=mix_format err={}", hresult_hex(hr));
        signal_start_state(start_state, map_start_hresult(hr));
        return;
    }
    // CoTaskPtr 接管：下面的日志会分配（可抛 bad_alloc），裸 CoTaskMemFree 会被跳过。
    // （capture 侧早已是 unique_ptr 风格，此处对齐；对象 8 字节、无函数指针开销。）
    const CoTaskPtr<WAVEFORMATEX> mix_format(raw_mix_format);
    log_debug_fmt("event=playback.mix_format backend=wasapi tag={} channels={} sample_rate_hz={} bits_per_sample={} block_align={}",
        mix_format->wFormatTag, mix_format->nChannels, mix_format->nSamplesPerSec,
        mix_format->wBitsPerSample, mix_format->nBlockAlign);

    auto requested_wave = make_wave_format(config.format);
    if (!requested_wave) {
        signal_start_state(start_state, AudioError::InvalidArgument);
        return;
    }
    const WAVEFORMATEX* stream_format = requested_wave->get();
    log_debug_fmt("event=playback.format_requested backend=wasapi block_align={} sample_rate_hz={} bits_per_sample={}",
        stream_format->nBlockAlign, stream_format->nSamplesPerSec, stream_format->wBitsPerSample);

    // ---- 诊断：端点混音格式 vs 请求格式 ----
    // 两者不一致 ⇒ Windows 的 SRC 在线路里（Windows 上音频发飘 / 发晚的头号原因）。
    // 此前只有一行启动日志，运行期完全不可见。
    //
    // 判定**用真正的 mix format**（GetMixFormat），不用 IsFormatSupported 的
    // closest_match：closest_match 在 S_OK（原生支持）时也会返回请求格式本身，
    // 据它判"是否重采样"会把结论判反（S_OK → 报"在重采样"，恰是反的）。
    // 混音格式在上面的 GetMixFormat 处已经拿到，这里只是把它接进诊断。
    //
    // （赋值放在下面变量声明之后——C++ 不允许用未声明的名字。）
    const bool mix_differs_from_request =
        (mix_format->nSamplesPerSec != stream_format->nSamplesPerSec)
        || (mix_format->nChannels != stream_format->nChannels);

    ComPtr<IAudioClient3> audio_client3;
    {
        IAudioClient3* raw_client3 = nullptr;
        if (SUCCEEDED(audio_client->QueryInterface(
                __uuidof(IAudioClient3), reinterpret_cast<void**>(&raw_client3)))
            && raw_client3 != nullptr) {
            audio_client3.reset(raw_client3);
        }
    }

    bool use_client3 = false;
    UINT32 period_frames = 0;
    UINT32 fundamental_period = 0; // 引擎基本周期（仅 IAudioClient3 可知；诊断用）
    // 把已经算出来/问出来但只进日志的值接进 stream_info。
    UINT32 default_period_frames = 0; // 引擎默认周期（仅 IAudioClient3）
    UINT32 min_period_frames = 0; // 设备允许的最小周期
    UINT32 max_period_frames = 0; // 设备允许的最大周期
    UINT32 fundamental_period_frames = 0; // 引擎基本周期（选定周期的"粒度单位"）
    bool engine_resampling = false; // 端点混音格式 ≠ 请求格式 ⇒ OS SRC 在线路里
    UINT32 mix_sample_rate = 0;
    UINT32 mix_channels = 0;
    // 混音格式（真值，来自 GetMixFormat）接进诊断：与请求格式不同 = OS SRC 在线路里。
    mix_sample_rate = mix_format->nSamplesPerSec;
    mix_channels = mix_format->nChannels;
    engine_resampling = mix_differs_from_request;
    log_debug_fmt("event=playback.iaudioclient3 backend=wasapi state={}", audio_client3 ? "available" : "unavailable");
    if (audio_client3) {
        AudioClientProperties properties { };
        properties.cbSize = sizeof(properties);
        properties.bIsOffload = FALSE;
        properties.eCategory = AudioCategory_Media;
        properties.Options = AUDCLNT_STREAMOPTIONS_MATCH_FORMAT;

        const HRESULT properties_hr = audio_client3->SetClientProperties(&properties);
        if (SUCCEEDED(properties_hr)) {
            WAVEFORMATEX* raw_closest = nullptr;
            const HRESULT support_hr = audio_client3->IsFormatSupported(
                AUDCLNT_SHAREMODE_SHARED,
                stream_format,
                &raw_closest);
            const CoTaskPtr<WAVEFORMATEX> closest_match { raw_closest };
            // closest_match **不再用于诊断**（它的语义随 S_OK/S_FALSE 变，拿它判
            // "是否重采样"会判反，见上面 mix format 处的说明）；这里留着只为
            // CoTaskMemFree 接管 raw_closest 的所有权。
            if (support_hr == S_OK) {
                UINT32 default_period = 0;
                UINT32 minimum_period = 0;
                UINT32 maximum_period = 0;

                const HRESULT period_hr = audio_client3->GetSharedModeEnginePeriod(
                    stream_format,
                    &default_period,
                    &fundamental_period,
                    &minimum_period,
                    &maximum_period);
                if (SUCCEEDED(period_hr)) {
                    // 诊断：三个周期界。是否重采样由 mix format 判定（见上），
                    // 不用 closest_match —— S_OK 时它等于请求格式，据此判会判反。
                    default_period_frames = default_period;
                    min_period_frames = minimum_period;
                    max_period_frames = maximum_period;
                    fundamental_period_frames = fundamental_period;
                    period_frames = choose_engine_period(
                        config.frames_per_buffer,
                        fundamental_period,
                        minimum_period,
                        maximum_period);
                    if (period_frames != 0) {
                        use_client3 = true;
                        log_debug_fmt(
                            "event=playback.engine_period backend=wasapi default_frames={} fundamental_frames={} min_frames={} max_frames={} selected_frames={}",
                            default_period,
                            fundamental_period,
                            minimum_period,
                            maximum_period,
                            period_frames);
                    }
                }
            } else if (support_hr != AUDCLNT_E_UNSUPPORTED_FORMAT) {
                log_warn_fmt("event=playback.start_failed backend=wasapi stage=client3_format_check err={}",
                    hresult_hex(support_hr));
            }
        } else {
            log_warn_fmt("event=playback.start_failed backend=wasapi stage=client3_properties err={}",
                hresult_hex(properties_hr));
        }
    }

    if (!use_client3) {
        WAVEFORMATEX* raw_closest = nullptr;
        const HRESULT support_hr = audio_client->IsFormatSupported(
            AUDCLNT_SHAREMODE_SHARED,
            stream_format,
            &raw_closest);
        const CoTaskPtr<WAVEFORMATEX> closest_match { raw_closest };
        // S_OK = 原生支持；S_FALSE = 引擎可重采样（共享模式直接沿用请求格式、由引擎
        // 转换）。仅 FAILED 才是真正不支持。
        // 诊断（是否重采样）由 mix format 判定，见上面 GetMixFormat 处的说明。
        if (FAILED(support_hr)) {
            log_error_fmt("event=playback.start_failed backend=wasapi stage=format_check err={}", hresult_hex(support_hr));
            signal_start_state(start_state,
                support_hr == AUDCLNT_E_UNSUPPORTED_FORMAT
                    ? AudioError::FormatUnsupported
                    : map_start_hresult(support_hr));
            return;
        }
    }

    const DWORD stream_flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    if (use_client3) {
        hr = audio_client3->InitializeSharedAudioStream(
            stream_flags,
            period_frames,
            stream_format,
            nullptr);

        // 优先用 IAudioClient3，但设备/引擎可能拒绝所请求的低延迟周期
        // （AUDCLNT_E_INVALID_DEVICE_PERIOD / ENGINE_PERIODICITY_LOCKED 等），
        // 即便旧的 shared-mode 路径可用。此时回退到 IAudioClient。
        //
        // ⚠️ 这条回退之所以成立，靠的是**两次调用的 flag 集完全一致**（都只有
        // EVENTCALLBACK，且它是该 API 文档支持的唯一 flag）：实机实测，该调用失败后
        // 同一对象仍能用旧式 Initialize 初始化（周期类失败与 flag 类失败都验过）。
        // 反过来，若被拒的是某个 flag（AUDCLNT_E_INVALID_STREAM_FLAG），同一对象随后带
        // **同一批 flag** 的旧式 Initialize 也会一并失败 —— 那时回退等于不存在。所以给这个
        // IAudioClient3 调用**加任何新 flag 之前**，必须先确认它被支持，否则回退路径会
        // 静默变成死代码（采集侧的 LOOPBACK 就是这种形态，见 wasapi_audio_capture.cpp）。
        if (FAILED(hr)) {
            log_warn_fmt(
                "event=playback.client3_init_failed backend=wasapi err={} fallback=legacy",
                hresult_hex(hr));
            use_client3 = false;

            WAVEFORMATEX* raw_closest = nullptr;
            const HRESULT support_hr = audio_client->IsFormatSupported(
                AUDCLNT_SHAREMODE_SHARED,
                stream_format,
                &raw_closest);
            const CoTaskPtr<WAVEFORMATEX> closest_match { raw_closest };
            // 同前：S_FALSE（引擎可重采样）非错误，仅 FAILED 才拒绝。
            if (FAILED(support_hr)) {
                signal_start_state(start_state,
                    support_hr == AUDCLNT_E_UNSUPPORTED_FORMAT
                        ? AudioError::FormatUnsupported
                        : map_start_hresult(support_hr));
                return;
            }
        }
    }
    if (!use_client3) {
        // 在 shared-mode 事件驱动缓冲下，两个 duration 参数都必须为 0；
        // 由 WASAPI 依据音频引擎调度周期自行决定缓冲大小。
        hr = audio_client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            stream_flags,
            0,
            0,
            stream_format,
            nullptr);
    }
    if (FAILED(hr)) {
        log_error_fmt("event=playback.start_failed backend=wasapi stage=initialize err={}", hresult_hex(hr));
        signal_start_state(start_state, map_start_hresult(hr));
        return;
    }

    hr = audio_client->SetEventHandle(static_cast<HANDLE>(audio_event_));
    if (FAILED(hr)) {
        log_error_fmt("event=playback.start_failed backend=wasapi stage=set_event_handle err={}", hresult_hex(hr));
        signal_start_state(start_state, map_start_hresult(hr));
        return;
    }

    UINT32 buffer_frames = 0;
    hr = audio_client->GetBufferSize(&buffer_frames);
    if (FAILED(hr) || buffer_frames == 0) {
        log_error_fmt("event=playback.start_failed backend=wasapi stage=get_buffer_size err={}", hresult_hex(hr));
        signal_start_state(start_state, map_start_hresult(hr));
        return;
    }
    log_debug_fmt("event=playback.stream_ready backend=wasapi device=\"{}\" mode={} period_frames={} buffer_frames={} block_align={} sample_rate_hz={} channels={} bits_per_sample={}",
        aqua::log_quote(device_id), use_client3 ? "client3" : "legacy", period_frames, buffer_frames,
        stream_format->nBlockAlign, stream_format->nSamplesPerSec, stream_format->nChannels,
        stream_format->wBitsPerSample);

    // 引擎周期换算成 ns：回调开销要跟"这一拍有多少预算"比才有意义
    // （cost=1ms 配 3.6ms 周期是安全的，配 1.2ms 就是每拍都迟到）。
    period_ns_.store(
        (period_frames != 0 && stream_format->nSamplesPerSec != 0)
            ? static_cast<std::uint64_t>(period_frames) * 1'000'000'000ull
                / stream_format->nSamplesPerSec
            : 0,
        std::memory_order_relaxed);

    // 端点水位：把"每拍灌满"改成"维持 periods × 周期"。period_frames==0 的 legacy
    // 路径或 periods<=0 时退回 buffer_frames（灌满旧行为）。详见 wasapi_endpoint_padding.h。
    padding_target_frames_.store(
        wasapi::resolve_padding_target_frames(
            buffer_frames, period_frames, config.endpoint_padding_periods),
        std::memory_order_relaxed);

    // ---- 缓存实际 stream 运行参数（诊断 stream_info()；一次性快照）----
    info_sample_rate_.store(stream_format->nSamplesPerSec, std::memory_order_relaxed);
    info_channels_.store(stream_format->nChannels, std::memory_order_relaxed);
    info_performance_mode_.store(
        use_client3 ? AudioStreamInfo::kPerformanceLowLatency : AudioStreamInfo::kPerformanceNone,
        std::memory_order_relaxed);
    // frames_per_burst **修正**：历史上这里存的是 fundamental_period（引擎基本周期），
    // 而真正传给 InitializeSharedAudioStream 的是 period_frames（requested==0 时通常是
    // fundamental 的整数倍，可能差数倍）——ClientRuntime 的几何地板回退值拿它当"引擎
    // 周期"会算错数倍。现在存**选定周期**；fundamental 单列一个字段（它是选定周期的
    // "粒度单位"——选定周期必是它的整数倍，两个都报出来才解释得了"周期为什么是 336
    // 而最小周期是 48"）。
    // legacy（非 client3）路径三个周期界都未知，period_frames 也是 0。
    const UINT32 reported_burst = (period_frames != 0) ? period_frames : fundamental_period;
    info_frames_per_burst_.store(reported_burst, std::memory_order_relaxed);
    info_engine_period_frames_.store(reported_burst, std::memory_order_relaxed);
    info_engine_period_min_frames_.store(min_period_frames, std::memory_order_relaxed);
    info_engine_period_max_frames_.store(max_period_frames, std::memory_order_relaxed);
    info_engine_period_default_frames_.store(default_period_frames, std::memory_order_relaxed);
    info_engine_period_fundamental_frames_.store(
        fundamental_period_frames != 0 ? fundamental_period_frames : fundamental_period,
        std::memory_order_relaxed);
    info_engine_resampling_.store(engine_resampling, std::memory_order_relaxed);
    info_mix_sample_rate_.store(mix_sample_rate, std::memory_order_relaxed);
    info_mix_channels_.store(mix_channels, std::memory_order_relaxed);
    info_buffer_frames_.store(buffer_frames, std::memory_order_relaxed);
    {
        std::lock_guard lock(info_device_mutex_);
        info_device_id_ = AudioDeviceId(device_id);
    }

    IAudioRenderClient* raw_render_client = nullptr;
    hr = audio_client->GetService(
        __uuidof(IAudioRenderClient),
        reinterpret_cast<void**>(&raw_render_client));
    if (FAILED(hr) || raw_render_client == nullptr) {
        log_error_fmt("event=playback.start_failed backend=wasapi stage=render_client err={}", hresult_hex(hr));
        signal_start_state(start_state, map_start_hresult(hr));
        return;
    }
    ComPtr<IAudioRenderClient> render_client(raw_render_client);

    // Start 之前先用静音预填充 endpoint 到**目标水位**（而不是整块缓冲）。这样能在
    // start() 返回前避免确定性的启动 underrun，且不会提前触发应用回调；预填到水位
    // 而非灌满，稳态 padding 从一开始就落在低延迟设定值上。
    // 静音字节规则的唯一来源是 AudioFormat::silence_byte()（U8=0x80，其余=0x00）。
    const std::byte silence_fill = config.format.silence_byte();
    const UINT32 prefill_frames = padding_target_frames_.load(std::memory_order_relaxed);
    BYTE* data = nullptr;
    hr = render_client->GetBuffer(prefill_frames, &data);
    if (FAILED(hr) || data == nullptr) {
        log_error_fmt("event=playback.start_failed backend=wasapi stage=initial_get_buffer err={}", hresult_hex(hr));
        signal_start_state(start_state, map_start_hresult(hr));
        return;
    }
    std::ranges::fill(
        std::span { reinterpret_cast<std::byte*>(data),
            static_cast<std::size_t>(prefill_frames) * stream_format->nBlockAlign },
        silence_fill);
    hr = render_client->ReleaseBuffer(prefill_frames, 0);
    if (FAILED(hr)) {
        log_error_fmt("event=playback.start_failed backend=wasapi stage=initial_release_buffer err={}", hresult_hex(hr));
        signal_start_state(start_state, map_start_hresult(hr));
        return;
    }

    hr = audio_client->Start();
    if (FAILED(hr)) {
        log_error_fmt("event=playback.start_failed backend=wasapi stage=start err={}", hresult_hex(hr));
        signal_start_state(start_state, map_start_hresult(hr));
        return;
    }

    // ---- IAudioClock / 端点自报延迟 ----
    // 两条互不依赖的证据：IAudioClock 给设备时钟频率与播放位置（位置在渲染
    // 循环里每 16 拍采一次），IAudioClient::GetStreamLatency 给端点自己报的
    // 输出延迟。与"输出已压帧数"（我们的记账差）对比着看才能分清是"我们算错"
    // 还是"端点确实这么慢"。取失败一律记 0（未上报），不影响播放。
    ComPtr<IAudioClock> clock; // 与流同寿命：渲染循环里每 16 拍采一次播放位置
    {
        IAudioClock* raw_clock = nullptr;
        hr = audio_client->GetService(__uuidof(IAudioClock), reinterpret_cast<void**>(&raw_clock));
        if (SUCCEEDED(hr) && raw_clock != nullptr) {
            clock.reset(raw_clock);
            UINT64 frequency = 0;
            if (SUCCEEDED(clock->GetFrequency(&frequency))) {
                info_clock_frequency_hz_.store(frequency, std::memory_order_relaxed);
            }
        } else {
            log_debug_fmt("event=playback.audio_clock_unavailable backend=wasapi err={}", hresult_hex(hr));
        }
        // 端点自报延迟来自 IAudioClient::GetStreamLatency（100ns 单位），
        // 不是 IAudioClock 的方法（IAudioClock 只有 Frequency/Position）。
        REFERENCE_TIME latency = 0; // 100ns 单位（LONGLONG）
        const HRESULT latency_hr = audio_client->GetStreamLatency(&latency);
        if (SUCCEEDED(latency_hr) && latency > 0) {
            info_clock_latency_ns_.store(static_cast<std::uint64_t>(latency) * 100ull,
                std::memory_order_relaxed);
        }
        // 0 / 失败 = 该端点未上报（界面上显示"—"）。把 hr 一起打出来，免得
        // "为什么这一行总是空"变成下一个要猜的问题。
        log_debug_fmt("event=playback.audio_clock backend=wasapi frequency_hz={} latency_ns={} hr={}",
            info_clock_frequency_hz_.load(std::memory_order_relaxed),
            info_clock_latency_ns_.load(std::memory_order_relaxed),
            hresult_hex(latency_hr));
    }

    log_debug_fmt("event=playback.stream_starting backend=wasapi device=\"{}\" channels={} sample_rate_hz={} mode={} period_frames={} buffer_frames={}",
        aqua::log_quote(device_id), config.format.channels, config.format.sample_rate,
        use_client3 ? "client3" : "legacy", period_frames, buffer_frames);
    running_.store(true, std::memory_order_release);
    signal_start_state(start_state, AudioError::None);

    HANDLE wait_handles[2] {
        static_cast<HANDLE>(stop_event_),
        static_cast<HANDLE>(audio_event_),
    };

    // 运行期失败退出：必须**先**置 running_=false 再 SetEvent。
    // 反序会让 event 线程在 running_ 仍为 true 时派发错误回调；上层
    // (ClientRuntime::service_playback_recovery) 据此认定"当前流健康"，把真实
    // 故障当成"被替换旧流的迟到错误"吸收掉，从而跳过本次恢复（只能等 500ms
    // 后的 silent-death 兜底，且错误通道会先误报"已恢复"）。
    auto fail_with = [this](AudioError e) noexcept {
        running_.store(false, std::memory_order_release);
        pending_error_.store(e, std::memory_order_release);
        ::SetEvent(static_cast<HANDLE>(error_event_));
    };

    for (;;) {
        const DWORD wait_result = ::WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
        if (wait_result == WAIT_OBJECT_0) {
            // RT 线程日志（见本文件顶部 AQUA_CLIENT_RT_DEBUG_LOG）。
#if AQUA_CLIENT_RT_DEBUG_LOG
            log_debug("event=playback.stop_event_received backend=wasapi");
#endif
            break;
        }
        if (wait_result != WAIT_OBJECT_0 + 1) {
            fail_with(AudioError::BackendFailed);
            break;
        }

        UINT32 padding_frames = 0;
        hr = audio_client->GetCurrentPadding(&padding_frames);
        if (FAILED(hr)) {
            fail_with(map_runtime_hresult(hr));
            break;
        }
        if (padding_frames > buffer_frames) {
            fail_with(AudioError::BackendFailed);
            break;
        }
        // 运行期统计：缓存当前 padding（音频线程写，诊断线程只读缓存，
        // 绝不跨线程调 GetCurrentPadding）。
        info_padding_frames_.store(padding_frames, std::memory_order_relaxed);

        const UINT32 available_frames = buffer_frames - padding_frames;
        if (available_frames == 0) {
            // 事件到了但端点缓冲**已满**、无事可写。⚠️ 这**不是** underrun：真正的
            // "我们迟到了"是下面 write_frames 很大（设备已把缓冲吃空，必须一次补
            // 一大块）——那由 catchup_frames 量化。
            stats_empty_event_skips_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        // 水位写入量：把 padding 维持到目标水位，而不是灌满整块缓冲。稳态下恰好
        // 写一个引擎周期；设备多吃了（迟到）则 padding 更低、本拍多写以追平。
        // target>=buffer（periods<=0 或 legacy）时 padding_write_frames 退回 available，
        // 即旧的灌满行为。
        const UINT32 target_frames = padding_target_frames_.load(std::memory_order_relaxed);
        const UINT32 write_frames = wasapi::padding_write_frames(
            buffer_frames, padding_frames, target_frames);
        if (write_frames == 0) {
            // padding 已在目标水位之上：本拍不写（与"缓冲满"同类，跑在设备前面）。
            stats_empty_event_skips_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        // 本拍写入量 ≈ 这次"迟到"了多少：正常 ≈ 引擎周期，远大于周期即明显迟到。
        info_catchup_frames_.store(write_frames, std::memory_order_relaxed);
        {
            const UINT32 prev_max = info_catchup_frames_max_.load(std::memory_order_relaxed);
            if (write_frames > prev_max) {
                info_catchup_frames_max_.store(write_frames, std::memory_order_relaxed);
            }
        }
        // 实际渲染趟数（真正会调用 frame_callback_ 的次数）。
        stats_callback_count_.fetch_add(1, std::memory_order_relaxed);

        data = nullptr;
        hr = render_client->GetBuffer(write_frames, &data);
        if (FAILED(hr) || data == nullptr) {
            fail_with(map_runtime_hresult(hr));
            break;
        }

        const std::size_t output_bytes = static_cast<std::size_t>(write_frames) * stream_format->nBlockAlign;
        std::span<std::byte> output(
            reinterpret_cast<std::byte*>(data), output_bytes);

        // ---- 回调开销：只量 frame_callback_ 本身，不含
        // GetBuffer/ReleaseBuffer（那两条是引擎的阻塞调用，混进来就分不清
        // "我们慢"还是"引擎慢"）。两次 steady_clock ≈ 40ns，占空比可忽略。----
        const auto cost_t0 = std::chrono::steady_clock::now();
        std::uint32_t written_frames = 0;
        try {
            written_frames = frame_callback_(output);
        } catch (const std::exception& e) {
#if AQUA_CLIENT_RT_DEBUG_LOG
            log_error_fmt("event=playback.callback_error backend=wasapi err=\"{}\"", aqua::log_quote(format_exception_message(e)));
#else
            (void)e;
#endif
            written_frames = 0;
            pending_error_.store(AudioError::BackendFailed, std::memory_order_release);
        } catch (...) {
#if AQUA_CLIENT_RT_DEBUG_LOG
            log_error("event=playback.callback_error backend=wasapi reason=unknown_exception");
#endif
            written_frames = 0;
            pending_error_.store(AudioError::BackendFailed, std::memory_order_release);
        }

        const auto cost_t1 = std::chrono::steady_clock::now();
        const auto cost_ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(cost_t1 - cost_t0).count());
        stats_callback_cost_ns_.store(cost_ns, std::memory_order_relaxed);
        {
            const auto prev_max = stats_callback_cost_max_ns_.load(std::memory_order_relaxed);
            if (cost_ns > prev_max) {
                stats_callback_cost_max_ns_.store(cost_ns, std::memory_order_relaxed);
            }
            // 超过这一拍的预算 = 这一拍来不及（下一拍就要追赶）。
            const auto budget_ns = period_ns_.load(std::memory_order_relaxed);
            if (budget_ns != 0 && cost_ns > budget_ns) {
                stats_callback_overruns_.fetch_add(1, std::memory_order_relaxed);
            }
        }

        if (written_frames > write_frames) {
            // RT 线程日志（见本文件顶部 AQUA_CLIENT_RT_DEBUG_LOG）。
#if AQUA_CLIENT_RT_DEBUG_LOG
            log_error_fmt(
                "event=playback.callback_overrun backend=wasapi returned_frames={} available_frames={}",
                written_frames,
                write_frames);
#endif
            written_frames = 0;
            pending_error_.store(AudioError::InvalidArgument, std::memory_order_release);
        }

        fill_silence_tail(output,
            static_cast<std::size_t>(written_frames) * stream_format->nBlockAlign,
            silence_fill);

        hr = render_client->ReleaseBuffer(write_frames, 0);
        if (FAILED(hr)) {
            fail_with(map_runtime_hresult(hr));
            break;
        }

        // 设备播放位置：每 16 拍采一次（COM 调用只在 audio 线程做——它是
        // MTA 的所有者；诊断线程读原子缓存，绝不跨线程碰 COM）。
        if (clock && (stats_callback_count_.load(std::memory_order_relaxed) & 0x0Full) == 0) {
            UINT64 position = 0;
            UINT64 qpc = 0;
            if (SUCCEEDED(clock->GetPosition(&position, &qpc))) {
                info_clock_position_ticks_.store(position, std::memory_order_relaxed);
            }
        }

        if (pending_error_.load(std::memory_order_acquire) != AudioError::None) {
            running_.store(false, std::memory_order_release);
            ::SetEvent(static_cast<HANDLE>(error_event_));
            break;
        }
    }

    (void)audio_client->Stop();
    running_.store(false, std::memory_order_release);
    // RT 线程日志（见本文件顶部 AQUA_CLIENT_RT_DEBUG_LOG）。
#if AQUA_CLIENT_RT_DEBUG_LOG
    log_debug("event=playback.audio_thread_exited backend=wasapi");
#endif
}

void WasapiAudioPlayback::event_thread_main(StreamGeneration generation) noexcept
{
    log_debug("event=playback.event_thread_entered backend=wasapi");
    const HANDLE wait_handles[2] {
        static_cast<HANDLE>(stop_event_),
        static_cast<HANDLE>(error_event_),
    };

    for (;;) {
        const DWORD result = ::WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
        if (result == WAIT_OBJECT_0) {
            log_debug("event=playback.event_thread_stopped backend=wasapi");
            return;
        }
        if (result != WAIT_OBJECT_0 + 1) {
            log_error_fmt("event=playback.error_thread_wait_failed backend=wasapi result={}", result);
            return;
        }

        // 先建立投递 fence，再取走 pending_error_：监督线程在二者之间看不到
        // “错误已消失但 callback 尚未执行”的空窗。callback 返回后才清 fence。
        error_dispatch_pending_.store(true, std::memory_order_release);
        const AudioError error = pending_error_.exchange(
            AudioError::None, std::memory_order_acq_rel);
        if (error == AudioError::None) {
            error_dispatch_pending_.store(false, std::memory_order_release);
            continue;
        }
        log_debug_fmt("event=playback.event backend=wasapi err={} stream_generation={}",
            audio_error_name(error), generation);
        if (event_callback_) {
            try {
                event_callback_(AudioStreamEvent { error, generation });
            } catch (...) {
                log_error("event=playback.event_callback_exception backend=wasapi");
            }
        } else {
            log_warn_fmt("event=playback.error backend=wasapi err={}", audio::audio_error_name(error));
        }
        error_dispatch_pending_.store(false, std::memory_order_release);
        return;
    }
}

} // namespace aqua::audio::wasapi
