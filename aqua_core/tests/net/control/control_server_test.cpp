#include "aqua/net/control/control_server.h"

#include <gtest/gtest.h>

#include <asio.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "aqua/logger/logger.h"

namespace {

namespace net = aqua::net;
namespace audio = aqua::audio;

constexpr std::uint16_t kUdpPort = 50000;
constexpr std::uint32_t kFrameCount = 175;

bool is_valid_utf8(std::string_view text)
{
    std::size_t i = 0;
    while (i < text.size()) {
        const auto c = static_cast<unsigned char>(text[i]);
        std::size_t extra = 0;
        if (c <= 0x7F) {
            extra = 0;
        } else if ((c & 0xE0u) == 0xC0u) {
            extra = 1;
            if (c < 0xC2u)
                return false;
        } else if ((c & 0xF0u) == 0xE0u) {
            extra = 2;
            if (c == 0xE0u && i + 1 < text.size()
                && static_cast<unsigned char>(text[i + 1]) < 0xA0u)
                return false;
            if (c == 0xEDu && i + 1 < text.size()
                && static_cast<unsigned char>(text[i + 1]) >= 0xA0u)
                return false;
        } else if ((c & 0xF8u) == 0xF0u) {
            extra = 3;
            if (c > 0xF4u)
                return false;
        } else {
            return false;
        }
        if (i + extra >= text.size())
            return false;
        for (std::size_t j = 1; j <= extra; ++j) {
            if ((static_cast<unsigned char>(text[i + j]) & 0xC0u) != 0x80u)
                return false;
        }
        i += extra + 1;
    }
    return true;
}

// SO_RCVTIMEO：对端不回包时让测试失败而不是挂死。
void set_receive_timeout(asio::ip::tcp::socket& socket, std::uint32_t ms)
{
#ifdef _WIN32
    const DWORD value = ms;
    ::setsockopt(static_cast<SOCKET>(socket.native_handle()), SOL_SOCKET, SO_RCVTIMEO,
        reinterpret_cast<const char*>(&value), sizeof(value));
#else
    const timeval value { static_cast<time_t>(ms / 1000),
        static_cast<suseconds_t>((ms % 1000) * 1000) };
    ::setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVTIMEO, &value, sizeof(value));
#endif
}

// 手写的阻塞客户端：故意不复用 ControlClient，保证服务端测试不依赖被测的
// 另一端实现（协议层测试要能单独失败）。
class Probe {
public:
    Probe(std::uint16_t port, bool ipv6)
        : socket_(ioc_)
    {
        std::error_code ec;
        const auto address = ipv6 ? asio::ip::make_address("::1", ec)
                                  : asio::ip::make_address("127.0.0.1", ec);
        if (ec) {
            return;
        }
        socket_.connect(asio::ip::tcp::endpoint(address, port), ec);
        if (ec) {
            return;
        }
        connected_ = true;
        set_receive_timeout(socket_, 2000);
    }

    [[nodiscard]] bool connected() const noexcept { return connected_; }

    template <typename Message>
    bool send(const Message& msg)
    {
        if (!connected_) {
            return false;
        }
        const auto wire = net::encode_message(msg);
        if (wire.empty()) {
            return false;
        }
        std::error_code ec;
        asio::write(socket_, asio::buffer(wire.data(), wire.size()), ec);
        return !ec;
    }

    // 绕过 encode_message 直接写 wire 字节：用于构造 encode 不会产生的东西。
    bool send_raw(std::span<const std::byte> wire)
    {
        if (!connected_ || wire.empty()) {
            return false;
        }
        std::error_code ec;
        asio::write(socket_, asio::buffer(wire.data(), wire.size()), ec);
        return !ec;
    }

    // 读一整帧（8 字节头 + body）。任何 IO 失败返回空。
    [[nodiscard]] std::vector<std::byte> receive()
    {
        if (!connected_) {
            return { };
        }
        std::array<std::byte, net::kFrameHeaderBytes> header { };
        std::error_code ec;
        asio::read(socket_, asio::buffer(header.data(), header.size()), ec);
        if (ec) {
            return { };
        }
        const auto parsed = net::parse_header(
            std::span<const std::byte, net::kFrameHeaderBytes>(header.data(), header.size()));
        if (!parsed) {
            return { };
        }
        std::vector<std::byte> frame(net::kFrameHeaderBytes + parsed->body_len);
        std::copy(header.begin(), header.end(), frame.begin());
        if (parsed->body_len != 0) {
            asio::read(socket_,
                asio::buffer(frame.data() + net::kFrameHeaderBytes, parsed->body_len), ec);
            if (ec) {
                return { };
            }
        }
        return frame;
    }

    // 等待对端关闭连接：读到 EOF/reset 为 true，读超时为 false。
    // 用来断言"空闲看门狗真的关掉了连接"，而不是只断言"没有回包"。
    [[nodiscard]] bool wait_for_peer_close(std::uint32_t max_wait_ms)
    {
        if (!connected_) {
            return true;
        }
        std::error_code ec;
        set_receive_timeout(socket_, max_wait_ms);
        std::array<std::byte, 1> byte { };
        asio::read(socket_, asio::buffer(byte), ec);
        set_receive_timeout(socket_, 2000);
        return ec == asio::error::eof || ec == asio::error::connection_reset
            || ec == asio::error::connection_aborted;
    }

private:
    asio::io_context ioc_;
    asio::ip::tcp::socket socket_;
    bool connected_ = false;
};

struct ServerFixture {
    aqua::session::SessionManager sessions;
    std::unique_ptr<net::ControlServer> server;
    std::optional<net::StreamTable> streams;
    std::jthread thread;

    ~ServerFixture()
    {
        if (server) {
            server->shutdown();
        }
        thread = std::jthread { }; // join
    }

    // negotiate = true 时启用按客户端编码的流表；否则保持"服务端定格式"。
    bool start(std::string ipv4, std::string ipv6, std::uint16_t udp_port = kUdpPort,
        bool negotiate = false, std::uint32_t packet_frames = kFrameCount,
        audio::MediaCodecKind codec = audio::MediaCodecKind::Pcm,
        std::uint32_t sample_rate = 48000, bool per_stream_duration = false,
        std::uint32_t max_streams = 8,
        std::chrono::milliseconds handshake_timeout = std::chrono::milliseconds { 0 },
        std::uint32_t max_connections = 0,
        std::chrono::milliseconds idle_timeout = std::chrono::milliseconds { 0 })
    {
        net::ControlServerConfig config;
        config.ipv4 = std::move(ipv4);
        config.ipv6 = std::move(ipv6);
        config.tcp_port = 0; // 内核分配，避免端口冲突
        config.udp_port = udp_port;
        if (handshake_timeout.count() > 0) {
            config.handshake_timeout = handshake_timeout;
        }
        if (max_connections != 0) {
            config.max_connections = max_connections;
        }
        if (idle_timeout.count() > 0) {
            config.idle_timeout = idle_timeout;
        }
        config.profile = aqua::session::StreamProfile {
            audio::AudioFormat { audio::AudioEncoding::PCM_F32LE, 2, sample_rate },
            codec,
            packet_frames,
        };
        if (negotiate) {
            net::ServerCapabilities caps;
            caps.allow_pcm = true;
            caps.allow_opus = true;
            caps.per_stream_packet_duration = per_stream_duration;
            caps.max_streams = max_streams;
            streams.emplace(caps, 0x5A17u);
            config.streams = &*streams;
        }
        server = std::make_unique<net::ControlServer>(sessions, std::move(config));
        if (!server->start().has_value()) {
            server.reset();
            return false;
        }
        thread = std::jthread([this] { server->run(); });
        return true;
    }
};

