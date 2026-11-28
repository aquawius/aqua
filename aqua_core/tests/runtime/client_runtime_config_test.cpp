#include "aqua/runtime/client_runtime.h"

#include "aqua/config/control_config.h"

#include <asio.hpp>
#include <gtest/gtest.h>

#include <limits>
#include <string>

namespace {

aqua::runtime::ClientRuntimeConfig make_valid_config()
{
    aqua::runtime::ClientRuntimeConfig cfg;
    cfg.server_ip = "127.0.0.1";
    cfg.server_port = 50052;
    cfg.client_name = "test-client";
    return cfg;
}

// 当前暴露到 CLI / C API / GUI 的 playout 数值字段（double 口径）。
// start()/connect 前的 Core 校验必须逐个覆盖；用成员指针避免"漏测某个字段"。
struct PlayoutNumericField {
    const char* name;
    double aqua::runtime::ClientRuntimeConfig::* member;
};

const PlayoutNumericField kPlayoutNumericFields[] {
    { "playout_capacity_ms", &aqua::runtime::ClientRuntimeConfig::playout_capacity_ms },
    { "playout_startup_target_ms", &aqua::runtime::ClientRuntimeConfig::playout_startup_target_ms },
    { "playout_floor_target_ms", &aqua::runtime::ClientRuntimeConfig::playout_floor_target_ms },
    { "playout_fixed_target_ms", &aqua::runtime::ClientRuntimeConfig::playout_fixed_target_ms },
    { "playout_stall_peak_cap_ms", &aqua::runtime::ClientRuntimeConfig::playout_stall_peak_cap_ms },
    { "playout_stall_peak_cap_slots", &aqua::runtime::ClientRuntimeConfig::playout_stall_peak_cap_slots },
    { "estimator_stall_peak_decay_ms_per_sec",
        &aqua::runtime::ClientRuntimeConfig::estimator_stall_peak_decay_ms_per_sec },
    { "estimator_stall_threshold_ms",
        &aqua::runtime::ClientRuntimeConfig::estimator_stall_threshold_ms },
    { "estimator_stall_threshold_packets",
        &aqua::runtime::ClientRuntimeConfig::estimator_stall_threshold_packets },
    { "event_eval_stall_peak_ms",
        &aqua::runtime::ClientRuntimeConfig::event_eval_stall_peak_ms },
    { "playout_event_eval_min_interval_ms",
        &aqua::runtime::ClientRuntimeConfig::playout_event_eval_min_interval_ms },
    { "drop_audio_percent", &aqua::runtime::ClientRuntimeConfig::drop_audio_percent },
};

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
    cfg.server_ip = "not-an-ip";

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
    v6.server_ip = "::1";
    EXPECT_FALSE(aqua::runtime::validate_client_endpoint(v6).has_value());
}

// INV-8 的反向用例。直接测校验函数（而不是只测 start() 返回 false）——否则用例会假绿：
// 没有 server 时 start() 本来就会因为连不上而失败，无法区分"被校验拦下"与"网络失败"。
TEST(ClientRuntimeConfigTest, EndpointValidatorRejectsWildcardRpcIp)
{
    for (const auto* wildcard : { "0.0.0.0", "::" }) {
        auto cfg = make_valid_config();
        cfg.server_ip = wildcard;
        const auto error = aqua::runtime::validate_client_endpoint(cfg);
        ASSERT_TRUE(error.has_value()) << wildcard;
        EXPECT_NE(error->find("concrete"), std::string::npos) << *error;
    }
}

TEST(ClientRuntimeConfigTest, EndpointValidatorRejectsV4MappedRpcIp)
{
    auto cfg = make_valid_config();
    cfg.server_ip = "::ffff:127.0.0.1";
    const auto error = aqua::runtime::validate_client_endpoint(cfg);
    ASSERT_TRUE(error.has_value());
    EXPECT_NE(error->find("v4-mapped"), std::string::npos) << *error;
}

TEST(ClientRuntimeConfigTest, EndpointValidatorRejectsNonLiteralAndZeroPort)
{
    auto literal = make_valid_config();
    literal.server_ip = "not-an-ip";
    EXPECT_TRUE(aqua::runtime::validate_client_endpoint(literal).has_value());

    auto port = make_valid_config();
    port.server_port = 0;
    EXPECT_TRUE(aqua::runtime::validate_client_endpoint(port).has_value());
}

