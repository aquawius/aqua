#ifndef AQUA_CONFIG_NETWORK_DEFAULT_H
#define AQUA_CONFIG_NETWORK_DEFAULT_H

// UDP 数据面的产品默认值。
// 传输缓冲、重传/退避、协议头等仍留在 aqua/net/udp/udp_config.h。

#include <cstdint>

namespace aqua::config {

// 数据面默认监听端口（server 绑定；实际值由控制面下发给 client）。
inline constexpr std::uint16_t DEFAULT_UDP_PORT = 50051;

// 打包时长的产品默认值：服务端未显式配置 per-codec 默认时长时按 codec 取默认。
// PCM 2 ms（低延迟优先），Opus 10 ms（编码效率/连续丢包韧性与包率的平衡）。
inline constexpr double DEFAULT_PCM_PACKET_MS = 2.0;
inline constexpr double DEFAULT_OPUS_PACKET_MS = 10.0;

} // namespace aqua::config

#endif // AQUA_CONFIG_NETWORK_DEFAULT_H
