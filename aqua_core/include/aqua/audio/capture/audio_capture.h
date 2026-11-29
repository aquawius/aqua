#ifndef AQUA_AUDIO_CAPTURE_AUDIO_CAPTURE_H
#define AQUA_AUDIO_CAPTURE_AUDIO_CAPTURE_H

// 输入流抽象（OS --push--> 应用）。
//
// 线程模型与回调生命周期（实现必须遵守）：
//   - block_callback 运行在后端的实时音频线程上，禁止阻塞（不得加锁/堆分配/IO）；
//   - block.data 仅在回调内有效，需要保留的数据必须自行拷贝；
//   - 回调签名 noexcept：任何异常都不得越过回调（实现负责捕获并记录）；
//   - start() 成功前不会触发回调；stop() 返回时保证回调不再被调用
//     （实现需等待音频线程退出后再返回）；
//   - stop() 后可再次 start()（同一实例复用）。
//   - 控制 API（start/stop/is_running/info）要求由同一个 control thread 调用，
//     不要求多个线程并发调用；backend 的实时音频线程与 event thread 不调用这些 API。
//
// 运行期错误（设备被拔出 / 音频服务重启等）通过 event_callback 投递，
// 与 start() 的同步返回值互补（start() 只覆盖启动期失败）：
//   - event_callback 运行在 backend 的内部线程（已退出实时音频数据路径），
//     不是调用 start()/stop() 的控制线程，回调必须快速返回；
//   - 不得在 block_callback / event_callback 内调用 stop() 或 start()
//     （stop() 会 join 该线程导致自死锁）；
//   - event_callback 为 nullptr 时，运行期错误仅记日志，上层可通过
//     is_running() 轮询感知流已停止；
//   - 事件必须带 stream generation（audio_stream_event.h）：manager 复用
//     同一个 backend 实例跨越多次 stop/start，无归属的错误不可判别。

#include "aqua/audio/audio_block.h"
#include "aqua/audio/audio_error.h"
#include "aqua/audio/audio_stream_event.h"
#include "aqua/audio/capture/audio_capture_config.h"
#include "aqua/compat/move_only_function.h"

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>

namespace aqua::audio {

class AudioDeviceManager;

// 采集块回调：后端在实时音频线程上推入一块变长 PCM（AudioBlock）。
// 回调状态经 lambda capture 传入（替代原 user_data 参数）。
// 类型经 compat 别名声明（MSVC = move_only_function；libc++ 回退 std::function）。
using AudioCaptureCallback = compat::MoveOnlyFunction<void(const AudioBlock&) noexcept>;

// 运行期事件回调：异步错误（DeviceDisconnected / BackendFailed 等），
// 带 stream generation（见 audio_stream_event.h）。
using AudioCaptureEventCallback = AudioStreamEventCallback;

// 已启动 AudioCapture 的实际流信息。
// format 是该音频流的权威格式：当 AudioCaptureConfig::format 未指定时，
// backend 在创建 stream 后解析得到的实际/shared-mode 格式会写入这里。
struct AudioCaptureInfo {
    AudioFormat format;
    std::uint32_t frames_per_buffer = 0;
};

// Capture 状态（时间线事实，不是错误）：
//   Active    —— 最近一次真实 packet 非 SILENT；
//   Silent    —— 最近一次真实 packet 带 SILENT flag，engine 时间轴仍在推进；
//   Quiescent —— 超过阈值没有真实 packet（loopback quiescence 等）。
// Quiescent 不是故障：backend 与 CaptureTimeline 都不合成样本；TimelineTick 只把
// 无内容墙钟段折算为媒体时钟跳变，接收端欠载由播放侧 concealment 负责。
enum class AudioCaptureState : std::uint8_t {
    Active,
    Silent,
    Quiescent,
};

[[nodiscard]] constexpr const char* capture_state_name(AudioCaptureState state) noexcept
{
    switch (state) {
    case AudioCaptureState::Active:
        return "active";
    case AudioCaptureState::Silent:
        return "silent";
    case AudioCaptureState::Quiescent:
        return "quiescent";
    }
    return "unknown";
}

// 时间线状态事件（与错误事件分离：state 不是 error）。
//   state == Quiescent —— 刚进入无数据状态；
//   state == Active/Silent —— 刚从 quiescence 恢复，gap_frames 是这次静默按墙钟
//                             折算的采样帧数（时间线据此推进媒体时间戳）。
struct AudioCaptureStateEvent {
    AudioCaptureState state = AudioCaptureState::Active;
    std::uint64_t gap_frames = 0;
    StreamGeneration generation = kNoStreamGeneration;
};

// 状态回调运行在后端实时线程上，必须 RT-safe（只允许原子写/有界内存操作）。
using AudioCaptureStateCallback = compat::MoveOnlyFunction<void(const AudioCaptureStateEvent&) noexcept>;

// Runtime diagnostics for the current capture run; intended for troubleshooting only.
struct AudioCaptureStats {
    std::uint64_t audio_events = 0;
    std::uint64_t packet_queries = 0;
    std::uint64_t packet_empty = 0;
    std::uint64_t packets_ready = 0;
    std::uint64_t get_buffer_success = 0;
    std::uint64_t callbacks = 0;
    std::uint64_t silent_callbacks = 0;
    // ---- 事件饥饿（loopback quiescence 等）----
    // 只统计"多久没有真实数据"，不统计任何合成输出：backend 不制造样本。
    std::uint64_t quiescent_events = 0; // 进入 quiescent 的次数
    std::uint64_t quiescent_ms = 0; // 累计处于 quiescent 的时长
    AudioCaptureState state = AudioCaptureState::Active;
    // 最近一次恢复时按墙钟折算的 gap（采样帧）；0 = 尚未发生恢复。
    std::uint64_t last_resume_gap_frames = 0;