[[nodiscard]] net::ConnectAck connect_and_wait(Probe& probe, const std::string& name,
    std::uint32_t capabilities = 0)
{
    net::ConnectRequest request;
    request.client_name = name;
    request.capabilities = capabilities;
    if (!probe.send(request)) {
        return { };
    }
    const auto wire = probe.receive();
    if (wire.empty()) {
        return { };
    }
    const auto frame = net::split_frame(wire);
    if (!frame || frame->type != net::MessageType::ConnectAck) {
        return { };
    }
    net::ConnectAck ack;
    if (!net::decode_message(frame->body, ack)) {
        return { };
    }
    return ack;
}

// 发一条完整 ConnectRequest 并解回 ConnectAck（协商用例复用）。
[[nodiscard]] net::ConnectAck connect_with(Probe& probe, const net::ConnectRequest& request)
{
    if (!probe.send(request)) {
        return { };
    }
    const auto wire = probe.receive();
    if (wire.empty()) {
        return { };
    }
    const auto frame = net::split_frame(wire);
    if (!frame || frame->type != net::MessageType::ConnectAck) {
        return { };
    }
    net::ConnectAck ack;
    if (!net::decode_message(frame->body, ack)) {
        return { };
    }
    return ack;
}

// ---- 协商：握手要么给出一条流，要么给出可读的拒绝 ----

TEST(ControlServerTest, ConnectPlacesTheClientOnAStreamWhenNegotiationIsEnabled)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    // 全零键 = 不表态：服务端按自己的会话配置给它一条流。
    const auto ack = connect_and_wait(probe, "probe");

    ASSERT_EQ(ack.status, net::StatusCode::Ok);
    EXPECT_NE(ack.stream_id, 0u);
    EXPECT_NE(ack.ssrc, 0u) << "客户端会钉住首包 SSRC，握手必须给出真实值";
    // 打包时长由 F 反算，四舍五入到微秒（175 帧 @48k = 3645.83 → 3646）。
    EXPECT_EQ(ack.packet_us, (kFrameCount * 1'000'000u + 24000u) / 48000u);
    EXPECT_EQ(fixture.streams->size(), 1u);
    // 会话已被绑到该流上：数据面据此筛选收件人。
    const auto snapshot = fixture.sessions.connected_snapshot();
    (void)snapshot; // 会话此刻还在 Created 状态（要等 heartbeat 才 Connected）
}

TEST(ControlServerTest, ConnectRejectsAConfigurationTheServerCannotProduce)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    net::ConnectRequest request;
    request.client_name = "wants-opus";
    request.desired.codec = 2; // Opus（线上值 = 枚举 +1），而服务端跑 PCM
    request.desired.encoding = 1;
    request.desired.sample_rate = 48000;
    request.desired.channels = 2;
    request.desired.packet_us = 5000;
    request.desired.opus_bitrate_kbps = 64;
    ASSERT_TRUE(probe.send(request));
    const auto wire = probe.receive();
    ASSERT_FALSE(wire.empty());
    const auto frame = net::split_frame(wire);
    ASSERT_TRUE(frame.has_value());
    net::ConnectAck ack;
    ASSERT_TRUE(net::decode_message(frame->body, ack));

    EXPECT_EQ(ack.status, net::StatusCode::InvalidArgument);
    // 换 codec 本身是允许的（PCM + Opus 并存是目标场景）；这条被拒的真正原因是
    // 帧时长不同：会话是 175 帧（3.65 ms），请求是 5 ms。原因要说得具体。
    EXPECT_EQ(ack.reject_reason,
        static_cast<std::uint8_t>(aqua::net::StreamReject::PacketDurationUnsupported));
    EXPECT_FALSE(ack.detail.empty());
    EXPECT_FALSE(ack.server_can.empty()) << "拒绝必须告诉用户服务端能跑什么";
    // 拒绝的握手不能留下半个会话或一条空流。
    EXPECT_EQ(fixture.sessions.session_count(), 0u);
    EXPECT_EQ(fixture.streams->size(), 0u);
}

TEST(ControlServerTest, ConnectRollsBackNewStreamWhenSessionDisappearsBeforeBind)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true));

    std::atomic_uint32_t hook_calls { 0 };
    std::atomic_uint32_t joined_subscribers { 0 };
    std::atomic_bool removed_before_bind { false };
    fixture.server->set_test_pre_bind_session(
        [&](std::uint32_t session_id, std::uint32_t stream_id) {
            hook_calls.fetch_add(1, std::memory_order_relaxed);
            const auto joined = fixture.streams->find(stream_id);
            if (joined) {
                joined_subscribers.store(joined->subscribers, std::memory_order_relaxed);
            }
            const auto removed = fixture.sessions.remove_session(session_id);
            removed_before_bind.store(removed.has_value() && removed->stream_id == 0,
                std::memory_order_relaxed);
        });

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    const auto failed = connect_and_wait(probe, "reaped-before-bind");
    EXPECT_EQ(failed.status, net::StatusCode::Internal);
    EXPECT_EQ(failed.detail, "session expired while binding stream");
    EXPECT_EQ(hook_calls.load(std::memory_order_relaxed), 1u);
    EXPECT_EQ(joined_subscribers.load(std::memory_order_relaxed), 1u)
        << "hook 必须在 join 成功后、bind 前运行";
    EXPECT_TRUE(removed_before_bind.load(std::memory_order_relaxed));
    EXPECT_EQ(fixture.sessions.session_count(), 0u);
    EXPECT_EQ(fixture.streams->size(), 0u);

    // 失败必须清理 connection 上的 session_id，并恰好撤销本次 join；同一连接和
    // 配置随后应能重新握手，而不是永久丢失流槽或订阅。
    fixture.server->set_test_pre_bind_session({ });
    const auto retry = connect_and_wait(probe, "reaped-before-bind");
    ASSERT_EQ(retry.status, net::StatusCode::Ok) << retry.detail;
    EXPECT_NE(retry.stream_id, 0u);
    EXPECT_EQ(fixture.sessions.session_count(), 1u);
    ASSERT_EQ(fixture.streams->size(), 1u);
    EXPECT_EQ(fixture.streams->find(retry.stream_id)->subscribers, 1u);
}