TEST(ClientRuntimeConfigTest, EndpointValidatorRequiresZoneForLinkLocalRpcIp)
{
    // link-local 缺 zone 时连控制面都发不出去（内核对无 scope 的 link-local 一律 EINVAL），
    // 更没有 zone 可以借给数据面。这条兑现 doc/network.md §1 的"两端都缺 zone 就报明确错误"，
    // 且与 ServerRuntime 数据面 bind 侧的校验对称。
    auto missing = make_valid_config();
    missing.server_ip = "fe80::1";
    const auto error = aqua::runtime::validate_client_endpoint(missing);
    ASSERT_TRUE(error.has_value());
    EXPECT_NE(error->find("zone"), std::string::npos) << *error;

    // 带上 zone（Windows 上是数字 ifIndex）就合法。
    auto zoned = make_valid_config();
    zoned.server_ip = "fe80::1%24";
    EXPECT_FALSE(aqua::runtime::validate_client_endpoint(zoned).has_value());
}

TEST(ClientRuntimeConfigTest, StartRejectsWildcardServerAddress)
{
    // CLI parser 会拦通配 server_ip，但 C API / JNI 不经过它 —— 这条守卫必须由 Core 自己提供。
    asio::io_context io;
    auto cfg = make_valid_config();
    cfg.server_ip = "0.0.0.0";

    aqua::runtime::ClientRuntime runtime(io, cfg);
    EXPECT_FALSE(runtime.start());
    EXPECT_EQ(runtime.state(), aqua::runtime::RuntimeState::Stopped);
}

// 手工 target 硬下限（--floor-target-ms）的 Core 校验：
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

    // CLI 的 --capacity-ms 也移动 T_max：160ms => T_max 140ms。
    cfg.playout_capacity_ms = 160.0;
    cfg.playout_floor_target_ms = 139.9;
    EXPECT_FALSE(aqua::runtime::validate_playout_floor_target(cfg).has_value());
    cfg.playout_floor_target_ms = 140.0;
    EXPECT_TRUE(aqua::runtime::validate_playout_floor_target(cfg).has_value());
}

// 连接期精确几何：capacity 55 槽 × 2ms = 110ms，headroom 20ms 折 10 槽，
// T_max = 45 槽 × 2ms = 90ms。floor 必须严格小于它；这里是 Core 在
// configure_playback 里做的那次校验的单一实现。
TEST(ClientRuntimeConfigTest, ExplicitSlotsDeferTargetCeilingUntilSessionGeometryIsKnown)
{
    auto cfg = make_valid_config();
    cfg.playout_capacity_slots = 200;
    cfg.playout_capacity_ms = 110.0;
    cfg.playout_fixed_target_ms = 100.0;
    EXPECT_FALSE(aqua::runtime::validate_playout_fixed_target(cfg).has_value());
    EXPECT_FALSE(aqua::runtime::validate_playout_fixed_target(cfg, 200, 2.0).has_value());

    cfg.playout_fixed_target_ms = 0.0;
    cfg.playout_floor_target_ms = 100.0;
    EXPECT_FALSE(aqua::runtime::validate_playout_floor_target(cfg).has_value());
    EXPECT_FALSE(aqua::runtime::validate_playout_floor_target(cfg, 200, 2.0).has_value());

    cfg.playout_floor_target_ms = 380.0;
    EXPECT_TRUE(aqua::runtime::validate_playout_floor_target(cfg, 200, 2.0).has_value());
}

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

// 固定 target（--fixed-target-ms）的 Core 校验与 floor 同一套口径：
//   0 = 自适应（永远合法）；负值/非有限值拒绝；>0 必须严格小于 T_max。
// 尚无会话几何时 T_max 按毫秒容量 − 20ms headroom 估算；连接期还会用换算后的
// 实际 capacity_slots/packet_ms 再验一次（见下面的 geometry 用例）。
TEST(ClientRuntimeConfigTest, FixedTargetValidatorRejectsInvalidAndAtOrAboveTMax)
{
    auto cfg = make_valid_config();
    EXPECT_DOUBLE_EQ(cfg.playout_fixed_target_ms, 0.0) << "默认自适应";
    EXPECT_FALSE(aqua::runtime::validate_playout_fixed_target(cfg).has_value());

    cfg.playout_fixed_target_ms = 20.0;
    EXPECT_FALSE(aqua::runtime::validate_playout_fixed_target(cfg).has_value());

    cfg.playout_fixed_target_ms = -1.0;
    const auto negative = aqua::runtime::validate_playout_fixed_target(cfg);
    ASSERT_TRUE(negative.has_value());
    EXPECT_NE(negative->find(">= 0"), std::string::npos) << *negative;

    cfg.playout_fixed_target_ms = std::numeric_limits<double>::infinity();
    const auto infinite = aqua::runtime::validate_playout_fixed_target(cfg);
    ASSERT_TRUE(infinite.has_value());
    EXPECT_NE(infinite->find("finite"), std::string::npos) << *infinite;

    cfg.playout_fixed_target_ms = std::numeric_limits<double>::quiet_NaN();
    EXPECT_TRUE(aqua::runtime::validate_playout_fixed_target(cfg).has_value());

    // 默认 capacity=110ms => T_max=90ms：89.9 合法、90 及以上拒绝（绝不静默钳制）。
    cfg.playout_fixed_target_ms = 89.9;
    EXPECT_FALSE(aqua::runtime::validate_playout_fixed_target(cfg).has_value());
    cfg.playout_fixed_target_ms = 90.0;
    const auto at_tmax = aqua::runtime::validate_playout_fixed_target(cfg);
    ASSERT_TRUE(at_tmax.has_value());
    EXPECT_NE(at_tmax->find("T_max"), std::string::npos) << *at_tmax;
    cfg.playout_fixed_target_ms = 120.0;
    EXPECT_TRUE(aqua::runtime::validate_playout_fixed_target(cfg).has_value());

    // capacity 移动 T_max：160ms => 140ms。
    cfg.playout_capacity_ms = 160.0;
    cfg.playout_fixed_target_ms = 139.9;
    EXPECT_FALSE(aqua::runtime::validate_playout_fixed_target(cfg).has_value());
    cfg.playout_fixed_target_ms = 140.0;
    EXPECT_TRUE(aqua::runtime::validate_playout_fixed_target(cfg).has_value());
}

