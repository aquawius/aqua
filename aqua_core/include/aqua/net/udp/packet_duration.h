#ifndef AQUA_NET_UDP_PACKET_DURATION_H
#define AQUA_NET_UDP_PACKET_DURATION_H

// 包时长合法性工具。默认值/范围常量在 aqua/config/network_config.h。

#include "aqua/config/network_config.h"

namespace aqua::net {

// 合法区间 (0, UDP_AUDIO_MAX_PACKET_MS]；NaN/±inf 由比较自然判为非法。
[[nodiscard]] constexpr bool is_valid_packet_duration_ms(double ms) noexcept
{
    return ms > 0.0 && ms <= config::UDP_AUDIO_MAX_PACKET_MS;
}

} // namespace aqua::net

#endif // AQUA_NET_UDP_PACKET_DURATION_H
