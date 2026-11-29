// AAudio 回放后端实现。设计决议：doc/android.md §3。

#include "audio/playback/aaudio/aaudio_audio_playback.h"

#include "aqua/audio/devices/audio_device_manager.h"
#include "aqua/logger/logger.h"
#include "audio/devices/aaudio/aaudio_device_manager.h"
#include "audio/public/aaudio/aaudio_error.h"
#include "audio/public/aaudio/aaudio_format.h"
#include "aqua/audio/playback/fill_silence.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <utility>

// RT（AAudio data callback）诊断日志开关：默认关闭。data callback 运行在
// AAudio 的实时线程上，spdlog 内部有锁，同步调用会破坏实时契约；仅离线排查
// 时临时置 1。不覆盖 on_error_callback：按 AAudio 语义它由独立的错误回调
// 线程投递（见 doc/android.md §3.3 / audio_playback.h），非 RT 渲染线程。
#ifndef AQUA_CLIENT_RT_DEBUG_LOG
#define AQUA_CLIENT_RT_DEBUG_LOG 0
#endif

namespace aqua::audio::aaudio {
namespace {

    // AudioStreamInfo 统一词汇与 AAudio 原生枚举数值锁定（诊断契约）。
    static_assert(AAUDIO_PERFORMANCE_MODE_NONE == AudioStreamInfo::kPerformanceNone,
        "AAudio performance mode values must match AudioStreamInfo vocabulary");
    static_assert(AAUDIO_PERFORMANCE_MODE_LOW_LATENCY == AudioStreamInfo::kPerformanceLowLatency,
        "AAudio performance mode values must match AudioStreamInfo vocabulary");
    static_assert(AAUDIO_PERFORMANCE_MODE_POWER_SAVING == AudioStreamInfo::kPerformancePowerSaving,
        "AAudio performance mode values must match AudioStreamInfo vocabulary");