// 连接期精确几何：与 floor 用例同一组边界。capacity 55 槽 × 2ms，headroom 20ms
// 折 10 槽 => T_max = 45×2 = 90ms；5ms 槽 22 槽 => T_max = 18×5 = 90ms；
// 7ms 帧 16 槽（110ms 容量四舍五入）=> T_max = 13×7 = 91ms。
TEST(ClientRuntimeConfigTest, FixedTargetValidatorUsesExactSessionGeometry)
{
    auto cfg = make_valid_config();
    cfg.playout_fixed_target_ms = 89.9;
    EXPECT_FALSE(aqua::runtime::validate_playout_fixed_target(cfg, 55, 2.0).has_value());
    cfg.playout_fixed_target_ms = 90.0;
    const auto at_tmax = aqua::runtime::validate_playout_fixed_target(cfg, 55, 2.0);
    ASSERT_TRUE(at_tmax.has_value());
    EXPECT_NE(at_tmax->find("T_max"), std::string::npos) << *at_tmax;

    cfg.playout_fixed_target_ms = 89.9;
    EXPECT_FALSE(aqua::runtime::validate_playout_fixed_target(cfg, 22, 5.0).has_value());
    cfg.playout_fixed_target_ms = 90.0;
    EXPECT_TRUE(aqua::runtime::validate_playout_fixed_target(cfg, 22, 5.0).has_value());

    cfg.playout_fixed_target_ms = 90.0;
    EXPECT_FALSE(aqua::runtime::validate_playout_fixed_target(cfg, 16, 7.0).has_value());
    cfg.playout_fixed_target_ms = 91.0;
    EXPECT_TRUE(aqua::runtime::validate_playout_fixed_target(cfg, 16, 7.0).has_value());
}

// 固定 target 与手工 floor 互斥：固定模式跳过全部自适应评估，floor 永远不会被
// 评估；静默忽略显式配置不可接受，聚合校验必须拒绝。
TEST(ClientRuntimeConfigTest, FixedAndFloorTargetsAreMutuallyExclusive)
{
    auto cfg = make_valid_config();
    cfg.playout_fixed_target_ms = 20.0;
    cfg.playout_floor_target_ms = 20.0;
    const auto error = aqua::runtime::validate_client_playout_config(cfg);
    ASSERT_TRUE(error.has_value());
    EXPECT_NE(error->find("playout_floor_target_ms"), std::string::npos) << *error;
    EXPECT_NE(error->find("fixed target"), std::string::npos) << *error;

    // 旧布尔固定模式（C ABI/GUI 的 4 槽路径）同样不评估 floor：一并拒绝。
    auto legacy = make_valid_config();
    legacy.playout_adaptive_target = false;
    legacy.playout_floor_target_ms = 20.0;
    EXPECT_TRUE(aqua::runtime::validate_client_playout_config(legacy).has_value());

    // 只有其中一个时合法。
    cfg.playout_floor_target_ms = 0.0;
    EXPECT_FALSE(aqua::runtime::validate_client_playout_config(cfg).has_value());
    legacy.playout_adaptive_target = true;
    legacy.playout_floor_target_ms = 0.0;
    legacy.playout_fixed_target_ms = 20.0;
    EXPECT_FALSE(aqua::runtime::validate_client_playout_config(legacy).has_value());
}

