// 固定毫秒 target（--fixed-target-ms）在真实 ClientRuntime 里的边界行为。
//
// 本文件驱动**真实 ClientRuntime**：真实 SessionManager + ControlServer + UdpServer、
// 真实 UDP 推流（recv strand / SSRC pinning / 组装全在生产路径）、mock manual
// backend 确定性驱动播放（fixture 范式同 client_runtime_ah_diag_test.cpp）。
//
// 钉住三件事：
//   1. fixed_ms 在会话几何边界解析成 slots_for_ms_ceil(fixed_ms) 槽：initial/prefill/
//      reset 都用这个槽数，init_target_ms/target_ms 显示解析后的固定值；
//   2. 固定模式完全不跑自适应评估（target_generation/target_changes/event_eval 恒 0，
//      playout_decision.adaptive=false）；被忽略的 startup target 与 test-only 强制槽
//      钩子不会生效；
//   3. 旧布尔（C ABI `jb_fixed_target != 0` 的映射）仍是历史固定 4 槽，不是毫秒映射；
//      固定值低于几何地板只 warn、不拒绝、不抬升。
//
// 日志行本身不可断言（spdlog sink 是全局的），warn 的判定输入由 Core 纯函数
// （resolve_playout_target_mode / resolve_playout_fixed_target_geometry）在
// client_runtime_config_test.cpp 里覆盖；这里覆盖运行期落点。

#include "aqua/runtime/client_runtime.h"

#include "aqua/audio/devices/audio_device.h"
#include "aqua/audio/playback/audio_playback.h"
#include "aqua/audio/playback/playback_manager.h"
#include "aqua/audio/playback/playout/playout_controller.h"
#include "aqua/logger/logger.h"
#include "aqua/net/control/control_server.h"
#include "aqua/net/udp/network_frame.h"
#include "aqua/net/udp/udp_server.h"
#include "aqua/session/session_manager.h"
#include "aqua/session/stream_profile.h"

#include "support/io_thread.h"

#include <asio.hpp>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace audio = aqua::audio;
namespace net = aqua::net;
namespace runtime = aqua::runtime;
using aqua::test::IoThread;
using namespace std::chrono_literals;

// 会话几何：PCM_S16LE mono 48kHz F=480（10ms 槽，960B payload，单 datagram）。
constexpr std::uint32_t kF = 480;
constexpr std::uint32_t kRate = 48000;
constexpr std::uint32_t kPayloadBytes = kF * 2;
constexpr std::uint32_t kSsrc = 0x5A5A5A5Au;
constexpr std::uint32_t kCapacitySlots = 30; // 显式窗口，不依赖 ms 推导

std::uint64_t now_ns()
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

template <typename Pred>
bool wait_for(Pred pred, std::chrono::milliseconds timeout = 5000ms)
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

std::vector<std::byte> audio_payload()
{
    return std::vector<std::byte>(kPayloadBytes, std::byte { 0x2A });
}

// manual only mock backend：测试线程手动 invoke_callback，确定性时序。
class ManualMockPlayback final : public audio::AudioPlayback {
public:
    ~ManualMockPlayback() override { stop(); }

    std::expected<void, audio::AudioError> start(const audio::AudioPlaybackConfig& config,
        audio::AudioPlaybackCallback callback,
        audio::AudioPlaybackEventCallback event_callback) noexcept override
    {
        if (running_.load(std::memory_order_acquire)) {
            return std::unexpected(audio::AudioError::AlreadyRunning);
        }
        if (!callback) {
            return std::unexpected(audio::AudioError::InvalidArgument);
        }
        config_ = config;
        callback_ = std::move(callback);
        event_callback_ = std::move(event_callback);
        output_.assign(static_cast<std::size_t>(kF) * config.format.frame_bytes(),
            std::byte { 0 });
        generation_.store(generation_counter_.fetch_add(1, std::memory_order_acq_rel) + 1,
            std::memory_order_release);
        running_.store(true, std::memory_order_release);
        return { };
    }

    [[nodiscard]] bool is_running() const noexcept override
    {
        return running_.load(std::memory_order_acquire);
    }

    [[nodiscard]] audio::StreamGeneration generation() const noexcept override
    {
        return generation_.load(std::memory_order_acquire);
    }

