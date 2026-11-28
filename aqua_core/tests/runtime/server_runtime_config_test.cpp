#include "aqua/audio/devices/audio_device_manager.h"
#include "aqua/audio/duration.h"
#include "aqua/runtime/server_runtime.h"

#include <asio.hpp>
#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>

namespace {

// 一份"能走到 bind 之前"的合法配置：每个用例只改坏它自己那一项，失败因此可归因。
aqua::runtime::ServerRuntimeConfig make_valid_config()
{
    aqua::runtime::ServerRuntimeConfig cfg;
    cfg.format = aqua::audio::AudioFormat { aqua::audio::AudioEncoding::PCM_F32LE, 2, 48000 };
    cfg.packet_frames = 144;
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

    // 只有两个地址，控制面与数据面共用；两个端口各管一条面。
    EXPECT_EQ(cfg.ipv4, aqua::config::DEFAULT_UDP_IPV4);
    EXPECT_EQ(cfg.ipv6, aqua::config::DEFAULT_UDP_IPV6);
    EXPECT_EQ(cfg.tcp_port, aqua::config::DEFAULT_TCP_PORT);
    EXPECT_EQ(cfg.udp_port, aqua::config::DEFAULT_UDP_PORT);
    EXPECT_EQ(cfg.capture.source, aqua::audio::AudioCaptureSource::OUTPUT_LOOPBACK);
    EXPECT_FALSE(cfg.capture.route.endpoint_request().has_value());
    EXPECT_FALSE(cfg.format.has_value());
    EXPECT_EQ(cfg.packet_frames, 0u);
    EXPECT_EQ(cfg.default_codec, aqua::audio::MediaCodecKind::Pcm);
    EXPECT_DOUBLE_EQ(cfg.default_pcm_packet_duration_ms, 2.0);
    EXPECT_DOUBLE_EQ(cfg.default_opus_packet_duration_ms, 5.0);
    EXPECT_EQ(cfg.default_opus_bitrate_kbps, 160u);
    EXPECT_TRUE(cfg.allow_pcm_connection);
    EXPECT_TRUE(cfg.allow_opus_connection);
}

TEST(ServerRuntimeConfigTest, CapabilitiesCarryAllowFlagsAndPerCodecDefaults)
{
    auto cfg = make_valid_config();
    cfg.default_pcm_packet_duration_ms = 2.5;
    cfg.default_opus_packet_duration_ms = 10.0;
    cfg.allow_pcm_connection = true;
    cfg.allow_opus_connection = false;

    const auto caps = aqua::runtime::make_server_capabilities(cfg);
    EXPECT_TRUE(caps.allow_pcm);
    EXPECT_FALSE(caps.allow_opus);
    EXPECT_TRUE(caps.per_stream_packet_duration);
    EXPECT_EQ(caps.default_pcm_packet_us, 2500u);
    EXPECT_EQ(caps.default_opus_packet_us, 10000u);
    EXPECT_EQ(caps.default_packet_us(aqua::audio::MediaCodecKind::Pcm), 2500u);
    EXPECT_EQ(caps.default_packet_us(aqua::audio::MediaCodecKind::Opus), 10000u);
    EXPECT_EQ(caps.max_frame_bytes, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES);
    EXPECT_EQ(caps.max_datagram_bytes, aqua::config::UDP_AUDIO_PAYLOAD_BYTES);
}

TEST(ServerRuntimeConfigTest, CapabilitiesUseTheSharedMillisecondConversion)
{
    // 客户端 --request-packet-ms 与服务端 per-codec 默认时长共用
    // audio::duration_us_from_ms（ms*1000+0.5 只有一份）。同一毫秒值在能力表里
    // 必须与共享换算逐位一致，不能各抄一份取整公式。
    const std::pair<double, std::uint32_t> cases[] {
        { 0.5, 500 },
        { 2.0, 2000 },
        { 2.5, 2500 },
        { 5.0, 5000 },
        { 10.0, 10000 },
        { 100.0, 100000 },
    };
    for (const auto& [ms, expected_us] : cases) {
        SCOPED_TRACE(ms);
        auto cfg = make_valid_config();
        cfg.default_pcm_packet_duration_ms = ms;
        const auto caps = aqua::runtime::make_server_capabilities(cfg);
        EXPECT_EQ(caps.default_pcm_packet_us, expected_us);

        const auto shared = aqua::audio::duration_us_from_ms(
            ms, aqua::config::UDP_AUDIO_MAX_PACKET_MS);
        ASSERT_TRUE(shared.has_value());
        EXPECT_EQ(caps.default_pcm_packet_us, *shared);
    }
}

TEST(ServerRuntimeConfigTest, SessionDurationAndFormatComeFromTheDefaultCodec)
{
    // PCM 会话：会话 F 由 default_pcm 派生；显式 F 存在时默认时长不再参与。
    {
        auto cfg = make_valid_config();
        cfg.packet_frames = 0;
        cfg.default_pcm_packet_duration_ms = 2.5;
        asio::io_context io;
        auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
        EXPECT_EQ(runtime->packet_frames(), 120u) << "2.5 ms @48 kHz";
    }
    {
        auto cfg = make_valid_config();
        cfg.packet_frames = 96;
        cfg.default_pcm_packet_duration_ms = 10.0;
        asio::io_context io;
        auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
        EXPECT_EQ(runtime->packet_frames(), 96u) << "显式 F 赢过默认时长";
    }
    // Opus 会话：F 由 default_opus 派生，且会话格式固定 48 kHz（采集 44.1k 时 SRC）。
    {
        auto cfg = make_valid_config();
        cfg.format = aqua::audio::AudioFormat {
            aqua::audio::AudioEncoding::PCM_F32LE, 2, 44100
        };
        cfg.packet_frames = 0;
        cfg.default_codec = aqua::audio::MediaCodecKind::Opus;
        cfg.default_opus_packet_duration_ms = 10.0;
        asio::io_context io;
        auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
        EXPECT_EQ(runtime->audio_format().sample_rate, 48000u);
        EXPECT_EQ(runtime->packet_frames(), 480u) << "10 ms @48 kHz";
    }
}

TEST(ServerRuntimeConfigTest, RejectsDuplicateCaptureFormatEntry)
{
    auto cfg = make_valid_config();
    cfg.capture.format = aqua::audio::AudioFormat {
        aqua::audio::AudioEncoding::PCM_F32LE, 2, 48000
    };
    expect_start_rejected(cfg);

    cfg = make_valid_config();
    cfg.format.reset();
    cfg.capture.format = aqua::audio::AudioFormat {
        aqua::audio::AudioEncoding::PCM_F32LE, 2, 48000
    };
    expect_start_rejected(cfg); // ServerRuntimeConfig 的唯一格式入口是顶层 format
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

TEST(ServerRuntimeConfigTest, RejectsNonProductOpusFrameCount)
{
    // Opus 已实现，但产品档位只认 120/240/480/960 帧；144 不在白名单。
    auto cfg = make_valid_config();
    cfg.default_codec = aqua::audio::MediaCodecKind::Opus;
    expect_start_rejected(cfg);
}

TEST(ServerRuntimeConfigTest, RejectsUnexpressiblePerCodecDefaultStreams)
{
    // 即使显式 F 让会话本身可用，只要某个被允许 codec 的"默认流"（客户端只表态
    // codec、不表态时长）在会话几何下表达不出来，就不能把它广告出去。
    // PCM 40ms @48k stereo f32 = 15360B > 8192B 帧上限。
    {
        auto cfg = make_valid_config(); // packet_frames=144：会话本身合法
        cfg.default_pcm_packet_duration_ms = 40.0;
        const auto plan = aqua::runtime::validate_default_stream_capabilities(cfg, *cfg.format);
        EXPECT_NE(plan.reject, aqua::net::StreamReject::None);
        EXPECT_EQ(plan.reject, aqua::net::StreamReject::FrameTooLarge) << plan.detail;
        expect_start_rejected(cfg);
    }
    // PCM 0.4ms @48k = 19 帧 = 0.396ms，低于 UDP_AUDIO_MIN_PACKET_MS 0.5ms；
    // validate_stream_key 本身不判包时长下限，必须在默认流校验里补上。
    {
        auto cfg = make_valid_config();
        cfg.default_pcm_packet_duration_ms = 0.4;
        const auto plan = aqua::runtime::validate_default_stream_capabilities(cfg, *cfg.format);
        EXPECT_EQ(plan.reject, aqua::net::StreamReject::PacketDurationUnsupported) << plan.detail;
        expect_start_rejected(cfg);
    }
}

TEST(ServerRuntimeConfigTest, DisablesASecondaryCodecWhoseDefaultStreamIsNotExpressible)
{
    // 44.1 kHz PCM 会话 + 默认允许的 Opus：Opus 固定 48 kHz，默认流表达不出来。
    // 不能拒绝整个服务，也不能静默把 allow_opus=true 广告出去；关闭 Opus、保留 PCM。
    auto cfg = make_valid_config();
    cfg.format = aqua::audio::AudioFormat { aqua::audio::AudioEncoding::PCM_F32LE, 2, 44100 };
    cfg.default_pcm_packet_duration_ms = 2.0;
    cfg.allow_pcm_connection = true;
    cfg.allow_opus_connection = true;

    const auto plan = aqua::runtime::validate_default_stream_capabilities(cfg, *cfg.format);
    EXPECT_EQ(plan.reject, aqua::net::StreamReject::None) << plan.detail;
    EXPECT_TRUE(plan.caps.allow_pcm);
    EXPECT_FALSE(plan.caps.allow_opus) << "Opus 在 44.1 kHz 会话上不可表达，不能广告 true";
    ASSERT_EQ(plan.disabled_codecs.size(), 1u);
    EXPECT_EQ(plan.disabled_codecs.front(), aqua::audio::MediaCodecKind::Opus);
    EXPECT_FALSE(plan.disabled_detail.empty());
    EXPECT_NE(plan.disabled_detail.find("opus"), std::string::npos) << plan.disabled_detail;

    // 48 kHz 会话上同一条 Opus 默认流是合法的：能力必须保持 true。
    auto ok = make_valid_config();
    const auto kept = aqua::runtime::validate_default_stream_capabilities(ok, *ok.format);
    EXPECT_EQ(kept.reject, aqua::net::StreamReject::None);
    EXPECT_TRUE(kept.caps.allow_pcm);
    EXPECT_TRUE(kept.caps.allow_opus);
    EXPECT_TRUE(kept.disabled_codecs.empty());
}

TEST(ServerRuntimeConfigTest, FortyFourOneSessionWithOpusDefaultsReachesBindInsteadOfConfigRejection)
{
    if (!has_capture_endpoint_for_valid_config()) {
        GTEST_SKIP() << "no default output device: start() aborts before bind";
    }
    // 44.1kHz PCM 会话 + allow_opus=true 是**默认服务形态**，不能因为 Opus
    // 默认流不可表达而拒绝启动。用"pin 一个必然失败的 v4 + 通配 v6"证明 start()
    // 已经越过默认流校验走到 bind（而不是在配置期被拒）。
    auto cfg = make_valid_config();
    cfg.format = aqua::audio::AudioFormat { aqua::audio::AudioEncoding::PCM_F32LE, 2, 44100 };
    cfg.packet_frames = 144;
    cfg.allow_pcm_connection = true;
    cfg.allow_opus_connection = true;
    cfg.udp_port = find_free_udp_port();
    cfg.tcp_port = cfg.udp_port;
    cfg.ipv4 = "192.0.2.1"; // TEST-NET-1：本机不可能持有 ⇒ 绑定必然失败
    cfg.ipv6 = "::";

    asio::io_context io;
    auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
    EXPECT_FALSE(runtime->start());
    EXPECT_TRUE(runtime->udp_served_families().v6)
        << "start() 在默认流校验阶段就被拒了；44.1kHz+Opus 默认配置必须能继续启动";
    EXPECT_FALSE(runtime->udp_served_families().v4);
}

TEST(ServerRuntimeConfigTest, DisablesASecondaryCodecWhenTheSessionInputCannotFeedIt)
{
    // 48 kHz s24 PCM 会话：Opus 编码器只吃 s16/f32。默认流校验必须关闭 Opus，
    // 而不是广告一条会在建编码器时失败的流。
    auto cfg = make_valid_config();
    cfg.format = aqua::audio::AudioFormat { aqua::audio::AudioEncoding::PCM_S24LE, 2, 48000 };
    cfg.allow_opus_connection = true;
    const auto plan = aqua::runtime::validate_default_stream_capabilities(cfg, *cfg.format);
    EXPECT_EQ(plan.reject, aqua::net::StreamReject::None) << plan.detail;
    EXPECT_TRUE(plan.caps.allow_pcm);
    EXPECT_FALSE(plan.caps.allow_opus);
}

TEST(ServerRuntimeConfigTest, RejectsInvalidDefaultPacketDurations)
{
    // 非有限/0/负值必须在启动期（碰后端之前）拒绝；caps 会把这些值传给逐流协商，
    // 留到第一次握手才失败会让服务端看起来"启动成功但没人能连"。
    for (const double bad : { 0.0, -1.0, std::numeric_limits<double>::quiet_NaN(),
             std::numeric_limits<double>::infinity(), 101.0 }) {
        auto cfg = make_valid_config();
        cfg.default_pcm_packet_duration_ms = bad;
        expect_start_rejected(cfg);

        cfg = make_valid_config();
        cfg.default_opus_packet_duration_ms = bad;
        expect_start_rejected(cfg);
    }

    // 区间合法但不在 Opus 产品菜单：同样拒绝。
    for (const double bad : { 3.0, 40.0, 60.0 }) {
        auto cfg = make_valid_config();
        cfg.default_opus_packet_duration_ms = bad;
        expect_start_rejected(cfg);
    }
}

TEST(ServerRuntimeConfigTest, RejectsCodecConnectionCombinationsThatLeaveNoStream)
{
    // 两种 codec 都禁：没有可服务的流。
    auto cfg = make_valid_config();
    cfg.allow_pcm_connection = false;
    cfg.allow_opus_connection = false;
    expect_start_rejected(cfg);

    // 会话自己的 codec 被禁：即使另一种还开着，服务端也开不出自己的流。
    cfg = make_valid_config();
    cfg.allow_pcm_connection = false;
    cfg.allow_opus_connection = true;
    expect_start_rejected(cfg);

    cfg = make_valid_config();
    cfg.default_codec = aqua::audio::MediaCodecKind::Opus;
    cfg.allow_pcm_connection = true;
    cfg.allow_opus_connection = false;
    expect_start_rejected(cfg);
}

TEST(ServerRuntimeConfigTest, RejectsInvalidGeometry)
{
    auto cfg = make_valid_config();
    cfg.packet_frames = 1; // < MIN_FRAMES_PER_SLOT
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
