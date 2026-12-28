#include "aqua/logger/logger.h"
#include "aqua/net/control/control_client.h"
#include "aqua/net/control/control_server.h"
#include "aqua/net/control/stream_table.h"

#include <gtest/gtest.h>

#include <atomic>
#include <array>
#include <chrono>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <spdlog/sinks/ostream_sink.h>

namespace {

namespace net = aqua::net;
namespace audio = aqua::audio;

struct Fixture {
    aqua::session::SessionManager sessions;
    // 声明在 server 之前：server 的 config 只保存裸指针，流表必须比它活得久。
    std::optional<net::StreamTable> streams;
    std::unique_ptr<net::ControlServer> server;
    std::jthread thread;

    ~Fixture()
    {
        if (server) {
            server->shutdown();
        }
        thread = std::jthread { };
    }

    // negotiate = true 时启用按客户端编码的流表，Connect 才能按请求的毫秒
    // 打包时长真实协商并回传 wire packet_us。
    bool start(bool negotiate = false)
    {
        net::ControlServerConfig config;
        config.ipv4 = "127.0.0.1";
        config.tcp_port = 0;
        config.udp_port = 50000;
        config.profile = aqua::session::StreamProfile {
            audio::AudioFormat { audio::AudioEncoding::PCM_F32LE, 2, 48000 },
            audio::MediaCodecKind::Pcm,
            175,
        };
        if (negotiate) {
            net::ServerCapabilities capabilities;
            capabilities.per_stream_packet_duration = true;
            streams.emplace(capabilities);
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

// 捕获 core 的结构化日志；析构恢复默认 logger，避免 ASSERT 提前返回时把
// 指向已销毁 ostringstream 的 sink 留给后续用例。
class CapturedLog {
public:
    CapturedLog()
        : sink_(std::make_shared<spdlog::sinks::ostream_sink_mt>(stream_))
        , previous_(spdlog::default_logger())
    {
        auto logger = std::make_shared<spdlog::logger>("control-client-test", sink_);
        logger->set_level(spdlog::level::trace);
        spdlog::set_default_logger(std::move(logger));
    }

    ~CapturedLog() { spdlog::set_default_logger(previous_); }

    [[nodiscard]] std::string str() const { return stream_.str(); }

private:
    std::ostringstream stream_;
    std::shared_ptr<spdlog::sinks::ostream_sink_mt> sink_;
    std::shared_ptr<spdlog::logger> previous_;
};

bool is_valid_utf8(std::string_view text)
{
    std::size_t i = 0;
    while (i < text.size()) {
        const auto byte = static_cast<unsigned char>(text[i]);
        std::size_t continuation_count = 0;
        if (byte <= 0x7F) {
            ++i;
            continue;
        }
        if ((byte & 0xE0u) == 0xC0u) {
            continuation_count = 1;
            if (byte < 0xC2u)
                return false;
        } else if ((byte & 0xF0u) == 0xE0u) {
            continuation_count = 2;
        } else if ((byte & 0xF8u) == 0xF0u) {
            continuation_count = 3;
            if (byte > 0xF4u)
                return false;
        } else {
            return false;
        }
        if (i + continuation_count >= text.size())
            return false;
        for (std::size_t j = 1; j <= continuation_count; ++j) {
            if ((static_cast<unsigned char>(text[i + j]) & 0xC0u) != 0x80u)
                return false;
        }
        const auto second = static_cast<unsigned char>(text[i + 1]);
        if ((byte == 0xE0u && second < 0xA0u) || (byte == 0xEDu && second > 0x9Fu)
            || (byte == 0xF0u && second < 0x90u) || (byte == 0xF4u && second > 0x8Fu)) {
            return false;
        }
        i += continuation_count + 1;
    }
    return true;
}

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

TEST(ControlClientTest, PacketMsPreferenceIsProjectedAtTheWireBoundaryOnly)
{
    // 配置/CLI 口径是毫秒；wire 是微秒。0 = 不表态必须保持 wire 0，
    // 正毫秒只经共享取整公式投影一次。
    EXPECT_EQ(net::wire_packet_us_from_ms(0.0), 0u);
    EXPECT_EQ(net::wire_packet_us_from_ms(2.0), 2000u);
    EXPECT_EQ(net::wire_packet_us_from_ms(2.5), 2500u);
    EXPECT_EQ(net::wire_packet_us_from_ms(5.0), 5000u);
    EXPECT_EQ(net::wire_packet_us_from_ms(10.0), 10000u);
    EXPECT_EQ(net::wire_packet_us_from_ms(100.0), 100000u);
    // 与历史 CLI 逐位一致的四舍五入：2.4999ms -> 2500us。
    EXPECT_EQ(net::wire_packet_us_from_ms(2.4999), 2500u);

    const auto nan = std::numeric_limits<double>::quiet_NaN();
    const auto inf = std::numeric_limits<double>::infinity();
    for (const double bad : { -1.0, 101.0, nan, inf, -inf }) {
        SCOPED_TRACE(bad);
        EXPECT_EQ(net::wire_packet_us_from_ms(bad), std::nullopt)
            << "0 以外的非法毫秒值必须返回 nullopt，由 connect 显式拒绝";
    }
}

TEST(ControlClientTest, ConnectSendsPacketPreferenceInWireMicroseconds)
{
    Fixture fixture;
    ASSERT_TRUE(fixture.start(/*negotiate=*/true));

    net::ControlClient client;
    ASSERT_TRUE(client.connect_to_server("127.0.0.1", fixture.server->bound_port()).has_value());

    net::ControlClient::StreamPreference preference;
    preference.codec = audio::MediaCodecKind::Pcm;
    preference.packet_ms = 2.5;
    const auto result = client.connect("client-probe", net::capability::kOpus, preference);
    ASSERT_TRUE(result.has_value()) << net::control_client_error_name(result.error());
    EXPECT_EQ(result->packet_us, 2500u) << "2.5ms 必须在 wire 上成为 2500us";
    EXPECT_EQ(result->frame_count, 120u) << "48kHz 上 2.5ms = 120 帧";
    EXPECT_TRUE(client.disconnect(result->session_id));
}

TEST(ControlClientTest, ConnectResultRejectsPacketDurationThatConflictsWithProfile)
{
    net::ConnectResult result;
    result.session_id = 1;
    result.udp_address = "127.0.0.1";
    result.udp_port = 50000;
    result.udp_family = aqua::net::IpFamily::V4;
    result.audio_format = audio::AudioFormat { audio::AudioEncoding::PCM_F32LE, 2, 48000 };
    result.codec = audio::MediaCodecKind::Pcm;
    result.frame_count = 96; // 2 ms @48 kHz

    result.packet_us = 2000;
    EXPECT_TRUE(result.is_valid());
    result.packet_us = 0; // 旧的非协商路径允许未填写
    EXPECT_TRUE(result.is_valid());
    result.packet_us = 10000;
    EXPECT_FALSE(result.is_valid()) << "ACK 的 packet_us 必须与 F/rate 同源";
}

TEST(ControlClientTest, ConnectRejectsInvalidPacketPreferenceBeforeIo)
{
    // 非法偏好必须在发 Connect 之前被拒绝；这里刻意不连服务端，也能拿到
    // InvalidPreference 而不是 IoFailed，证明校验发生在 wire 转换点。
    const auto nan = std::numeric_limits<double>::quiet_NaN();
    const auto inf = std::numeric_limits<double>::infinity();
    for (const double bad : { -1.0, 101.0, nan, inf }) {
        SCOPED_TRACE(bad);
        net::ControlClient client;
        net::ControlClient::StreamPreference preference;
        preference.packet_ms = bad;
        const auto result = client.connect("client-probe", 0, preference);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error(), net::ControlClientError::InvalidPreference);
    }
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

TEST(ControlClientTest, ConnectFailureLogUsesNormalizedAsioSystemError)
{
    // 先占一个端口再释放，得到一个"确定没人监听"的端口号。不同 Windows 网络栈
    // 可能立即 refuse，也可能由客户端 deadline 先触发 asio::error::timed_out；
    // 因此不断言具体错误码，直接验证最终日志字段的 UTF-8 契约。
    asio::io_context ioc;
    asio::ip::tcp::acceptor probe(ioc,
        asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
    const auto port = probe.local_endpoint().port();
    probe.close();

    CapturedLog log;
    net::ControlClient client;
    const auto connected = client.connect_to_server("127.0.0.1", port);
    EXPECT_FALSE(connected.has_value());
    EXPECT_EQ(connected.error(), net::ControlClientError::ConnectFailed);

    const auto output = log.str();
    const auto field = output.find("err=\"");
    ASSERT_NE(field, std::string::npos) << output;
    const auto begin = field + std::string_view("err=\"").size();
    const auto end = output.find('"', begin);
    ASSERT_NE(end, std::string::npos) << output;
    const auto message = std::string_view(output).substr(begin, end - begin);
    EXPECT_TRUE(is_valid_utf8(message)) << output;
#ifdef _WIN32
    if (::GetACP() == 936) {
        EXPECT_NE(message.find("连接"), std::string::npos)
            << "Simplified-Chinese Windows must log a real Chinese system message";
    }
#endif
}

TEST(ControlClientTest, ConnectRejectsNonLiteralAddress)
{
    net::ControlClient client;
    const auto connected = client.connect_to_server("localhost", 50051);
    EXPECT_FALSE(connected.has_value());
    EXPECT_EQ(connected.error(), net::ControlClientError::InvalidAddress);
}

TEST(ControlClientTest, BracketedIpv6LiteralIsNotRejectedAsAnInvalidAddress)
{
    // 校验入口 validate_client_endpoint 走 parse_ip_address，它会剥掉可选的方括号。
    // 连接期若仍用 make_address，用户输入的 "[::1]" 会通过校验却报"服务器地址无效"——
    // 报错与输入自相矛盾，CLI/GUI/C API 三条入口都受影响。
    // 端口 1 上不会有人监听，但地址本身必须被接受：结果不能是 InvalidAddress。
    net::ControlClient client;
    const auto connected = client.connect_to_server("[::1]", 1);
    ASSERT_FALSE(connected.has_value());
    EXPECT_NE(connected.error(), net::ControlClientError::InvalidAddress);
}

TEST(ControlClientTest, CloseReleasesControlSocket)
{
    Fixture fixture;
    ASSERT_TRUE(fixture.start());

    net::ControlClient client;
    ASSERT_TRUE(client.connect_to_server("127.0.0.1", fixture.server->bound_port()).has_value());
    ASSERT_TRUE(client.is_connected());
    client.close();
    EXPECT_FALSE(client.is_connected());
    client.close();
    EXPECT_FALSE(client.is_connected());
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

    // 服务端 reaper 删掉会话（连接仍持有自己的 session_id）：下一次探活应得到
    // session_valid=false。不能用客户端 Disconnect 模拟——那会同时清空连接归属，
    // 让后续 Keepalive 走越权拒绝（InvalidArgument→TransportDead），测不到 SessionGone。
    ASSERT_TRUE(fixture.sessions.remove_session(result->session_id).has_value());

    ASSERT_EQ(future.wait_for(std::chrono::seconds { 3 }), std::future_status::ready);
    EXPECT_EQ(future.get(), net::ControlClient::KeepaliveStatus::SessionGone);
    client.stop_keepalive();
}

TEST(ControlClientTest, CleanDisconnectStillSentAfterStopKeepalive)
{
    Fixture fixture;
    ASSERT_TRUE(fixture.start());

    net::ControlClient client;
    ASSERT_TRUE(client.connect_to_server("127.0.0.1", fixture.server->bound_port()).has_value());
    const auto result = client.connect("client-clean-stop", 0);
    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(fixture.sessions.session_count(), 1u);

    client.start_keepalive(result->session_id, std::chrono::milliseconds { 20 },
        [](net::ControlClient::KeepaliveStatus) { });
    client.stop_keepalive();

    // 4052625a：stop_keepalive 的 abort 只用于中断在途探活等待，不是"连接已死"
    // 锁存；不清掉的话其后所有 request（含干净 stop 的 best-effort Disconnect）
    // 都会在 write_all_deadline 里失败，服务端只能等 reaper 超时删会话。
    EXPECT_TRUE(client.disconnect(result->session_id))
        << "stop_keepalive 之后的干净 Disconnect 必须仍能发出";
    EXPECT_EQ(fixture.sessions.session_count(), 0u)
        << "Disconnect 应让服务端即时删会话，而不是等 reaper";
}

TEST(ControlClientTest, StopKeepaliveInterruptsPendingReplyRead)
{
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor(io,
        asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
    ASSERT_TRUE(acceptor.is_open());
    acceptor.listen();
    acceptor.non_blocking(true);
    asio::ip::tcp::socket peer(io);
    std::atomic<bool> request_seen { false };
    std::jthread server([&](std::stop_token stop) {
        std::error_code ec;
        while (!stop.stop_requested()) {
            acceptor.accept(peer, ec);
            if (ec == asio::error::would_block || ec == asio::error::try_again) {
                std::this_thread::sleep_for(std::chrono::milliseconds { 5 });
                continue;
            }
            if (ec) {
                return;
            }
            break;
        }
        if (stop.stop_requested()) {
            return;
        }
        peer.non_blocking(true, ec);
        if (ec) {
            return;
        }
        std::array<std::byte, 10> request { };
        std::size_t done = 0;
        while (done < request.size() && !stop.stop_requested()) {
            const auto n = peer.read_some(asio::buffer(request.data() + done, request.size() - done), ec);
            if (ec == asio::error::would_block || ec == asio::error::try_again) {
                std::this_thread::sleep_for(std::chrono::milliseconds { 5 });
                continue;
            }
            if (ec || n == 0) {
                return;
            }
            done += n;
        }
        if (done == request.size()) {
            request_seen.store(true, std::memory_order_release);
        }
        // 故意不回复，直到测试停止服务器。
        while (!stop.stop_requested()) {
            std::this_thread::sleep_for(std::chrono::milliseconds { 5 });
        }
    });

    net::ControlClient client;
    ASSERT_TRUE(client.connect_to_server("127.0.0.1", acceptor.local_endpoint().port()).has_value());
    client.start_keepalive(1, std::chrono::milliseconds { 1 },
        [](net::ControlClient::KeepaliveStatus) { });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds { 2 };
    while (!request_seen.load(std::memory_order_acquire)
        && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds { 5 });
    }
    EXPECT_TRUE(request_seen.load(std::memory_order_acquire));

    const auto before_stop = std::chrono::steady_clock::now();
    client.stop_keepalive();
    const auto elapsed = std::chrono::steady_clock::now() - before_stop;
    EXPECT_LT(elapsed, std::chrono::milliseconds { 500 })
        << "stop must interrupt a pending reply without waiting for the 2s IO timeout";
    client.close();
    server.request_stop();
    server.join();
}

TEST(ControlClientTest, KeepaliveStartAndStopAreSafeUnderConcurrency)
{
    net::ControlClient client;
    constexpr int worker_count = 4;
    constexpr int iterations = 64;
    std::atomic<int> ready { 0 };
    std::atomic<bool> go { false };
    std::atomic<int> failures { 0 };
    std::vector<std::jthread> workers;
    workers.reserve(worker_count);

    for (int i = 0; i < worker_count; ++i) {
        workers.emplace_back([&, i] {
            ready.fetch_add(1, std::memory_order_release);
            while (!go.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            try {
                for (int n = 0; n < iterations; ++n) {
                    if ((i + n) % 2 == 0) {
                        client.start_keepalive(1, std::chrono::hours { 1 },
                            [](net::ControlClient::KeepaliveStatus) { });
                    } else {
                        client.stop_keepalive();
                    }
                }
            } catch (...) {
                failures.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    while (ready.load(std::memory_order_acquire) != worker_count) {
        std::this_thread::yield();
    }
    go.store(true, std::memory_order_release);
    workers.clear();
    client.stop_keepalive();
    EXPECT_EQ(failures.load(), 0);
}

TEST(ControlClientTest, KeepaliveHandlerReentrantStartStopCannotDeadlock)
{
    Fixture fixture;
    ASSERT_TRUE(fixture.start());

    net::ControlClient client;
    ASSERT_TRUE(client.connect_to_server("127.0.0.1", fixture.server->bound_port()).has_value());
    const auto result = client.connect("client-probe", 0);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(client.disconnect(result->session_id));

    auto promise = std::make_shared<std::promise<void>>();
    auto future = promise->get_future();
    client.start_keepalive(result->session_id, std::chrono::milliseconds { 20 },
        [&, promise](net::ControlClient::KeepaliveStatus) {
            client.start_keepalive(result->session_id, std::chrono::milliseconds { 20 },
                [](net::ControlClient::KeepaliveStatus) { });
            client.stop_keepalive();
            promise->set_value();
        });

    ASSERT_EQ(future.wait_for(std::chrono::seconds { 3 }), std::future_status::ready);
    client.stop_keepalive();
}

TEST(ControlClientTest, ExternalStopWaitsForActiveKeepaliveHandler)
{
    Fixture fixture;
    ASSERT_TRUE(fixture.start());

    net::ControlClient client;
    ASSERT_TRUE(client.connect_to_server("127.0.0.1", fixture.server->bound_port()).has_value());
    const auto result = client.connect("client-probe", 0);
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(client.disconnect(result->session_id));

    auto entered = std::make_shared<std::promise<void>>();
    auto entered_future = entered->get_future();
    auto release = std::make_shared<std::promise<void>>();
    auto release_future = release->get_future();
    client.start_keepalive(result->session_id, std::chrono::milliseconds { 20 },
        [entered, release_future = std::move(release_future)](net::ControlClient::KeepaliveStatus) mutable {
            entered->set_value();
            release_future.wait();
        });
    ASSERT_EQ(entered_future.wait_for(std::chrono::seconds { 3 }), std::future_status::ready);

    std::atomic<bool> stop_returned { false };
    std::jthread stopper([&] {
        client.stop_keepalive();
        stop_returned.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds { 50 });
    EXPECT_FALSE(stop_returned.load(std::memory_order_acquire));
    release->set_value();
    stopper.join();
    EXPECT_TRUE(stop_returned.load(std::memory_order_acquire));
}

TEST(ControlClientTest, ThrowingSystemErrorHandlerIsNormalizedAndCannotEscapeWorkerThread)
{
#ifdef _WIN32
    const std::system_error error(WSAEADDRINUSE, std::system_category(), "ignored narrow message");
#else
    const std::system_error error(
        std::make_error_code(std::errc::address_in_use), "ignored narrow message");
#endif
    const auto expected = aqua::format_exception_message(error);
    // CapturedLog 必须在 Fixture 之前构造、之后析构：spdlog 的
    // set_default_logger 与并发日志读取不安全，换成捕获 logger 时不能有
    // server 线程仍在写日志。
    CapturedLog log;
    {
        Fixture fixture;
        ASSERT_TRUE(fixture.start());
        {
            net::ControlClient client;
            ASSERT_TRUE(client.connect_to_server("127.0.0.1", fixture.server->bound_port()).has_value());
            const auto result = client.connect("client-probe", 0);
            ASSERT_TRUE(result.has_value());
            ASSERT_TRUE(client.disconnect(result->session_id));

            auto promise = std::make_shared<std::promise<void>>();
            auto future = promise->get_future();
            client.start_keepalive(result->session_id, std::chrono::milliseconds { 20 },
                [promise, error](net::ControlClient::KeepaliveStatus) mutable {
                    promise->set_value();
                    throw error;
                });

            ASSERT_EQ(future.wait_for(std::chrono::seconds { 3 }), std::future_status::ready);
            // 离开作用域后 jthread 成员析构会 join；此时读取捕获流才没有数据竞争。
        }
    }

    const auto output = log.str();
    EXPECT_NE(output.find("event=control.keepalive_handler_failed"), std::string::npos) << output;
    EXPECT_NE(output.find("err=\"" + aqua::log_quote(expected) + "\""), std::string::npos)
        << output;
    EXPECT_EQ(output.find("ignored narrow message"), std::string::npos)
        << "std::system_error must be rendered from its code, not its raw what()";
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
    const auto rejection = client.last_rejection();
    EXPECT_EQ(rejection.reason, net::StreamReject::None);
    EXPECT_FALSE(rejection.detail.empty()) << "拒绝的 detail 必须留给上层生成短错误文案";
    EXPECT_EQ(fixture.sessions.session_count(), 1u) << "拒绝不应留下第二个会话";
}