TEST(ControlServerTest, ConnectRollsBackOnlyOneSubscriptionWhenReusingStream)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true));

    Probe surviving(fixture.server->bound_port(), false);
    ASSERT_TRUE(surviving.connected());
    const auto first = connect_and_wait(surviving, "surviving-client");
    ASSERT_EQ(first.status, net::StatusCode::Ok);
    const auto existing = fixture.streams->find(first.stream_id);
    ASSERT_TRUE(existing.has_value());
    ASSERT_EQ(existing->subscribers, 1u);

    std::atomic_uint32_t hook_calls { 0 };
    std::atomic_uint32_t joined_subscribers { 0 };
    std::atomic_bool removed_before_bind { false };
    fixture.server->set_test_pre_bind_session(
        [&](std::uint32_t session_id, std::uint32_t stream_id) {
            hook_calls.fetch_add(1, std::memory_order_relaxed);
            EXPECT_EQ(stream_id, first.stream_id);
            const auto joined = fixture.streams->find(stream_id);
            if (joined) {
                joined_subscribers.store(joined->subscribers, std::memory_order_relaxed);
            }
            const auto removed = fixture.sessions.remove_session(session_id);
            removed_before_bind.store(removed.has_value() && removed->stream_id == 0,
                std::memory_order_relaxed);
        });

    Probe reconnecting(fixture.server->bound_port(), false);
    ASSERT_TRUE(reconnecting.connected());
    const auto failed = connect_and_wait(reconnecting, "reaped-before-bind");
    EXPECT_EQ(failed.status, net::StatusCode::Internal);
    EXPECT_EQ(failed.detail, "session expired while binding stream");
    EXPECT_EQ(hook_calls.load(std::memory_order_relaxed), 1u);
    EXPECT_EQ(joined_subscribers.load(std::memory_order_relaxed), 2u)
        << "复用流时 join 也必须先把订阅计数加到 2";
    EXPECT_TRUE(removed_before_bind.load(std::memory_order_relaxed));
    EXPECT_EQ(fixture.sessions.session_count(), 1u);
    EXPECT_TRUE(fixture.sessions.get_session(first.session_id).has_value());
    ASSERT_EQ(fixture.streams->size(), 1u);
    const auto rolled_back = fixture.streams->find(first.stream_id);
    ASSERT_TRUE(rolled_back.has_value());
    EXPECT_EQ(rolled_back->subscribers, 1u)
        << "失败只能 leave 一次，不能摘掉仍存活的订阅者";

    fixture.server->set_test_pre_bind_session({ });
    const auto retry = connect_and_wait(reconnecting, "reaped-before-bind");
    ASSERT_EQ(retry.status, net::StatusCode::Ok) << retry.detail;
    EXPECT_EQ(retry.stream_id, first.stream_id);
    EXPECT_EQ(fixture.sessions.session_count(), 2u);
    const auto joined_again = fixture.streams->find(first.stream_id);
    ASSERT_TRUE(joined_again.has_value());
    EXPECT_EQ(joined_again->subscribers, 2u);

    // 完整的订阅所有权仍归各自 session：断开重试者不能影响原订阅者。
    ASSERT_TRUE(reconnecting.send(net::DisconnectRequest { retry.session_id }));
    ASSERT_FALSE(reconnecting.receive().empty());
    const auto after_retry_disconnect = fixture.streams->find(first.stream_id);
    ASSERT_TRUE(after_retry_disconnect.has_value());
    EXPECT_EQ(after_retry_disconnect->subscribers, 1u);
    ASSERT_TRUE(surviving.send(net::DisconnectRequest { first.session_id }));
    ASSERT_FALSE(surviving.receive().empty());
    EXPECT_EQ(fixture.streams->size(), 0u);
}

// 换 codec 不换帧几何：服务端跑 PCM 5 ms，另一个客户端要 Opus 5 ms —— 两条流并存。
TEST(ControlServerTest, ASecondClientCanTakeAnotherCodecOnTheSameFrameGeometry)
{
    ServerFixture fixture;
    // 5 ms @48k = 240 帧：这个时长对 PCM 和 Opus 都合法。
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true,
        /*packet_frames=*/240));

    Probe pcm_probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(pcm_probe.connected());
    const auto pcm_ack = connect_and_wait(pcm_probe, "pcm-client");
    ASSERT_EQ(pcm_ack.status, net::StatusCode::Ok);

    Probe opus_probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(opus_probe.connected());
    net::ConnectRequest request;
    request.client_name = "opus-client";
    request.desired.codec = 2; // Opus（线上值 = 枚举 +1）
    request.desired.encoding = 1; // s16（Opus 接受）
    request.desired.sample_rate = 48000;
    request.desired.channels = 2;
    request.desired.packet_us = 5000;
    request.desired.opus_bitrate_kbps = 64;
    ASSERT_TRUE(opus_probe.send(request));
    const auto wire = opus_probe.receive();
    ASSERT_FALSE(wire.empty());
    const auto frame = net::split_frame(wire);
    ASSERT_TRUE(frame.has_value());
    net::ConnectAck opus_ack;
    ASSERT_TRUE(net::decode_message(frame->body, opus_ack));

    ASSERT_EQ(opus_ack.status, net::StatusCode::Ok);
    // 两条流：不同 id、不同 SSRC。同 id 意味着一个客户端会收到另一个 codec 的音频。
    EXPECT_NE(opus_ack.stream_id, pcm_ack.stream_id);
    EXPECT_NE(opus_ack.ssrc, pcm_ack.ssrc);
    EXPECT_EQ(fixture.streams->size(), 2u);
    // 会话分别绑在各自的流上（数据面据此筛选收件人）。
    EXPECT_EQ(fixture.sessions.session_count(), 2u);
}

// 换 codec 必须是双向的：Opus 会话也要能服务只要 PCM 的客户端。
// 单行道规则（只允许 PCM 会话 → Opus 流）会让"服务器已开 Opus、某台客户端解不动
// Opus"这种最常见的混用直接连不上，而服务端明明有 PCM 样本可以直接直通。
TEST(ControlServerTest, AnOpusServerCanAlsoServeAPcmClient)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true,
        /*packet_frames=*/240, audio::MediaCodecKind::Opus));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    net::ConnectRequest request;
    request.client_name = "wants-pcm";
    request.desired.codec = 1; // 线上值 1 = PCM（枚举 +1）：明确要 PCM，不是"不表态"
    request.desired.encoding = 3; // PCM_F32LE，与会话一致
    ASSERT_TRUE(probe.send(request));
    const auto wire = probe.receive();
    ASSERT_FALSE(wire.empty());
    const auto frame = net::split_frame(wire);
    ASSERT_TRUE(frame.has_value());
    net::ConnectAck ack;
    ASSERT_TRUE(net::decode_message(frame->body, ack));

    ASSERT_EQ(ack.status, net::StatusCode::Ok);
    EXPECT_EQ(ack.codec, 0u) << "回传的 codec 必须是 PCM，不是会话的 Opus";
    // 表里只有这一条 PCM 流：会话自己的 Opus 流只有在**有客户端订阅**时才存在，
    // 而这里唯一的客户端要的是 PCM。
    ASSERT_EQ(fixture.streams->size(), 1u);
    const auto entry = fixture.streams->snapshot().front(); // 快照：读路径不再拿内部引用
    EXPECT_EQ(entry.key.codec, aqua::audio::MediaCodecKind::Pcm);
    EXPECT_EQ(entry.key.packet_us, 5000u); // 与会话同帧几何（240 帧 @48k）
    EXPECT_NE(entry.ssrc, 0u);
}

} // namespace

TEST(ControlServerTest, ConnectReturnsSessionAndGeometry)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", ""));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    const auto ack = connect_and_wait(probe, "probe", net::capability::kOpus);

    ASSERT_EQ(ack.status, net::StatusCode::Ok);
    EXPECT_NE(ack.session_id, 0u);
    EXPECT_EQ(ack.udp_port, kUdpPort);
    EXPECT_EQ(ack.frame_count, kFrameCount);
    EXPECT_EQ(ack.format.sample_rate, 48000u);
    EXPECT_EQ(fixture.sessions.session_count(), 1u);
}

