#include "aqua/net/control/control_client.h"
#include "aqua/net/control/control_server.h"

#include <gtest/gtest.h>

#include <future>
#include <memory>
#include <string>
#include <thread>

namespace {

namespace net = aqua::net;
namespace audio = aqua::audio;

struct Fixture {
    aqua::session::SessionManager sessions;
    std::unique_ptr<net::ControlServer> server;
    std::jthread thread;

    ~Fixture()
    {
        if (server) {
            server->shutdown();
        }
        thread = std::jthread { };
    }

    bool start()
    {
        net::ControlServerConfig config;
        config.ipv4 = "127.0.0.1";
        config.tcp_port = 0;
        config.udp_port = 50000;
        config.profile = aqua::session::StreamProfile {
            audio::AudioFormat { audio::AudioEncoding::PCM_F32LE, 2, 48000 },
            audio::MediaCodecKind::Pcm,
            175,
            false,
        };
        server = std::make_unique<net::ControlServer>(sessions, std::move(config));
        if (!server->start().has_value()) {
            server.reset();
            return false;
        }
        thread = std::jthread([this] { server->run(); });
        return true;
    }
};

} // namespace

TEST(ControlClientTest, ConnectDerivesDataPlaneAddressFromControlConnection)
{
    Fixture fixture;
    ASSERT_TRUE(fixture.start());

    net::ControlClient client;
    ASSERT_TRUE(client.connect_to_server("127.0.0.1", fixture.server->bound_port()).has_value());

    const auto result = client.connect("client-probe", net::capability::kOpus);
    ASSERT_TRUE(result.has_value()) << net::control_client_error_name(result.error());
    EXPECT_NE(result->session_id, 0u);
    EXPECT_EQ(result->udp_address, "127.0.0.1"); // 由控制连接推导，不是服务端下发
    EXPECT_EQ(result->udp_port, 50000);
    EXPECT_EQ(result->udp_family, aqua::net::IpFamily::V4);
    EXPECT_EQ(result->frame_count, 175u);
    EXPECT_TRUE(result->audio_format.is_valid());
    EXPECT_EQ(fixture.sessions.session_count(), 1u);

    EXPECT_TRUE(client.disconnect(result->session_id));
    EXPECT_EQ(fixture.sessions.session_count(), 0u);
}

TEST(ControlClientTest, ConnectToClosedPortFails)
{
    // 先占一个端口再释放，得到一个"确定没人监听"的端口号。
    asio::io_context ioc;
    asio::ip::tcp::acceptor probe(ioc, asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
    const auto port = probe.local_endpoint().port();
    probe.close();

    net::ControlClient client;
    const auto connected = client.connect_to_server("127.0.0.1", port);
    EXPECT_FALSE(connected.has_value());
    EXPECT_EQ(connected.error(), net::ControlClientError::ConnectFailed);
}

TEST(ControlClientTest, ConnectRejectsNonLiteralAddress)
{
    net::ControlClient client;
    const auto connected = client.connect_to_server("localhost", 50051);
    EXPECT_FALSE(connected.has_value());
    EXPECT_EQ(connected.error(), net::ControlClientError::InvalidAddress);
}

TEST(ControlClientTest, KeepaliveReportsSessionGone)
{
    Fixture fixture;
    ASSERT_TRUE(fixture.start());

    net::ControlClient client;
    ASSERT_TRUE(client.connect_to_server("127.0.0.1", fixture.server->bound_port()).has_value());
    const auto result = client.connect("client-probe", 0);
    ASSERT_TRUE(result.has_value());

    auto promise = std::make_shared<std::promise<net::ControlClient::KeepaliveStatus>>();
    auto future = promise->get_future();
    client.start_keepalive(result->session_id, std::chrono::milliseconds { 20 },
        [promise](net::ControlClient::KeepaliveStatus status) { promise->set_value(status); });

    // 服务端删掉会话：下一次探活应得到 session_valid=false。
    ASSERT_TRUE(client.disconnect(result->session_id));

    ASSERT_EQ(future.wait_for(std::chrono::seconds { 3 }), std::future_status::ready);
    EXPECT_EQ(future.get(), net::ControlClient::KeepaliveStatus::SessionGone);
    client.stop_keepalive();
}

TEST(ControlClientTest, ARefusedHandshakeMapsToRejected)
{
    // 同一连接上第二次 Connect 会被服务端拒绝（连接已有会话）。客户端必须把
    // 非 OK 的 ConnectAck 映射成 Rejected，而不是当成连接错误或成功。
    // 拒绝的结构化内容（reason/server_can）由控制协议测试单独钉住。
    Fixture fixture;
    ASSERT_TRUE(fixture.start());

    net::ControlClient client;
    ASSERT_TRUE(client.connect_to_server("127.0.0.1", fixture.server->bound_port()).has_value());
    const auto first = client.connect("client-probe", 0);
    ASSERT_TRUE(first.has_value()) << net::control_client_error_name(first.error());

    const auto second = client.connect("client-probe", 0);
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error(), net::ControlClientError::Rejected);
    EXPECT_EQ(fixture.sessions.session_count(), 1u) << "拒绝不应留下第二个会话";
}
