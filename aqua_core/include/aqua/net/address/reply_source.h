#ifndef AQUA_NET_ADDRESS_REPLY_SOURCE_H
#define AQUA_NET_ADDRESS_REPLY_SOURCE_H

// 本端「回包源」身份：收包时的目的地址 + 入接口索引。
//
// 为什么需要它：server 绑定通配地址（0.0.0.0 / ::）时，内核按 RFC 6724 为每个
// 出站包选源地址。多 IPv6 地址（永久 + 隐私临时）下选中的常是临时地址，而客户端
// 的 UDP 目的地址是永久地址——严格 SPI/有状态防火墙按「回包源 == 请求目的」放行，
// 于是回程被丢（TCP 控制面仍成功，形成"控制面通、数据面死"）。
//
// 解法：收包时用 IPV6_PKTINFO / IP_PKTINFO 记下「这个包是发给本机哪个地址、从哪块
// 网卡进来的」，回包/后续发往同一对端的包用 sendmsg 指定同一源地址与出接口，
// 做到「从哪来的包就从哪个地址回」。绑定 :: 语义不变（仍监听所有地址）。

#include <asio/ip/address.hpp>

namespace aqua::net {

struct ReplySource {
    // 本端地址（收包目的地址）。unspecified = 未知（平台未开 PKTINFO / 未收过包）。
    asio::ip::address address { };
    // 入接口索引（if_nametoindex 语义）。0 = 未指定，由内核按路由选接口。
    // 多网卡/VPN 场景必须带上，否则同地址多接口时可能走错口。
    int ifindex { 0 };

    [[nodiscard]] bool valid() const noexcept { return !address.is_unspecified(); }

    friend bool operator==(const ReplySource&, const ReplySource&) = default;
};

} // namespace aqua::net

#endif // AQUA_NET_ADDRESS_REPLY_SOURCE_H