// start() 侧端到端：非法固定 target 在碰设备/网络前拒绝，状态回 Stopped。
TEST(ClientRuntimeConfigTest, StartRejectsInvalidFixedTarget)
{
    for (const auto fixed : { -1.0, 90.0,
             std::numeric_limits<double>::infinity() }) {
        asio::io_context io;
        auto cfg = make_valid_config();
        cfg.playout_fixed_target_ms = fixed;
        SCOPED_TRACE(fixed);
        aqua::runtime::ClientRuntime runtime(io, cfg);
        EXPECT_FALSE(runtime.start());
        EXPECT_EQ(runtime.state(), aqua::runtime::RuntimeState::Stopped);
    }
    // floor + fixed 同样在 start 被聚合校验拒绝。
    asio::io_context io;
    auto cfg = make_valid_config();
    cfg.playout_fixed_target_ms = 20.0;
    cfg.playout_floor_target_ms = 20.0;
    aqua::runtime::ClientRuntime runtime(io, cfg);
    EXPECT_FALSE(runtime.start());
    EXPECT_EQ(runtime.state(), aqua::runtime::RuntimeState::Stopped);
}

// target 模式解析（Core 单一实现）：毫秒字段是权威；旧布尔只表达历史 4 槽；
// 固定模式下 startup target 与 test-only 强制槽钩子的"将被忽略"标记置位。
TEST(ClientRuntimeConfigTest, TargetModeResolutionIsMillisecondsAuthoritative)
{
    auto cfg = make_valid_config();
    auto mode = aqua::runtime::resolve_playout_target_mode(cfg);
    EXPECT_FALSE(mode.fixed) << "默认自适应";
    EXPECT_FALSE(mode.legacy_four_slots);
    EXPECT_DOUBLE_EQ(mode.fixed_ms, 0.0);
    EXPECT_FALSE(mode.startup_target_ignored);
    EXPECT_FALSE(mode.test_force_hook_inert);
    EXPECT_TRUE(aqua::runtime::playout_target_is_adaptive(cfg));

    // 毫秒固定：fixed/legacy 互斥，CLI 的默认布尔保持 true。
    cfg.playout_fixed_target_ms = 20.0;
    mode = aqua::runtime::resolve_playout_target_mode(cfg);
    EXPECT_TRUE(mode.fixed);
    EXPECT_FALSE(mode.legacy_four_slots);
    EXPECT_DOUBLE_EQ(mode.fixed_ms, 20.0);
    EXPECT_FALSE(aqua::runtime::playout_target_is_adaptive(cfg));

    // 旧布尔 false + 毫秒 0：历史固定 4 槽（C ABI `jb_fixed_target != 0`）。
    auto legacy = make_valid_config();
    legacy.playout_adaptive_target = false;
    mode = aqua::runtime::resolve_playout_target_mode(legacy);
    EXPECT_TRUE(mode.fixed);
    EXPECT_TRUE(mode.legacy_four_slots);
    EXPECT_DOUBLE_EQ(mode.fixed_ms, 0.0);
    EXPECT_FALSE(aqua::runtime::playout_target_is_adaptive(legacy));

    // 毫秒字段压过旧布尔（CLI 写毫秒，C ABI/GUI 写布尔）。
    legacy.playout_fixed_target_ms = 15.0;
    mode = aqua::runtime::resolve_playout_target_mode(legacy);
    EXPECT_TRUE(mode.fixed);
    EXPECT_FALSE(mode.legacy_four_slots);
    EXPECT_DOUBLE_EQ(mode.fixed_ms, 15.0);

    // 固定模式下 startup target 显式配置 / 强制槽钩子 = 启动期 warn 的依据。
    cfg.startup_target_explicit = true;
    cfg.playout_test_force_target_slots = 7;
    mode = aqua::runtime::resolve_playout_target_mode(cfg);
    EXPECT_TRUE(mode.startup_target_ignored);
    EXPECT_TRUE(mode.test_force_hook_inert);
    // 自适应模式下这两个旋钮都有效，不产生"被忽略"标记。
    cfg.playout_fixed_target_ms = 0.0;
    mode = aqua::runtime::resolve_playout_target_mode(cfg);
    EXPECT_FALSE(mode.fixed);
    EXPECT_FALSE(mode.startup_target_ignored);
    EXPECT_FALSE(mode.test_force_hook_inert);
}

