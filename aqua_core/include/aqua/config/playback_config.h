#ifndef AQUA_CONFIG_PLAYBACK_CONFIG_H
#define AQUA_CONFIG_PLAYBACK_CONFIG_H

// 回放配置（值语义）。

#include "aqua/audio/audio_format.h"
#include "aqua/audio/devices/audio_route.h"
#include "aqua/config/audio_config.h"

#include <chrono>
#include <cstdint>
#include <limits>

namespace aqua::audio {

struct AudioPlaybackConfig {
    // 路由请求（唯一的设备选择入口）：System = 由平台选择并后续变更端点，
    // Application = 把这条流绑定到 route.device。
    //
    // 注意这是「请求」而非「策略」：绑定失败时是降级还是 Fatal 由 manager 的
    // RoutePolicy 决定（见 devices/route_policy.h），client 侧恒为降级。
    AudioRoute route = AudioRoute::follow_system();

    // 回放格式：回调按该格式填充 output。设备不支持时 start() 返回 FormatUnsupported；
    // 回放不做转换，转换（如需）由上层在喂给回调之前完成。
    AudioFormat format;

    // ClientRuntime 的 PlaybackFormatStage 在 WASAPI 启动前已按 endpoint mix format
    // 配置时设为 true。PlaybackManager 每次尝试 route candidate 都要求该 endpoint
    // 的完整 AudioFormat 与 format 精确一致，避免切到不同几何后 callback 仍按旧格式
    // 解释 output。其他调用方保持 false（原有行为）；AAudio 当前不做 endpoint 预查询。
    bool require_endpoint_format_match = false;

    // 请求的缓冲大小（帧；所有声道合计的一组 sample frame）。
    //
    // **逐后端语义不同**，各自按自己的契约折算，实际回调粒度可以不同：
    //   - WASAPI：0（默认）= 向 IAudioClient3 要 `GetSharedModeEnginePeriod` 的
    //     minimum_period（向上取到 fundamental 倍数），即**设备允许的最小周期**，
    //     也就是本选项能达到的最低延迟；非 0 = 折算到最接近的 fundamental 倍数并钳到
    //     [min_period, max_period]。引擎默认周期（shared 引擎 10ms ≈ 480 帧 @48k）
    //     **不再**是默认值，要退回它得显式传该帧数。
    //   - AAudio：0（默认）= **不设置容量**，由 AAudio 按 performance mode 自行选择
    //     缓冲（Android 侧的低延迟主要来自 `low_latency` = PERFORMANCE_MODE_LOW_LATENCY，
    //     默认开）；非 0 = 只设**容量上限**（`setBufferCapacityInFrames`），实际 buffer
    //     size 由 AAudio 决定且可小于容量 —— 真正决定 AAudio 延迟的是 buffer *size*
    //     （`AAudioStream_setBufferSizeInFrames`），本后端不设置它。
    //
    // ⚠️ 这是**音频设备 I/O 粒度**，与链路层每包帧数 F 不是一回事：F 由 MTU
    // 预算（1400B payload）与 5ms 时长上限决定，属于**网络分包**粒度。两者唯一
    // 交汇点是几何地板 ceil(本值 / F) + 1（= "一次回调用掉几个网络包"），而它
    // 同时是自适应 target 的硬下限——这就是低延迟场景要让本值变小的
    // 原因。调小它换到的是更紧的实时调度裕度：CPU 跟不上时的丢帧发生在设备层，
    // jitter buffer 观察不到。
    std::uint32_t frames_per_buffer = config::DEFAULT_AUDIO_FRAMES_PER_BUFFER;

    // 是否请求低延迟播放路径。Android/AAudio 使用此选项选择
    // LOW_LATENCY + SHARED 或 NONE + SHARED；其它后端应忽略。默认关闭。
    bool low_latency = config::DEFAULT_PLAYBACK_LOW_LATENCY;

