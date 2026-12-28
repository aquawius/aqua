#include "aqua/audio/devices/audio_device_manager.h"
#include "aqua/audio/audio_block.h"
#include "aqua/audio/capture/audio_capture.h"
#include "aqua/audio/capture/capture_manager.h"
#include "aqua/audio/duration.h"
#include "aqua/runtime/server_runtime.h"
#include "aqua/net/control/control_protocol.h"
#include "support/io_thread.h"
#include "support/allocation_guard.h"
#include "support/runtime_test_access.h"

#include <asio.hpp>
#include <gtest/gtest.h>
#include <spdlog/spdlog.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using aqua::runtime::ServerRuntimeTestAccess;

using namespace std::chrono_literals;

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

// Device-free capture backend for ServerRuntime lifecycle/error-order tests.
// The event thread is owned by the backend: stop() joins it, matching WASAPI's
// callback lifecycle and exposing a premature restart as a blocked tick.
class MockCapture final : public aqua::audio::AudioCapture {
public:
    explicit MockCapture(bool report_pending_error = true)
        : report_pending_error_(report_pending_error)
    {
    }

    ~MockCapture() override { stop(); }

    std::expected<void, aqua::audio::AudioError> start(
        const aqua::audio::AudioCaptureConfig& config,
        aqua::audio::AudioCaptureCallback block,
        aqua::audio::AudioCaptureEventCallback event,
        aqua::audio::AudioCaptureStateCallback state) noexcept override
    {
        if (running_.load(std::memory_order_acquire) || !block) {
            return std::unexpected(aqua::audio::AudioError::InvalidArgument);
        }
        if (fail_next_start_) {
            fail_next_start_ = false;
            return std::unexpected(aqua::audio::AudioError::BackendFailed);
        }
        config_ = config;
        block_ = std::move(block);
        event_ = std::move(event);
        state_ = std::move(state);
        info_.format = config.format.value_or(aqua::audio::AudioFormat {
            aqua::audio::AudioEncoding::PCM_S16LE, 1, 48000 });
        info_.frames_per_buffer = config.frames_per_buffer;
        generation_.store(generation_counter_.fetch_add(1, std::memory_order_acq_rel) + 1,
            std::memory_order_release);
        running_.store(true, std::memory_order_release);
        start_calls_.fetch_add(1, std::memory_order_relaxed);
        return { };
    }

