#ifndef AQUA_AUDIO_CAPTURE_CAPTURE_STATE_H
#define AQUA_AUDIO_CAPTURE_CAPTURE_STATE_H

// CaptureSwitchState：采集生命周期的管理级状态维度
// （doc/diagnostics.md §3.2，对称 playback 侧 playback_state.h）。
//
// 两个正交状态维度，独立观测：
//   - 流级 AudioCaptureState（Active/Silent/Quiescent，本文件）：
//     backend 内部时间轴状态，描述采集时间轴是否在推进；
//   - 管理级 CaptureSwitchState（本文件）：描述 ServerRuntime 内 capture
//     流的管理状态，由 CaptureManager 维护。
//
// RuntimeState 语义收窄为"网络会话生命"；典型组合：
//   - RuntimeState=Running + CaptureSwitchState=Running    正常采集
//   - RuntimeState=Running + CaptureSwitchState=Switching  设备切换事务中
//     （旧流已停、新流未成；本窗口内到达的错误事件是旧流滞留错误，
//     由 ServerRuntime::on_capture_event 的 Switching gate 丢弃）
//   - RuntimeState=Running + CaptureSwitchState=Fatal      瞬态：候选链
//     耗尽/预算超限，control timer 观察到后将 stop 整个 runtime（≤500ms）
//
// Fatal 不是普通 capture 失败，而是 restart 事务候选链耗尽的终态
// （doc/devices_and_switching.md §5.3；无 capture 的 server 会话无意义）。

#include <cstdint>

namespace aqua::audio {

enum class AudioCaptureSource {
    INPUT_DEVICE,
    OUTPUT_LOOPBACK,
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

enum class CaptureSwitchState : std::uint8_t {
    Inactive, // 未启动 / 已停止
    Starting, // 首次 start 进行中
    Running, // 采集运行中
    Switching, // restart 事务进行中（旧流已停、新流未成）
    Fatal, // 切换事务终态：候选链耗尽或重试预算超限；runtime 终止前的最后状态
};

inline constexpr const char* capture_switch_state_name(CaptureSwitchState state) noexcept
{
    switch (state) {
    case CaptureSwitchState::Inactive:
        return "inactive";
    case CaptureSwitchState::Starting:
        return "starting";
    case CaptureSwitchState::Running:
        return "running";
    case CaptureSwitchState::Switching:
        return "switching";
    case CaptureSwitchState::Fatal:
        return "fatal";
    default:
        return "unknown";
    }
}

} // namespace aqua::audio

#endif // AQUA_AUDIO_CAPTURE_CAPTURE_STATE_H