// 固定 target 的几何解析：slots_for_ms_ceil 守住"不低于请求值"；只受结构容量
// （capacity−1）约束，不套 capacity×2/3；低于几何地板只标记（warn 依据）。
TEST(ClientRuntimeConfigTest, FixedTargetGeometryUsesCeilAndStructuralCapacityOnly)
{
    auto cfg = make_valid_config();
    constexpr std::uint32_t kFrames = 96; // 2ms @48k
    constexpr std::uint32_t kRate = 48000;

    // 2ms 槽：2.5ms → 2 槽（ceil，低于几何地板 3 → 只标记不抬升），20ms → 10 槽。
    cfg.playout_fixed_target_ms = 2.5;
    auto geometry = aqua::runtime::resolve_playout_fixed_target_geometry(
        cfg, kFrames, kRate, 3, 55);
    EXPECT_EQ(geometry.slots, 2u);
    EXPECT_TRUE(geometry.below_geometric_floor);
    cfg.playout_fixed_target_ms = 5.0;
    EXPECT_EQ(aqua::runtime::resolve_playout_fixed_target_geometry(cfg, kFrames, kRate, 3, 55)
                  .slots,
        3u)
        << "5ms / 2ms = 2.5 → ceil 3 槽";
    cfg.playout_fixed_target_ms = 20.0;
    EXPECT_EQ(aqua::runtime::resolve_playout_fixed_target_geometry(cfg, kFrames, kRate, 3, 55)
                  .slots,
        10u);

    // 高于几何地板：不标记（warn 只服务"固定值比地板还浅"这一种情况）。
    cfg.playout_fixed_target_ms = 40.0;
    geometry = aqua::runtime::resolve_playout_fixed_target_geometry(cfg, kFrames, kRate, 3, 55);
    EXPECT_EQ(geometry.slots, 20u);
    EXPECT_FALSE(geometry.below_geometric_floor);

    // 结构容量只到 capacity−1：capacity 8 时 20ms（10 槽）被钳到 7，不套 2/3（=5）。
    cfg.playout_fixed_target_ms = 20.0;
    EXPECT_EQ(aqua::runtime::resolve_playout_fixed_target_geometry(cfg, kFrames, kRate, 3, 8)
                  .slots,
        7u);

    // 0 = 自适应 / 旧 4 槽模式：不产生 fixed 槽数（走旧路径）。
    cfg.playout_fixed_target_ms = 0.0;
    EXPECT_EQ(aqua::runtime::resolve_playout_fixed_target_geometry(cfg, kFrames, kRate, 3, 55)
                  .slots,
        0u);
    auto legacy = make_valid_config();
    legacy.playout_adaptive_target = false;
    EXPECT_EQ(aqua::runtime::resolve_playout_fixed_target_geometry(legacy, kFrames, kRate, 3, 55)
                  .slots,
        0u);
}

// 默认 0（自适应）与显式 0 必须逐位等价：模式、几何解析与全部 playout 字段一致，
// 保证"不传新参数 = 旧行为"。
TEST(ClientRuntimeConfigTest, ZeroFixedTargetIsBitIdenticalToAdaptiveBaseline)
{
    auto baseline = make_valid_config();

    auto explicit_zero = make_valid_config();
    explicit_zero.playout_fixed_target_ms = 0.0;

    const auto baseline_mode = aqua::runtime::resolve_playout_target_mode(baseline);
    const auto zero_mode = aqua::runtime::resolve_playout_target_mode(explicit_zero);
    EXPECT_EQ(baseline_mode.fixed, zero_mode.fixed);
    EXPECT_EQ(baseline_mode.legacy_four_slots, zero_mode.legacy_four_slots);
    EXPECT_DOUBLE_EQ(baseline_mode.fixed_ms, zero_mode.fixed_ms);
    EXPECT_EQ(aqua::runtime::playout_target_is_adaptive(baseline),
        aqua::runtime::playout_target_is_adaptive(explicit_zero));

    EXPECT_EQ(aqua::runtime::resolve_playout_fixed_target_geometry(
                  baseline, 96, 48000, 3, 55)
                  .slots,
        aqua::runtime::resolve_playout_fixed_target_geometry(
            explicit_zero, 96, 48000, 3, 55)
            .slots);
    EXPECT_FALSE(aqua::runtime::validate_playout_fixed_target(baseline).has_value());
    EXPECT_FALSE(aqua::runtime::validate_playout_fixed_target(explicit_zero).has_value());
    EXPECT_FALSE(aqua::runtime::validate_client_playout_config(baseline).has_value());
    EXPECT_FALSE(aqua::runtime::validate_client_playout_config(explicit_zero).has_value());
}

// 聚合校验的正面契约：默认配置与文档列出的极值哨兵全部合法。
TEST(ClientRuntimeConfigTest, PlayoutValidatorAcceptsDefaultsAndDocumentedSentinels)
{
    auto cfg = make_valid_config();
    EXPECT_FALSE(aqua::runtime::validate_client_playout_config(cfg).has_value());

    // 显式调过的合法值 + "关闭/默认"哨兵：0、负值都必须保持原义。
    cfg.playout_capacity_ms = 88.0;
    cfg.playout_startup_target_ms = 22.0;
    cfg.playout_floor_target_ms = 20.0;
    cfg.playout_stall_peak_cap_ms = 0.0; // 0 = 关闭 stall 峰值项
    cfg.playout_stall_peak_cap_slots = -1.0; // 旧槽口径：回落策略默认
    cfg.estimator_stall_peak_decay_ms_per_sec = 0.0; // 0 = 峰值永久保持
    cfg.estimator_stall_threshold_ms = 0.0; // 0 = 关检测
    cfg.estimator_stall_threshold_packets = 0.0; // 旧包周期字段 0 也保持原义（合法）
    cfg.event_eval_stall_peak_ms = 0.0; // 0 = 关闭事件触发
    cfg.playout_event_eval_min_interval_ms = 0.0; // 阈值 0 时间隔可任意（含 0）
    cfg.drop_audio_percent = 100.0;
    EXPECT_FALSE(aqua::runtime::validate_client_playout_config(cfg).has_value());

    cfg.playout_stall_peak_cap_ms = -5.0; // <0 = 策略默认
    cfg.estimator_stall_peak_decay_ms_per_sec = -1.0; // <0 = 策略默认
    cfg.estimator_stall_threshold_ms = -5.0; // <0 = auto 哨兵
    cfg.estimator_stall_threshold_packets = -1.0; // 旧口径 <0 = auto（合法）
    cfg.drop_audio_percent = 0.0;
    EXPECT_FALSE(aqua::runtime::validate_client_playout_config(cfg).has_value());
}