TEST(ControlServerTest, KeepaliveTracksSessionLifecycle)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", ""));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    const auto ack = connect_and_wait(probe, "probe");
    ASSERT_EQ(ack.status, net::StatusCode::Ok);
    ASSERT_NE(ack.session_id, 0u);

    net::KeepaliveRequest keepalive;
    keepalive.session_id = ack.session_id;
    ASSERT_TRUE(probe.send(keepalive));
    const auto alive_wire = probe.receive();
    ASSERT_FALSE(alive_wire.empty());
    const auto alive_frame = net::split_frame(alive_wire);
    ASSERT_TRUE(alive_frame.has_value());
    net::KeepaliveAck alive;
    ASSERT_TRUE(net::decode_message(alive_frame->body, alive));
    EXPECT_EQ(alive.status, net::StatusCode::Ok);
    EXPECT_TRUE(alive.session_valid);

    net::DisconnectRequest disconnect;
    disconnect.session_id = ack.session_id;
    ASSERT_TRUE(probe.send(disconnect));
    const auto gone_wire = probe.receive();
    ASSERT_FALSE(gone_wire.empty());
    const auto gone_frame = net::split_frame(gone_wire);
    ASSERT_TRUE(gone_frame.has_value());
    net::DisconnectAck gone;
    ASSERT_TRUE(net::decode_message(gone_frame->body, gone));
    EXPECT_EQ(gone.status, net::StatusCode::Ok);
    EXPECT_EQ(fixture.sessions.session_count(), 0u);

    // 会话已不在：valid=false（客户端应停止，而不是重试）。
    ASSERT_TRUE(probe.send(keepalive));
    const auto invalid_wire = probe.receive();
    ASSERT_FALSE(invalid_wire.empty());
    const auto invalid_frame = net::split_frame(invalid_wire);
    ASSERT_TRUE(invalid_frame.has_value());
    net::KeepaliveAck invalid;
    ASSERT_TRUE(net::decode_message(invalid_frame->body, invalid));
    EXPECT_FALSE(invalid.session_valid);
}

TEST(ControlServerTest, ConnectRejectsEmptyClientName)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", ""));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    const auto ack = connect_and_wait(probe, "");
    EXPECT_EQ(ack.status, net::StatusCode::InvalidArgument);
    EXPECT_EQ(ack.session_id, 0u);
    EXPECT_EQ(fixture.sessions.session_count(), 0u);
}

TEST(ControlServerTest, UnknownMessageTypeIsAnsweredWithError)
{
    for (const auto raw : { 0x00, 0x08, 0x09, 0x0A, 0x0B, 0x7E, 0xFF }) {
        SCOPED_TRACE(raw);
        ServerFixture fixture;
        ASSERT_TRUE(fixture.start("127.0.0.1", ""));

        Probe probe(fixture.server->bound_port(), false);
        ASSERT_TRUE(probe.connected());
        // 帧头合法、类型未知（含退休 TCP 媒体类型）：服务端应走默认 Error，
        // 而不是专用媒体拒绝帧或断开。
        const auto wire = net::make_frame(static_cast<net::MessageType>(raw), { });
        ASSERT_TRUE(probe.send_raw(wire));
        const auto reply_wire = probe.receive();
        ASSERT_FALSE(reply_wire.empty());
        const auto frame = net::split_frame(reply_wire);
        ASSERT_TRUE(frame.has_value());
        EXPECT_EQ(frame->type, net::MessageType::Error);
        net::ErrorMessage error;
        ASSERT_TRUE(net::decode_message(frame->body, error));
        EXPECT_EQ(error.status, net::StatusCode::InvalidArgument);
        EXPECT_EQ(error.detail, "unexpected message type");
    }
}

// 握手成功后连接不能永久空闲：handshake_timeout 只管"握手前"，而 64 条连接的
// 槽位（每条还占一个 4 KB 收包缓冲）会被"发一次 Connect 就不说话"的对端长期
// 占满。空闲看门狗在握手完成时装上，此后每个完整帧都会重装。
TEST(ControlServerTest, IdleConnectionIsClosedAfterTheIdleTimeout)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/false, kFrameCount,
        audio::MediaCodecKind::Pcm, 48000, /*per_stream_duration=*/false, /*max_streams=*/8,
        /*handshake_timeout=*/std::chrono::milliseconds { 0 }, /*max_connections=*/0,
        /*idle_timeout=*/std::chrono::milliseconds { 150 }));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    const auto ack = connect_and_wait(probe, "idle-client");
    ASSERT_EQ(ack.status, net::StatusCode::Ok);

    // 握手后一帧都不发：连接必须在 idle_timeout 之后被服务端关闭（读到 EOF/reset，
    // 而不是读超时）。
    EXPECT_TRUE(probe.wait_for_peer_close(3000));
}

// 帧处理里抛出的异常必须被关在这一条连接里。它从 asio 完成回调逃出去会被抛给
// io_context::run() 的调用方——那是 control_thread_ 的 jthread 函数体，std::terminate
// 会带走整个服务端进程，所有客户端同时断连。用 pre-bind hook 注入一次抛出。
TEST(ControlServerTest, AThrowingFrameHandlerClosesOnlyThatConnection)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true));

    std::atomic<int> hook_calls { 0 };
    fixture.server->set_test_pre_bind_session([&hook_calls](std::uint32_t, std::uint32_t) {
        hook_calls.fetch_add(1, std::memory_order_relaxed);
        throw std::runtime_error("injected frame handler failure");
    });

    Probe bad(fixture.server->bound_port(), false);
    ASSERT_TRUE(bad.connected());
    net::ConnectRequest request;
    request.client_name = "throwing-client";
    ASSERT_TRUE(bad.send(request));
    // 服务端关掉这一条：客户端读到 EOF，而不是挂到接收超时。
    EXPECT_TRUE(bad.wait_for_peer_close(3000));
    EXPECT_EQ(hook_calls.load(std::memory_order_relaxed), 1);

    // 进程活着，且其他连接不受影响：清掉钩子后新连接照常握手。
    fixture.server->set_test_pre_bind_session({ });
    Probe good(fixture.server->bound_port(), false);
    ASSERT_TRUE(good.connected());
    const auto ack = connect_and_wait(good, "healthy-client");
    EXPECT_EQ(ack.status, net::StatusCode::Ok) << ack.detail;
}

// 44.1 kHz 的会话不能把"5 ms"和"4989 µs"判成两种几何：两者折算后都是 220 帧，
// 必须共享同一条流。按微秒比较会在这里把兼容的请求拒掉。
TEST(ControlServerTest, ADurationRequestMatchesTheSameGeometryAtANonDivisibleRate)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true,
        /*packet_frames=*/220, audio::MediaCodecKind::Pcm, /*sample_rate=*/44100));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    net::ConnectRequest request;
    request.client_name = "44k-client";
    request.desired.codec = 1; // PCM（线上值 = 枚举 +1）
    request.desired.packet_us = 5000; // 会话的 220 帧 = 4989 µs
    ASSERT_TRUE(probe.send(request));
    const auto wire = probe.receive();
    ASSERT_FALSE(wire.empty());
    const auto frame = net::split_frame(wire);
    ASSERT_TRUE(frame.has_value());
    net::ConnectAck ack;
    ASSERT_TRUE(net::decode_message(frame->body, ack));

    ASSERT_EQ(ack.status, net::StatusCode::Ok) << ack.detail;
    EXPECT_EQ(ack.frame_count, 220u);
    // 回传的是**实际**时长，不是请求值。
    EXPECT_EQ(ack.packet_us, 4989u);
}