    // 端点缓冲水位（引擎周期的倍数；仅 WASAPI 共享模式生效，其它后端忽略）。
    //
    // 事件驱动共享模式下，每拍写多少由这个水位决定：旧实现把端点缓冲灌满，
    // 输出延迟被钉在 buffer/rate；本选项把稳态 padding 压到约 `periods × 周期`，
    // 端点延迟随之降到约 `periods × 周期 / rate`。1.5（默认）= 留半个周期的
    // 欠载余量换最低延迟；调大更稳但更慢，调到 1.0 余量为零（调度稍慢即抽空）。
    //
    //   - <= 0：灌满旧行为（拿不到引擎周期的 legacy 路径也恒走这条）。
    //   - > 0：钳到 [1 个周期, buffer_frames]，见 wasapi_endpoint_padding.h。
    //
    // ⚠️ 这是**设备端点**的排队深度，与 jitter buffer 的 target 是两层独立的延迟；
    // 调小它不改变 target，但会减少设备层欠载裕度——CPU/调度跟不上时的丢帧发生在
    // 设备层（xrun），jitter buffer 观察不到。
    double endpoint_padding_periods = config::DEFAULT_ENDPOINT_PADDING_PERIODS;
};

// 把 `frames_per_buffer` 折算成"只收 int32 的 API"能接受的容量参数
// （当前唯一使用方：AAudio 的 `AAudioStreamBuilder_setBufferCapacityInFrames`）。
//
// 为什么需要这一层：本值是 uint32，直接 static_cast<int32_t> 会让 0x80000000 以上的请求
// 变成**负数** —— 一个"超大请求"反而退化成一个非法的小缓冲，后端要么拒开流、要么行为未
// 定义。WASAPI 侧不受影响：它在 u64 域把请求钳到引擎周期区间（见
// `audio/public/wasapi/wasapi_engine_period.h` 的 `choose_engine_period`），不会溢出。
// 语义与 WASAPI 对齐：**钳制**而不是拒绝 —— 请求过大是配置错误，不该让会话起不来
// （`WasapiAudioPlaybackTest.StartWithHugeFramesPerBufferSucceeds` 钉的就是这条）。
[[nodiscard]] constexpr std::int32_t frames_per_buffer_as_int32(std::uint32_t frames) noexcept
{
    constexpr auto kMax = static_cast<std::uint32_t>((std::numeric_limits<std::int32_t>::max)());
    return static_cast<std::int32_t>(frames > kMax ? kMax : frames);
}

} // namespace aqua::audio

namespace aqua::config {

// 设备丢失/跟随/路由 settle 的重试预算。
inline constexpr std::chrono::seconds PLAYBACK_RETRY_WINDOW { 10 };
inline constexpr unsigned PLAYBACK_MAX_ERROR_RESTARTS = 3;
inline constexpr std::chrono::seconds PLAYBACK_FOLLOW_WINDOW { 10 };
inline constexpr unsigned PLAYBACK_MAX_FOLLOWS = 3;
inline constexpr std::chrono::milliseconds PLAYBACK_FOLLOW_COALESCE { 200 };
inline constexpr std::chrono::milliseconds PLAYBACK_ROUTE_SETTLE_WINDOW { 400 };
inline constexpr std::chrono::milliseconds PLAYBACK_SETTLE_RETRY_INTERVAL { 200 };
inline constexpr std::chrono::seconds PLAYBACK_SETTLE_WINDOW { 5 };
inline constexpr unsigned PLAYBACK_MAX_SETTLE_RESTARTS = 8;

// 链末回滚的有界重试（tick pacing）。
inline constexpr unsigned PLAYBACK_SWITCH_RETRY_ATTEMPTS = 4;
inline constexpr std::chrono::milliseconds PLAYBACK_SWITCH_RETRY_BACKOFF { 200 };

} // namespace aqua::config

#endif // AQUA_CONFIG_PLAYBACK_CONFIG_H
