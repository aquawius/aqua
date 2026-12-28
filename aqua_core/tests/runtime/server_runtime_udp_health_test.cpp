#include "aqua/audio/capture/audio_capture.h"
#include "aqua/net/udp/network_frame.h"
#include "aqua/runtime/server_runtime.h"
#include "support/io_thread.h"
#include "support/runtime_test_access.h"

#include <asio.hpp>
#include <gtest/gtest.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace {

using namespace std::chrono_literals;
using aqua::net::IpFamily;
using aqua::runtime::ServerRuntimeTestAccess;

// 捕获 UDP 健康日志到临时文件，析构时恢复 logger 并删除文件。
// 不能只调用 shutdown_logger()：它只 flush，不会释放文件 sink；后续用例会
// 继续写入同一文件，Windows 上也会因文件仍打开而删除失败。
class ScopedHealthLog final {
public:
    explicit ScopedHealthLog(std::filesystem::path path)
        : path_(std::move(path))
        , previous_(spdlog::default_logger())
    {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
        aqua::init_logger(path_.string());
        aqua::set_log_level(aqua::LogLevel::Info);
    }

    ~ScopedHealthLog()
    {
        aqua::shutdown_logger();
        // spdlog 会把 "aqua_core" logger 缓存在 registry 的 loggers_ map 里；
        // 只恢复 default_logger 不会释放文件 sink（Windows 上文件仍打开、删不掉）。
        spdlog::drop("aqua_core");
        if (previous_) {
            spdlog::set_default_logger(previous_);
        }
        std::error_code ec;
        std::filesystem::remove(path_, ec);
    }

    ScopedHealthLog(const ScopedHealthLog&) = delete;
    ScopedHealthLog& operator=(const ScopedHealthLog&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
    std::shared_ptr<spdlog::logger> previous_;
};

class HealthMockCapture final : public aqua::audio::AudioCapture {
public:
    std::expected<void, aqua::audio::AudioError> start(
        const aqua::audio::AudioCaptureConfig& config,
        aqua::audio::AudioCaptureCallback,
        aqua::audio::AudioCaptureEventCallback,
        aqua::audio::AudioCaptureStateCallback) noexcept override
    {
        info_.format = config.format.value_or(aqua::audio::AudioFormat {
            aqua::audio::AudioEncoding::PCM_S16LE, 1, 48000 });
        info_.frames_per_buffer = 480;
        generation_.store(1, std::memory_order_release);
        running_.store(true, std::memory_order_release);
        return { };
    }

    [[nodiscard]] aqua::audio::AudioCaptureInfo info() const noexcept override { return info_; }
    [[nodiscard]] bool is_running() const noexcept override
    {
        return running_.load(std::memory_order_acquire);
    }
    [[nodiscard]] aqua::audio::StreamGeneration generation() const noexcept override
    {
        return generation_.load(std::memory_order_acquire);
    }
    void stop() noexcept override
    {
        running_.store(false, std::memory_order_release);
        generation_.store(aqua::audio::kNoStreamGeneration, std::memory_order_release);
    }

private:
    aqua::audio::AudioCaptureInfo info_;
    std::atomic<bool> running_ { false };
    std::atomic<aqua::audio::StreamGeneration> generation_ {
        aqua::audio::kNoStreamGeneration
    };
};

template <typename Pred>
bool wait_for(Pred pred, std::chrono::milliseconds timeout = 2s)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(2ms);
    }
    return pred();
}

std::uint16_t find_free_udp_port()
{
    for (int attempt = 0; attempt < 20; ++attempt) {
        asio::io_context io;
        asio::ip::udp::socket v6(io,
            asio::ip::udp::endpoint(asio::ip::address_v6::loopback(), 0));
        const auto port = v6.local_endpoint().port();
        asio::ip::udp::socket v4(io);
        std::error_code ec;
        v4.open(asio::ip::udp::v4(), ec);
        if (!ec) {
            v4.bind(asio::ip::udp::endpoint(asio::ip::address_v4::loopback(), port), ec);
        }
        if (!ec) {
            return port;
        }
    }
    return 0;
}

std::uint16_t find_free_tcp_port()
{
    for (int attempt = 0; attempt < 20; ++attempt) {
        asio::io_context io;
        asio::ip::tcp::acceptor v6(io);
        std::error_code ec;
        v6.open(asio::ip::tcp::v6(), ec);
        if (!ec) {
            v6.set_option(asio::ip::v6_only(true), ec);
        }
        if (!ec) {
            v6.bind(asio::ip::tcp::endpoint(asio::ip::address_v6::loopback(), 0), ec);
        }
        if (ec) {
            continue;
        }
        const auto port = v6.local_endpoint().port();
        asio::ip::tcp::acceptor v4(io);
        v4.open(asio::ip::tcp::v4(), ec);
        if (!ec) {
            v4.bind(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), port), ec);
        }
        if (!ec) {
            return port;
        }
    }
    return 0;
}

