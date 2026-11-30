// ah（arrival_ahead_slots）1 槽偏移修正的硬回归。
//
// 口径：ah = A − H_slot = frontier − floor(media_frontier/F) − 1（槽单位、
// 向下取整；H 含亚槽余数，槽化有 <1 槽量化误差）。仅 u64 有效（u16 路径
// media_frontier≡0 → 0 哨兵）。正常稳态（前沿槽==已接受槽）= −1；到达领先
// j 槽（锁死态，OOW 被拒但 frontier 推进）= j−1。
//
// 非同构声明：本文件驱动**真实 ClientRuntime 的诊断快照路径**——ah 的计算点
// 在 client_runtime.cpp 的 take_diagnostics_snapshot()（po 块），不是
// snapshot_view 透传（snapshot_view_test.cpp 的 −3 断言）也不是 controller
// 算术单测。fixture 范式同 client_runtime_resync_resilience_test.cpp：真实
// SessionManager + ControlServer + UdpServer、真实 UDP 推流（recv strand /
// SSRC pinning / 组装全在生产路径）、mock manual backend 确定性驱动播放。

#include "aqua/runtime/client_runtime.h"

#include "aqua/audio/devices/audio_device.h"
#include "aqua/audio/devices/audio_route.h"
#include "aqua/audio/playback/audio_playback.h"
#include "aqua/audio/playback/playback_manager.h"
#include "aqua/audio/playback/playout/playout_controller.h"
#include "aqua/net/control/control_server.h"
#include "aqua/net/udp/network_frame.h"
#include "aqua/net/udp/udp_server.h"
#include "aqua/session/session_manager.h"
#include "aqua/session/stream_profile.h"

#include "support/io_thread.h"
#include "support/runtime_test_access.h"

#include <asio.hpp>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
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
constexpr double kCapacityMs = 300.0; // 10ms 槽 × 30：OOW 判据确定（不依赖默认容量）

std::uint64_t now_ns()
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// 有界轮询等待（测试用；生产路径不 sleep）。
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

// manual only mock backend（范式同 resync_resilience 的 MockPlayback 裁剪）：
// 测试线程手动 invoke_callback，确定性时序；stop 遵守 AudioPlayback 契约。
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
        info.output_buffering_frames = kF;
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

    // manual 模式：驱动一次回调（返回填充帧数）。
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

// 真实服务端 fixture（同 resync_resilience）：SessionManager + ControlServer
// （TCP 控制面，端口 0）+ UdpServer（数据面，端口 0）。析构序：控制面 shutdown +
// join → udp stop → io stop + join；测试里的 runtime 先于 fixture 析构。
struct AhServerFixture {
    std::shared_ptr<aqua::session::SessionManager> sessions
        = std::make_shared<aqua::session::SessionManager>();
    asio::io_context io;
    net::UdpServer udp { io, sessions };
    std::unique_ptr<net::ControlServer> control;
    std::jthread control_thread;
    std::optional<IoThread> io_thread;
    std::uint16_t tcp_port = 0;