    // ---- 吞吐量（callbacks 只知道"几次"，不知道"多少帧"）----
    // 只统计真实 packet 交付的帧，因此 captured_frames / callbacks = 平均 packet
    // 大小（帧）。
    std::uint64_t captured_frames = 0;
    std::uint64_t captured_bytes = 0;

    // ---- GetNextPacketSize 的可变性观测 ----
    // WASAPI shared 模式下 packet size 是变长的；这三个值用于判断"事件 -> packet"
    // 这条链路上是否出现了异常的小包/巨包。min 为 0 表示尚无样本。
    std::uint32_t packet_frames_last = 0;
    std::uint32_t packet_frames_min = 0;
    std::uint32_t packet_frames_max = 0;

    // ---- quiescence 的"形状" ----
    // quiescent_ms 累计值无法区分「100 次 50ms」与「1 次 5000ms」，这两个字段补齐：
    // current 为当前这一轮已持续的毫秒数（非 quiescent 时为 0），max 为本次运行
    // 最长的一次 quiescent 持续时长。
    std::uint64_t current_quiescent_ms = 0;
    std::uint64_t max_quiescent_ms = 0;
    // ---- 引擎断流信号 ----
    // GetBuffer 返回的 AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY：Windows 官方在说
    // "引擎在底下重建了渲染流，紧随其后的音频与之前不连续"——**切歌的典型场景**，
    // 也是 xrun 的潜在来源（见 doc/server_audio_path.md §2 / doc/architecture.md §7）。
    std::uint64_t data_discontinuity_events = 0;

    // WASAPI device/QPC position telemetry for capture-clock diagnosis. Position samples
    // are valid only when has_position_sample is true and must be compared within the same
    // stream_generation + position_epoch. Epoch changes at DATA_DISCONTINUITY or timestamp
    // errors; generation changes on stream restart. Explicit validity keeps device position
    // zero from being confused with an uninitialized sentinel. Snapshot fields are
    // independent atomic reads and may straddle a packet update.
    std::uint64_t stream_generation = 0;
    std::uint64_t position_epoch = 0;
    bool has_position_sample = false;
    std::uint64_t position_invalid_events = 0; // timestamp error flag or missing QPC position
    std::uint64_t first_device_position = 0;
    std::uint64_t last_device_position = 0;
    std::uint64_t first_qpc_ns = 0;
    std::uint64_t last_qpc_ns = 0;
    std::uint64_t first_position_captured_frames = 0;
    std::uint64_t last_position_captured_frames = 0;
    std::uint64_t first_position_steady_ns = 0;
    std::uint64_t last_position_steady_ns = 0;
};

// 输入流抽象。跨平台接口，具体实现见 src/audio/capture/<backend>/。
class AudioCapture {
public:
    virtual ~AudioCapture() = default;

    // 以 config 启动采集。
    // block_callback 为空或 config 非法 -> InvalidArgument。
    // config.format == nullopt 时由 backend 选择并报告实际 stream format；
    // 指定 format 时必须由 backend 原生支持，否则返回 FormatUnsupported。
    //
    // 输出契约：block_callback 只交付真实样本（可带 SILENT 内容），不合成静音；
    // 时间线元数据随 AudioBlock 一起交付。时间轴连续性由 CaptureTimeline 负责。
    // state_callback 只上报时间线状态事实（Quiescent / 恢复），不是错误。
    virtual std::expected<void, AudioError>
    start(const AudioCaptureConfig& config,
        AudioCaptureCallback block_callback,
        AudioCaptureEventCallback event_callback = { },
        AudioCaptureStateCallback state_callback = { }) noexcept = 0;

    // start() 成功后返回当前音频流的实际信息（快照；AudioCaptureInfo 为小 POD，
    // 按值返回与 AudioPlayback::stream_info() 对齐，调用方不受 restart 重写影响）。
    // 未运行时返回上一次成功 start() 的信息，若实例从未成功启动，则为默认值。
    [[nodiscard]] virtual AudioCaptureInfo info() const noexcept = 0;

    [[nodiscard]] virtual bool is_running() const noexcept = 0;

    // True while a runtime error is latched or its event callback is still being
    // delivered. Supervision must not replace the stream inside that window.
    [[nodiscard]] virtual bool has_pending_error() const noexcept { return false; }

    // 当前流的代号（每次成功 start() 递增；无流时为 kNoStreamGeneration）。
    // 对称 AudioPlayback::generation()；纯虚，理由同彼处。
    // 线程安全：任意线程可调。
    [[nodiscard]] virtual StreamGeneration generation() const noexcept = 0;

    // Backend runtime diagnostics. Implementations may return zeroed stats when
    // no diagnostics are available.
    [[nodiscard]] virtual AudioCaptureStats stats() const noexcept { return { }; }

    // 停止采集并等待回调线程退出。未运行时调用为 no-op。可再次 start()。
    // 不得从 frame_callback / event_callback 内直接调用 stop()。
    virtual void stop() noexcept = 0;
};

// 工厂：创建当前平台的采集后端（如 WASAPI）。device_manager 必须在本对象生命周期内保持有效。
// 该平台尚未实现时返回 nullptr。
std::unique_ptr<AudioCapture> create_capture(AudioDeviceManager& device_manager);

} // namespace aqua::audio

#endif // AQUA_AUDIO_CAPTURE_AUDIO_CAPTURE_H
