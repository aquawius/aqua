#ifndef AQUA_CONFIG_RUNTIME_DEFAULT_H
#define AQUA_CONFIG_RUNTIME_DEFAULT_H

// runtime / dispatcher 的产品默认值。
// 端口归 network/control 默认头；playout/诊断节奏归各自默认头。

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace aqua::config {

// 数据面默认绑定地址（逐族各一条 socket）。
inline constexpr char DEFAULT_UDP_IPV4[] = "0.0.0.0";
inline constexpr char DEFAULT_UDP_IPV6[] = "::";

// 共享 PCM 块环容量（帧）：200ms @48kHz。
inline constexpr std::size_t BLOCK_RING_CAPACITY_FRAMES = 9600;

// 每流编码帧交接队列槽数。
inline constexpr std::uint32_t ENCODED_FRAME_QUEUE_CAPACITY_SLOTS = 32;

// 发送线程晚醒时的有界追赶上限（帧）。
inline constexpr std::uint32_t DISPATCH_MAX_CATCHUP_BURST = 5;

// 发送线程无流可发时的短睡。
inline constexpr std::chrono::milliseconds DISPATCH_IDLE_SLEEP { 1 };

// 运行态控制轮询周期。
inline constexpr std::chrono::milliseconds RUNTIME_CONTROL_POLL_INTERVAL { 500 };

// 源静默期间时钟 marker 的墙钟节流。
inline constexpr std::chrono::milliseconds CLOCK_MARKER_THROTTLE { 100 };

} // namespace aqua::config

#endif // AQUA_CONFIG_RUNTIME_DEFAULT_H