TEST(ControlServerTest, DisconnectReleasesTheStreamItOwned)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    const auto ack = connect_and_wait(probe, "probe");
    ASSERT_EQ(ack.status, net::StatusCode::Ok);
    ASSERT_EQ(fixture.streams->size(), 1u);

    net::DisconnectRequest disconnect { ack.session_id };
    ASSERT_TRUE(probe.send(disconnect));
    ASSERT_FALSE(probe.receive().empty());
    // 流引用归零即释放：不释放的话每次正常的连/断都会永久占一个流槽。
    EXPECT_EQ(fixture.streams->size(), 0u);
    EXPECT_EQ(fixture.sessions.session_count(), 0u);
}

TEST(ControlServerTest, DisconnectOfAnotherSessionIsRejected)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true));

    Probe a(fixture.server->bound_port(), false);
    Probe b(fixture.server->bound_port(), false);
    ASSERT_TRUE(a.connected());
    ASSERT_TRUE(b.connected());
    const auto ack_a = connect_and_wait(a, "a");
    const auto ack_b = connect_and_wait(b, "b");
    ASSERT_EQ(ack_a.status, net::StatusCode::Ok);
    ASSERT_EQ(ack_b.status, net::StatusCode::Ok);
    ASSERT_EQ(fixture.streams->size(), 1u) << "同配置应共享一条流";

    // 会话归属：A 的连接不得删除 B 的会话（连接只能销毁自己建立的 session）。
    ASSERT_TRUE(a.send(net::DisconnectRequest { ack_b.session_id }));
    const auto reject_wire = a.receive();
    ASSERT_FALSE(reject_wire.empty());
    const auto reject_frame = net::split_frame(reject_wire);
    ASSERT_TRUE(reject_frame.has_value());
    net::DisconnectAck rejected;
    ASSERT_TRUE(net::decode_message(reject_frame->body, rejected));
    EXPECT_EQ(rejected.status, net::StatusCode::InvalidArgument);
    EXPECT_EQ(fixture.sessions.session_count(), 2u);
    EXPECT_TRUE(fixture.sessions.get_session(ack_a.session_id).has_value());
    EXPECT_TRUE(fixture.sessions.get_session(ack_b.session_id).has_value());
    EXPECT_EQ(fixture.streams->size(), 1u);

    // Keepalive 同样不得跨连接探测/续命他人的会话（存活 oracle）。
    ASSERT_TRUE(a.send(net::KeepaliveRequest { ack_b.session_id }));
    const auto ka_wire = a.receive();
    ASSERT_FALSE(ka_wire.empty());
    const auto ka_frame = net::split_frame(ka_wire);
    ASSERT_TRUE(ka_frame.has_value());
    net::KeepaliveAck ka;
    ASSERT_TRUE(net::decode_message(ka_frame->body, ka));
    EXPECT_EQ(ka.status, net::StatusCode::InvalidArgument);
    EXPECT_FALSE(ka.session_valid);

    // A 断开自己的会话仍然可用：只释放 A 的流引用，B 的会话与流保留。
    ASSERT_TRUE(a.send(net::DisconnectRequest { ack_a.session_id }));
    ASSERT_FALSE(a.receive().empty());
    EXPECT_EQ(fixture.sessions.session_count(), 1u);
    EXPECT_TRUE(fixture.sessions.get_session(ack_b.session_id).has_value());
    ASSERT_EQ(fixture.streams->size(), 1u);
    const auto surviving = fixture.streams->find(ack_a.stream_id);
    ASSERT_TRUE(surviving.has_value());
    EXPECT_EQ(surviving->subscribers, 1u);

    // B 断开自己的会话后才真正释放共享流。
    ASSERT_TRUE(b.send(net::DisconnectRequest { ack_b.session_id }));
    ASSERT_FALSE(b.receive().empty());
    EXPECT_EQ(fixture.sessions.session_count(), 0u);
    EXPECT_EQ(fixture.streams->size(), 0u);
}

TEST(ControlServerTest, DisconnectOfAlreadyReapedSessionDoesNotReleaseSharedStream)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true));

    Probe a(fixture.server->bound_port(), false);
    Probe b(fixture.server->bound_port(), false);
    ASSERT_TRUE(a.connected());
    ASSERT_TRUE(b.connected());
    const auto ack_a = connect_and_wait(a, "a");
    const auto ack_b = connect_and_wait(b, "b");
    ASSERT_EQ(ack_a.status, net::StatusCode::Ok);
    ASSERT_EQ(ack_b.status, net::StatusCode::Ok);
    ASSERT_EQ(ack_a.stream_id, ack_b.stream_id);
    ASSERT_EQ(fixture.streams->size(), 1u);

    // 模拟 reaper 已抢先删除 B 并释放其流引用；随后迟到的 Disconnect 必须幂等，
    // 不能再次 leave 同一条共享流，把仍存活的 A 一起摘掉。
    const auto reaped = fixture.sessions.remove_session(ack_b.session_id);
    ASSERT_TRUE(reaped.has_value());
    EXPECT_EQ(reaped->stream_id, ack_b.stream_id);
    ASSERT_TRUE(fixture.streams->leave(reaped->stream_id));
    ASSERT_TRUE(b.send(net::DisconnectRequest { ack_b.session_id }));
    ASSERT_FALSE(b.receive().empty());
    EXPECT_EQ(fixture.sessions.session_count(), 1u);
    ASSERT_EQ(fixture.streams->size(), 1u);
    const auto surviving = fixture.streams->find(ack_a.stream_id);
    ASSERT_TRUE(surviving.has_value());
    EXPECT_EQ(surviving->subscribers, 1u);

    ASSERT_TRUE(a.send(net::DisconnectRequest { ack_a.session_id }));
    ASSERT_FALSE(a.receive().empty());
    EXPECT_EQ(fixture.streams->size(), 0u);
}

TEST(ControlServerTest, ASecondConnectOnTheSameConnectionIsRefused)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    const auto first = connect_and_wait(probe, "first");
    ASSERT_EQ(first.status, net::StatusCode::Ok);
    const auto second = connect_and_wait(probe, "second");

    EXPECT_EQ(second.status, net::StatusCode::InvalidArgument);
    EXPECT_FALSE(second.detail.empty());
    // 旧会话不能被静默顶掉（否则它的流引用再没有释放入口）。
    EXPECT_EQ(fixture.sessions.session_count(), 1u);
    EXPECT_EQ(fixture.streams->size(), 1u);
}

