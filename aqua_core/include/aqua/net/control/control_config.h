#ifndef AQUA_NET_CONTROL_CONTROL_CONFIG_H
#define AQUA_NET_CONTROL_CONTROL_CONFIG_H

// 控制面（TCP）的硬限制与兼容入口。
// 产品默认值（端口、client 名、keepalive、allow 标志）已收口到
// config/control_default.h；本文件只保留长度/协议边界。

#include "aqua/config/control_default.h"

#include <cstddef>
#include <cstdint>

namespace aqua::config {

// 硬限制不属于“默认值”，留在 feature 头。
inline constexpr std::size_t CONTROL_MAX_CLIENT_NAME_BYTES { 128 };

} // namespace aqua::config

#endif // AQUA_NET_CONTROL_CONTROL_CONFIG_H
