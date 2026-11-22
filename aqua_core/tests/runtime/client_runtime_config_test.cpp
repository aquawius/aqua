#include "aqua/runtime/client_runtime.h"

#include "aqua/net/control/control_config.h"

#include <asio.hpp>
#include <gtest/gtest.h>

#include <limits>
#include <string>

namespace {

aqua::runtime::ClientRuntimeConfig make_valid_config()
{
    aqua::runtime::ClientRuntimeConfig cfg;
    cfg.rpc_ip = "127.0.0.1";
    cfg.rpc_port = 50052;
    cfg.client_name = "test-client";
    return cfg;
}

TEST(ClientRuntimeConfigTest, RejectsOversizedJitterBuffer)
{
    asio::io_context io;
    auto cfg = make_valid_config();
    cfg.playout_capacity_slots = aqua::config::PLAYOUT_MAX_CAPACITY_SLOTS + 1;

    aqua::runtime::ClientRuntime runtime(io, cfg);
    EXPECT_FALSE(runtime.start());
    EXPECT_EQ(runtime.state(), aqua::runtime::RuntimeState::Stopped);
}

TEST(ClientRuntimeConfigTest, RejectsInvalidServerAddress)
{
    asio::io_context io;
    auto cfg = make_valid_config();
    cfg.rpc_ip = "not-an-ip";

    aqua::runtime::ClientRuntime runtime(io, cfg);
    EXPECT_FALSE(runtime.start());
    EXPECT_EQ(runtime.state(), aqua::runtime::RuntimeState::Stopped);
}

TEST(ClientRuntimeConfigTest, RejectsEmptyClientName)
{
    asio::io_context io;
    auto cfg = make_valid_config();
    cfg.client_name.clear();

    aqua::runtime::ClientRuntime runtime(io, cfg);
    EXPECT_FALSE(runtime.start());
    EXPECT_EQ(runtime.state(), aqua::runtime::RuntimeState::Stopped);
}

// client_name 是协议约束（服务端 Connect 硬拒 >CONTROL_MAX_CLIENT_NAME_BYTES），
// 不变量必须在 Core ——C API / JNI 都不经过 CLI parser。直接测校验函数，
// 否则用例会假绿：没有 server 时 start() 本来就会因连不上而失败。
TEST(ClientRuntimeConfigTest, IdentityValidatorRejectsEmptyAndOversizedClientName)
{
    auto empty = make_valid_config();
    empty.client_name.clear();
    const auto empty_error = aqua::runtime::validate_client_identity(empty);
    ASSERT_TRUE(empty_error.has_value());
    EXPECT_NE(empty_error->find("empty"), std::string::npos) << *empty_error;

    auto oversized = make_valid_config();
    oversized.client_name = std::string(aqua::config::CONTROL_MAX_CLIENT_NAME_BYTES + 1, 'x');
    const auto oversized_error = aqua::runtime::validate_client_identity(oversized);
    ASSERT_TRUE(oversized_error.has_value());
    EXPECT_NE(oversized_error->find("at most"), std::string::npos) << *oversized_error;
}

TEST(ClientRuntimeConfigTest, IdentityValidatorAcceptsBoundaryLengths)
{
    // 恰好等于上限合法（服务端是 > 才拒）。
    auto at_limit = make_valid_config();
    at_limit.client_name = std::string(aqua::config::CONTROL_MAX_CLIENT_NAME_BYTES, 'x');
    EXPECT_FALSE(aqua::runtime::validate_client_identity(at_limit).has_value());

    auto one_byte_over = make_valid_config();
    one_byte_over.client_name = std::string(aqua::config::CONTROL_MAX_CLIENT_NAME_BYTES + 1, 'x');
    EXPECT_TRUE(aqua::runtime::validate_client_identity(one_byte_over).has_value());
}

TEST(ClientRuntimeConfigTest, StartRejectsOversizedClientName)
{
    asio::io_context io;
    auto cfg = make_valid_config();
    cfg.client_name = std::string(aqua::config::CONTROL_MAX_CLIENT_NAME_BYTES + 1, 'x');

    aqua::runtime::ClientRuntime runtime(io, cfg);
    EXPECT_FALSE(runtime.start());
    EXPECT_EQ(runtime.state(), aqua::runtime::RuntimeState::Stopped);
}

TEST(ClientRuntimeConfigTest, EndpointValidatorAcceptsConcreteLiterals)
{
    auto v4 = make_valid_config();
    EXPECT_FALSE(aqua::runtime::validate_client_endpoint(v4).has_value());

    auto v6 = make_valid_config();
    v6.rpc_ip = "::1";
    EXPECT_FALSE(aqua::runtime::validate_client_endpoint(v6).has_value());
}

// INV-8 的反向用例。直接测校验函数（而不是只测 start() 返回 false）——否则用例会假绿：
// 没有 server 时 start() 本来就会因为连不上而失败，无法区分"被校验拦下"与"网络失败"。
TEST(ClientRuntimeConfigTest, EndpointValidatorRejectsWildcardRpcIp)
{
    for (const auto* wildcard : { "0.0.0.0", "::" }) {
        auto cfg = make_valid_config();
        cfg.rpc_ip = wildcard;
        const auto error = aqua::runtime::validate_client_endpoint(cfg);
        ASSERT_TRUE(error.has_value()) << wildcard;
        EXPECT_NE(error->find("concrete"), std::string::npos) << *error;
    }
}

TEST(ClientRuntimeConfigTest, EndpointValidatorRejectsV4MappedRpcIp)
{
    auto cfg = make_valid_config();
    cfg.rpc_ip = "::ffff:127.0.0.1";
    const auto error = aqua::runtime::validate_client_endpoint(cfg);
    ASSERT_TRUE(error.has_value());
    EXPECT_NE(error->find("v4-mapped"), std::string::npos) << *error;
}

TEST(ClientRuntimeConfigTest, EndpointValidatorRejectsNonLiteralAndZeroPort)
{
    auto literal = make_valid_config();
    literal.rpc_ip = "not-an-ip";
    EXPECT_TRUE(aqua::runtime::validate_client_endpoint(literal).has_value());

    auto port = make_valid_config();
    port.rpc_port = 0;
    EXPECT_TRUE(aqua::runtime::validate_client_endpoint(port).has_value());
}

TEST(ClientRuntimeConfigTest, EndpointValidatorRequiresZoneForLinkLocalRpcIp)
{
    // link-local 缺 zone 时连控制面都发不出去（内核对无 scope 的 link-local 一律 EINVAL），
    // 更没有 zone 可以借给数据面。这条兑现 doc/network.md §1 的"两端都缺 zone 就报明确错误"，
    // 且与 ServerRuntime 数据面 bind 侧的校验对称。
    auto missing = make_valid_config();
    missing.rpc_ip = "fe80::1";
    const auto error = aqua::runtime::validate_client_endpoint(missing);
    ASSERT_TRUE(error.has_value());
    EXPECT_NE(error->find("zone"), std::string::npos) << *error;

    // 带上 zone（Windows 上是数字 ifIndex）就合法。
    auto zoned = make_valid_config();
    zoned.rpc_ip = "fe80::1%24";
    EXPECT_FALSE(aqua::runtime::validate_client_endpoint(zoned).has_value());
}

TEST(ClientRuntimeConfigTest, StartRejectsWildcardServerAddress)
{
    // CLI parser 会拦通配 rpc_ip，但 C API / JNI 不经过它 —— 这条守卫必须由 Core 自己提供。
    asio::io_context io;
    auto cfg = make_valid_config();
    cfg.rpc_ip = "0.0.0.0";

    aqua::runtime::ClientRuntime runtime(io, cfg);
    EXPECT_FALSE(runtime.start());
    EXPECT_EQ(runtime.state(), aqua::runtime::RuntimeState::Stopped);
}

// 手工 target 硬下限（--playback-floor-target-ms）的 Core 校验：
//   0 = off 永远合法；负值 / 非有限值拒绝；>0 必须严格小于 T_max。
// 尚无会话几何时 T_max 按毫秒容量 − 20ms headroom 估算；连接期还会用换算后的
// 实际 capacity_slots/packet_ms 再验一次（见下面的 geometry 用例）。
TEST(ClientRuntimeConfigTest, FloorTargetValidatorRejectsInvalidAndAtOrAboveTMax)
{
    auto cfg = make_valid_config();
    EXPECT_FALSE(aqua::runtime::validate_playout_floor_target(cfg).has_value());

    cfg.playout_floor_target_ms = 20.0;
    EXPECT_FALSE(aqua::runtime::validate_playout_floor_target(cfg).has_value());

    cfg.playout_floor_target_ms = -1.0;
    const auto negative = aqua::runtime::validate_playout_floor_target(cfg);
    ASSERT_TRUE(negative.has_value());
    EXPECT_NE(negative->find(">= 0"), std::string::npos) << *negative;

    cfg.playout_floor_target_ms = std::numeric_limits<double>::infinity();
    const auto infinite = aqua::runtime::validate_playout_floor_target(cfg);
    ASSERT_TRUE(infinite.has_value());
    EXPECT_NE(infinite->find("finite"), std::string::npos) << *infinite;

    cfg.playout_floor_target_ms = std::numeric_limits<double>::quiet_NaN();
    EXPECT_TRUE(aqua::runtime::validate_playout_floor_target(cfg).has_value());

    // 默认 capacity=110ms => T_max=90ms（headroom 20ms）：89.9 合法、90 及以上拒绝。
    cfg.playout_floor_target_ms = 89.9;
    EXPECT_FALSE(aqua::runtime::validate_playout_floor_target(cfg).has_value());
    cfg.playout_floor_target_ms = 90.0;
    const auto at_tmax = aqua::runtime::validate_playout_floor_target(cfg);
    ASSERT_TRUE(at_tmax.has_value());
    EXPECT_NE(at_tmax->find("T_max"), std::string::npos) << *at_tmax;
    cfg.playout_floor_target_ms = 120.0;
    EXPECT_TRUE(aqua::runtime::validate_playout_floor_target(cfg).has_value());

    // CLI 的 --playback-capacity-ms 也移动 T_max：160ms => T_max 140ms。
    cfg.playout_capacity_ms = 160.0;
    cfg.playout_floor_target_ms = 139.9;
    EXPECT_FALSE(aqua::runtime::validate_playout_floor_target(cfg).has_value());
    cfg.playout_floor_target_ms = 140.0;
    EXPECT_TRUE(aqua::runtime::validate_playout_floor_target(cfg).has_value());
}

// 连接期精确几何：capacity 55 槽 × 2ms = 110ms，headroom 20ms 折 10 槽，
// T_max = 45 槽 × 2ms = 90ms。floor 必须严格小于它；这里是 Core 在
// configure_playback 里做的那次校验的单一实现。
TEST(ClientRuntimeConfigTest, FloorTargetValidatorUsesExactSessionGeometry)
{
    auto cfg = make_valid_config();
    cfg.playout_floor_target_ms = 89.9;
    EXPECT_FALSE(aqua::runtime::validate_playout_floor_target(cfg, 55, 2.0).has_value());
    cfg.playout_floor_target_ms = 90.0;
    const auto at_tmax = aqua::runtime::validate_playout_floor_target(cfg, 55, 2.0);
    ASSERT_TRUE(at_tmax.has_value());
    EXPECT_NE(at_tmax->find("T_max"), std::string::npos) << *at_tmax;

    // 5ms 槽：capacity 22 槽 = 110ms，headroom 4 槽 => T_max = 18×5 = 90ms。
    cfg.playout_floor_target_ms = 89.9;
    EXPECT_FALSE(aqua::runtime::validate_playout_floor_target(cfg, 22, 5.0).has_value());
    cfg.playout_floor_target_ms = 90.0;
    EXPECT_TRUE(aqua::runtime::validate_playout_floor_target(cfg, 22, 5.0).has_value());

    // 毫秒容量换算成槽会略微改变 T_max：110ms @7ms 帧 => 16 槽 = 112ms，
    // headroom ceil(20/7)=3 槽 => T_max = 13×7 = 91ms。90ms 因此合法。
    cfg.playout_floor_target_ms = 90.0;
    EXPECT_FALSE(aqua::runtime::validate_playout_floor_target(cfg, 16, 7.0).has_value());
    cfg.playout_floor_target_ms = 91.0;
    EXPECT_TRUE(aqua::runtime::validate_playout_floor_target(cfg, 16, 7.0).has_value());
}

// start() 在碰设备/网络之前拒绝非法下限（原因写日志，状态回 Stopped）。
TEST(ClientRuntimeConfigTest, StartRejectsInvalidFloorTarget)
{
    for (const auto floor : { -1.0, 90.0,
             std::numeric_limits<double>::infinity() }) {
        asio::io_context io;
        auto cfg = make_valid_config();
        cfg.playout_floor_target_ms = floor;
        SCOPED_TRACE(floor);
        aqua::runtime::ClientRuntime runtime(io, cfg);
        EXPECT_FALSE(runtime.start());
        EXPECT_EQ(runtime.state(), aqua::runtime::RuntimeState::Stopped);
    }
}

} // namespace
