#ifndef AQUA_AUDIO_PUBLIC_WASAPI_WASAPI_ENDPOINT_PADDING_H
#define AQUA_AUDIO_PUBLIC_WASAPI_WASAPI_ENDPOINT_PADDING_H

// WASAPI 共享模式端点缓冲的"水位"折算（仅回放使用）。
//
// 契约算术（有意不依赖 Windows SDK），故放在 include/ 而非后端实现目录：
// audio_playback_config.h 点名本文件为水位语义出处。
//
// 背景：事件驱动共享模式下，旧实现每个回调都把端点缓冲**灌满**
// （available = buffer_frames − padding，整块写回）。这会让端点里永远排着
// `buffer_frames − 一个周期` 的帧，输出延迟被钉在上限。实测一台 48kHz 设备：
// buffer=738、周期=336，稳态 padding=402，端点延迟 (402+336)/48k ≈ 15.4ms，
// 占整条链路延迟的四成——而引擎每拍其实只消费一个周期。
//
// 把"灌满"改成"维持一个水位设定值 S"：每拍只写 `S − padding`（钳到可写空间），
// 稳态 padding 在 [S−周期, S] 间摆动，新写样本前面排队的帧从 `buffer−周期` 降到
// `S−周期`，端点延迟随之从 buffer/rate 降到约 S/rate。代价是欠载余量从
// `buffer−周期` 缩到 `S−周期`：S 越小延迟越低、调度裕度越紧。S 以**引擎周期的
// 倍数**表达，随设备周期自动缩放。
//
// 本文件**有意不依赖 Windows SDK**：输入就是 GetBufferSize / 选定引擎周期 /
// GetCurrentPadding 给出的帧数，纯算术，单测无需音频设备（与 wasapi_engine_period.h
// 同一套路）。

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace aqua::audio::wasapi {

// 由"缓冲帧数 / 引擎周期帧数 / 水位倍数"算出端点 padding 的目标帧数 S。
//
//   - buffer_frames == 0：无缓冲可言，返回 0（调用方据此跳过水位逻辑）。
//   - period_frames == 0（legacy 非 IAudioClient3 路径，周期未知）或 periods <= 0：
//     返回 buffer_frames，即**灌满**的旧行为——拿不到周期就不冒险压低水位。
//   - 否则 S = round(periods × period_frames)，钳到 [period_frames, buffer_frames]。
//     下界取一个周期：低于它欠载余量为负，必然每拍抽空；periods < 1 会被抬到 1。
//     上界取 buffer_frames：水位不可能超过缓冲本身。
[[nodiscard]] inline std::uint32_t resolve_padding_target_frames(
    std::uint32_t buffer_frames, std::uint32_t period_frames, double periods) noexcept
{
    if (buffer_frames == 0) {
        return 0;
    }
    if (period_frames == 0 || !(periods > 0.0)) {
        return buffer_frames;
    }
    const auto requested = static_cast<std::int64_t>(
        std::llround(periods * static_cast<double>(period_frames)));
    const auto lo = static_cast<std::int64_t>(period_frames);
    const auto hi = static_cast<std::int64_t>(buffer_frames);
    const auto clamped = std::clamp<std::int64_t>(requested, lo, hi);
    return static_cast<std::uint32_t>(clamped);
}

// 给定当前 padding 与目标水位 S，算出本拍应写入的帧数。
//
//   - 可写空间 available = buffer_frames − padding_frames（padding 越界则视为 0）。
//   - S >= buffer_frames：灌满旧行为，写满 available。
//   - padding >= S：已在水位之上，本拍不写（返回 0，调用方跳过这一拍）。
//   - 否则写 `S − padding`，但不超过 available。稳态下 padding = S − 周期，
//     于是恰好写一个周期；设备多吃了（迟到）则 padding 更低、本拍多写以追平。
[[nodiscard]] inline std::uint32_t padding_write_frames(
    std::uint32_t buffer_frames, std::uint32_t padding_frames,
    std::uint32_t target_frames) noexcept
{
    if (buffer_frames == 0 || padding_frames >= buffer_frames) {
        return 0;
    }
    const std::uint32_t available = buffer_frames - padding_frames;
    if (target_frames >= buffer_frames) {
        return available;
    }
    if (padding_frames >= target_frames) {
        return 0;
    }
    return std::min(target_frames - padding_frames, available);
}

} // namespace aqua::audio::wasapi

#endif // AQUA_AUDIO_PUBLIC_WASAPI_WASAPI_ENDPOINT_PADDING_H