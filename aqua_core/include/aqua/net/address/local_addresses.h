#ifndef AQUA_NET_ADDRESS_LOCAL_ADDRESSES_H
#define AQUA_NET_ADDRESS_LOCAL_ADDRESSES_H

// 枚举本机已配置的单播地址（绑定地址下拉 / 排障展示用）。
//
// 语义边界（刻意收窄，避免"看起来能绑其实不灵"的条目）：
//   - 只返回单播地址；unspecified、IPv6 链路本地（fe80::/10）不返回——
//     后者绑定必须带 ifindex（scope id），单靠地址字面量语义含糊，列入下拉
//     只会诱导出"填了却绑不上"的组合。
//   - 环回（127.0.0.1 / ::1）**保留**：本机自测是合法绑定目标。
//   - IPv4 链路本地（169.254/16）保留：它是普通单播绑定目标，无特殊语义。
//   - 只列处于 UP 状态的接口；DOWN 接口上的地址绑了也没人能连。
//
// 返回顺序：v4 在前、族内按字节序升序、去重。枚举失败（权限/平台限制）
// 返回空列表——调用方自行退化为"只有通配地址可选"，不抛异常。

#include <asio/ip/address.hpp>

#include <vector>

namespace aqua::net {

[[nodiscard]] std::vector<asio::ip::address> list_local_unicast_addresses();

} // namespace aqua::net

#endif // AQUA_NET_ADDRESS_LOCAL_ADDRESSES_H