// stall 门的 Core 解析（单一实现）：auto = max(5 × packet_ms, 15ms)，由会话几何
// 的 packet_ms 决定；2ms/5ms/10ms 与 44.1k 几何都必须落到同一物理公式。
TEST(ClientRuntimeConfigTest, EstimatorStallGateResolverAutoScalesWithPacketDuration)
{
    auto cfg = make_valid_config();
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_threshold_ms, -1.0) << "默认 auto 哨兵";
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_threshold_packets, 5.0) << "旧字段默认值";

    struct Case {
        double packet_ms;
        double expected_ms;
    };
    const Case cases[] {
        { 2.0, 15.0 }, // PCM 2ms：5 周期只有 10ms，落到 15ms 物理地板
        { 2.5, 15.0 },
        { 5.0, 25.0 }, // Opus 5ms
        { 10.0, 50.0 }, // PCM 10ms
        { 1000.0 * 441.0 / 44100.0, 50.0 }, // 44.1kHz、441 帧 = 10ms
    };
    for (const auto& c : cases) {
        SCOPED_TRACE(::testing::Message() << "packet_ms=" << c.packet_ms);
        const auto gate = aqua::runtime::resolve_estimator_stall_gate(cfg, c.packet_ms);
        EXPECT_DOUBLE_EQ(gate.threshold_ms, c.expected_ms);
        EXPECT_EQ(gate.source, aqua::audio::EstimatorStallGateSource::Auto);
        EXPECT_FALSE(gate.below_floor) << "auto 自带 15ms 地板，永远不低于地板";
        EXPECT_DOUBLE_EQ(
            aqua::runtime::resolve_estimator_stall_threshold_ms(cfg, c.packet_ms),
            c.expected_ms);
        EXPECT_EQ(aqua::runtime::resolve_estimator_stall_gate_source(cfg),
            aqua::audio::EstimatorStallGateSource::Auto);
    }
}

// 显式毫秒字段权威：0 = 关检测；>0 = 精确物理门，**不套 15ms 地板**。
// 10ms 是合法配置，只在 below_floor 上标记"启动期要警告"（正常采集块成串
// 间隔约 7~11ms，低于地板可能把稳态发送误判成 stall）。
TEST(ClientRuntimeConfigTest, EstimatorStallGateResolverExplicitMillisecondsWin)
{
    auto cfg = make_valid_config();
    for (const double ms : { 0.0, 10.0, 15.0, 50.0 }) {
        SCOPED_TRACE(ms);
        cfg.estimator_stall_threshold_ms = ms;
        cfg.estimator_stall_threshold_packets = 12.0; // 显式毫秒必须压过旧字段
        const auto gate = aqua::runtime::resolve_estimator_stall_gate(cfg, 2.0);
        EXPECT_DOUBLE_EQ(gate.threshold_ms, ms);
        EXPECT_EQ(gate.source, ms > 0.0 ? aqua::audio::EstimatorStallGateSource::Exact
                                        : aqua::audio::EstimatorStallGateSource::Disabled);
        EXPECT_EQ(gate.below_floor, ms == 10.0)
            << "只有 0 < ms < 15 的显式门需要启动期警告";
        EXPECT_DOUBLE_EQ(
            aqua::runtime::resolve_estimator_stall_threshold_ms(cfg, 2.0), ms);
    }
}