    [[nodiscard]] aqua::audio::AudioCaptureInfo info() const noexcept override { return info_; }
    [[nodiscard]] bool is_running() const noexcept override
    {
        return running_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool has_pending_error() const noexcept override
    {
        return report_pending_error_ && error_dispatch_pending_.load(std::memory_order_acquire);
    }
    [[nodiscard]] aqua::audio::StreamGeneration generation() const noexcept override
    {
        return generation_.load(std::memory_order_acquire);
    }
    [[nodiscard]] aqua::audio::AudioCaptureStats stats() const noexcept override
    {
        aqua::audio::AudioCaptureStats stats;
        stats.stream_generation = generation_.load(std::memory_order_relaxed);
        return stats;
    }

    void stop() noexcept override
    {
        if (event_thread_.joinable() && event_thread_.get_id() != std::this_thread::get_id()) {
            event_thread_.join();
        }
        const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
        generation_.store(aqua::audio::kNoStreamGeneration, std::memory_order_release);
        if (was_running) {
            stop_calls_.fetch_add(1, std::memory_order_relaxed);
        }
        block_ = nullptr;
        event_ = nullptr;
        state_ = nullptr;
    }

    void defer_stream_death(aqua::audio::AudioError error, std::promise<void>& entered,
        std::shared_future<void> release) noexcept
    {
        const auto generation = generation_.load(std::memory_order_acquire);
        error_dispatch_pending_.store(true, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        event_thread_ = std::jthread([this, error, generation, &entered,
                                         release = std::move(release)] {
            entered.set_value();
            release.wait();
            if (event_) {
                event_(aqua::audio::AudioStreamEvent { error, generation });
            }
            error_dispatch_pending_.store(false, std::memory_order_release);
        });
    }

    void fail_next_start() noexcept { fail_next_start_ = true; }

    void emit_block(std::span<const std::byte> data, std::uint64_t qpc_ns = 0) noexcept
    {
        if (!block_) return;
        aqua::audio::AudioBlock block;
        block.data = data;
        block.qpc_ns = qpc_ns;
        block_(block);
    }

    void fire_event(aqua::audio::AudioError error) noexcept
    {
        if (event_) {
            event_(aqua::audio::AudioStreamEvent {
                error, generation_.load(std::memory_order_acquire) });
        }
    }

    [[nodiscard]] std::uint64_t start_calls() const noexcept
    {
        return start_calls_.load(std::memory_order_relaxed);
    }

private:
    aqua::audio::AudioCaptureConfig config_;
    aqua::audio::AudioCaptureInfo info_;
    aqua::audio::AudioCaptureCallback block_;
    aqua::audio::AudioCaptureEventCallback event_;
    aqua::audio::AudioCaptureStateCallback state_;
    std::jthread event_thread_;
    std::atomic<bool> running_ { false };
    std::atomic<bool> error_dispatch_pending_ { false };
    const bool report_pending_error_;
    bool fail_next_start_ = false;
    std::atomic<aqua::audio::StreamGeneration> generation_counter_ {
        aqua::audio::kNoStreamGeneration
    };
    std::atomic<aqua::audio::StreamGeneration> generation_ {
        aqua::audio::kNoStreamGeneration
    };
    std::atomic<std::uint64_t> start_calls_ { 0 };
    std::atomic<std::uint64_t> stop_calls_ { 0 };
};

std::uint16_t find_free_tcp_port()
{
    asio::io_context io;
    asio::ip::tcp::acceptor probe(io);
    std::error_code ec;
    probe.open(asio::ip::tcp::v4(), ec);
    if (!ec) {
        probe.bind(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0), ec);
    }
    return ec ? 0 : probe.local_endpoint(ec).port();
}

template <typename Pred>
bool wait_for(Pred pred, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000))
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(1ms);
    }
    return pred();
}

aqua::runtime::ServerRuntimeConfig make_injected_runtime_config()
{
    auto cfg = make_valid_config();
    cfg.format = aqua::audio::AudioFormat { aqua::audio::AudioEncoding::PCM_S16LE, 1, 48000 };
    cfg.packet_frames = 480;
    cfg.default_pcm_packet_duration_ms = 10.0;
    cfg.allow_opus_connection = false;
    cfg.ipv4 = "127.0.0.1";
    cfg.ipv6.clear();
    cfg.udp_port = find_free_udp_port();
    cfg.tcp_port = find_free_tcp_port();
    return cfg;
}

std::unique_ptr<aqua::audio::CaptureManager> make_mock_capture_manager(MockCapture*& mock,
    bool report_pending_error = true)
{
    auto capture = std::make_unique<MockCapture>(report_pending_error);
    mock = capture.get();
    return std::make_unique<aqua::audio::CaptureManager>(std::move(capture), nullptr);
}