void send_heartbeat(asio::ip::udp::socket& sender, const asio::ip::udp::endpoint& endpoint,
    std::uint32_t session_id)
{
    const auto packet = aqua::net::NetworkFrame::heartbeat(session_id).encode();
    std::error_code ec;
    sender.send_to(asio::buffer(packet), endpoint, 0, ec);
    EXPECT_FALSE(ec) << ec.message();
}

TEST(ServerRuntimeUdpHealthTest, DualStackDegradesAndRecoversPerFamily)
{
    const auto udp_port = find_free_udp_port();
    const auto tcp_port = find_free_tcp_port();
    if (udp_port == 0 || tcp_port == 0) {
        GTEST_SKIP() << "dual-stack loopback unavailable";
    }

    asio::io_context io;
    aqua::test::IoThread io_thread(io);
    aqua::runtime::ServerRuntimeConfig cfg;
    cfg.format = aqua::audio::AudioFormat { aqua::audio::AudioEncoding::PCM_S16LE, 1, 48000 };
    cfg.packet_frames = 480;
    cfg.default_pcm_packet_duration_ms = 10.0;
    cfg.allow_opus_connection = false;
    cfg.ipv4 = "127.0.0.1";
    cfg.ipv6 = "::1";
    cfg.udp_port = udp_port;
    cfg.tcp_port = tcp_port;
    cfg.session_timeout = 1h;
    cfg.session_reap_interval = 1h;

    // 先安装日志 logger 再启动 runtime 线程：init_logger 替换 spdlog 默认
    // logger 不是与并发日志读取同步的，必须在任何后台线程写日志前完成。
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto log_path = std::filesystem::current_path()
        / ("aqua_udp_health_" + std::to_string(stamp) + ".log");
    ScopedHealthLog log_file(log_path);

    auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
    ServerRuntimeTestAccess::set_capture(*runtime,
        std::make_unique<aqua::audio::CaptureManager>(
            std::make_unique<HealthMockCapture>(), nullptr));
    ASSERT_TRUE(runtime->start());

    auto& sessions = ServerRuntimeTestAccess::sessions(*runtime);
    auto& udp = ServerRuntimeTestAccess::udp(*runtime);
    const auto v4_id = sessions.create_session(IpFamily::V4);
    const auto v6_id = sessions.create_session(IpFamily::V6);
    ASSERT_TRUE(v4_id.has_value());
    ASSERT_TRUE(v6_id.has_value());

    asio::ip::udp::socket sender4(io, asio::ip::udp::v4());
    asio::ip::udp::socket sender6(io, asio::ip::udp::v6());
    const auto endpoint4 = udp.local_endpoint(IpFamily::V4);
    const auto endpoint6 = udp.local_endpoint(IpFamily::V6);
    ASSERT_NE(endpoint4.port(), 0u);
    ASSERT_NE(endpoint6.port(), 0u);

    auto v4_heartbeats = udp.heartbeat_received(IpFamily::V4);
    send_heartbeat(sender4, endpoint4, *v4_id);
    ASSERT_TRUE(wait_for([&] { return udp.heartbeat_received(IpFamily::V4) > v4_heartbeats; }));

    auto reap = ServerRuntimeTestAccess::make_reap_state(io);
    constexpr auto health_interval = 10ms;
    constexpr int warn_ticks = 300;
    for (int i = 0; i < warn_ticks; ++i) {
        if ((i + 1) % 10 == 0) {
            v4_heartbeats = udp.heartbeat_received(IpFamily::V4);
            send_heartbeat(sender4, endpoint4, *v4_id);
            ASSERT_TRUE(wait_for([&] {
                return udp.heartbeat_received(IpFamily::V4) > v4_heartbeats;
            }));
        }
        ServerRuntimeTestAccess::check_udp_receive_health(*runtime, reap, health_interval);
    }

    auto v6_heartbeats = udp.heartbeat_received(IpFamily::V6);
    send_heartbeat(sender6, endpoint6, *v6_id);
    ASSERT_TRUE(wait_for([&] { return udp.heartbeat_received(IpFamily::V6) > v6_heartbeats; }));
    ServerRuntimeTestAccess::check_udp_receive_health(*runtime, reap, health_interval);

    runtime->stop();
    aqua::shutdown_logger();
    std::ifstream input(log_file.path(), std::ios::binary);
    const std::string content((std::istreambuf_iterator<char>(input)),
        std::istreambuf_iterator<char>());
    input.close();

    EXPECT_NE(content.find("event=server.udp_health state=degraded family=v6"),
        std::string::npos);
    EXPECT_NE(content.find("event=server.udp_health state=recovered family=v6"),
        std::string::npos);
    EXPECT_EQ(content.find("event=server.udp_health state=degraded family=v4"),
        std::string::npos);
}

} // namespace