// auto 哨兵（<0）下回退 C ABI/GUI 的旧包周期字段，保持其原语义：
// >0 且非默认 = max(packets × packet_ms, 15ms)；0 = 关；其余 = auto。
// 旧字段默认 5.0 与 auto 公式等价，所以未配置前端行为不变。
TEST(ClientRuntimeConfigTest, EstimatorStallGateResolverFallsBackToLegacyPackets)
{
    auto cfg = make_valid_config();
    cfg.estimator_stall_threshold_packets = 12.0;
    auto gate = aqua::runtime::resolve_estimator_stall_gate(cfg, 2.0);
    EXPECT_DOUBLE_EQ(gate.threshold_ms, 24.0);
    EXPECT_EQ(gate.source, aqua::audio::EstimatorStallGateSource::LegacyPackets);
    EXPECT_FALSE(gate.below_floor);
    EXPECT_DOUBLE_EQ(
        aqua::runtime::resolve_estimator_stall_threshold_ms(cfg, 5.0), 60.0);

    // 旧口径同样套 15ms 地板：3 包 @2ms = 6ms → 15ms。
    cfg.estimator_stall_threshold_packets = 3.0;
    EXPECT_DOUBLE_EQ(aqua::runtime::resolve_estimator_stall_threshold_ms(cfg, 2.0), 15.0);

    // 0 = 关检测（旧 GUI 显式关的语义；预设通常先把 0 归一到 5）。
    cfg.estimator_stall_threshold_packets = 0.0;
    gate = aqua::runtime::resolve_estimator_stall_gate(cfg, 2.0);
    EXPECT_DOUBLE_EQ(gate.threshold_ms, 0.0);
    EXPECT_EQ(gate.source, aqua::audio::EstimatorStallGateSource::Disabled);

    // <0 = auto。
    cfg.estimator_stall_threshold_packets = -1.0;
    gate = aqua::runtime::resolve_estimator_stall_gate(cfg, 2.0);
    EXPECT_DOUBLE_EQ(gate.threshold_ms, 15.0);
    EXPECT_EQ(gate.source, aqua::audio::EstimatorStallGateSource::Auto);

    // 默认 5.0 走 auto（公式等价），而不是 legacy 分支。
    cfg.estimator_stall_threshold_packets = 5.0;
    gate = aqua::runtime::resolve_estimator_stall_gate(cfg, 5.0);
    EXPECT_DOUBLE_EQ(gate.threshold_ms, 25.0);
    EXPECT_EQ(gate.source, aqua::audio::EstimatorStallGateSource::Auto);
}

// 每个暴露字段的非有限值都必须在 Core 被拒（C API / JNI / GUI 不经过 CLI）。
TEST(ClientRuntimeConfigTest, PlayoutValidatorRejectsNonFiniteFields)
{
    const auto nan = std::numeric_limits<double>::quiet_NaN();
    const auto inf = std::numeric_limits<double>::infinity();
    for (const auto& field : kPlayoutNumericFields) {
        for (const double bad : { nan, inf, -inf }) {
            auto cfg = make_valid_config();
            cfg.*(field.member) = bad;
            SCOPED_TRACE(testing::Message() << field.name << " = " << bad);
            const auto error = aqua::runtime::validate_client_playout_config(cfg);
            ASSERT_TRUE(error.has_value()) << field.name;
            EXPECT_NE(error->find(field.name), std::string::npos) << *error;
        }
    }
}

// 有限但越界的值：与 CLI 相同的区间规则在 Core 也必须生效。
TEST(ClientRuntimeConfigTest, PlayoutValidatorRejectsOutOfRangeFields)
{
    auto expect_rejected = [](aqua::runtime::ClientRuntimeConfig cfg, const char* needle) {
        const auto error = aqua::runtime::validate_client_playout_config(cfg);
        ASSERT_TRUE(error.has_value());
        EXPECT_NE(error->find(needle), std::string::npos) << *error;
    };

    auto cfg = make_valid_config();
    cfg.playout_capacity_ms = 0.0;
    expect_rejected(cfg, "playout_capacity_ms");
    cfg.playout_capacity_ms = -1.0;
    expect_rejected(cfg, "playout_capacity_ms");

    cfg = make_valid_config();
    cfg.playout_startup_target_ms = -1.0;
    expect_rejected(cfg, "playout_startup_target_ms");

    cfg = make_valid_config();
    cfg.playout_floor_target_ms = -1.0;
    expect_rejected(cfg, "playout_floor_target_ms");
    cfg.playout_floor_target_ms = 90.0; // 默认 capacity 110 → T_max 90
    expect_rejected(cfg, "T_max");

    cfg = make_valid_config();
    cfg.event_eval_stall_peak_ms = -1.0;
    expect_rejected(cfg, "event_eval_stall_peak_ms");

    cfg = make_valid_config();
    cfg.playout_event_eval_min_interval_ms = 0.0; // 默认阈值 30 > 0
    expect_rejected(cfg, "playout_event_eval_min_interval_ms");

    cfg = make_valid_config();
    cfg.drop_audio_percent = -1.0;
    expect_rejected(cfg, "drop_audio_percent");
    cfg.drop_audio_percent = 101.0;
    expect_rejected(cfg, "drop_audio_percent");
}

