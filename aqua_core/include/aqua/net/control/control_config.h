#ifndef AQUA_NET_CONTROL_CONTROL_CONFIG_H
#define AQUA_NET_CONTROL_CONTROL_CONFIG_H

// 控制面（TCP）的可调参数。常量位于 aqua::config 命名空间，与 udp_config.h /
// audio_config.h 风格一致。
//
// 历史：这些常量原名 GRPC_*（在 net/grpc/grpc_config.h），v2 用自有 TCP 协议
// 取代 gRPC 后迁到这里并改名。UDP 保活（Heartbeat）从来不经过控制面。

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace aqua::config {

// 控制面默认端口（server 监听 / client 连接）。两族共用同一端口。
inline constexpr std::uint16_t DEFAULT_TCP_PORT = 50051;

// 默认 client 显示名（仅用于 server 侧识别与日志；长度上限见
// CONTROL_MAX_CLIENT_NAME_BYTES）。
inline constexpr char DEFAULT_CLIENT_NAME[] = "aqua-client";

// 同步请求的 IO 超时（connect / disconnect / keepalive 共用），control_client.cpp 使用。
// 对端 TCP 已连但不再回复时，防止客户端无限阻塞。
inline constexpr std::chrono::milliseconds CONTROL_IO_TIMEOUT { 2000 };

inline constexpr std::size_t CONTROL_MAX_CLIENT_NAME_BYTES { 128 };

// 探活节奏：client 每间隔一次 Keepalive 请求。
// session 超时（SESSION_TIMEOUT = 5s）是间隔的 5 倍，单个 ping 抖动不误杀。
inline constexpr std::chrono::milliseconds CONTROL_KEEPALIVE_INTERVAL { 1000 };

// transport 级失败容忍：连续 N 次 IO 失败才判 TransportDead（control_client.cpp
// 的 keepalive 循环使用），单次抖动不杀连接。这是 **transport 层**的阈值，与 UDP
// 稳态 HEARTBEAT_ACK_MISS_THRESHOLD = 5（数据路径层）、SESSION_TIMEOUT = 5s
// （session 层）判定的是不同对象；三处数值接近纯属历史巧合，不是需要同步的参数。
// SessionGone（server 明确说会话不在）仍立即上报——那是确定性结论，不是抖动。
inline constexpr std::uint32_t CONTROL_KEEPALIVE_MISS_THRESHOLD = 3;

// 服务端默认的流表/连接能力。允许 PCM/Opus 两种连接是产品默认；实际会话的
// default_codec 与 CLI 覆盖仍由 ServerRuntimeConfig 决定。
inline constexpr std::uint32_t DEFAULT_MAX_STREAMS = 8;
inline constexpr bool DEFAULT_ALLOW_PCM_CONNECTION = true;
inline constexpr bool DEFAULT_ALLOW_OPUS_CONNECTION = true;

} // namespace aqua::config

#endif // AQUA_NET_CONTROL_CONTROL_CONFIG_H
