#include "aqua/net/control/control_server.h"

#include <gtest/gtest.h>

#include <asio.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

namespace {

namespace control = aqua::control;
namespace audio = aqua::audio;

constexpr std::uint16_t kUdpPort = 50000;
constexpr std::uint32_t kFrameCount = 175;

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
        const auto wire = control::encode_message(msg);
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
        std::array<std::byte, control::kFrameHeaderBytes> header { };
        std::error_code ec;
        asio::read(socket_, asio::buffer(header.data(), header.size()), ec);
        if (ec) {
            return { };
        }
        const auto parsed = control::parse_header(
            std::span<const std::byte, control::kFrameHeaderBytes>(header.data(), header.size()));
        if (!parsed) {
            return { };
        }
        std::vector<std::byte> frame(control::kFrameHeaderBytes + parsed->body_len);
        std::copy(header.begin(), header.end(), frame.begin());
        if (parsed->body_len != 0) {
            asio::read(socket_,
                asio::buffer(frame.data() + control::kFrameHeaderBytes, parsed->body_len), ec);
            if (ec) {
                return { };
            }
        }
        return frame;
    }

private:
    asio::io_context ioc_;
    asio::ip::tcp::socket socket_;
    bool connected_ = false;
};

struct ServerFixture {
    aqua::session::SessionManager sessions;
    std::unique_ptr<control::ControlServer> server;
    std::jthread thread;

    ~ServerFixture()
    {
        if (server) {
            server->shutdown();
        }
        thread = std::jthread { }; // join
    }

    bool start(std::string ipv4, std::string ipv6, std::uint16_t udp_port = kUdpPort)
    {
        control::ControlServerConfig config;
        config.ipv4 = std::move(ipv4);
        config.ipv6 = std::move(ipv6);
        config.tcp_port = 0; // 内核分配，避免端口冲突
        config.udp_port = udp_port;
        config.profile = aqua::session::StreamProfile {
            audio::AudioFormat { audio::AudioEncoding::PCM_F32LE, 2, 48000 },
            audio::MediaCodecKind::Pcm,
            kFrameCount,
            false,
        };
        server = std::make_unique<control::ControlServer>(sessions, std::move(config));
        if (!server->start().has_value()) {
            server.reset();
            return false;
        }
        thread = std::jthread([this] { server->run(); });
        return true;
    }
};

[[nodiscard]] control::ConnectAck connect_and_wait(Probe& probe, const std::string& name,
    std::uint32_t capabilities = 0)
{
    control::ConnectRequest request;
    request.client_name = name;
    request.capabilities = capabilities;
    if (!probe.send(request)) {
        return { };
    }
    const auto wire = probe.receive();
    if (wire.empty()) {
        return { };
    }
    const auto frame = control::split_frame(wire);
    if (!frame || frame->type != control::MessageType::ConnectAck) {
        return { };
    }
    control::ConnectAck ack;
    if (!control::decode_message(frame->body, ack)) {
        return { };
    }
    return ack;
}

} // namespace

TEST(ControlServerTest, ConnectReturnsSessionAndGeometry)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", ""));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    const auto ack = connect_and_wait(probe, "probe", control::capability::kOpus);

    ASSERT_EQ(ack.status, control::StatusCode::Ok);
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
    ASSERT_EQ(ack.status, control::StatusCode::Ok);
    ASSERT_NE(ack.session_id, 0u);

    control::KeepaliveRequest keepalive;
    keepalive.session_id = ack.session_id;
    ASSERT_TRUE(probe.send(keepalive));
    const auto alive_wire = probe.receive();
    ASSERT_FALSE(alive_wire.empty());
    const auto alive_frame = control::split_frame(alive_wire);
    ASSERT_TRUE(alive_frame.has_value());
    control::KeepaliveAck alive;
    ASSERT_TRUE(control::decode_message(alive_frame->body, alive));
    EXPECT_EQ(alive.status, control::StatusCode::Ok);
    EXPECT_TRUE(alive.session_valid);

    control::DisconnectRequest disconnect;
    disconnect.session_id = ack.session_id;
    ASSERT_TRUE(probe.send(disconnect));
    const auto gone_wire = probe.receive();
    ASSERT_FALSE(gone_wire.empty());
    const auto gone_frame = control::split_frame(gone_wire);
    ASSERT_TRUE(gone_frame.has_value());
    control::DisconnectAck gone;
    ASSERT_TRUE(control::decode_message(gone_frame->body, gone));
    EXPECT_EQ(gone.status, control::StatusCode::Ok);
    EXPECT_EQ(fixture.sessions.session_count(), 0u);

    // 会话已不在：valid=false（客户端应停止，而不是重试）。
    ASSERT_TRUE(probe.send(keepalive));
    const auto invalid_wire = probe.receive();
    ASSERT_FALSE(invalid_wire.empty());
    const auto invalid_frame = control::split_frame(invalid_wire);
    ASSERT_TRUE(invalid_frame.has_value());
    control::KeepaliveAck invalid;
    ASSERT_TRUE(control::decode_message(invalid_frame->body, invalid));
    EXPECT_FALSE(invalid.session_valid);
}

TEST(ControlServerTest, ConnectRejectsEmptyClientName)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", ""));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    const auto ack = connect_and_wait(probe, "");
    EXPECT_EQ(ack.status, control::StatusCode::InvalidArgument);
    EXPECT_EQ(ack.session_id, 0u);
    EXPECT_EQ(fixture.sessions.session_count(), 0u);
}

TEST(ControlServerTest, UnknownMessageTypeIsAnsweredWithError)
{
    ServerFixture fixture;
    ASSERT_TRUE(fixture.start("127.0.0.1", ""));

    Probe probe(fixture.server->bound_port(), false);
    ASSERT_TRUE(probe.connected());
    // 帧头合法、类型未知：服务端应回 Error(InvalidArgument) 而不是断开。
    const auto wire = control::make_frame(static_cast<control::MessageType>(0x7E), { });
    ASSERT_TRUE(probe.send_raw(wire));
    const auto reply_wire = probe.receive();
    ASSERT_FALSE(reply_wire.empty());
    const auto frame = control::split_frame(reply_wire);
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(frame->type, control::MessageType::Error);
    control::ErrorMessage error;
    ASSERT_TRUE(control::decode_message(frame->body, error));
    EXPECT_EQ(error.status, control::StatusCode::InvalidArgument);
}

TEST(ControlServerTest, StartRejectsInvalidConfig)
{
    aqua::session::SessionManager sessions;
    control::ControlServerConfig config;
    config.ipv4 = "127.0.0.1";
    config.udp_port = 0; // 握手下发的数据面端口非法
    config.profile = aqua::session::StreamProfile {
        audio::AudioFormat { audio::AudioEncoding::PCM_F32LE, 2, 48000 },
        audio::MediaCodecKind::Pcm,
        kFrameCount,
        false,
    };
    control::ControlServer server(sessions, config);
    const auto started = server.start();
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), control::ControlError::InvalidConfig);

    // 两族都关：同样非法（没有可服务的地址族）。
    config.ipv4.clear();
    config.udp_port = kUdpPort;
    control::ControlServer empty(sessions, config);
    const auto empty_started = empty.start();
    ASSERT_FALSE(empty_started.has_value());
    EXPECT_EQ(empty_started.error(), control::ControlError::InvalidConfig);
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
    EXPECT_EQ(ack.status, control::StatusCode::Ok);

    // ……而 v4 客户端连同一端口应当被拒（没有 v4 listener，不是"降级接受"）。
    Probe v4(fixture.server->bound_port(), false);
    EXPECT_FALSE(v4.connected());
}