TEST(ControlServerTest, StartRejectsInvalidConfig)
{
    aqua::session::SessionManager sessions;
    net::ControlServerConfig config;
    config.ipv4 = "127.0.0.1";
    config.udp_port = 0; // 握手下发的数据面端口非法
    config.profile = aqua::session::StreamProfile {
        audio::AudioFormat { audio::AudioEncoding::PCM_F32LE, 2, 48000 },
        audio::MediaCodecKind::Pcm,
        kFrameCount,
    };
    net::ControlServer server(sessions, config);
    const auto started = server.start();
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), net::ControlError::InvalidConfig);

    // 两族都关：同样非法（没有可服务的地址族）。
    config.ipv4.clear();
    config.udp_port = kUdpPort;
    net::ControlServer empty(sessions, config);
    const auto empty_started = empty.start();
    ASSERT_FALSE(empty_started.has_value());
    EXPECT_EQ(empty_started.error(), net::ControlError::InvalidConfig);
}

TEST(ControlServerTest, StartFailureLogsUtf8Error)
{
    const auto suffix = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const auto path = (std::filesystem::current_path()
        / ("aqua_control_server_encoding_" + suffix + ".log"))
                          .string();
    std::error_code cleanup_ec;
    std::filesystem::remove(path, cleanup_ec);

    asio::io_context ioc;
    asio::ip::tcp::acceptor blocker(ioc);
    blocker.open(asio::ip::tcp::v4(), cleanup_ec);
    ASSERT_FALSE(cleanup_ec) << cleanup_ec.message();
    blocker.bind(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0), cleanup_ec);
    ASSERT_FALSE(cleanup_ec) << cleanup_ec.message();
    blocker.listen(asio::socket_base::max_listen_connections, cleanup_ec);
    ASSERT_FALSE(cleanup_ec) << cleanup_ec.message();

    aqua::session::SessionManager sessions;
    net::ControlServerConfig config;
    config.ipv4 = "127.0.0.1";
    config.tcp_port = blocker.local_endpoint().port();
    config.udp_port = kUdpPort;
    config.profile = aqua::session::StreamProfile {
        audio::AudioFormat { audio::AudioEncoding::PCM_F32LE, 2, 48000 },
        audio::MediaCodecKind::Pcm,
        kFrameCount,
    };
    net::ControlServer server(sessions, config);

    aqua::init_logger(path);
    aqua::set_log_level(aqua::LogLevel::Info);
    const auto started = server.start();
    aqua::init_logger();

    std::ifstream in(path, std::ios::binary);
    const std::string content((std::istreambuf_iterator<char>(in)),
        std::istreambuf_iterator<char>());
    in.close();
    std::filesystem::remove(path, cleanup_ec);

    EXPECT_FALSE(started.has_value());
    if (started) {
        return;
    }
    EXPECT_EQ(started.error(), net::ControlError::BindFailed);
    EXPECT_NE(content.find("event=control.listen_failed"), std::string::npos);
    EXPECT_TRUE(is_valid_utf8(content)) << "system error text must be logged as UTF-8";
}

TEST(ControlServerTest, V6OnlyListenerDoesNotAcceptV4)
{
    ServerFixture fixture;
    if (!fixture.start("", "::1")) {
        GTEST_SKIP() << "IPv6 loopback unavailable";
    }
    ASSERT_TRUE(fixture.server->serves(aqua::net::IpFamily::V6));
    EXPECT_FALSE(fixture.server->serves(aqua::net::IpFamily::V4));

    // v6 客户端能连上同一端口……
    Probe v6(fixture.server->bound_port(), true);
    ASSERT_TRUE(v6.connected());
    const auto ack = connect_and_wait(v6, "v6-probe");
    EXPECT_EQ(ack.status, net::StatusCode::Ok);

    // ……而 v4 客户端连同一端口应当被拒（没有 v4 listener，不是"降级接受"）。
    Probe v4(fixture.server->bound_port(), false);
    EXPECT_FALSE(v4.connected());
}

// 块环模式下，第二条流可以有自己的打包时长：ack 必须回报**这条流**的 F，
// 而不是会话的 F（报错会让客户端的播放在错误帧长上跑）。
TEST(ControlServerTest, PerStreamPacketDurationIsReportedBackPerStream)
{
    ServerFixture fixture;
    // 会话 5 ms = 240 帧；允许每流不同帧长（ring 模式）。
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true,
        /*packet_frames=*/240, audio::MediaCodecKind::Pcm, /*sample_rate=*/48000,
        /*per_stream_duration=*/true));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    net::ConnectRequest request;
    request.client_name = "wants-2ms";
    request.desired.codec = 1; // PCM
    request.desired.encoding = 3; // f32，与会话一致
    request.desired.packet_us = 2000;
    ASSERT_TRUE(probe.send(request));
    const auto wire = probe.receive();
    ASSERT_FALSE(wire.empty());
    const auto frame = net::split_frame(wire);
    ASSERT_TRUE(frame.has_value());
    net::ConnectAck ack;
    ASSERT_TRUE(net::decode_message(frame->body, ack));

    ASSERT_EQ(ack.status, net::StatusCode::Ok);
    EXPECT_EQ(ack.frame_count, 96u) << "ack 必须回报 2 ms 流的 F，而不是会话的 240";
    EXPECT_EQ(ack.packet_us, 2000u);
    EXPECT_EQ(ack.codec, 0u) << "PCM 的线上值 = 枚举 0";
    ASSERT_EQ(fixture.streams->size(), 1u);
    EXPECT_EQ(fixture.streams->snapshot().front().packet_frames, 96u);
}

// 335 us @48k 恰好是 16 帧，能绕过旧的最小帧数检查，但实际 333 us 低于产品
// 0.5 ms 下限。控制面必须把流表的 PacketDurationUnsupported 原样回给客户端。
TEST(ControlServerTest, ConnectRejectsPcmPacketDurationBelowTheProductMinimum)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true,
        /*packet_frames=*/240, audio::MediaCodecKind::Pcm, /*sample_rate=*/48000,
        /*per_stream_duration=*/true));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    net::ConnectRequest request;
    request.client_name = "wants-335us-pcm";
    request.desired.codec = 1; // PCM（线上值 = 枚举 +1）
    request.desired.encoding = 3; // f32，与会话一致
    request.desired.sample_rate = 48000;
    request.desired.channels = 2;
    request.desired.packet_us = 335;
    const auto ack = connect_with(probe, request);

    EXPECT_EQ(ack.status, net::StatusCode::InvalidArgument);
    EXPECT_EQ(ack.reject_reason,
        static_cast<std::uint8_t>(aqua::net::StreamReject::PacketDurationUnsupported));
    EXPECT_NE(ack.detail.find("requested 335 us"), std::string::npos) << ack.detail;
    EXPECT_NE(ack.detail.find("actual 333 us"), std::string::npos) << ack.detail;
    EXPECT_NE(ack.detail.find("500..100000 us"), std::string::npos) << ack.detail;
    EXPECT_EQ(fixture.sessions.session_count(), 0u);
    EXPECT_EQ(fixture.streams->size(), 0u);
}

