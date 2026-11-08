#include "aqua/net/control/control_client.h"
#include "aqua/net/control/control_server.h"

#include <gtest/gtest.h>

#include <future>
#include <memory>
#include <string>
#include <thread>

namespace {

namespace control = aqua::control;
namespace audio = aqua::audio;

struct Fixture {
    aqua::session::SessionManager sessions;
    std::unique_ptr<control::ControlServer> server;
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
        control::ControlServerConfig config;
        config.ipv4 = "127.0.0.1";
        config.tcp_port = 0;
        config.udp_port = 50000;
        config.profile = aqua::session::StreamProfile {
            audio::AudioFormat { audio::AudioEncoding::PCM_F32LE, 2, 48000 },
            audio::MediaCodecKind::Pcm,
            175,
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

} // namespace

TEST(ControlClientTest, ConnectDerivesDataPlaneAddressFromControlConnection)
{
    Fixture fixture;
    ASSERT_TRUE(fixture.start());

    control::ControlClient client;
    ASSERT_TRUE(client.connect_to_server("127.0.0.1", fixture.server->bound_port()).has_value());

    const auto result = client.connect("client-probe", control::capability::kOpus);
    ASSERT_TRUE(result.has_value()) << control::control_client_error_name(result.error());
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

    control::ControlClient client;
    const auto connected = client.connect_to_server("127.0.0.1", port);
    EXPECT_FALSE(connected.has_value());
    EXPECT_EQ(connected.error(), control::ControlClientError::ConnectFailed);
}

TEST(ControlClientTest, ConnectRejectsNonLiteralAddress)
{
    control::ControlClient client;
    const auto connected = client.connect_to_server("localhost", 50051);
    EXPECT_FALSE(connected.has_value());
    EXPECT_EQ(connected.error(), control::ControlClientError::InvalidAddress);
}

TEST(ControlClientTest, KeepaliveReportsSessionGone)
{
    Fixture fixture;
    ASSERT_TRUE(fixture.start());

    control::ControlClient client;
    ASSERT_TRUE(client.connect_to_server("127.0.0.1", fixture.server->bound_port()).has_value());
    const auto result = client.connect("client-probe", 0);
    ASSERT_TRUE(result.has_value());

    auto promise = std::make_shared<std::promise<control::ControlClient::KeepaliveStatus>>();
    auto future = promise->get_future();
    client.start_keepalive(result->session_id, std::chrono::milliseconds { 20 },
        [promise](control::ControlClient::KeepaliveStatus status) { promise->set_value(status); });

    // 服务端删掉会话：下一次探活应得到 session_valid=false。
    ASSERT_TRUE(client.disconnect(result->session_id));

    ASSERT_EQ(future.wait_for(std::chrono::seconds { 3 }), std::future_status::ready);
    EXPECT_EQ(future.get(), control::ControlClient::KeepaliveStatus::SessionGone);
    client.stop_keepalive();
}