    // 低延迟模式只改变 AAudio 的 stream 类型，不保证 buffer size 一定小；
    // 部分设备仍会给 50ms+ 的默认缓冲。低延迟路径尝试收到 2 个 burst
    // （48k/192 帧 burst = 8ms）；申请失败或没有变低就回退到系统默认。
    // 1 个 burst 没有调度余量，不作为产品默认。
    constexpr std::uint32_t kLowLatencyBufferBursts = 2;

} // namespace

AAudioAudioPlayback::AAudioAudioPlayback(AudioDeviceManager& device_manager)
    : device_manager_(device_manager)
{
    log_debug("event=playback.backend_created backend=aaudio");
}

AAudioAudioPlayback::~AAudioAudioPlayback()
{
    stop();
}

std::expected<void, AudioError> AAudioAudioPlayback::start(
    const AudioPlaybackConfig& config,
    AudioPlaybackCallback callback,
    AudioPlaybackEventCallback event_callback) noexcept
{
    // 路由请求（devices/audio_route.h）：跟随系统 = 不带端点 id，AudioPolicy
    // 保有路由权；Application = 绑定到具体 id。
    const auto requested_device = config.route.endpoint_request();
    log_debug_fmt("event=playback.config backend=aaudio route={} device=\"{}\" channels={} sample_rate_hz={} encoding={} buffer_frames={} low_latency={}",
        audio_route_authority_name(config.route.authority),
        aqua::log_quote(requested_device ? requested_device->value() : std::string("system")),
        config.format.channels, config.format.sample_rate, static_cast<int>(config.format.encoding),
        config.frames_per_buffer, config.low_latency);

    // 半死流防护：error callback 把共享 state 的 running 置 false 但不 close
    // （close 留给控制线程 stop()，避免在回调线程内关流死锁）。若不经 stop()
    // 直接 start()，旧 stream_ 会被覆盖泄漏且旧 data 回调仍在飞。
    {
        std::lock_guard lock(state_mutex_);
        if (stream_ != nullptr
            || (current_state_ && current_state_->running.load(std::memory_order_acquire))) {
            log_error("event=playback.start_rejected backend=aaudio reason=already_running");
            return std::unexpected(AudioError::AlreadyRunning);
        }
    }
    if (!callback) {
        log_error("event=playback.start_rejected backend=aaudio reason=callback_empty");
        return std::unexpected(AudioError::InvalidArgument);
    }
    if (!config.format.is_valid()) {
        log_error("event=playback.start_rejected backend=aaudio reason=format_invalid");
        return std::unexpected(AudioError::InvalidArgument);
    }

    const auto requested_format = to_aaudio_format(config.format.encoding);
    if (!requested_format) {
        log_error_fmt("event=playback.start_rejected backend=aaudio reason=encoding_not_supported encoding={}",
            static_cast<int>(config.format.encoding));
        return std::unexpected(requested_format.error());
    }

    // resolve 仅用于设备方向校验与日志；实际是否绑定端点由下面的
    // setDeviceId 分支按路由权威决定。
    const auto resolved = device_manager_.resolve(AudioDeviceDirection::OUTPUT, requested_device);
    if (!resolved) {
        log_error_fmt("event=playback.start_failed backend=aaudio stage=device_resolve err={}", audio_error_name(resolved.error()));
        return std::unexpected(resolved.error());
    }
    log_debug_fmt("event=playback.device_resolved backend=aaudio id=\"{}\" name=\"{}\" default={}",
        aqua::log_quote(resolved->id.value()), aqua::log_quote(resolved->name), resolved->is_default);

    // builder RAII：所有退出路径统一 delete。无状态 deleter 的 unique_ptr，
    // 取代局部 BuilderGuard（后者可拷贝、builder 未判空）。
    struct BuilderDeleter {
        void operator()(AAudioStreamBuilder* builder) const noexcept
        {
            if (builder != nullptr) {
                AAudioStreamBuilder_delete(builder);
            }
        }
    };

    // ---- 流身份槽位与共享状态 ----
    // data callback 使用 StreamSlot；error callback 只拿 generation 令牌，并从
    // 注册表取 shared_ptr<StreamState>。两条 open 路径共用同一 slot/state/generation。
    std::shared_ptr<detail::StreamState> state;
    try {
        state = std::make_shared<detail::StreamState>(
            generation_counter_.fetch_add(1, std::memory_order_acq_rel) + 1);
        auto slot = std::make_unique<StreamSlot>();
        slot->self = this;
        slot->generation = state->generation;
        slot->state = state.get();
        slot->context = std::make_shared<CallbackContext>();
        slot->context->callback = std::move(callback);
        current_slot_ = std::move(slot);
        {
            std::lock_guard lock(state_mutex_);
            current_state_ = state;
        }
    } catch (...) {
        current_slot_.reset();
        {
            std::lock_guard lock(state_mutex_);
            current_state_.reset();
        }
        return std::unexpected(AudioError::BackendFailed);
    }

    state->set_event_callback(std::move(event_callback));

    // 播放设备路由（doc/devices_and_switching.md §8.4）：Application 权威下把
    // "android:N" 编码的显式设备映射为 setDeviceId；System 权威**不设**——
    // 这正是让系统输出切换器保有路由权的原因。
    //
    // 注意平台事实边界（doc/devices_and_switching.md §2.3）：setDeviceId 仅对 USB/BT
    // 外接设备可靠，对内建设备（扬声器/听筒）行为未定义。钉住内建设备时 AudioPolicy 可能
    // 立刻把流断开，这由 PlaybackManager 的 settle 预算吸收（见
    // playback_manager.h 的 kRouteSettleWindow），backend 不做特判。
    // 只解析一次，两条 open 路径共用（避免重试重复打日志）。
    std::optional<std::int32_t> pinned_device_id;
    if (config.route.is_pinned()) {
        pinned_device_id = parse_aaudio_device_id(*requested_device);
        if (pinned_device_id.has_value()) {
            log_debug_fmt("event=playback.routing backend=aaudio device_id={}", *pinned_device_id);
        }
        // 非法格式已在 resolve() 阶段拒绝，这里防御性跳过。
    }

    // ---- 「建 builder -> 全量配置 -> open」的完整流程（可重复调用）----
    // 抽成 lambda 是为了低延迟降级重试能拿到一个**全新的 builder**：AAudio 没有文档
    // 承诺"openStream 失败的 builder 可复用"，而本项目在 WASAPI 那边吃过"被判非法的
    // 状态黏在对象上、回退静默变成死代码"的亏（见 wasapi_audio_capture.cpp 里
    // LOOPBACK 为何连试都不试），所以这里按最坏假设做 —— 每次都从零重放整份配置，
    // 不依赖任何未文档化的对象状态。
    // builder_create_ok 只用于让失败日志指出卡在哪一步（createStreamBuilder 还是 open）。
    bool builder_create_ok = true;
    const auto open_stream = [&](aaudio_performance_mode_t mode,
                                 AAudioStream** out_stream) -> aaudio_result_t {
        AAudioStreamBuilder* raw_builder = nullptr;
        const aaudio_result_t create_result = AAudio_createStreamBuilder(&raw_builder);
        if (create_result != AAUDIO_OK || raw_builder == nullptr) {
            builder_create_ok = false;
            return create_result;
        }
        const std::unique_ptr<AAudioStreamBuilder, BuilderDeleter> builder { raw_builder };

        // 契约格式全量下发；采样率是否被系统 SRC 由回读校验决定（设计决议 §3.1）。
        AAudioStreamBuilder_setFormat(raw_builder, *requested_format);
        AAudioStreamBuilder_setChannelCount(raw_builder, static_cast<int32_t>(config.format.channels));
        AAudioStreamBuilder_setSampleRate(raw_builder, static_cast<int32_t>(config.format.sample_rate));
        AAudioStreamBuilder_setDirection(raw_builder, AAUDIO_DIRECTION_OUTPUT);
        AAudioStreamBuilder_setPerformanceMode(raw_builder, mode);
        AAudioStreamBuilder_setSharingMode(raw_builder, AAUDIO_SHARING_MODE_SHARED);
        AAudioStreamBuilder_setUsage(raw_builder, AAUDIO_USAGE_MEDIA);
        if (pinned_device_id.has_value()) {
            AAudioStreamBuilder_setDeviceId(raw_builder, *pinned_device_id);
        }
        // framesPerCallback 自适应（设计决议 §3.2）：不设固定回调粒度，
        // AAudio 按设备原生 burst 分发，播放窗口的 prefill/几何地板最准。
        // config.frames_per_buffer 在这里只作为**容量上限**下发（0 = 不设置容量，由 AAudio
        // 按 performance mode 自行决定）。容量 != 实际 buffer size：`setBufferCapacityInFrames`
        // 只是天花板，AAudio 可以不占满；真正决定本后端延迟的是 buffer *size*
        // （`AAudioStream_setBufferSizeInFrames`），本项目不设置。低延迟靠 `low_latency`
        // —— AAUDIO_PERFORMANCE_MODE_LOW_LATENCY 使用更小的缓冲区。
        // 折算走 frames_per_buffer_as_int32()：容量参数是 int32_t，u32 直转会让超大请求变负数
        // （契约见 playback.config.h）。
        if (config.frames_per_buffer != 0) {
            AAudioStreamBuilder_setBufferCapacityInFrames(
                raw_builder, frames_per_buffer_as_int32(config.frames_per_buffer));
        }

        // data callback 绑定 slot；error callback 只接收 generation 整数令牌。
        // 两条 open 路径共用同一 slot/state/generation。
        AAudioStreamBuilder_setDataCallback(
            raw_builder, &AAudioAudioPlayback::on_data_callback, current_slot_.get());
        AAudioStreamBuilder_setErrorCallback(
            raw_builder, &AAudioAudioPlayback::on_error_callback,
            reinterpret_cast<void*>(static_cast<std::uintptr_t>(state->generation)));

        return AAudioStreamBuilder_openStream(raw_builder, out_stream);
    };

    const aaudio_performance_mode_t requested_mode = config.low_latency
        ? AAUDIO_PERFORMANCE_MODE_LOW_LATENCY
        : AAUDIO_PERFORMANCE_MODE_NONE;

    AAudioStream* raw_stream = nullptr;
    aaudio_result_t result = open_stream(requested_mode, &raw_stream);
    if (result == AAUDIO_ERROR_UNAVAILABLE && config.low_latency) {
        // ---- 低延迟降级重试（只此一次）----
        // AAUDIO_ERROR_UNAVAILABLE 的语义含混（设备不可用 vs 请求的配置不可用，见
        // doc/known_issues.md §7）。老设备 / 被裁剪的音频栈可能拒绝低延迟配置，此时用普通
        // 性能模式重开一次仍能出流 —— 比直接判死划算。降级后 getPerformanceMode() 会
        // 回读为 none，诊断页的「性能模式」与启动日志都会如实显示，不需要额外上报通道。
        //
        // 不重试其它结果：格式不符 / 设备已断开不是换个性能模式能解决的。
        log_warn_fmt(
            "event=playback.low_latency_retry backend=aaudio aaudio_result={} fallback=performance_none",
            aaudio_result_name(result));
        // 对失败的 openStream 不做任何假设（AAudio 未承诺失败时不动出参）：把出参显式
        // 清回 nullptr，让"有没有流"只由下面这一次调用决定。
        raw_stream = nullptr;
        result = open_stream(AAUDIO_PERFORMANCE_MODE_NONE, &raw_stream);
    }
    if (result != AAUDIO_OK || raw_stream == nullptr) {
        // 两个分支各写一次：log_*_fmt 的格式串是 consteval 校验的，必须字面量，
        // 不能用三元表达式在运行期选。
        if (builder_create_ok) {
            log_error_fmt("event=playback.start_failed backend=aaudio stage=open_stream aaudio_result={} code={}",
                aaudio_result_name(result), static_cast<int>(result));
        } else {
            log_error_fmt("event=playback.start_failed backend=aaudio stage=create_builder aaudio_result={} code={}",
                aaudio_result_name(result), static_cast<int>(result));
        }
        // open 未成功，注册表项尚未建立；slot 可直接释放。
        current_slot_.reset();
        {
            std::lock_guard lock(state_mutex_);
            current_state_.reset();
        }
        state->clear_event_callback();
        return std::unexpected(map_aaudio_error(result));
    }

    // stream RAII：openStream 成功即接管——下面回读校验 / requestStart 的四个
    // 失败分支不再各自重复 AAudioStream_close 三连。此刻 stream 尚未 start，
    // deleter 只需 close（无需 requestStop）。
    struct StreamDeleter {
        void operator()(AAudioStream* stream) const noexcept
        {
            if (stream != nullptr) {
                AAudioStream_close(stream);
            }
        }
    };
    // 非 const：下面 requestStart 成功后要 release() 移交成员。
    std::unique_ptr<AAudioStream, StreamDeleter> opened_stream { raw_stream };

    // open 成功后、requestStart 前注册 error callback 状态。注册表按
    // (stream, generation) 索引，close 后指针复用也不会把旧事件认作新流。
    try {
        detail::error_callback_registry().add(raw_stream, state);
    } catch (...) {
        opened_stream.reset();
        current_slot_.reset();
        {
            std::lock_guard lock(state_mutex_);
            current_state_.reset();
        }
        state->clear_event_callback();
        return std::unexpected(AudioError::BackendFailed);
    }

    // 失败清理：先撤销 error 注册并 retire 共享状态，再 close data stream。
    // error callback 可能已拷贝 shared_ptr，retire 会让它在锁外静默返回；
    // close 返回后 data callback 不再使用 slot/self，此时释放二者才安全。
    const auto abandon = [this, &opened_stream, &state, raw_stream]() noexcept {
        state->retire();
        detail::error_callback_registry().remove(raw_stream, state->generation);
        opened_stream.reset(); // AAudioStream_close，同步等待 data callback
        current_slot_.reset();
        {
            std::lock_guard lock(state_mutex_);
            current_state_.reset();
        }
        state->clear_event_callback();
    };

    // ---- 回读实际 stream 配置并做字节契约硬校验（设计决议 §3.1）----
    const auto actual_format = from_aaudio_format(AAudioStream_getFormat(raw_stream));
    const auto actual_channels = static_cast<std::uint32_t>(AAudioStream_getChannelCount(raw_stream));
    const auto actual_rate = static_cast<std::uint32_t>(AAudioStream_getSampleRate(raw_stream));

    if (actual_format != config.format.encoding) {
        log_error_fmt("event=playback.start_rejected backend=aaudio reason=encoding_mismatch actual_encoding={} requested_encoding={}",
            static_cast<int>(actual_format.value_or(AudioEncoding::INVALID)),
            static_cast<int>(config.format.encoding));
        abandon();
        return std::unexpected(AudioError::FormatUnsupported);
    }
    if (actual_channels != config.format.channels) {
        log_error_fmt("event=playback.start_rejected backend=aaudio reason=channels_mismatch actual_channels={} requested_channels={}",
            actual_channels, config.format.channels);
        abandon();
        return std::unexpected(AudioError::FormatUnsupported);
    }
    if (actual_rate != config.format.sample_rate) {
        // 采样率允许系统 SRC：±1% 速率执行器吸收漂移（设计决议 §3.1）。
        log_info_fmt("event=playback.sample_rate_adjusted backend=aaudio requested_sample_rate_hz={} actual_sample_rate_hz={} reason=system_src",
            config.format.sample_rate, actual_rate);
    }

    current_slot_->context->frame_bytes = config.format.frame_bytes();
    current_slot_->context->silence_byte = config.format.silence_byte();
    if (current_slot_->context->frame_bytes == 0) {
        log_error("event=playback.start_rejected backend=aaudio reason=frame_bytes_zero");
        abandon();
        return std::unexpected(AudioError::InvalidArgument);
    }

    // 新流 = 新时间轴：写入帧数与设备已播位置必须一起归零，否则上一条流的累计值
    // 会与新流的设备位置（从 0 起）相减，算出荒谬的"缓冲帧数"。**必须在
    // requestStart 之前**清——回调一旦开始投递，写入计数就只增不减。
    stats_frames_written_.store(0, std::memory_order_relaxed);
    info_output_buffering_frames_.store(0, std::memory_order_relaxed);
    result = AAudioStream_requestStart(raw_stream);
    if (result != AAUDIO_OK) {
        log_error_fmt("event=playback.start_failed backend=aaudio stage=request_start aaudio_result={} code={}",
            aaudio_result_name(result), static_cast<int>(result));
        abandon(); // 内含注册表撤销与 state retire
        return std::unexpected(map_aaudio_error(result));
    }

    // ---- requestStart 返回成功 ≠ 流还活着 ----
    // 设备可能在 requestStart 与下面两行之间就被摘掉，error callback 已经跑完
    // report_fatal_once（pending_error + running=false + 派发 + 置
    // fatal_reported）。此时若照常 state->running.store(true)，三重后果叠加：
    //   1. is_running() 说谎 -> 上层 silent-death 兜底（Running && !is_running）
    //      永不触发；
    //   2. fatal_reported 已置位 -> 不会再有第二次上报；
    //   3. 那次派发携带的 generation 尚未被 manager 认领（PlaybackManager 是在
    //      start() **返回之后**才 store active_generation_），因此被 provenance
    //      过滤当成旧流讣告丢弃。
    // 合起来 = 流已死、无人知晓、会话看起来健康：永久静音。
    // 实测形态见 temp/android_switch.log：requestStart 成功而 DISCONNECTED 在
    // +17ms 到达。两个标志都查，因为 pending_error 先于 fatal_reported 置位。
    if (state->fatal_reported.load(std::memory_order_acquire)
        || state->pending_error.load(std::memory_order_acquire) != AudioError::None) {
        const AudioError error
            = state->pending_error.exchange(AudioError::None, std::memory_order_acq_rel);
        log_warn_fmt(
            "event=playback.start_failed backend=aaudio stage=request_start_died err={}",
            audio_error_name(error));
        abandon();
        return std::unexpected(error == AudioError::None
                ? AudioError::DeviceDisconnected
                : error);
    }

    // ---- 低延迟缓冲收紧：PERFORMANCE_MODE_LOW_LATENCY 只选 stream 类型，
    // 不保证系统给的 buffer size 足够小。部分设备默认仍会到 50ms+。
    // 先记住系统默认 size，再尝试收到 2 个 burst；申请失败、实际没有变低、
    // 或返回值异常时恢复默认，绝不留下一个比默认更差的 buffer。
    if (config.low_latency) {
        const auto burst = AAudioStream_getFramesPerBurst(raw_stream);
        const auto capacity = AAudioStream_getBufferCapacityInFrames(raw_stream);
        const auto default_frames = AAudioStream_getBufferSizeInFrames(raw_stream);
        if (burst > 0 && default_frames > 0) {
            auto requested = std::min(
                static_cast<std::uint32_t>(default_frames),
                static_cast<std::uint32_t>(burst) * kLowLatencyBufferBursts);
            if (capacity > 0) {
                requested = std::min(requested, static_cast<std::uint32_t>(capacity));
            }
            if (requested < static_cast<std::uint32_t>(default_frames)) {
                const auto adjusted = AAudioStream_setBufferSizeInFrames(
                    raw_stream, static_cast<std::int32_t>(requested));
                if (adjusted > 0 && adjusted < default_frames) {
                    log_info_fmt(
                        "event=playback.low_latency_buffer backend=aaudio requested_frames={} actual_frames={} default_frames={} burst_frames={} capacity_frames={}",
                        requested, adjusted, default_frames, burst, capacity);
                }
                else {
                    // 系统拒绝、返回 0/负值，或实际没有变低：显式恢复默认。
                    const auto restored
                        = AAudioStream_setBufferSizeInFrames(raw_stream, default_frames);
                    log_warn_fmt(
                        "event=playback.low_latency_buffer backend=aaudio fallback=default requested_frames={} adjusted={} default_frames={} restored={} burst_frames={} capacity_frames={}",
                        requested, adjusted, default_frames, restored, burst, capacity);
                }
            }
            else {
                log_info_fmt(
                    "event=playback.low_latency_buffer backend=aaudio fallback=already_min requested_frames={} default_frames={} burst_frames={} capacity_frames={}",
                    requested, default_frames, burst, capacity);
            }
        }
        else {
            log_warn_fmt(
                "event=playback.low_latency_buffer backend=aaudio fallback=unavailable default_frames={} burst_frames={} capacity_frames={}",
                default_frames, burst, capacity);
        }
    }

    // requestStart 成功才把所有权移交成员（此后 stop() 负责 requestStop+close）。
    state->running.store(true, std::memory_order_release);
    if (state->fatal_reported.load(std::memory_order_acquire)
        || state->pending_error.load(std::memory_order_acquire) != AudioError::None) {
        const AudioError error
            = state->pending_error.exchange(AudioError::None, std::memory_order_acq_rel);
        state->running.store(false, std::memory_order_release);
        log_warn_fmt(
            "event=playback.start_failed backend=aaudio stage=startup_finalize_died err={}",
            audio_error_name(error));
        abandon();
        return std::unexpected(error == AudioError::None
                ? AudioError::DeviceDisconnected
                : error);
    }
    // start 已确认没有迟到致命错误，才把流所有权移交给 stop()。
    stream_ = opened_stream.release();

    // ---- 回读实际 stream 运行参数：日志 + 诊断缓存（一次性快照）----
    // 不读取 sharing mode（项目明确仅 SHARED）、不读取 callback_frames（未设
    // setFramesPerCallback，回读恒为 unspecified）。
    // buffer size **只进启动日志、不进诊断结构**：它才是决定延迟的量，而
    // AudioStreamInfo::buffer_capacity_frames 上报的是容量（天花板）。旧注释断言
    // "size 恒等于容量"，AAudio 并无此承诺（setBufferSizeInFrames 文档明说 "you will
    // probably not get the exact size you request"）—— 改成实测打印，让真机跑一次就能判定。
    const auto performance_mode = AAudioStream_getPerformanceMode(raw_stream);
    const auto frames_per_burst = AAudioStream_getFramesPerBurst(raw_stream);
    const auto capacity = AAudioStream_getBufferCapacityInFrames(raw_stream);
    const auto buffer_size = AAudioStream_getBufferSizeInFrames(raw_stream);
    // 实际输出设备回读（doc/devices_and_switching.md §8.4）：UNSPECIFIED 时
    // 留空（未知）；restart 事务的 previous_active_device 由此捕获。
    const auto actual_device_id = AAudioStream_getDeviceId(raw_stream);
    if (actual_device_id != AAUDIO_UNSPECIFIED) {
        std::lock_guard lock(info_device_mutex_);
        info_device_id_ = encode_aaudio_device_id(actual_device_id);
    }

    info_sample_rate_.store(actual_rate, std::memory_order_relaxed);
    info_channels_.store(actual_channels, std::memory_order_relaxed);
    info_performance_mode_.store(performance_mode, std::memory_order_relaxed);
    // 这三个 getter 返回 int32_t，**失败时是负的错误码**。直接转 uint32 会把
    // -896 变成 4294966400 —— 而 buffer_size 正是"输出延迟"那个数的输入，
    // 一个垃圾值会算出荒谬的延迟。负值一律记 0（= 未上报）。
    info_frames_per_burst_.store(
        frames_per_burst > 0 ? static_cast<std::uint32_t>(frames_per_burst) : 0U,
        std::memory_order_relaxed);
    info_buffer_capacity_.store(
        capacity > 0 ? static_cast<std::uint32_t>(capacity) : 0U,
        std::memory_order_relaxed);
    // 真实 buffer size（诊断）：**决定 AAudio 输出延迟的是它，不是 capacity**
    // （capacity 是天花板）。此前只进启动日志，运行期完全不可见——Android 上
    // 于是没有任何字段能回答"输出侧压了多少"。
    info_buffer_size_.store(
        buffer_size > 0 ? static_cast<std::uint32_t>(buffer_size) : 0U,
        std::memory_order_relaxed);
    // burst 时长（ns）= 回调开销的预算分母；0 = 未上报（overruns 就不计）。
    stats_period_ns_.store(
        (frames_per_burst > 0 && actual_rate > 0)
            ? static_cast<std::uint64_t>(frames_per_burst) * 1'000'000'000ull
                / static_cast<std::uint64_t>(actual_rate)
            : 0U,
        std::memory_order_relaxed);

    log_info_fmt("event=playback.backend_started backend=aaudio performance={} frames_per_burst={} capacity_frames={} buffer_size_frames={} channels={} sample_rate_hz={} requested_sample_rate_hz={}",
        audio_stream_performance_name(performance_mode),
        frames_per_burst, capacity, buffer_size,
        actual_channels, actual_rate, config.format.sample_rate);
    return { };
}

bool AAudioAudioPlayback::is_running() const noexcept
{
    std::lock_guard lock(state_mutex_);
    return current_state_
        && current_state_->running.load(std::memory_order_acquire);
}

StreamGeneration AAudioAudioPlayback::generation() const noexcept
{
    std::lock_guard lock(state_mutex_);
    return current_state_ ? current_state_->generation : kNoStreamGeneration;
}

AudioStreamInfo AAudioAudioPlayback::stream_info() const noexcept
{
    // sample_rate=0 表示尚未 start（或已 stop 清零）→ backend=None。
    if (info_sample_rate_.load(std::memory_order_relaxed) == 0) {
        return { };
    }
    AudioStreamInfo info;
    info.backend = AudioStreamInfo::Backend::AAudio;
    info.sample_rate = info_sample_rate_.load(std::memory_order_relaxed);
    info.channels = info_channels_.load(std::memory_order_relaxed);
    info.performance_mode = info_performance_mode_.load(std::memory_order_relaxed);
    info.frames_per_burst = info_frames_per_burst_.load(std::memory_order_relaxed);
    info.buffer_capacity_frames = info_buffer_capacity_.load(std::memory_order_relaxed);
    info.buffer_size_frames = info_buffer_size_.load(std::memory_order_relaxed);
    // 输出缓冲里压了多少帧：由回调在**采样时刻就地相减**后存入（见回调里的
    // 注释：分开相减会放大到 15 个 burst）。0 = 尚未取到（设备位置还没刷新）。
    info.output_buffering_frames = info_output_buffering_frames_.load(std::memory_order_relaxed);
    // 运行期统计（Gauge）：data callback 次数 + xRun（AAudio 侧欠载）。
    info.callback_count = stats_callback_count_.load(std::memory_order_relaxed);
    info.xrun_count = stats_xrun_count_.load(std::memory_order_relaxed);
    info.callback_cost_ns = stats_callback_cost_ns_.load(std::memory_order_relaxed);
    info.callback_cost_max_ns = stats_callback_cost_max_ns_.load(std::memory_order_relaxed);
    info.callback_overruns = stats_callback_overruns_.load(std::memory_order_relaxed);
    try {
        std::lock_guard lock(info_device_mutex_);
        info.device_id = AudioDeviceId(info_device_id_);
    } catch (...) {
        // lock 失败理论上不可达；device_id 留空即可（noexcept 契约优先）。
    }
    return info;
}

void AAudioAudioPlayback::stop() noexcept
{
    log_debug("event=playback.stop_requested backend=aaudio");

    std::shared_ptr<detail::StreamState> state;
    StreamGeneration stopping_generation = kNoStreamGeneration;
    {
        std::lock_guard lock(state_mutex_);
        state = current_state_;
        if (!state && stream_ == nullptr) {
            return;
        }
        if (state) {
            stopping_generation = state->generation;
            // 先撤销 error 注册与 active 门控。此后才到达的迟到事件既查不到
            // 状态，也会在已取到状态的 report_fatal_once 中被静默丢弃。
            state->retire();
            if (stream_ != nullptr) {
                detail::error_callback_registry().remove(stream_, stopping_generation);
            }
            current_state_.reset();
        }
    }

    if (stream_ != nullptr) {
        // close 同步等待 data callback 返回；error callback 不在此列，但它只
        // 持有 shared_ptr<StreamState>，不解引用 slot/self。回调内不做 close。
        (void)AAudioStream_requestStop(stream_);
        AAudioStream_close(stream_);
        stream_ = nullptr;
    }
    current_slot_.reset();

    if (state) {
        // close 后 RT 回调已停止，此时领取 pending error 不会与 RT 发布竞争。
        if (state->dispatch_pending_error()) {
            log_debug_fmt("event=playback.stopped_with_error backend=aaudio stream_generation={}",
                stopping_generation);
        }
        state->clear_event_callback();
        log_debug_fmt("event=playback.stopped backend=aaudio stale_events_dropped={}",
            state->stale_events_dropped.load(std::memory_order_relaxed));
    }

    // 诊断缓存清零：stream_info() 回到 backend=None。
    info_sample_rate_.store(0, std::memory_order_relaxed);
    info_channels_.store(0, std::memory_order_relaxed);
    info_performance_mode_.store(0, std::memory_order_relaxed);
    info_frames_per_burst_.store(0, std::memory_order_relaxed);
    info_buffer_capacity_.store(0, std::memory_order_relaxed);
    info_buffer_size_.store(0, std::memory_order_relaxed);
    stats_frames_written_.store(0, std::memory_order_relaxed);
    info_output_buffering_frames_.store(0, std::memory_order_relaxed);
    stats_callback_count_.store(0, std::memory_order_relaxed);
    stats_xrun_count_.store(0, std::memory_order_relaxed);
    stats_callback_cost_ns_.store(0, std::memory_order_relaxed);
    stats_callback_cost_max_ns_.store(0, std::memory_order_relaxed);
    stats_callback_overruns_.store(0, std::memory_order_relaxed);
    stats_period_ns_.store(0, std::memory_order_relaxed);
    {
        std::lock_guard lock(info_device_mutex_);
        info_device_id_.clear();
    }
}

void AAudioAudioPlayback::report_fatal_rt(const StreamSlot& slot, AudioError error) noexcept
{
    // RT 路径只操作 slot 所属共享状态的原子字段；不拿锁、不分配、不派发事件。
    if (slot.state == nullptr) {
        return;
    }
    slot.state->report_fatal_rt(error);
}

aaudio_data_callback_result_t AAudioAudioPlayback::on_data_callback(
    AAudioStream* stream, void* user_data, void* audio_data, int32_t num_frames) noexcept
{
    // 只有 data callback 使用 StreamSlot；close 同步等待它返回，所以 slot/self
    // 的生命周期由控制线程的 close->reset 顺序保证。stop 先 retire state，随后
    // 才到达的 data callback 在访问 self 前即可静默退出。
    auto* slot = static_cast<StreamSlot*>(user_data);
    if (slot == nullptr || slot->state == nullptr || num_frames <= 0
        || !slot->state->active.load(std::memory_order_acquire)) {
        return AAUDIO_CALLBACK_RESULT_STOP;
    }
    auto* self = slot->self;
    if (self == nullptr) {
        return AAUDIO_CALLBACK_RESULT_STOP;
    }
    auto* state = slot->state;
    const auto context = slot->context;
    if (context == nullptr) {
        return AAUDIO_CALLBACK_RESULT_STOP;
    }

    // 运行期统计：data callback 次数；xrun 每 64 次回调采样一次
    // （RT 上节流——getXRunCount 是轻量读，仍不每次调用）。负数 = 错误，忽略。
    const auto calls = self->stats_callback_count_.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((calls & 0x3F) == 0) {
        const auto xrun = AAudioStream_getXRunCount(stream);
        if (xrun >= 0) {
            self->stats_xrun_count_.store(static_cast<std::uint64_t>(xrun),
                std::memory_order_relaxed);
        }
    }

    const std::size_t output_bytes = static_cast<std::size_t>(num_frames) * context->frame_bytes;
    const std::span<std::byte> output(static_cast<std::byte*>(audio_data), output_bytes);

    // 回调开销：只量 frame_callback 本身（ns，内部量不用 ms）。
    const auto cost_t0 = std::chrono::steady_clock::now();
    std::uint32_t written_frames = 0;
    if (context->callback) {
        // 回调契约：noexcept 语义由 pull 侧保证（播放窗口 pull 不抛）；
        // 兜底捕获任何异常，静音填充、上报致命错误并停止分发。
        try {
            written_frames = context->callback(output);
        } catch (...) {
            // RT 线程日志（见本文件顶部 AQUA_CLIENT_RT_DEBUG_LOG）。
#if AQUA_CLIENT_RT_DEBUG_LOG
            log_error("event=playback.callback_error backend=aaudio reason=exception");
#endif
            std::ranges::fill(output, context->silence_byte);
            // RT 上只置原子 fatal 标志；事件投递交错误线程 / stop() 路径。
            self->report_fatal_rt(*slot, AudioError::BackendFailed);
            return AAUDIO_CALLBACK_RESULT_STOP;
        }
    }

    {
        const auto cost_t1 = std::chrono::steady_clock::now();
        const auto cost_ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(cost_t1 - cost_t0).count());
        self->stats_callback_cost_ns_.store(cost_ns, std::memory_order_relaxed);
        const auto prev_max = self->stats_callback_cost_max_ns_.load(std::memory_order_relaxed);
        if (cost_ns > prev_max) {
            self->stats_callback_cost_max_ns_.store(cost_ns, std::memory_order_relaxed);
        }
        const auto period_ns = self->stats_period_ns_.load(std::memory_order_relaxed);
        if (period_ns != 0 && cost_ns > period_ns) {
            self->stats_callback_overruns_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    if (written_frames > static_cast<std::uint32_t>(num_frames)) {
        // RT 线程日志（见本文件顶部 AQUA_CLIENT_RT_DEBUG_LOG）。
#if AQUA_CLIENT_RT_DEBUG_LOG
        log_error_fmt("event=playback.callback_overrun backend=aaudio returned_frames={} requested_frames={}",
            written_frames, num_frames);
#endif
        std::ranges::fill(output, context->silence_byte);
        // RT 上只置原子 fatal 标志；事件投递交错误线程 / stop() 路径。
        self->report_fatal_rt(*slot, AudioError::BackendFailed);
        return AAUDIO_CALLBACK_RESULT_STOP;
    }

    // 契约：未填满部分补静音，避免复用残留数据（audio_playback.h 头注释）。
    fill_silence_tail(output,
        static_cast<std::size_t>(written_frames) * context->frame_bytes,
        context->silence_byte);

    // 累计写入帧数：诊断用"写入帧数 − 设备已播帧数 = 输出缓冲里压了多少帧"
    // （= 输出侧延迟地板，单位与采样率同一条时间轴，无需时钟标定）。
    // 一次 relaxed 原子加，RT 路径可忽略。
    const auto total_written = self->stats_frames_written_.fetch_add(
        written_frames, std::memory_order_relaxed) + written_frames;

    // 设备已播位置（诊断）：**只在回调里取**——回调拿到的 stream 指针按契约是
    // 有效的，而诊断线程读裸指针有 ABA 风险（流被 close 后指针可能被新流复用）。
    // getTimestamp 属于 NDK 明列的"可在 data callback 里调用"的 AAudioStream_get*
    // 族；仍按 16 次取一次（~6Hz，诊断采样 1Hz 绰绰有余），避免每次回调都打
    // 一次跨进程查询。
    //
    // **相减必须在同一个采样时刻做**：设备位置每 16 次才刷新，若在快照里拿"新鲜
    // 的写入数 − 陈旧的设备位置"，会把差值放大到最多 15 个 burst（~60ms），
    // 而真实缓冲只有几毫秒——那是个会误导人的数。故在采样点就地相减、存结果。
    if (self->stats_callback_count_.load(std::memory_order_relaxed) % 16 == 0) {
        int64_t frame_position = 0;
        int64_t time_ns = 0;
        if (AAudioStream_getTimestamp(stream, CLOCK_MONOTONIC, &frame_position, &time_ns)
            == AAUDIO_OK) {
            const auto played = static_cast<std::uint64_t>(frame_position < 0 ? 0 : frame_position);
            self->info_output_buffering_frames_.store(
                (total_written > played)
                    ? static_cast<std::uint32_t>(total_written - played)
                    : 0U,
                std::memory_order_relaxed);
        }
    }

    if (state->pending_error.load(std::memory_order_acquire) != AudioError::None) {
        // error callback 已通过 report_fatal_once 即时上报；这里只停流。
        return AAUDIO_CALLBACK_RESULT_STOP;
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void AAudioAudioPlayback::on_error_callback(
    AAudioStream* stream, void* user_data, aaudio_result_t error) noexcept
{
    // user_data 只是 generation 整数令牌，绝不是 StreamSlot*。AAudio 的
    // error callback 可能晚于 close 甚至播放器析构，因此这里不得解引用 slot，
    // 也不得读取裸 self。按 (stream, generation) 取共享状态；查不到即旧流/已停。
    const auto token = reinterpret_cast<std::uintptr_t>(user_data);
    if (token == 0) {
        return;
    }
    const auto generation = static_cast<StreamGeneration>(token);
    auto state = detail::error_callback_registry().find(stream, generation);
    if (!state) {
        return;
    }
    const AudioError mapped = map_aaudio_error(error);
    if (mapped == AudioError::None) {
        return;
    }
    log_warn_fmt("event=playback.error_callback backend=aaudio aaudio_result={} code={} err={} stream_generation={}",
        aaudio_result_name(error), static_cast<int>(error), audio_error_name(mapped),
        generation);

    // 发布 pending error 并即时投递事件；state 的 active/fatal_reported 门控
    // 保证 stop 后的迟到讣告静默丢弃，shared_ptr 保证在途派递不访问已析构对象。
    state->report_fatal_once(mapped);
}

} // namespace aqua::audio::aaudio