// 请求一个"编码上合法、但不在产品菜单"的时长：拒绝原因必须具体到 Opus 档位，
// 并给出服务端实际能跑的会话配置（这正是 CLI 日志里要展示的内容）。
TEST(ControlServerTest, NonProductOpusDurationKeepsTheSpecificRejection)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true,
        /*packet_frames=*/240, audio::MediaCodecKind::Opus, /*sample_rate=*/48000,
        /*per_stream_duration=*/true));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    net::ConnectRequest request;
    request.client_name = "wants-3ms-opus";
    request.desired.codec = 2; // Opus
    request.desired.encoding = 3; // f32，与会话一致（否则会先被编码不匹配拦住）
    request.desired.sample_rate = 48000;
    request.desired.channels = 2;
    request.desired.packet_us = 3000; // 3 ms：codec 能表达，产品不开放
    request.desired.opus_bitrate_kbps = 64;
    ASSERT_TRUE(probe.send(request));
    const auto wire = probe.receive();
    ASSERT_FALSE(wire.empty());
    const auto frame = net::split_frame(wire);
    ASSERT_TRUE(frame.has_value());
    net::ConnectAck ack;
    ASSERT_TRUE(net::decode_message(frame->body, ack));

    EXPECT_EQ(ack.status, net::StatusCode::InvalidArgument);
    EXPECT_EQ(ack.reject_reason,
        static_cast<std::uint8_t>(aqua::net::StreamReject::PacketDurationUnsupported));
    EXPECT_NE(ack.detail.find("2.5/5/10/20"), std::string::npos) << ack.detail;
    ASSERT_FALSE(ack.server_can.empty());
    EXPECT_NE(ack.server_can.front().find("opus"), std::string::npos) << ack.server_can.front();
    EXPECT_EQ(fixture.sessions.session_count(), 0u);
    EXPECT_EQ(fixture.streams->size(), 0u);
}

// 只表态 codec、不表态时长：服务端用**该 codec** 的 per-codec 默认时长补齐，
// 而不是把会话的 PCM 2 ms 几何硬套到 Opus 上（后者会被帧长白名单拒绝）。
TEST(ControlServerTest, AnotherCodecWithoutDurationGetsThatCodecsDefaultDuration)
{
    ServerFixture fixture;
    // PCM 会话 2 ms = 96 帧；Opus 的 per-codec 默认是 5 ms = 240 帧。
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true,
        /*packet_frames=*/96, audio::MediaCodecKind::Pcm, /*sample_rate=*/48000,
        /*per_stream_duration=*/true));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    net::ConnectRequest request;
    request.client_name = "opus-default-duration";
    request.desired.codec = 2; // Opus（线上值 = 枚举 +1）
    request.desired.encoding = 1; // s16（Opus 接受）
    ASSERT_TRUE(probe.send(request));
    const auto wire = probe.receive();
    ASSERT_FALSE(wire.empty());
    const auto frame = net::split_frame(wire);
    ASSERT_TRUE(frame.has_value());
    net::ConnectAck ack;
    ASSERT_TRUE(net::decode_message(frame->body, ack));

    ASSERT_EQ(ack.status, net::StatusCode::Ok) << ack.detail;
    EXPECT_EQ(ack.codec, 1u) << "Opus 的线上值 = 枚举 1";
    EXPECT_EQ(ack.frame_count, 240u) << "Opus 默认 5 ms @48k";
    EXPECT_EQ(ack.packet_us, 5000u);
    ASSERT_EQ(fixture.streams->size(), 1u);
    EXPECT_EQ(fixture.streams->snapshot().front().key.opus_bitrate_kbps,
        aqua::config::DEFAULT_OPUS_BITRATE_KBPS)
        << "Opus 默认码率来自 aqua::config";
}

// 与会话同 codec、未表态时长：必须沿用**会话实际时长**（会话可能被显式 F 覆盖），
// 不能拿 per-codec 默认值（这里是 PCM 2 ms）把会话几何改掉。
TEST(ControlServerTest, SameCodecWithoutDurationKeepsTheSessionDuration)
{
    ServerFixture fixture;
    // 会话 PCM 5 ms = 240 帧；per-codec PCM 默认仍是 2 ms（96 帧）。
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true,
        /*packet_frames=*/240, audio::MediaCodecKind::Pcm, /*sample_rate=*/48000,
        /*per_stream_duration=*/true));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    net::ConnectRequest request;
    request.client_name = "pcm-session-duration";
    request.desired.codec = 1; // PCM（线上值 = 枚举 +1）：明确表态，非"未表态"
    ASSERT_TRUE(probe.send(request));
    const auto wire = probe.receive();
    ASSERT_FALSE(wire.empty());
    const auto frame = net::split_frame(wire);
    ASSERT_TRUE(frame.has_value());
    net::ConnectAck ack;
    ASSERT_TRUE(net::decode_message(frame->body, ack));

    ASSERT_EQ(ack.status, net::StatusCode::Ok) << ack.detail;
    EXPECT_EQ(ack.codec, 0u);
    EXPECT_EQ(ack.frame_count, 240u) << "会话的 5 ms，不是 PCM 默认 2 ms";
    EXPECT_EQ(ack.packet_us, 5000u);
}

// per_stream_packet_duration = false：帧队列只能供一种帧长，未表态时长必须
// 回落到会话几何；per-codec 默认值不能在这里生效（否则会拒绝本可服务的请求）。
TEST(ControlServerTest, PerCodecDefaultDurationOnlyAppliesWhenPerStreamDurationIsAllowed)
{
    ServerFixture fixture;
    // 会话 PCM 10 ms = 480 帧；若错误地套用 Opus 默认，帧数会与 480 不同而被拒。
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true,
        /*packet_frames=*/480, audio::MediaCodecKind::Pcm, /*sample_rate=*/48000,
        /*per_stream_duration=*/false));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    net::ConnectRequest request;
    request.client_name = "opus-session-duration";
    request.desired.codec = 2; // Opus，未表态时长
    request.desired.encoding = 1; // s16
    ASSERT_TRUE(probe.send(request));
    const auto wire = probe.receive();
    ASSERT_FALSE(wire.empty());
    const auto frame = net::split_frame(wire);
    ASSERT_TRUE(frame.has_value());
    net::ConnectAck ack;
    ASSERT_TRUE(net::decode_message(frame->body, ack));

    ASSERT_EQ(ack.status, net::StatusCode::Ok) << ack.detail;
    EXPECT_EQ(ack.frame_count, 480u) << "会话 10 ms";
    EXPECT_EQ(ack.packet_us, 10000u);
}

// 流表满时，desired 的 join 失败不是终态：acceptable 可能命中一条可复用的已有流。
// 旧实现把失败的 accept() 当终态返回，客户端明明给了合法次选也连不上。
TEST(ControlServerTest, AcceptableFallbackContinuesAfterAJoinFailure)
{
    ServerFixture fixture;
    // 会话 5 ms = 240 帧；只有 1 个流槽位，第一个客户端先占满。
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true,
        /*packet_frames=*/240, audio::MediaCodecKind::Pcm, /*sample_rate=*/48000,
        /*per_stream_duration=*/true, /*max_streams=*/1));
    Probe first(fixture.server->bound_port(), false);
    ASSERT_TRUE(first.connected());
    const auto first_ack = connect_and_wait(first, "first");
    ASSERT_EQ(first_ack.status, net::StatusCode::Ok);
    ASSERT_EQ(fixture.streams->size(), 1u);

    Probe second(fixture.server->bound_port(), false);
    ASSERT_TRUE(second.connected());
    net::ConnectRequest request;
    request.client_name = "second";
    // desired 合法，但需要新流 → 表满；acceptable 回到会话自己的 5 ms → 可复用。
    request.desired.codec = 1; // PCM
    request.desired.encoding = 3; // f32
    request.desired.packet_us = 2000;
    net::WireStreamKey fallback;
    fallback.codec = 1; // PCM
    fallback.encoding = 3;
    fallback.packet_us = 5000;
    request.acceptable.push_back(fallback);

    const auto ack = connect_with(second, request);
    ASSERT_EQ(ack.status, net::StatusCode::Ok) << ack.detail;
    EXPECT_EQ(ack.stream_id, first_ack.stream_id) << "应命中已有的 5 ms 流";
    EXPECT_EQ(ack.frame_count, 240u);
    EXPECT_EQ(ack.packet_us, 5000u);
    EXPECT_EQ(fixture.streams->size(), 1u);
}