    [[nodiscard]] audio::AudioStreamInfo stream_info() const noexcept override
    {
        if (!running_.load(std::memory_order_acquire)) {
            return { };
        }
        audio::AudioStreamInfo info;
        info.backend = audio::AudioStreamInfo::Backend::Wasapi;
        info.sample_rate = config_.format.sample_rate;
        info.channels = config_.format.channels;
        info.performance_mode = audio::AudioStreamInfo::kPerformanceNone;
        info.frames_per_burst = kF;
        info.buffer_capacity_frames = kF;
        info.device_id = audio::AudioDeviceId("mock-default");
        return info;
    }

    void stop() noexcept override
    {
        running_.store(false, std::memory_order_release);
        generation_.store(audio::kNoStreamGeneration, std::memory_order_release);
        callback_ = nullptr;
        event_callback_ = nullptr;
    }

    std::uint32_t invoke_callback() noexcept
    {
        if (!callback_) {
            return 0;
        }
        return callback_(std::span<std::byte>(output_));
    }

private:
    audio::AudioPlaybackConfig config_;
    audio::AudioPlaybackCallback callback_;
    audio::AudioPlaybackEventCallback event_callback_;
    std::vector<std::byte> output_;
    std::atomic<bool> running_ { false };
    std::atomic<audio::StreamGeneration> generation_counter_ { audio::kNoStreamGeneration };
    std::atomic<audio::StreamGeneration> generation_ { audio::kNoStreamGeneration };
};

// 真实服务端 fixture（同 ah_diag / resync_resilience）。packet_frames 可参数化：
// 3.6458ms 槽（F=175）用来构造"解析期按毫秒容量通过、连接期按实际槽几何越界"的场景。
struct FixedTargetServerFixture {
    std::shared_ptr<aqua::session::SessionManager> sessions
        = std::make_shared<aqua::session::SessionManager>();
    asio::io_context io;
    net::UdpServer udp { io, sessions };
    std::unique_ptr<net::ControlServer> control;
    std::jthread control_thread;
    std::optional<IoThread> io_thread;
    std::uint16_t tcp_port = 0;
    std::uint32_t packet_frames = kF;

    bool start(std::uint32_t frames = kF)
    {
        packet_frames = frames;
        if (!udp.bind("127.0.0.1", 0).has_value()) {
            return false;
        }
        if (!udp.start().has_value()) {
            return false;
        }
        net::ControlServerConfig cfg;
        cfg.ipv4 = "127.0.0.1";
        cfg.tcp_port = 0;
        cfg.udp_port = udp.local_endpoint().port();
        cfg.profile = aqua::session::StreamProfile {
            audio::AudioFormat { audio::AudioEncoding::PCM_S16LE, 1, kRate },
            audio::MediaCodecKind::Pcm,
            packet_frames,
            false,
        };
        control = std::make_unique<net::ControlServer>(*sessions, std::move(cfg));
        if (!control->start().has_value()) {
            control.reset();
            return false;
        }
        control_thread = std::jthread([this] { control->run(); });
        io_thread.emplace(io);
        tcp_port = control->bound_port();
        return true;
    }

    ~FixedTargetServerFixture()
    {
        if (control) {
            control->shutdown();
        }
        control_thread = std::jthread { };
        control.reset();
        udp.stop();
        io_thread.reset();
    }
};

runtime::ClientRuntimeConfig make_runtime_config(std::uint16_t port)
{
    runtime::ClientRuntimeConfig cfg;
    cfg.server_ip = "127.0.0.1";
    cfg.server_port = port;
    cfg.client_name = "fixed-target-test";
    cfg.heartbeat_handshake_interval = 50ms;
    cfg.playout_capacity_slots = kCapacitySlots;
    // 确定性回调几何：480 帧/拍 → 几何地板 3 槽（10ms 槽 + 粗槽追加 1）。
    cfg.playback.frames_per_buffer = kF;
    return cfg;
}

bool broadcast_audio(FixedTargetServerFixture& fixture, std::uint16_t seq, std::uint32_t ts)
{
    const auto payload = audio_payload();
    const auto frame = net::NetworkFrame::audio(seq, ts, kSsrc,
        std::span<const std::byte>(payload));
    auto wire = std::make_shared<const std::vector<std::byte>>(frame.encode());
    const auto sent = fixture.udp.broadcast(std::move(wire));
    return sent.has_value() && *sent > 0;
}

