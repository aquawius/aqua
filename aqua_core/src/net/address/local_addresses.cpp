#include "aqua/net/address/local_addresses.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#else
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#endif

#include <algorithm>
#include <cstring>

namespace aqua::net {

namespace {

    // sockaddr → asio 地址。失败返回 unspecified（调用方过滤）。
    // 字节拷贝直接取网络序内存布局（地址字节序即网络序），与大小端无关。
    [[nodiscard]] asio::ip::address address_from_sockaddr(const sockaddr* sa) noexcept
    {
        if (!sa) {
            return { };
        }
        if (sa->sa_family == AF_INET) {
            const auto* a = reinterpret_cast<const sockaddr_in*>(sa);
            asio::ip::address_v4::bytes_type b { };
            std::memcpy(b.data(), &a->sin_addr, 4);
            return asio::ip::address_v4(b);
        }
        if (sa->sa_family == AF_INET6) {
            const auto* a = reinterpret_cast<const sockaddr_in6*>(sa);
            asio::ip::address_v6::bytes_type b { };
            std::memcpy(b.data(), &a->sin6_addr, 16);
            return asio::ip::address_v6(b, a->sin6_scope_id);
        }
        return { };
    }

    // IPv6 链路本地 fe80::/10：绑定必须带 ifindex，不进候选列表。
    [[nodiscard]] bool is_v6_link_local(const asio::ip::address& addr) noexcept
    {
        if (!addr.is_v6()) {
            return false;
        }
        const auto b = addr.to_v6().to_bytes();
        return b[0] == 0xFE && (b[1] & 0xC0) == 0x80;
    }

    // 入列表前的统一过滤 + 归一化。
    void push_unique(std::vector<asio::ip::address>& out, const sockaddr* sa)
    {
        const auto addr = address_from_sockaddr(sa);
        if (addr.is_unspecified() || is_v6_link_local(addr)) {
            return;
        }
        out.push_back(addr);
    }

    // 排序（v4 在前、族内字节序升序）+ 去重。
    void sort_and_dedup(std::vector<asio::ip::address>& out)
    {
        std::sort(out.begin(), out.end(), [](const asio::ip::address& a, const asio::ip::address& b) {
            if (a.is_v4() != b.is_v4()) {
                return a.is_v4();
            }
            return a < b;
        });
        out.erase(std::unique(out.begin(), out.end()), out.end());
    }

} // namespace

std::vector<asio::ip::address> list_local_unicast_addresses()
{
    std::vector<asio::ip::address> out;

#if defined(_WIN32)
    // GetAdaptersAddresses：一次拿全 v4+v6。初值给足量，按
    // ERROR_BUFFER_OVERFLOW 返回的真实大小扩容一次即可。
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST
        | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG size = 15 * 1024;
    std::vector<unsigned char> buf(size);
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    ULONG rc = ::GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, addrs, &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        rc = ::GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, addrs, &size);
    }
    if (rc != NO_ERROR) {
        return out;
    }
    for (auto* adapter = addrs; adapter; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp) {
            continue;
        }
        for (auto* u = adapter->FirstUnicastAddress; u; u = u->Next) {
            push_unique(out, u->Address.lpSockaddr);
        }
    }
#else
    ifaddrs* ifap = nullptr;
    if (::getifaddrs(&ifap) != 0) {
        return out;
    }
    for (auto* ifa = ifap; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || (ifa->ifa_flags & IFF_UP) == 0) {
            continue;
        }
        push_unique(out, ifa->ifa_addr);
    }
    ::freeifaddrs(ifap);
#endif

    sort_and_dedup(out);
    return out;
}

} // namespace aqua::net
