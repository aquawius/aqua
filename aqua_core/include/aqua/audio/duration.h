#ifndef AQUA_AUDIO_DURATION_H
#define AQUA_AUDIO_DURATION_H

#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>

namespace aqua::audio {

// 时长单位的单一换算点：毫秒（配置/CLI 口径）→ 微秒（wire / 能力口径）。
//
// 为什么必须共享：取整公式（ms*1000 + 0.5，四舍五入到最近微秒）曾分别出现在
// 客户端 `--request-packet-ms` 转换与服务端 `packet_us_for_ms`（per-codec 能力
// 默认时长）里。两份一旦漂移，同一个配置值在握手两侧会得到不同的微秒数
// （2.5ms 必须恒为 2500us）。本函数是唯一实现，调用方不得再手抄这个算式。
//
// 客户端侧：CLI/ClientRuntime 只保存 `request_packet_ms`，本函数只在
// ControlClient 发 Connect 的 wire 边界被调用（见 wire_packet_us_from_ms）。
//
// 合法性：只接受有限、> 0、<= max_ms 且换算结果可放进 uint32 的值。非有限
// （NaN/±Inf）、0、负值和越界一律返回 nullopt——调用方必须把它变成**显式拒绝**
// （CLI 报错 / 服务端启动期拒绝），不得静默钳成 0 或默认值。
//
// max_ms 是每个调用方的产品上界，必须有限且 > 0：
//   - 服务端 per-codec 默认时长：config::UDP_AUDIO_MAX_PACKET_MS（100ms）；
//   - 客户端握手偏好：同为 100ms，但 0 是独立的“不表态”哨兵，由调用方先行处理。
[[nodiscard]] constexpr std::optional<std::uint32_t> duration_us_from_ms(
    double ms, double max_ms) noexcept
{
    if (!std::isfinite(ms) || !std::isfinite(max_ms) || !(max_ms > 0.0)
        || !(ms > 0.0) || ms > max_ms) {
        return std::nullopt;
    }
    // 与历史实现逐位一致的唯一取整公式。
    const double us = ms * 1000.0 + 0.5;
    if (us > static_cast<double>(std::numeric_limits<std::uint32_t>::max())) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(us);
}

} // namespace aqua::audio

#endif // AQUA_AUDIO_DURATION_H
