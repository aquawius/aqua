#include "aqua/audio/devices/audio_device_manager.h"
#include "aqua/runtime/server_runtime.h"

#include <asio.hpp>
#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string>

namespace {

// 一份"能走到 bind 之前"的合法配置：每个用例只改坏它自己那一项，失败因此可归因。
aqua::runtime::ServerRuntimeConfig make_valid_config()
{
    aqua::runtime::ServerRuntimeConfig cfg;
    cfg.format = aqua::audio::AudioFormat { aqua::audio::AudioEncoding::PCM_F32LE, 2, 48000 };
    cfg.frame_count = 144;
    cfg.ipv4 = "127.0.0.1";
    cfg.ipv6.clear(); // 测试默认只开 v4，避免 IPv6 环境差异
    cfg.udp_port = 50052;
    cfg.tcp_port = 50052;
    return cfg;
}

// 所有配置期拒绝都必须发生在**碰后端之前**：不绑端口、不启采集。
void expect_start_rejected(const aqua::runtime::ServerRuntimeConfig& cfg)
{
    asio::io_context io;
    auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
    EXPECT_FALSE(runtime->start());
    EXPECT_EQ(runtime->state(), aqua::runtime::RuntimeState::Stopped);
}

std::uint16_t find_free_udp_port()
{
    asio::io_context io;
    asio::ip::udp::socket probe(io,
        asio::ip::udp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
    return probe.local_endpoint().port();
}

bool has_capture_endpoint_for_valid_config()
{
    auto manager = aqua::audio::create_device_manager();
    return manager
        && manager->resolve(aqua::audio::AudioDeviceDirection::OUTPUT, std::nullopt).has_value();
}

} // namespace

TEST(ServerRuntimeConfigTest, DefaultConfigurationMatchesZeroArgumentServerBaseline)
{
    const aqua::runtime::ServerRuntimeConfig cfg;

    // D8：只有两个地址，控制面与数据面共用；两个端口各管一条面。
    EXPECT_EQ(cfg.ipv4, aqua::config::DEFAULT_UDP_IPV4);
    EXPECT_EQ(cfg.ipv6, aqua::config::DEFAULT_UDP_IPV6);
    EXPECT_EQ(cfg.tcp_port, aqua::config::DEFAULT_TCP_PORT);
    EXPECT_EQ(cfg.udp_port, aqua::config::DEFAULT_UDP_PORT);
    EXPECT_EQ(cfg.capture.source, aqua::audio::AudioCaptureSource::OUTPUT_LOOPBACK);
    EXPECT_FALSE(cfg.capture.route.endpoint_request().has_value());
    EXPECT_FALSE(cfg.format.has_value());
    EXPECT_EQ(cfg.frame_count, 0u);
    EXPECT_EQ(cfg.audio_queue_capacity_slots, aqua::config::DEFAULT_AUDIO_QUEUE_CAPACITY_SLOTS);
}

TEST(ServerRuntimeConfigTest, RejectsInvalidListenAddresses)
{
    auto cfg = make_valid_config();
    cfg.ipv4 = "not-an-ip";
    expect_start_rejected(cfg);

    cfg = make_valid_config();
    cfg.ipv4.clear();
    cfg.ipv6 = "not-an-ip";
    expect_start_rejected(cfg);

    // v4-mapped 字面量：归一化后是 v4、文本形态却是 v6，两个槽都不该收。
    cfg = make_valid_config();
    cfg.ipv4 = "::ffff:127.0.0.1";
    expect_start_rejected(cfg);

    // 槽与族必须一致：v4 槽里塞 v6、v6 槽里塞 v4 都是配置错误。
    cfg = make_valid_config();
    cfg.ipv4 = "::1";
    expect_start_rejected(cfg);

    cfg = make_valid_config();
    cfg.ipv4.clear();
    cfg.ipv6 = "192.168.1.5";
    expect_start_rejected(cfg);
}

TEST(ServerRuntimeConfigTest, RejectsZoneLessLinkLocalIpv6)
{
    // link-local 必须带自己的 zone：缺了内核不知道走哪块网卡。
    auto cfg = make_valid_config();
    cfg.ipv4.clear();
    cfg.ipv6 = "fe80::1";
    expect_start_rejected(cfg);
}

TEST(ServerRuntimeConfigTest, RejectsWhenBothFamiliesDisabled)
{
    auto cfg = make_valid_config();
    cfg.ipv4.clear();
    cfg.ipv6.clear();
    expect_start_rejected(cfg);
}

TEST(ServerRuntimeConfigTest, RejectsZeroPorts)
{
    auto cfg = make_valid_config();
    cfg.tcp_port = 0;
    expect_start_rejected(cfg);

    cfg = make_valid_config();
    cfg.udp_port = 0;
    expect_start_rejected(cfg);
}

TEST(ServerRuntimeConfigTest, RejectsUnimplementedCodec)
{
    auto cfg = make_valid_config();
    cfg.codec = aqua::audio::MediaCodecKind::Opus;
    expect_start_rejected(cfg);
}

TEST(ServerRuntimeConfigTest, RejectsInvalidGeometry)
{
    auto cfg = make_valid_config();
    cfg.frame_count = 1; // < MIN_FRAMES_PER_SLOT
    expect_start_rejected(cfg);

    cfg = make_valid_config();
    cfg.audio_queue_capacity_slots = 0;
    expect_start_rejected(cfg);
}

TEST(ServerRuntimeConfigTest, RejectsStartWhenPinnedIpv4BindFails)
{
    if (!has_capture_endpoint_for_valid_config()) {
        GTEST_SKIP() << "no default output device: start() aborts before bind";
    }
    auto cfg = make_valid_config();
    cfg.udp_port = find_free_udp_port();
    cfg.ipv4 = "192.0.2.1"; // TEST-NET-1：本机不可能持有 ⇒ 绑定必然失败
    cfg.ipv6 = "::"; // 通配 v6 能绑上，用它证明流程真的走到了 bind

    asio::io_context io;
    auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
    EXPECT_FALSE(runtime->start());
    EXPECT_TRUE(runtime->udp_served_families().v6) << "start() 未走到 bind 阶段，本用例失去意义";
    EXPECT_FALSE(runtime->udp_served_families().v4);
}

TEST(ServerRuntimeConfigTest, RejectsStartWhenBothPinnedBindsFail)
{
    if (!has_capture_endpoint_for_valid_config()) {
        GTEST_SKIP() << "no default output device: start() aborts before bind";
    }
    auto cfg = make_valid_config();
    cfg.udp_port = find_free_udp_port();
    cfg.ipv4 = "192.0.2.1"; // TEST-NET-1
    cfg.ipv6 = "2001:db8::1"; // 文档地址：本机不可能持有

    asio::io_context io;
    auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
    EXPECT_FALSE(runtime->start());
    EXPECT_FALSE(runtime->udp_served_families().v4);
    EXPECT_FALSE(runtime->udp_served_families().v6);
}