bool drive_to_content(ManualMockPlayback& mock, audio::PlayoutController& store,
    int max_beats = 40)
{
    for (int i = 0; i < max_beats; ++i) {
        mock.invoke_callback();
        if (store.state() == audio::PlayoutState::Content) {
            return true;
        }
    }
    return store.state() == audio::PlayoutState::Content;
}

// ---- ① 固定 40ms：几何边界解析成 4 槽（ceil），全链路不跑自适应评估 ----
TEST(ClientRuntimeFixedTargetTest, PollControlReturnsStopDegradedForHeartbeatFailure)
{
    FixedTargetServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto mock_owned = std::make_unique<ManualMockPlayback>();
    auto cfg = make_runtime_config(fixture.tcp_port);
    cfg.heartbeat_handshake_interval = 10ms;
    runtime::ClientRuntime rt(fixture.io, cfg);
    rt.set_test_playback(std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    // 不建立 UDP association：握手 miss 会锁存 heartbeat_failed，且没有可用的
    // UDP 会话。poll_control 必须直接返回 StopDegraded（异步初始化失败与 miss
    // 失败共用该锁存信号）。
    fixture.udp.stop();
    ASSERT_TRUE(rt.start());
    ASSERT_TRUE(wait_for([&] { return rt.udp_heartbeat_failed(); }, 2000ms));
    EXPECT_EQ(rt.poll_control(), runtime::ClientRuntime::ControlPoll::StopDegraded);
    EXPECT_EQ(rt.state(), runtime::RuntimeState::Degraded);
    rt.stop();
}

TEST(ClientRuntimeFixedTargetTest, FixedTargetMsResolvesAtGeometryAndSkipsAdaptiveEvaluation)
{
    FixedTargetServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto mock_owned = std::make_unique<ManualMockPlayback>();
    auto* mock = mock_owned.get();
    auto cfg = make_runtime_config(fixture.tcp_port);
    cfg.playout_fixed_target_ms = 40.0; // 10ms 槽 → 4 槽；高于几何地板 3
    runtime::ClientRuntime rt(fixture.io, cfg);
    rt.set_test_playback(std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    ASSERT_TRUE(rt.start());
    auto* store = rt.test_playout_controller();
    ASSERT_NE(store, nullptr);
    ASSERT_TRUE(wait_for([&] { return rt.heartbeat_ack_count() >= 1; }));

    // 连接期解析：initial target = ceil(40ms / 10ms) = 4 槽，且槽数作为权威值进入策略。
    ASSERT_EQ(store->target_slots(), 4u);
    ASSERT_EQ(store->policy().config().fixed_initial_target_slots, 4u);
    EXPECT_DOUBLE_EQ(store->policy().config().initial_target_ms, 40.0);
    EXPECT_EQ(store->policy().config().initial_target_slots(store->packet_ms()), 4u)
        << "ms→槽必须直接命中固定槽数，不得浮点往返漂移";

    // 推 8 槽：prefill 门槛 = 固定 4 槽；开播落点 = 固定槽数。
    for (std::uint32_t s = 0; s < 8; ++s) {
        ASSERT_TRUE(broadcast_audio(fixture, static_cast<std::uint16_t>(s), s * kF));
    }
    ASSERT_TRUE(wait_for([&] { return store->frontier() >= 7; }));
    ASSERT_TRUE(drive_to_content(*mock, *store));

    auto snap = rt.take_diagnostics_snapshot();
    EXPECT_EQ(snap.playout.target_slots, 4u);
    EXPECT_DOUBLE_EQ(snap.playout.target_ms, 40.0);
    EXPECT_DOUBLE_EQ(snap.playout.init_target_ms, 40.0) << "init_target_ms = 解析后的固定值";
    EXPECT_FALSE(snap.playout_decision.adaptive) << "固定模式必须报告 adaptive=false";
    EXPECT_DOUBLE_EQ(snap.playout_decision.fixed_target_ms, 40.0);
    EXPECT_EQ(snap.playout_decision.geometric_floor_slots, 3u);

    // 再灌更多包并驱动多拍：若 update_target 被调用，clean 链路的第一次评估会把
    // T 从 4 槽降到地面（generation 变化）。固定模式必须一个都不发生。
    for (std::uint32_t s = 8; s < 40; ++s) {
        ASSERT_TRUE(broadcast_audio(fixture, static_cast<std::uint16_t>(s), s * kF));
    }
    ASSERT_TRUE(wait_for([&] { return store->frontier() >= 39; }));
    for (int i = 0; i < 20; ++i) {
        mock->invoke_callback();
    }
    EXPECT_EQ(store->target_slots(), 4u) << "固定 target 不随实测抖动/地板变化";
    EXPECT_EQ(store->target_generation(), 0u) << "自适应评估从未运行（无实际 T 变更）";
    EXPECT_EQ(store->target_changes(), 0u) << "涨/跌/forced 动作计数必须为 0";
    EXPECT_EQ(store->event_eval_count(), 0u) << "stall 事件触发评估不得运行";
    // 直接探针：update_target() 在早退之前就会记录 observe-only 快照（lead/deficit/
    // saturation/conceal）。固定模式不调用它，所以这些记录点必须停在 0——这比"T 没变"
    // 更直接（T 不变也可能只是评估拍还没到）。
    EXPECT_EQ(store->obs_lead_frames(), 0u) << "update_target 不得被调用";
    EXPECT_EQ(store->obs_late_deficit(), 0);
    EXPECT_EQ(store->obs_rate_saturated(), 0u);
    EXPECT_EQ(store->obs_conceal_loss_slots(), 0u);

    snap = rt.take_diagnostics_snapshot();
    EXPECT_EQ(snap.playout.target_slots, 4u);
    EXPECT_EQ(snap.playout_decision.geometric_floor_slots, 3u);

    rt.stop();
}

// ---- ② 旧布尔（C ABI jb_fixed_target != 0 的映射）仍是历史固定 4 槽 ----
// C API 只把 jb_fixed_target 映射成 playout_adaptive_target，不写毫秒字段；
// 这条路径必须与 P4 之前逐位一致（4 槽起步，不是 ceil(某个 ms)）。
TEST(ClientRuntimeFixedTargetTest, LegacyFixedBoolStillStartsAtFourSlots)
{
    FixedTargetServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto mock_owned = std::make_unique<ManualMockPlayback>();
    auto cfg = make_runtime_config(fixture.tcp_port);
    cfg.playout_adaptive_target = false; // == jb_fixed_target != 0
    cfg.playout_fixed_target_ms = 0.0;
    runtime::ClientRuntime rt(fixture.io, cfg);
    rt.set_test_playback(std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    ASSERT_TRUE(rt.start());
    auto* store = rt.test_playout_controller();
    ASSERT_NE(store, nullptr);
    ASSERT_TRUE(wait_for([&] { return rt.heartbeat_ack_count() >= 1; }));

    EXPECT_EQ(store->target_slots(), 4u) << "C ABI 固定模式仍是 4 槽";
    EXPECT_EQ(store->policy().config().fixed_initial_target_slots, 0u)
        << "旧路径不写固定槽数覆盖，保持历史 initial_target_ms 路径";
    const auto snap = rt.take_diagnostics_snapshot();
    EXPECT_FALSE(snap.playout_decision.adaptive);
    EXPECT_DOUBLE_EQ(snap.playout_decision.fixed_target_ms, 0.0)
        << "旧布尔固定模式没有毫秒值（不是映射）";

    rt.stop();
}

// ---- ③ 固定值低于几何地板：只 warn，不拒绝、不抬升；被忽略的旋钮不生效 ----
TEST(ClientRuntimeFixedTargetTest, FixedTargetBelowFloorIsKeptAndIgnoredKnobsAreInert)
{
    FixedTargetServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto mock_owned = std::make_unique<ManualMockPlayback>();
    auto cfg = make_runtime_config(fixture.tcp_port);
    cfg.playout_fixed_target_ms = 20.0; // 2 槽 < 几何地板 3 槽
    // 固定模式下这两个显式旋钮都不会生效：start 只 warn，不得拒绝。
    cfg.startup_target_explicit = true;
    cfg.playout_startup_target_ms = 22.0;
    cfg.playout_test_force_target_slots = 20;
    runtime::ClientRuntime rt(fixture.io, cfg);
    rt.set_test_playback(std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));

    // 日志捕获（once per process；gtest_discover_tests 每个 TEST 独立进程）：
    // 三条 warn 的**发射**本身是行为的一部分——显式配置不能被静默忽略。
    const auto log_path
        = (std::filesystem::current_path() / "aqua_fixed_target_warn.log").string();
    std::error_code ec;
    std::filesystem::remove(log_path, ec);
    aqua::init_logger(log_path);
    aqua::set_log_level(aqua::LogLevel::Warn);

    ASSERT_TRUE(rt.start()) << "低于几何地板只警告，不得拒绝启动";
    auto* store = rt.test_playout_controller();
    ASSERT_NE(store, nullptr);
    ASSERT_TRUE(wait_for([&] { return rt.heartbeat_ack_count() >= 1; }));

    // 固定值不被几何地板抬起（也不被 startup target 抬高）。
    EXPECT_EQ(store->target_slots(), 2u) << "固定就是固定：低于地板也不抬升";
    const auto snap = rt.take_diagnostics_snapshot();
    EXPECT_EQ(snap.playout_decision.geometric_floor_slots, 3u);
    EXPECT_EQ(snap.playout.target_slots, 2u);
    EXPECT_FALSE(snap.playout_decision.adaptive);
    EXPECT_DOUBLE_EQ(snap.playout_decision.fixed_target_ms, 20.0);

    // test-only 强制槽钩子：评估不运行，所以钩子（在 update_target 内）恒不生效。
    EXPECT_EQ(store->target_slots(), 2u) << "强制槽钩子在固定模式下必须 inert";
    EXPECT_EQ(store->target_generation(), 0u);

    {
        std::ifstream in(log_path, std::ios::binary);
        ASSERT_TRUE(in.good()) << "log file was not created: " << log_path;
        const std::string content(
            (std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        EXPECT_NE(content.find("event=client.fixed_target_below_floor"), std::string::npos)
            << "低于几何地板必须 warn 一次";
        EXPECT_NE(content.find("event=client.fixed_target_startup_ignored"), std::string::npos)
            << "固定模式下显式 startup target 被忽略必须 warn";
        EXPECT_NE(content.find("event=client.fixed_target_force_hook_ignored"), std::string::npos)
            << "固定模式下 test-only 强制槽钩子 inert 必须 warn";
    }
    aqua::init_logger(); // 还原纯控制台，再删临时文件（Windows 打开中的文件删不掉）
    std::filesystem::remove(log_path, ec);

    rt.stop();
}

// ---- ④ 连接期按会话实际几何拒绝：解析期通过、连接期 T_max 变小时必须拒绝 ----
// F=175 @48k = 3.6458ms 槽；默认 110ms 容量 → 30 槽，headroom ceil(20/3.6458)=6 槽，
// 连接期 T_max = 24 槽 = 87.5ms。CLI/start 期按毫秒容量估算 T_max = 90ms，所以
// 88ms 能过解析期；连接期必须被 Core 拒绝（不静默钳制）。87ms 仍然合法，且
// slots_for_ms_ceil(87 / 3.6458) = 24 槽（落在 T_max 槽数上，毫秒值本身仍 < T_max）。
TEST(ClientRuntimeFixedTargetTest, FixedTargetIsRevalidatedAgainstSessionGeometryAtConnect)
{
    {
        FixedTargetServerFixture fixture;
        ASSERT_TRUE(fixture.start(175));
        auto mock_owned = std::make_unique<ManualMockPlayback>();
        auto cfg = make_runtime_config(fixture.tcp_port);
        cfg.playout_capacity_slots = 0; // 用默认 110ms → 会话换算成 30 槽
        cfg.playout_fixed_target_ms = 88.0;
        runtime::ClientRuntime rt(fixture.io, cfg);
        rt.set_test_playback(
            std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
        EXPECT_FALSE(rt.start()) << "连接期 T_max（87.5ms）以下才合法，88ms 必须拒绝";
        EXPECT_EQ(rt.state(), runtime::RuntimeState::Stopped);
    }
    {
        FixedTargetServerFixture fixture;
        ASSERT_TRUE(fixture.start(175));
        auto mock_owned = std::make_unique<ManualMockPlayback>();
        auto cfg = make_runtime_config(fixture.tcp_port);
        cfg.playout_capacity_slots = 0;
        cfg.playout_fixed_target_ms = 87.0;
        runtime::ClientRuntime rt(fixture.io, cfg);
        rt.set_test_playback(
            std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
        ASSERT_TRUE(rt.start()) << "87ms < 连接期 T_max 87.5ms，必须接受";
        auto* store = rt.test_playout_controller();
        ASSERT_NE(store, nullptr);
        EXPECT_EQ(store->target_slots(), 24u)
            << "ceil(87 / 3.6458) = 24 槽（毫秒值仍严格小于 T_max）";
        rt.stop();
    }
}

} // namespace