// Opus 会话上的 PCM 直通是合法方向：codec 不同不是"不支持"，位深一致即可直通。
// 逐流打包时长开启时还可以用与 Opus 会话不同的 PCM 时长（2 ms = 96 帧）。
TEST(ControlServerTest, PcmFromAnOpusSessionKeepsItsOwnPacketDuration)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true,
        /*packet_frames=*/240, audio::MediaCodecKind::Opus, /*sample_rate=*/48000,
        /*per_stream_duration=*/true));
    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    net::ConnectRequest request;
    request.client_name = "pcm-2ms-from-opus";
    request.desired.codec = 1; // PCM（线上值 = 枚举 +1）
    request.desired.encoding = 3; // f32，与会话一致
    request.desired.packet_us = 2000;
    const auto ack = connect_with(probe, request);

    ASSERT_EQ(ack.status, net::StatusCode::Ok) << ack.detail;
    EXPECT_EQ(ack.codec, 0u);
    EXPECT_EQ(ack.frame_count, 96u) << "PCM 2 ms @48k，与 Opus 会话的 240 帧不同";
    EXPECT_EQ(ack.packet_us, 2000u);
    ASSERT_EQ(fixture.streams->size(), 1u);
    EXPECT_EQ(fixture.streams->snapshot().front().key.codec, aqua::audio::MediaCodecKind::Pcm);
}

// PCM-from-Opus 的真实约束不匹配必须报真实原因（采样率），不能因为 codec 不同
// 就一律 CodecUnsupported。
TEST(ControlServerTest, PcmFromAnOpusSessionReportsTheRealMismatch)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true,
        /*packet_frames=*/240, audio::MediaCodecKind::Opus, /*sample_rate=*/48000,
        /*per_stream_duration=*/true));
    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    net::ConnectRequest request;
    request.client_name = "pcm-wrong-rate";
    request.desired.codec = 1; // PCM
    request.desired.encoding = 3; // f32
    request.desired.sample_rate = 44100; // 与会话 48 kHz 不同
    const auto ack = connect_with(probe, request);

    EXPECT_EQ(ack.status, net::StatusCode::InvalidArgument);
    EXPECT_EQ(ack.reject_reason,
        static_cast<std::uint8_t>(aqua::net::StreamReject::RateUnsupported))
        << ack.detail;
    EXPECT_NE(ack.detail.find("sample rate"), std::string::npos) << ack.detail;
    EXPECT_FALSE(ack.server_can.empty());
    EXPECT_EQ(fixture.streams->size(), 0u);
}

// 逐流打包时长开启时，跨 codec 换时长是合法请求（PCM 5 ms 会话提供 Opus 10 ms 流）。
TEST(ControlServerTest, PerStreamDurationCanChangeAcrossCodecs)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true,
        /*packet_frames=*/240, audio::MediaCodecKind::Pcm, /*sample_rate=*/48000,
        /*per_stream_duration=*/true));
    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    net::ConnectRequest request;
    request.client_name = "opus-10ms-from-pcm-5ms";
    request.desired.codec = 2; // Opus
    request.desired.encoding = 1; // s16（Opus 接受）
    request.desired.packet_us = 10000;
    request.desired.opus_bitrate_kbps = 64;
    const auto ack = connect_with(probe, request);

    ASSERT_EQ(ack.status, net::StatusCode::Ok) << ack.detail;
    EXPECT_EQ(ack.codec, 1u) << "Opus 的线上值 = 枚举 1";
    EXPECT_EQ(ack.frame_count, 480u) << "10 ms @48k";
    EXPECT_EQ(ack.packet_us, 10000u);
    EXPECT_EQ(fixture.streams->size(), 1u);
}

// 线上 codec 值不是 pcm/opus 时必须拒绝，不能按 PCM 处理。
TEST(ControlServerTest, UnknownWireCodecIsRejected)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/true));
    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    net::ConnectRequest request;
    request.client_name = "unknown-codec";
    request.desired.codec = 99;
    request.desired.encoding = 3;
    request.desired.sample_rate = 48000;
    request.desired.channels = 2;
    request.desired.packet_us = 5000;
    const auto ack = connect_with(probe, request);

    EXPECT_EQ(ack.status, net::StatusCode::InvalidArgument);
    EXPECT_EQ(ack.reject_reason,
        static_cast<std::uint8_t>(aqua::net::StreamReject::CodecUnsupported))
        << ack.detail;
    EXPECT_NE(ack.detail.find("unknown codec"), std::string::npos) << ack.detail;
    EXPECT_EQ(fixture.sessions.session_count(), 0u);
    EXPECT_EQ(fixture.streams->size(), 0u);
}

// 半开连接：只发 1 字节、不完成帧头，握手计时器必须主动断链，不能无限占 FD。
TEST(ControlServerTest, PartialHandshakeIsClosedByTimeout)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/false,
        kFrameCount, audio::MediaCodecKind::Pcm, 48000, false, 8,
        std::chrono::milliseconds { 50 }));
    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    const std::array<std::byte, 1> partial { std::byte { 0x41 } };
    ASSERT_TRUE(probe.send_raw(partial));
    EXPECT_TRUE(probe.receive().empty()) << "握手超时应关闭连接（EOF/读失败）";
}

TEST(ControlServerTest, UnknownFrameDoesNotCancelHandshakeTimeout)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/false,
        kFrameCount, audio::MediaCodecKind::Pcm, 48000, false, 8,
        std::chrono::milliseconds { 50 }));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    const auto unknown = net::make_frame(static_cast<net::MessageType>(0x7F), { });
    ASSERT_TRUE(probe.send_raw(unknown));
    ASSERT_FALSE(probe.receive().empty()) << "未知消息必须先收到明确错误";

    const auto started = std::chrono::steady_clock::now();
    EXPECT_TRUE(probe.receive().empty()) << "未完成 Connect 时握手超时仍必须关闭连接";
    EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::milliseconds { 1000 });
}

// 连接上限：达到上限后新 accept 立刻关闭，不能继续消耗 FD/内存。
TEST(ControlServerTest, ConnectionLimitRejectsExtraConnections)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", "", kUdpPort, /*negotiate=*/false,
        kFrameCount, audio::MediaCodecKind::Pcm, 48000, false, 8,
        std::chrono::milliseconds { 0 }, /*max_connections=*/1));
    Probe first(fixture.server->bound_port(), false);
    ASSERT_TRUE(first.connected());
    const auto first_ack = connect_and_wait(first, "first");
    ASSERT_EQ(first_ack.status, net::StatusCode::Ok);

    Probe second(fixture.server->bound_port(), false);
    ASSERT_TRUE(second.connected());
    net::ConnectRequest request;
    request.client_name = "second";
    (void)second.send(request);
    EXPECT_TRUE(second.receive().empty()) << "超限连接不应收到 ConnectAck";
}
