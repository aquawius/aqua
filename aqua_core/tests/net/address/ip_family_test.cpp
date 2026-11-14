#include "aqua/net/address/ip_family.h"

#include <gtest/gtest.h>

#include <asio/ip/address.hpp>

namespace {

using aqua::net::effective_family;
using aqua::net::is_native_family;
using aqua::net::FamilySet;
using aqua::net::ip_family_name;
using aqua::net::IpFamily;
using aqua::net::normalize_for_display;
using aqua::net::apply_link_local_scope;

// ---- effective_family ----

TEST(IpFamilyTest, EffectiveFamilyDistinguishesV4AndV6)
{
    EXPECT_EQ(effective_family(asio::ip::make_address("192.168.1.10")), IpFamily::V4);
    EXPECT_EQ(effective_family(asio::ip::make_address("0.0.0.0")), IpFamily::V4);
    EXPECT_EQ(effective_family(asio::ip::make_address("2001:db8::1")), IpFamily::V6);
    EXPECT_EQ(effective_family(asio::ip::make_address("fd00::1")), IpFamily::V6);
    // 通配 IPv6 仍然是"IPv6 服务的族"，不是 v4
    EXPECT_EQ(effective_family(asio::ip::make_address("::")), IpFamily::V6);
    EXPECT_EQ(effective_family(asio::ip::make_address("::1")), IpFamily::V6);
    // link-local 仍是 v6（zone id 不改变族判定）
    EXPECT_EQ(effective_family(asio::ip::make_address("fe80::1")), IpFamily::V6);
}

TEST(IpFamilyTest, EffectiveFamilyNormalizesIpv4MappedToV4)
{
    // ::ffff:a.b.c.d 在套接字层是 IPv6，但服务的是 IPv4 客户端 —— 必须归一化为 V4，
    // 否则会出现"用 v6 槽服务 v4 客户端"。
    EXPECT_EQ(effective_family(asio::ip::make_address("::ffff:192.168.1.10")), IpFamily::V4);
    EXPECT_EQ(effective_family(asio::ip::make_address("::ffff:0.0.0.0")), IpFamily::V4);
    EXPECT_EQ(effective_family(asio::ip::make_address("::ffff:255.255.255.255")), IpFamily::V4);
}

TEST(IpFamilyTest, NativeFamilyRejectsV4MappedForBothFamilies)
{
    // is_native_family 与 effective_family 的区别就是本用例的核心：
    // v4-mapped 归一化后算 V4，但它**不是任何一族的原生文本形态** ——
    // 所有"要把地址交给套接字层"的地方都必须拒绝它（否则会开出 AF_INET6 socket）。
    const auto v4 = asio::ip::make_address("192.168.1.10");
    const auto v4_any = asio::ip::make_address("0.0.0.0");
    const auto v6 = asio::ip::make_address("2001:db8::1");
    const auto v6_any = asio::ip::make_address("::");
    const auto mapped = asio::ip::make_address("::ffff:192.168.1.10");

    EXPECT_TRUE(is_native_family(v4, IpFamily::V4));
    EXPECT_TRUE(is_native_family(v4_any, IpFamily::V4));
    EXPECT_TRUE(is_native_family(v6, IpFamily::V6));
    EXPECT_TRUE(is_native_family(v6_any, IpFamily::V6));

    // 对照：同一个地址，分类函数说 V4、原生函数两边都不认。
    EXPECT_EQ(effective_family(mapped), IpFamily::V4);
    EXPECT_FALSE(is_native_family(mapped, IpFamily::V4));
    EXPECT_FALSE(is_native_family(mapped, IpFamily::V6));

    // 交叉形态一律不成立。
    EXPECT_FALSE(is_native_family(v6, IpFamily::V4));
    EXPECT_FALSE(is_native_family(v4, IpFamily::V6));
    EXPECT_FALSE(is_native_family(v6_any, IpFamily::V4));
    EXPECT_FALSE(is_native_family(v4_any, IpFamily::V6));

    // Unknown 不是任何地址的"原生族"：与 FamilySet::contains(Unknown) 恒 false 同一条
    // 约定。少了这条，调用方一旦把"族未知"传进来，v6 地址会被判成"原生"而静默放行。
    EXPECT_FALSE(is_native_family(v4, IpFamily::Unknown));
    EXPECT_FALSE(is_native_family(v6, IpFamily::Unknown));
    EXPECT_FALSE(is_native_family(mapped, IpFamily::Unknown));
}

// ---- normalize_for_display ----

TEST(IpFamilyTest, NormalizeForDisplayUnmapsIpv4Mapped)
{
    EXPECT_EQ(normalize_for_display(asio::ip::make_address("::ffff:192.168.1.10")), "192.168.1.10");
    EXPECT_EQ(normalize_for_display(asio::ip::make_address("192.168.1.10")), "192.168.1.10");
}

TEST(IpFamilyTest, NormalizeForDisplayKeepsNativeV6Untouched)
{
    const auto v6 = asio::ip::make_address("2001:db8::1");
    EXPECT_EQ(normalize_for_display(v6), v6.to_string());
    const auto loopback = asio::ip::make_address("::1");
    EXPECT_EQ(normalize_for_display(loopback), "::1");
}

// ---- FamilySet / ip_family_name ----

TEST(IpFamilyTest, FamilySetReportsContainment)
{
    const FamilySet both { true, true };
    EXPECT_TRUE(both.contains(IpFamily::V4));
    EXPECT_TRUE(both.contains(IpFamily::V6));
    EXPECT_FALSE(both.contains(IpFamily::Unknown));
    EXPECT_FALSE(both.empty());

    const FamilySet v4_only { true, false };
    EXPECT_TRUE(v4_only.contains(IpFamily::V4));
    EXPECT_FALSE(v4_only.contains(IpFamily::V6));

    const FamilySet none { };
    EXPECT_TRUE(none.empty());
    EXPECT_FALSE(none.contains(IpFamily::V4));
    EXPECT_FALSE(none.contains(IpFamily::V6));
}

TEST(IpFamilyTest, FamilySetNameIsStableForLogs)
{
    // 注意：不要在 EXPECT_EQ 里直接写 "FamilySet { true, true }" —— 花括号里的逗号
    // 会被预处理器当作宏参数分隔符（EXPECT_EQ 收到 3 个参数，编译报 C2660）。
    const FamilySet both { true, true };
    const FamilySet v4_only { true, false };
    const FamilySet v6_only { false, true };
    const FamilySet none { };
    EXPECT_EQ(both.to_string(), "v4+v6");
    EXPECT_EQ(v4_only.to_string(), "v4");
    EXPECT_EQ(v6_only.to_string(), "v6");
    EXPECT_EQ(none.to_string(), "none");
}

TEST(IpFamilyTest, IpFamilyNames)
{
    EXPECT_STREQ(ip_family_name(IpFamily::V4), "v4");
    EXPECT_STREQ(ip_family_name(IpFamily::V6), "v6");
    EXPECT_STREQ(ip_family_name(IpFamily::Unknown), "unknown");
}

} // namespace