    bool start()
    {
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
            kF,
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

    ~AhServerFixture()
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
    cfg.client_name = "ah-diag-test";
    cfg.heartbeat_handshake_interval = 50ms; // 关联快速建立
    cfg.playout_capacity_ms = kCapacityMs;
    // 确定性回调几何：480 帧/拍 → 几何地板 3 槽、初始 T=4 槽。
    cfg.playback.frames_per_buffer = kF;
    return cfg;
}

// 经真实 UDP 数据面广播一帧音频（首帧 pin SSRC；ts=seq*F → media_frame=seq*F）。
bool broadcast_audio(AhServerFixture& fixture, std::uint16_t seq, std::uint32_t ts)
{
    const auto payload = audio_payload();
    const auto frame = net::NetworkFrame::audio(seq, ts, kSsrc,
        std::span<const std::byte>(payload));
    auto wire = std::make_shared<const std::vector<std::byte>>(frame.encode());
    const auto sent = fixture.udp.broadcast(std::move(wire));
    return sent.has_value() && *sent > 0;
}

// 注入 seq 0..count-1 并等待全部经 recv strand 落进 store（frontier=count-1）。
bool seed_stream(AhServerFixture& fixture, audio::PlayoutController& store,
    std::uint32_t count)
{
    for (std::uint32_t s = 0; s < count; ++s) {
        if (!broadcast_audio(fixture, static_cast<std::uint16_t>(s), s * kF)) {
            return false;
        }
    }
    return wait_for([&] { return store.frontier() >= count - 1; });
}

// manual backend：驱动回调直到 Content（Prebuffer 攒够 T 即开播；确定性，
// 不 sleep 碰运气——速率执行器 ±0.5% 不影响 producer 侧 frontier/media_frontier）。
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

// ---- ① u64 正常稳态：前沿槽==已接受槽 → ah=−1（A−H_slot=−1 为正常）----
TEST(ClientRuntimeAhDiagTest, U64SteadyStateAhIsMinusOne)
{
    AhServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto mock_owned = std::make_unique<ManualMockPlayback>();
    auto* mock = mock_owned.get();
    runtime::ClientRuntime rt(fixture.io, make_runtime_config(fixture.tcp_port));
    runtime::ClientRuntimeTestAccess::set_playback(rt, std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    ASSERT_TRUE(rt.start());
    auto* store = runtime::ClientRuntimeTestAccess::playout_controller(rt);
    ASSERT_NE(store, nullptr);
    ASSERT_TRUE(wait_for([&] { return rt.heartbeat_ack_count() >= 1; }));

    // 8 帧经真实 recv strand（u64 直通 push）：A=7、m=7F → H_slot=8。
    ASSERT_TRUE(seed_stream(fixture, *store, 8));
    ASSERT_TRUE(store->has_u64_media());
    ASSERT_TRUE(drive_to_content(*mock, *store));

    // 稳态判据：前沿槽==已接受槽（播放消费只动 playhead，不动 producer 前沿）。
    ASSERT_EQ(store->frontier(), 7u);
    ASSERT_EQ(store->media_frontier(), 7u * kF);
    const auto snap = rt.take_diagnostics_snapshot();
    EXPECT_EQ(snap.playout.frontier, 7u);
    EXPECT_EQ(snap.playout.media_frontier, 7u * kF);
    // ah = A − H_slot = 7 − 8 = −1（旧式 A − floor(m/F) = 0，早一槽）。
    EXPECT_EQ(snap.playout.arrival_ahead_slots, -1);
    EXPECT_FALSE(snap.ledger.total_measured());
    EXPECT_DOUBLE_EQ(snap.ledger.total_ms(), snap.ledger.sum_ms());

    rt.stop();
}

// ---- ② u64 到达领先 j 槽（锁死态）：OOW 被拒但 frontier 推进 → ah=j−1 ----
TEST(ClientRuntimeAhDiagTest, U64ArrivalAheadAhIsLeadMinusOne)
{
    AhServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto mock_owned = std::make_unique<ManualMockPlayback>();
    auto* mock = mock_owned.get();
    runtime::ClientRuntime rt(fixture.io, make_runtime_config(fixture.tcp_port));
    runtime::ClientRuntimeTestAccess::set_playback(rt, std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    ASSERT_TRUE(rt.start());
    auto* store = runtime::ClientRuntimeTestAccess::playout_controller(rt);
    ASSERT_NE(store, nullptr);
    ASSERT_TRUE(wait_for([&] { return rt.heartbeat_ack_count() >= 1; }));

    // 已接受前沿 k=7；播放进入 Content（play floor 落地，窗口判据生效）。
    ASSERT_TRUE(seed_stream(fixture, *store, 8));
    ASSERT_TRUE(drive_to_content(*mock, *store));
    ASSERT_EQ(store->media_frontier(), 7u * kF);

    // 到达领先 j=40 槽：seq 47 远超窗口（47 − floor ≥ 30）→ store 拒为 OOW，
    // 但 frontier（last_seen_extended_）含被拒包仍推进到 47；media_frontier 冻结。
    constexpr std::uint32_t kLead = 40;
    constexpr std::uint16_t kAheadSeq = 7 + kLead;
    ASSERT_TRUE(broadcast_audio(fixture, kAheadSeq, kAheadSeq * kF));
    ASSERT_TRUE(wait_for([&] { return store->frontier() >= kAheadSeq; }));
    EXPECT_EQ(store->media_frontier(), 7u * kF) << "OOW 被拒包不得推进已接受媒体前沿";

    const auto snap = rt.take_diagnostics_snapshot();
    EXPECT_EQ(snap.playout.frontier, kAheadSeq);
    EXPECT_GE(snap.playout.consecutive_oow, 1u) << "seq 47 必须被 store 拒为越窗（push 侧计数）";
    // ah = A − H_slot = 47 − 8 = 39 = j−1（旧式输出 j=40，早一槽触发）。
    EXPECT_EQ(snap.playout.arrival_ahead_slots, static_cast<std::int64_t>(kLead) - 1);

    rt.stop();
}

// ---- ③ u16 路径：media_frontier≡0、ah 无意义 → 0 哨兵（has_u64_media 门控）----
// 生产 recv 路径恒走 u64 push；u16 store 状态经 ClientRuntimeTestAccess::playout_controller() 直接驱动
// （此刻 recv strand 无音频到达，测试线程是唯一 push 生产者——SPSC 契约成立，
// 范式同 resync_resilience 的 push_new_stream）。判别力：frontier=4 而
// media_frontier=0，旧式会输出 4，新式必须输出 0 哨兵。
TEST(ClientRuntimeAhDiagTest, U16PathAhIsZeroSentinel)
{
    AhServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto mock_owned = std::make_unique<ManualMockPlayback>();
    runtime::ClientRuntime rt(fixture.io, make_runtime_config(fixture.tcp_port));
    runtime::ClientRuntimeTestAccess::set_playback(rt, std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    ASSERT_TRUE(rt.start());
    auto* store = runtime::ClientRuntimeTestAccess::playout_controller(rt);
    ASSERT_NE(store, nullptr);
    ASSERT_TRUE(wait_for([&] { return rt.heartbeat_ack_count() >= 1; }));

    // 未收任何 u64 包：has_u64_media=false（动态标志，不能静态判定）。
    ASSERT_FALSE(store->has_u64_media());
    const auto unanchored = rt.take_diagnostics_snapshot();
    EXPECT_FALSE(unanchored.playout.anchored);
    EXPECT_DOUBLE_EQ(unanchored.playout.e2e_ms, 0.0);
    EXPECT_FALSE(unanchored.ledger.total_measured());
    EXPECT_EQ(unanchored.playout.arrival_ahead_slots, 0);

    // u16 legacy push（无 media_sequence/media_frame）：frontier 推进、
    // media_frontier 恒 0。不经 UDP（生产 recv 恒 u64），直驱 store。
    const auto payload = audio_payload();
    for (std::uint16_t s = 0; s < 5; ++s) {
        const auto r = store->push(s, s * kF, kSsrc, net::kRtpPayloadTypePcm,
            std::span<const std::byte>(payload), now_ns());
        ASSERT_EQ(r, net::PacketStorePushResult::Accepted) << "u16 slot " << s;
    }
    ASSERT_FALSE(store->has_u64_media());
    ASSERT_EQ(store->frontier(), 4u);
    ASSERT_EQ(store->media_frontier(), 0u);

    const auto snap = rt.take_diagnostics_snapshot();
    EXPECT_EQ(snap.playout.frontier, 4u);
    EXPECT_EQ(snap.playout.media_frontier, 0u);
    EXPECT_EQ(snap.playout.arrival_ahead_slots, 0) << "u16 无 exact media → 0 哨兵（旧式误报 4）";

    rt.stop();
}

} // namespace