// list_local_unicast_addresses 回归：
//   1) 无重复、已排序（v4 在前、族内升序）；
//   2) 不含 unspecified 与 IPv6 链路本地（fe80::/10）；
//   3) 环回 127.0.0.1 几乎必然在列（Windows CI / Android / 桌面 Linux 都有 lo）。

#include <aqua/net/address/local_addresses.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <asio/ip/address.hpp>

TEST(LocalAddressesTest, SortedDedupedAndFilteredList)
{
    const auto list = aqua::net::list_local_unicast_addresses();

    // 排序契约：v4 在前，族内 operator< 升序。
    EXPECT_TRUE(std::is_sorted(list.begin(), list.end(),
        [](const asio::ip::address& a, const asio::ip::address& b) {
            if (a.is_v4() != b.is_v4()) {
                return a.is_v4();
            }
            return a < b;
        }));

    // 去重契约。
    EXPECT_EQ(std::adjacent_find(list.begin(), list.end()), list.end());

    for (const auto& addr : list) {
        EXPECT_FALSE(addr.is_unspecified());
        if (addr.is_v6()) {
            const auto b = addr.to_v6().to_bytes();
            const bool link_local = b[0] == 0xFE && (b[1] & 0xC0) == 0x80;
            EXPECT_FALSE(link_local) << "fe80::/10 must not be offered: " << addr.to_string();
        }
    }
}

TEST(LocalAddressesTest, LoopbackV4Present)
{
    const auto list = aqua::net::list_local_unicast_addresses();
    const bool has_loopback = std::any_of(list.begin(), list.end(),
        [](const asio::ip::address& a) {
            return a.is_v4() && a.to_string() == "127.0.0.1";
        });
    EXPECT_TRUE(has_loopback) << "loopback is a legitimate bind target and must be listed";
}