// 握手 ptime 偏好也走 Core 聚合校验：0 = 不表态，正毫秒限 (0, 100]；
// 非有限/负值/越界必须在 start() 碰网络之前拒绝（C API / JNI 不经过 CLI）。
TEST(ClientRuntimeConfigTest, RequestPacketMsValidatorAcceptsSentinelAndBoundaries)
{
    auto cfg = make_valid_config();
    cfg.request_packet_ms = 0.0;
    EXPECT_FALSE(aqua::runtime::validate_client_playout_config(cfg).has_value());
    cfg.request_packet_ms = 2.5;
    EXPECT_FALSE(aqua::runtime::validate_client_playout_config(cfg).has_value());
    cfg.request_packet_ms = 100.0;
    EXPECT_FALSE(aqua::runtime::validate_client_playout_config(cfg).has_value());

    const auto nan = std::numeric_limits<double>::quiet_NaN();
    const auto inf = std::numeric_limits<double>::infinity();
    for (const double bad : { -1.0, 100.1, nan, inf, -inf }) {
        cfg.request_packet_ms = bad;
        SCOPED_TRACE(bad);
        const auto error = aqua::runtime::validate_client_playout_config(cfg);
        ASSERT_TRUE(error.has_value());
        EXPECT_NE(error->find("request_packet_ms"), std::string::npos) << *error;
    }
}

TEST(ClientRuntimeConfigTest, RequestOpusBitrateValidatorUsesSharedBounds)
{
    auto cfg = make_valid_config();
    for (const std::uint32_t valid : { 0U, 6U, 512U }) {
        cfg.request_opus_bitrate_kbps = valid;
        EXPECT_FALSE(aqua::runtime::validate_client_playout_config(cfg).has_value())
            << "valid bitrate=" << valid;
    }
    for (const std::uint32_t invalid : { 1U, 5U, 513U,
             std::numeric_limits<std::uint32_t>::max() }) {
        cfg.request_opus_bitrate_kbps = invalid;
        const auto error = aqua::runtime::validate_client_playout_config(cfg);
        ASSERT_TRUE(error.has_value()) << "invalid bitrate=" << invalid;
        EXPECT_NE(error->find("request_opus_bitrate_kbps"), std::string::npos) << *error;
    }
}

// playback callback 的帧数不能超过 StreamResampler 的单拍处理上限。
// 0 = 后端自选仍合法；恰好等于上限合法；越界必须在碰设备/网络前给出明确配置错误。
TEST(ClientRuntimeConfigTest, PlayoutValidatorEnforcesResamplerFrameLimit)
{
    auto cfg = make_valid_config();
    cfg.playback.frames_per_buffer = 0;
    EXPECT_FALSE(aqua::runtime::validate_client_playout_config(cfg).has_value());

    cfg.playback.frames_per_buffer = aqua::audio::StreamResampler::kMaxFramesPerProcess;
    EXPECT_FALSE(aqua::runtime::validate_client_playout_config(cfg).has_value());

    cfg.playback.frames_per_buffer = aqua::audio::StreamResampler::kMaxFramesPerProcess + 1u;
    const auto error = aqua::runtime::validate_client_playout_config(cfg);
    ASSERT_TRUE(error.has_value());
    EXPECT_NE(error->find("playback.frames_per_buffer"), std::string::npos) << *error;
    EXPECT_NE(error->find(std::to_string(aqua::audio::StreamResampler::kMaxFramesPerProcess)),
        std::string::npos) << *error;
}

TEST(ClientRuntimeConfigTest, StartRejectsOversizedPlaybackFramesPerBuffer)
{
    asio::io_context io;
    auto cfg = make_valid_config();
    cfg.playback.frames_per_buffer = aqua::audio::StreamResampler::kMaxFramesPerProcess + 1u;

    aqua::runtime::ClientRuntime runtime(io, cfg);
    EXPECT_FALSE(runtime.start());
    EXPECT_EQ(runtime.state(), aqua::runtime::RuntimeState::Stopped);
    const auto error = runtime.last_start_error();
    EXPECT_NE(error.find("playback.frames_per_buffer"), std::string::npos) << error;
}

// start() 侧端到端：每个字段的 NaN/Inf 都在碰设备/网络前拒绝，状态回 Stopped。
TEST(ClientRuntimeConfigTest, StartRejectsNonFinitePlayoutFields)
{
    const auto nan = std::numeric_limits<double>::quiet_NaN();
    const auto inf = std::numeric_limits<double>::infinity();
    for (const auto& field : kPlayoutNumericFields) {
        for (const double bad : { nan, inf }) {
            asio::io_context io;
            auto cfg = make_valid_config();
            cfg.*(field.member) = bad;
            SCOPED_TRACE(testing::Message() << field.name << " = " << bad);
            aqua::runtime::ClientRuntime runtime(io, cfg);
            EXPECT_FALSE(runtime.start());
            EXPECT_EQ(runtime.state(), aqua::runtime::RuntimeState::Stopped);
        }
    }
}

} // namespace