std::expected<aqua::net::ConnectAck, std::string> connect_control(
    asio::ip::tcp::socket& client, std::uint16_t port)
{
    const asio::ip::tcp::endpoint endpoint(asio::ip::address_v4::loopback(), port);
    std::error_code ec;
    client.connect(endpoint, ec);
    if (ec) {
        return std::unexpected(ec.message());
    }
    aqua::net::ConnectRequest request;
    request.client_name = "server-runtime-test";
    const auto wire = aqua::net::encode_message(request);
    if (wire.empty()) {
        return std::unexpected("empty Connect frame");
    }
    asio::write(client, asio::buffer(wire), ec);
    if (ec) {
        return std::unexpected(ec.message());
    }
    std::array<std::byte, aqua::net::kFrameHeaderBytes> header { };
    asio::read(client, asio::buffer(header), ec);
    if (ec) {
        return std::unexpected(ec.message());
    }
    const auto parsed = aqua::net::parse_header(std::span<const std::byte,
        aqua::net::kFrameHeaderBytes>(header));
    if (!parsed) {
        return std::unexpected("invalid ConnectAck header");
    }
    std::vector<std::byte> body(parsed->body_len);
    if (!body.empty()) {
        asio::read(client, asio::buffer(body), ec);
        if (ec) {
            return std::unexpected(ec.message());
        }
    }
    std::vector<std::byte> reply(header.begin(), header.end());
    reply.insert(reply.end(), body.begin(), body.end());
    const auto decoded = aqua::net::split_frame(reply);
    if (!decoded || decoded->type != aqua::net::MessageType::ConnectAck) {
        return std::unexpected("invalid ConnectAck frame");
    }
    aqua::net::ConnectAck ack;
    if (!aqua::net::decode_message(decoded->body, ack)) {
        return std::unexpected("invalid ConnectAck body");
    }
    return ack;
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

// start_error_ 会被 GUI 与 C API 直接显示给用户，必须指向真正被拒的那个旋钮。
// 这两处曾经都报 udp_port_not_positive（复制粘贴残留），用户会去改端口。
TEST(ServerRuntimeConfigTest, BindRejectionNamesTheOptionThatWasRejected)
{
    const auto reject_reason = [](const aqua::runtime::ServerRuntimeConfig& cfg) {
        asio::io_context io;
        auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
        EXPECT_FALSE(runtime->start());
        return runtime->last_start_error();
    };

    auto cfg = make_valid_config();
    cfg.ipv4 = "not-an-ip";
    auto why = reject_reason(cfg);
    EXPECT_NE(why.find("--bind-ipv4"), std::string::npos) << why;
    EXPECT_NE(why.find("invalid_ip_literal"), std::string::npos) << why;
    EXPECT_EQ(why.find("udp_port_not_positive"), std::string::npos) << why;

    cfg = make_valid_config();
    cfg.ipv4.clear();
    cfg.ipv6 = "not-an-ip";
    why = reject_reason(cfg);
    EXPECT_NE(why.find("--bind-ipv6"), std::string::npos) << why;
    EXPECT_NE(why.find("invalid_ip_literal"), std::string::npos) << why;
    EXPECT_EQ(why.find("udp_port_not_positive"), std::string::npos) << why;

    // 槽与族不符：v4 槽里塞 v6。
    cfg = make_valid_config();
    cfg.ipv4 = "::1";
    why = reject_reason(cfg);
    EXPECT_NE(why.find("--bind-ipv4"), std::string::npos) << why;
    EXPECT_NE(why.find("family_mismatch"), std::string::npos) << why;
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

TEST(ServerRuntimeConfigTest, OpusSessionNormalizesNonCodecCaptureEncoding)
{
    asio::io_context io;
    aqua::test::IoThread io_thread(io);
    auto cfg = make_valid_config();
    cfg.format = aqua::audio::AudioFormat { aqua::audio::AudioEncoding::PCM_S32LE, 2, 48000 };
    cfg.packet_frames = 0;
    cfg.default_codec = aqua::audio::MediaCodecKind::Opus;
    cfg.default_opus_packet_duration_ms = 5.0;
    cfg.allow_pcm_connection = true;
    cfg.allow_opus_connection = true;
    cfg.ipv4 = "127.0.0.1";
    cfg.ipv6.clear();
    cfg.udp_port = find_free_udp_port();
    cfg.tcp_port = find_free_tcp_port();
    ASSERT_NE(cfg.udp_port, 0u);
    ASSERT_NE(cfg.tcp_port, 0u);

    auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
    MockCapture* mock = nullptr;
    ServerRuntimeTestAccess::set_capture(*runtime, make_mock_capture_manager(mock));
    ASSERT_NE(mock, nullptr);
    ASSERT_TRUE(runtime->start()) << runtime->last_start_error();

    const auto snapshot = runtime->take_diagnostics_snapshot();
    EXPECT_EQ(snapshot.capture_format.encoding, aqua::audio::AudioEncoding::PCM_S32LE);
    EXPECT_EQ(snapshot.audio_format.encoding, aqua::audio::AudioEncoding::PCM_F32LE);
    EXPECT_EQ(snapshot.audio_format.sample_rate, 48000u);
    EXPECT_TRUE(snapshot.allow_pcm_connection);
    EXPECT_TRUE(snapshot.allow_opus_connection);
    EXPECT_TRUE(snapshot.disabled_codec_detail.empty());

    std::vector<std::byte> block(240 * 2 * sizeof(std::int32_t), std::byte { });
    mock->emit_block(block);
    const auto after = runtime->take_diagnostics_snapshot();
    EXPECT_EQ(after.packetizer.input_blocks, 1u);
    EXPECT_EQ(after.packetizer.frames_emitted, 240u);

    runtime->stop();
    EXPECT_EQ(runtime->state(), aqua::runtime::RuntimeState::Stopped);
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

void exercise_delayed_capture_error(bool report_pending_error)
{    asio::io_context io;
    aqua::test::IoThread io_thread(io);
    auto cfg = make_injected_runtime_config();
    ASSERT_NE(cfg.tcp_port, 0u);
    ASSERT_NE(cfg.udp_port, 0u);
    auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
    MockCapture* mock = nullptr;
    ServerRuntimeTestAccess::set_capture(*runtime, make_mock_capture_manager(mock, report_pending_error));
    ASSERT_NE(mock, nullptr);
    ASSERT_TRUE(runtime->start());
    ASSERT_EQ(mock->start_calls(), 1u);

    std::promise<void> entered;
    auto entered_future = entered.get_future();
    std::promise<void> release;
    auto released = release.get_future().share();
    mock->defer_stream_death(aqua::audio::AudioError::BackendFailed, entered, released);
    const bool event_entered = entered_future.wait_for(3s) == std::future_status::ready;
    if (!event_entered) {
        release.set_value();
    }
    ASSERT_TRUE(event_entered);

    // First dead-stream observation is only a handshake: wait one supervision
    // tick for the already-started backend error delivery to win the race.
    auto service = std::async(std::launch::async, [&] {
        return runtime->service_capture_switching();
    });
    const auto service_status = service.wait_for(std::chrono::seconds(1));
    if (report_pending_error) {
        auto second = std::async(std::launch::async, [&] {
            return runtime->service_capture_switching();
        });
        const auto second_status = second.wait_for(std::chrono::seconds(1));
        release.set_value();
        EXPECT_NE(second_status, std::future_status::timeout)
            << "pending-error fence must survive more than one supervision tick";
        EXPECT_EQ(second.get(), aqua::runtime::ServerRuntime::CaptureServiceAction::None);
    } else {
        release.set_value();
    }
    const auto action = service.get();

    EXPECT_NE(service_status, std::future_status::timeout)
        << "silent-death restart ran ahead of the capture error callback";
    EXPECT_EQ(action, aqua::runtime::ServerRuntime::CaptureServiceAction::None);
    EXPECT_EQ(mock->start_calls(), 1u);
    ASSERT_TRUE(wait_for([&] {
        return runtime->state() == aqua::runtime::RuntimeState::Degraded
            && runtime->last_audio_error() == aqua::audio::AudioError::BackendFailed;
    })) << "the original current-generation capture error was swallowed";
    EXPECT_EQ(runtime->state(), aqua::runtime::RuntimeState::Degraded);
    EXPECT_EQ(runtime->service_capture_switching(),
        aqua::runtime::ServerRuntime::CaptureServiceAction::None);
    EXPECT_EQ(mock->start_calls(), 1u);

    runtime->stop();
    EXPECT_EQ(runtime->state(), aqua::runtime::RuntimeState::Stopped);
}

void exercise_direct_capture_restart(bool fail_restart)
{
    asio::io_context io;
    aqua::test::IoThread io_thread(io);
    auto cfg = make_injected_runtime_config();
    ASSERT_NE(cfg.tcp_port, 0u);
    ASSERT_NE(cfg.udp_port, 0u);
    auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
    MockCapture* mock = nullptr;
    ServerRuntimeTestAccess::set_capture(*runtime, make_mock_capture_manager(mock));
    ASSERT_NE(mock, nullptr);
    ASSERT_TRUE(runtime->start());
    ASSERT_EQ(mock->start_calls(), 1u);

    if (fail_restart) {
        mock->fail_next_start();
    }
    mock->fire_event(aqua::audio::AudioError::DeviceDisconnected);
    const auto action = runtime->service_capture_switching();
    const auto snapshot = runtime->take_diagnostics_snapshot();

    if (fail_restart) {
        EXPECT_EQ(action, aqua::runtime::ServerRuntime::CaptureServiceAction::Fatal);
        EXPECT_EQ(snapshot.capture_switch.state, aqua::audio::CaptureSwitchState::Fatal);
        EXPECT_EQ(snapshot.capture_switch.last_outcome, aqua::audio::SwitchOutcome::Fatal);
        EXPECT_EQ(snapshot.capture_switch.last_switch_error, aqua::audio::AudioError::BackendFailed);
    } else {
        EXPECT_EQ(action, aqua::runtime::ServerRuntime::CaptureServiceAction::Restarted);
        EXPECT_EQ(mock->start_calls(), 2u);
        EXPECT_EQ(runtime->state(), aqua::runtime::RuntimeState::Running);
        EXPECT_EQ(runtime->last_audio_error(), aqua::audio::AudioError::None);
        EXPECT_EQ(snapshot.capture_switch.state, aqua::audio::CaptureSwitchState::Running);
        EXPECT_EQ(snapshot.capture_switch.last_outcome, aqua::audio::SwitchOutcome::Switched);
    }

    runtime->stop();
    EXPECT_EQ(runtime->state(), aqua::runtime::RuntimeState::Stopped);
}

TEST(ServerRuntimeCaptureSwitchingTest, DeviceErrorRestartReturnsRestartedAndPublishesSnapshot)
{
    exercise_direct_capture_restart(false);
}

TEST(ServerRuntimeCaptureSwitchingTest, ExhaustedRestartReturnsFatalAndPublishesSnapshot)
{
    exercise_direct_capture_restart(true);
}

TEST(ServerRuntimeErrorHandshakeTest, DelayedCaptureErrorWinsOverSilentDeathTick)
{
    exercise_delayed_capture_error(false);
}

TEST(ServerRuntimeErrorHandshakeTest, PendingCaptureErrorFencesSilentDeath)
{
    exercise_delayed_capture_error(true);
}

TEST(ServerRuntimeLifecycleTest, StopClosesHandshakenControlConnection)
{
    asio::io_context io;
    aqua::test::IoThread io_thread(io);
    auto cfg = make_injected_runtime_config();
    ASSERT_NE(cfg.tcp_port, 0u);
    ASSERT_NE(cfg.udp_port, 0u);
    auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
    MockCapture* mock = nullptr;
    ServerRuntimeTestAccess::set_capture(*runtime, make_mock_capture_manager(mock));
    ASSERT_NE(mock, nullptr);
    ASSERT_TRUE(runtime->start());

    asio::io_context client_io;
    asio::ip::tcp::socket client(client_io);
    const auto ack = connect_control(client, cfg.tcp_port);
    ASSERT_TRUE(ack.has_value()) << ack.error();
    EXPECT_EQ(ack->status, aqua::net::StatusCode::Ok);
    ASSERT_NE(ack->session_id, 0u);
    EXPECT_EQ(runtime->session_count(), 1u);

    runtime->stop();
    EXPECT_EQ(runtime->state(), aqua::runtime::RuntimeState::Stopped);
    EXPECT_EQ(runtime->session_count(), 0u);

    // The established server-side socket/FD must be destroyed by stop(), not
    // retained until ServerRuntime destruction. A bounded async read distinguishes
    // FIN/EOF from the old behaviour (no response and a full IO timeout).
    std::array<std::byte, 1> byte { };
    std::error_code read_ec;
    std::size_t read_count = 0;
    asio::steady_timer deadline(client_io);
    deadline.expires_after(500ms);
    client.async_read_some(asio::buffer(byte),
        [&](std::error_code error, std::size_t count) {
            read_ec = error;
            read_count = count;
            std::error_code ignored;
            deadline.cancel(ignored);
        });
    deadline.async_wait([&](std::error_code error) {
        if (!error) {
            std::error_code ignored;
            client.cancel(ignored);
        }
    });
    client_io.restart();
    client_io.run();
    EXPECT_TRUE(read_ec == asio::error::eof || read_ec == asio::error::connection_reset);
    EXPECT_EQ(read_count, 0u);

    runtime->stop(); // idempotent after control_ release
    EXPECT_EQ(runtime->state(), aqua::runtime::RuntimeState::Stopped);
}

TEST(ServerRuntimeLifecycleTest, ReaperTimerRemovesIdleSession)
{
    asio::io_context io;
    aqua::test::IoThread io_thread(io);
    auto cfg = make_injected_runtime_config();
    cfg.session_timeout = std::chrono::milliseconds { 50 };
    cfg.session_reap_interval = std::chrono::milliseconds { 20 };
    ASSERT_NE(cfg.tcp_port, 0u);
    ASSERT_NE(cfg.udp_port, 0u);
    auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
    MockCapture* mock = nullptr;
    ServerRuntimeTestAccess::set_capture(*runtime, make_mock_capture_manager(mock));
    ASSERT_TRUE(runtime->start());

    asio::io_context client_io;
    asio::ip::tcp::socket client(client_io);
    const auto ack = connect_control(client, cfg.tcp_port);
    ASSERT_TRUE(ack.has_value()) << ack.error();
    ASSERT_NE(ack->session_id, 0u);
    EXPECT_EQ(runtime->session_count(), 1u);

    // 不发 Keepalive：真实 reaper timer 必须按短超时删除会话，而不是只靠
    // SessionManager 的手工 remove 或 pre-bind hook。
    ASSERT_TRUE(wait_for([&] { return runtime->session_count() == 0; }, 3s));
    EXPECT_EQ(runtime->stream_snapshot(ack->stream_id), std::nullopt);
    EXPECT_EQ(runtime->state(), aqua::runtime::RuntimeState::Running);
    runtime->stop();
}

TEST(ServerRuntimeErrorChannelTest, AudioErrorEpochFollowsLatchAndClear)
{
    asio::io_context io;
    aqua::test::IoThread io_thread(io);
    auto cfg = make_injected_runtime_config();
    auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
    MockCapture* mock = nullptr;
    ServerRuntimeTestAccess::set_capture(*runtime, make_mock_capture_manager(mock));
    ASSERT_TRUE(runtime->start());

    // 与 ClientRuntime 同一口径：值变化才递增纪元，同值重复不递增；
    // 清零也是一次事件（轮询方能区分"从来没有错"与"刚恢复"）。
    const auto e0 = runtime->audio_error_epoch();
    EXPECT_EQ(runtime->last_audio_error(), aqua::audio::AudioError::None);

    // 设备丢失（不是后端内部错误）只置待处理标志并记错误，不迁 Degraded。
    mock->fire_event(aqua::audio::AudioError::DeviceDisconnected);
    EXPECT_EQ(runtime->last_audio_error(), aqua::audio::AudioError::DeviceDisconnected);
    const auto e1 = runtime->audio_error_epoch();
    EXPECT_GT(e1, e0);

    mock->fire_event(aqua::audio::AudioError::DeviceDisconnected);
    EXPECT_EQ(runtime->audio_error_epoch(), e1) << "同值重复不得推进纪元";

    // 设备丢失驱动 restart 事务，成功后错误清零（值语义：正在发生 -> 已恢复）。
    const auto verdict = runtime->poll_control();
    EXPECT_EQ(verdict, aqua::runtime::ServerRuntime::ControlPoll::Continue);
    EXPECT_EQ(runtime->last_audio_error(), aqua::audio::AudioError::None);
    EXPECT_GT(runtime->audio_error_epoch(), e1) << "清零也是一次事件";
    runtime->stop();
}

TEST(ServerRuntimeErrorChannelTest, StartErrorAndPollVerdictAreQueryable)
{
    asio::io_context io;
    aqua::test::IoThread io_thread(io);
    auto cfg = make_injected_runtime_config();
    cfg.tcp_port = 0;
    {
        auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
        EXPECT_FALSE(runtime->start());
        EXPECT_EQ(runtime->state(), aqua::runtime::RuntimeState::Stopped);
        const auto why = runtime->last_start_error();
        EXPECT_NE(why.find("tcp_port_not_positive"), std::string::npos)
            << "GUI/C API 需要能显示可行动的失败原因，实际=" << why;
    }

    // 非设备丢失的后端错误 -> Degraded -> StopDegraded（终态原因可查）。
    auto good = make_injected_runtime_config();
    auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, good);
    MockCapture* mock = nullptr;
    ServerRuntimeTestAccess::set_capture(*runtime, make_mock_capture_manager(mock));
    ASSERT_TRUE(runtime->start());
    EXPECT_EQ(runtime->poll_control(), aqua::runtime::ServerRuntime::ControlPoll::Continue);
    mock->fire_event(aqua::audio::AudioError::BackendFailed);
    EXPECT_EQ(runtime->poll_control(), aqua::runtime::ServerRuntime::ControlPoll::StopDegraded);
    EXPECT_EQ(runtime->last_terminal_reason(),
        aqua::runtime::ServerRuntime::TerminalReason::CaptureEventError);
    EXPECT_NE(std::string(runtime->last_terminal_error()).size(), 0u);
    runtime->stop();
}

// RT 零分配守卫：服务端采集回调路径不得在 RT 线程做堆分配。
// Debug presets 打开 RT 调试日志（设计上允许破坏 RT 契约），测量期间临时关闭
// 默认 logger，验证正常路径本身的零分配。
TEST(ServerRuntimeRtGuardTest, OnCaptureBlockDoesNotAllocate)
{
    asio::io_context io;
    aqua::test::IoThread io_thread(io);
    auto cfg = make_injected_runtime_config();
    auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
    MockCapture* mock = nullptr;
    ServerRuntimeTestAccess::set_capture(*runtime, make_mock_capture_manager(mock));
    ASSERT_TRUE(runtime->start());

    // S16 mono 48k / 480 帧（10ms）：与 make_injected_runtime_config 几何一致。
    std::vector<std::byte> pcm(480 * 2, std::byte { 0x11 });
    const aqua::audio::AudioBlock block {
        .data = std::span<const std::byte>(pcm),
        .qpc_ns = 0,
        .frames = 480,
    };

    auto* logger = spdlog::default_logger_raw();
    const auto previous_level = logger ? logger->level() : spdlog::level::info;
    if (logger) {
        logger->set_level(spdlog::level::off);
    }
    aqua::test::ScopedAllocationCounter counter;
    ServerRuntimeTestAccess::on_capture_block(*runtime, block);
    const auto allocations = counter.stop();
    if (logger) {
        logger->set_level(previous_level);
    }
    EXPECT_EQ(allocations, 0u) << "on_capture_block 在 RT 线程发生了堆分配";

    runtime->stop();
}
