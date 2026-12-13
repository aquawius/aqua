#ifndef AQUA_CONFIG_CONTROL_CONFIG_H
#define AQUA_CONFIG_CONTROL_CONFIG_H

// 控制面（TCP）的默认值、边界与 keepalive 常量。
// 运行期使用方直接 include 本文件；旧的 net/control/control_config.h 已移除。

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace aqua::config {

// 控制面默认端口（server 监听 / client 连接）。两族共用同一端口。
inline constexpr std::uint16_t DEFAULT_TCP_PORT = 50051;

// client 未显式配置时的控制面目标（GUI/runtime 默认；CLI 仍要求显式 --server-ip）。
inline constexpr char DEFAULT_SERVER_IP[] = "127.0.0.1";

// 默认 client 显示名（仅用于 server 侧识别与日志；长度上限见下）。
inline constexpr char DEFAULT_CLIENT_NAME[] = "aqua-client";

// 同步请求的 IO 超时（connect / disconnect / keepalive 共用）。
inline constexpr std::chrono::milliseconds CONTROL_IO_TIMEOUT { 2000 };

// client 显示名 hard limit（协议边界，不是可调默认值）。
inline constexpr std::size_t CONTROL_MAX_CLIENT_NAME_BYTES { 128 };

// 探活节奏：client 每间隔一次 Keepalive 请求；session 超时是它的 5 倍。
inline constexpr std::chrono::milliseconds CONTROL_KEEPALIVE_INTERVAL { 1000 };

// transport 级失败容忍：连续 N 次 IO 失败才判 TransportDead。
inline constexpr std::uint32_t CONTROL_KEEPALIVE_MISS_THRESHOLD = 3;

// 连接建立后、首个完整控制帧之前的最长等待；半开连接不得无限占 FD。
inline constexpr std::chrono::milliseconds CONTROL_HANDSHAKE_TIMEOUT { 2000 };
// 握手成功后的**空闲看门狗**：连接上连续这么久没有任何完整控制帧即关闭。
//
// 为什么需要它：handshake_timeout 只管"握手前"，而握手成功后连接可以永久空闲——
// 64 条连接的槽位（每条还占一个 4 KB 收包缓冲）会被"发一次 Connect 然后不说话"
// 的对端长期占满，合法客户端随后被 connection_limit 拒绝。
//
// 取值推导：客户端 keepalive 每 CONTROL_KEEPALIVE_INTERVAL(1s) 一帧（它在 Connect
// 成功后立即启动，早于播放管线初始化），所以健康连接的空闲上限约 1s + 一次请求
// 耗时(≤CONTROL_IO_TIMEOUT 2s) = 3s；5s 留一整个 keepalive 周期余量，同时不晚于
// SESSION_TIMEOUT(5s) 的会话过期语义。
inline constexpr std::chrono::milliseconds CONTROL_IDLE_TIMEOUT { 5000 };
// 同时存在的控制连接上限（含握手中的连接）。
inline constexpr std::uint32_t CONTROL_MAX_CONNECTIONS = 64;

// 服务端默认的流表/连接能力。
inline constexpr std::uint32_t DEFAULT_MAX_STREAMS = 8;
inline constexpr bool DEFAULT_ALLOW_PCM_CONNECTION = true;
inline constexpr bool DEFAULT_ALLOW_OPUS_CONNECTION = true;

} // namespace aqua::config

#endif // AQUA_CONFIG_CONTROL_CONFIG_H
