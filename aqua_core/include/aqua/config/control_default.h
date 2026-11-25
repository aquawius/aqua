#ifndef AQUA_CONFIG_CONTROL_DEFAULT_H
#define AQUA_CONFIG_CONTROL_DEFAULT_H

// 控制面（TCP）的产品默认值。
// keepalive 的传输层阈值是默认调优值，也放在这里；客户端名长度上限等硬限制
// 仍留在 aqua/net/control/control_config.h。

#include <chrono>
#include <cstdint>

namespace aqua::config {

// 控制面默认端口（server 监听 / client 连接）；两族共用。
inline constexpr std::uint16_t DEFAULT_TCP_PORT = 50051;

// 默认 client 显示名（仅用于 server 侧识别与日志）。
inline constexpr char DEFAULT_CLIENT_NAME[] = "aqua-client";

// 同步控制请求的 IO 超时（connect / disconnect / keepalive 共用）。
inline constexpr std::chrono::milliseconds CONTROL_IO_TIMEOUT { 2000 };

// 探活节奏；session 超时是它的 5 倍，单个 ping 抖动不误杀。
inline constexpr std::chrono::milliseconds CONTROL_KEEPALIVE_INTERVAL { 1000 };

// 连续 N 次 IO 失败才判 TransportDead。
inline constexpr std::uint32_t CONTROL_KEEPALIVE_MISS_THRESHOLD = 3;

// 服务端默认的流表/连接能力。
inline constexpr std::uint32_t DEFAULT_MAX_STREAMS = 8;
inline constexpr bool DEFAULT_ALLOW_PCM_CONNECTION = true;
inline constexpr bool DEFAULT_ALLOW_OPUS_CONNECTION = true;

} // namespace aqua::config

#endif // AQUA_CONFIG_CONTROL_DEFAULT_H
