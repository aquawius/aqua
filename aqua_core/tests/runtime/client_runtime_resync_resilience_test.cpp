// resync 韧性测试包 —— 三层覆盖。
//
//   1. 设备切换 NO-reset 回归（设备切换契约）：PlaybackManager + 真实
//      PlayoutController + mock backend，证明 restart 事务（显式切换 /
//      错误驱动 / 同设备 restart）**绝不** reset 播放窗口——Timeline 连续、
//      seq/frontier/playhead/lead/target 结转、resync_events 恒 0、
//      PushGate 恒 Running（runtime 级）。reset 的可观测代理：frontier 归零 /
//      playhead 重锚 / lead 丢失 / target 重播种 / resync_events++，任一发生
//      即说明事务误走了 service_resync/reset 路径（旧实现会失败）。
//   2. ClientRuntime 级合成 resync e2e（test-only）：真实控制面
//      （ControlServer）+ 真实 UDP 数据面（UdpServer.broadcast）+ 注入的
//      mock PlaybackManager（ClientRuntimeTestAccess 注入缝）。旧流走真实 recv strand
//      （SSRC pinning / 组装 / 三个 gated tap 全在生产路径上）；新流身份
//      （generation++）直接驱动 tracker（生产重发起 = 全新 runtime，
//      generation→Resync 路径在生产是死代码，不做 SSRC pass-through）。
//      覆盖全编排：Quiescing→drain→Quiesced→Execute（stop join pull →
//      service_resync → estimator reset → restart）→gate Running；瞬态包被
//      门拦截（accepted 涨而 frontier/estimator 冻结）；新流干净
//      Prebuffer→Content，无假前向重锚。manual 与 threaded 两种 backend。
//   3. 干净死亡 / 干净起步：控制面死亡→Degraded→StopDegraded、
//      播放链耗尽→Fatal→StopFatal、WaitDrain 期间 stop（gate 还原 Running，
//      迟到 drain no-op）；teardown 后 gate Running / playback Inactive /
//      poll_control 安全 / stop 幂等。fresh start 无残留（一次性生命周期，
//      重发起 = 新对象，新 runtime 快照全零）。
//
// 与协议/状态机/strand 单元层（runtime/gating/）和 controller reset 单元层
// （playout_controller_test.cpp）非同构：本文件是唯一驱动「真实数据面 + 完整编排 +
// 设备事务」的集成层。

#include "aqua/runtime/client_runtime.h"

#include "aqua/audio/devices/audio_device.h"
#include "aqua/audio/devices/audio_route.h"
#include "aqua/audio/playback/audio_playback.h"
#include "aqua/audio/playback/playback_manager.h"
#include "aqua/audio/playback/playout/playout_controller.h"
#include "aqua/audio/playback/playout/playout_policy.h"
#include "aqua/audio/playback/playout/source_clock_tracker.h"
#include "aqua/net/control/control_server.h"
#include "aqua/net/udp/network_frame.h"
#include "aqua/net/udp/udp_server.h"
#include "aqua/session/session_manager.h"
#include "aqua/session/stream_profile.h"

#include "support/io_thread.h"
#include "support/runtime_test_access.h"

#include <asio.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <future>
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
constexpr std::uint32_t kFrameBytes = 2;
constexpr std::uint32_t kPayloadBytes = kF * kFrameBytes;
constexpr std::uint32_t kSsrcOld = 0x11111111u;
constexpr std::uint32_t kSsrcNew = 0x22222222u;

std::int64_t now_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// 有界轮询等待（测试用；生产路径不 sleep）。
template <typename Pred>
bool wait_for(Pred pred, std::chrono::milliseconds timeout = 3000ms)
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

// 非零内容 payload（与静音区分；runtime 级断言用计数器/播放头，不解内容）。
std::vector<std::byte> audio_payload()
{
    return std::vector<std::byte>(kPayloadBytes, std::byte { 0x2A });
}

// 首 sample 编码 seq+1（S16LE；0 保留给静音判据）——manager 级时间轴连续性断言用。
std::vector<std::byte> seq_payload(std::uint64_t seq)
{
    auto data = std::vector<std::byte>(kPayloadBytes, std::byte { 0 });
    const auto value = static_cast<std::uint16_t>(seq + 1);
    data[0] = static_cast<std::byte>(value & 0xFF);
    data[1] = static_cast<std::byte>(value >> 8);
    return data;
}

std::uint64_t decode_seq(std::span<const std::byte> output)
{
    if (output.size() < 2) {
        return 0;
    }
    return static_cast<std::uint64_t>(
        static_cast<std::uint16_t>(static_cast<std::uint8_t>(output[0]))
        | (static_cast<std::uint16_t>(static_cast<std::uint8_t>(output[1])) << 8));
}

// 可编排回放后端 mock（范式同 tests/audio/playback_manager_test.cpp 的成熟
// mock，裁剪到本文件所需）：manual 模式测试线程手动 invoke_callback（确定性
// 时序）；threaded 模式后台线程周期回调（真实 RT join 语义）。stop() 遵守
// AudioPlayback 契约：join 回调线程后才返回；generation 取单调计数器（stop
// 归零后不重号，manager provenance 过滤据此判别事件归属）。
class MockPlayback final : public audio::AudioPlayback {
public:
    struct Behavior {
        bool threaded = false;
        std::chrono::milliseconds pull_interval { 1 };
        std::uint32_t frames_per_callback = kF;
        // false exercises ClientRuntime's one-tick handshake; true exercises
        // the backend pending-error fence used by WASAPI.
        bool report_pending_error = true;
    };

    explicit MockPlayback(Behavior behavior)
        : behavior_(behavior)
    {
    }

    ~MockPlayback() override { stop(); }

    // 可编排失败：对指定 device 的 start() 返回该错误（nullopt 匹配跟随系统）。
    void fail_device(std::optional<audio::AudioDeviceId> device, audio::AudioError error)
    {
        fail_rules_.emplace_back(std::move(device), error);
    }

    std::expected<void, audio::AudioError> start(const audio::AudioPlaybackConfig& config,
        audio::AudioPlaybackCallback callback,
        audio::AudioPlaybackEventCallback event_callback) noexcept override
    {
        const auto requested = config.route.endpoint_request();
        if (running_.load(std::memory_order_acquire)) {
            return std::unexpected(audio::AudioError::AlreadyRunning);
        }
        if (!callback) {
            return std::unexpected(audio::AudioError::InvalidArgument);
        }
        for (const auto& [device, error] : fail_rules_) {
            if (device == requested) {
                return std::unexpected(error);
            }
        }
        config_ = config;
        callback_ = std::move(callback);
        event_callback_ = std::move(event_callback);
        output_.assign(static_cast<std::size_t>(behavior_.frames_per_callback)
                * config.format.frame_bytes(),
            std::byte { 0 });
        stop_flag_.store(false, std::memory_order_release);
        start_calls_.fetch_add(1, std::memory_order_relaxed);
        generation_.store(generation_counter_.fetch_add(1, std::memory_order_acq_rel) + 1,
            std::memory_order_release);
        running_.store(true, std::memory_order_release);
        if (behavior_.threaded) {
            thread_ = std::jthread(&MockPlayback::thread_main, this);
        }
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

    [[nodiscard]] bool has_pending_error() const noexcept override
    {
        return (behavior_.report_pending_error
                && error_dispatch_pending_.load(std::memory_order_acquire))
            || rt_pending_error_.load(std::memory_order_acquire) != audio::AudioError::None;
    }

    [[nodiscard]] bool dispatch_pending_error() noexcept override
    {
        const auto error = rt_pending_error_.exchange(audio::AudioError::None,
            std::memory_order_acq_rel);
        if (error == audio::AudioError::None) {
            return false;
        }
        if (event_callback_) {
            event_callback_(audio::AudioStreamEvent { error,
                generation_.load(std::memory_order_acquire) });
        }
        return true;
    }

    void report_rt_error(audio::AudioError error) noexcept
    {
        rt_pending_error_.store(error, std::memory_order_release);
        running_.store(false, std::memory_order_release);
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
        info.frames_per_burst = behavior_.frames_per_callback;
        info.buffer_capacity_frames = behavior_.frames_per_callback;
        const auto requested = config_.route.endpoint_request();
        info.device_id = requested ? *requested : audio::AudioDeviceId("mock-default");
        return info;
    }

    void stop() noexcept override
    {
        stop_flag_.store(true, std::memory_order_release);
        if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) {
            thread_.join();
        }
        if (event_thread_.joinable() && event_thread_.get_id() != std::this_thread::get_id()) {
            event_thread_.join();
        }
        const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
        generation_.store(audio::kNoStreamGeneration, std::memory_order_release);
        if (was_running) {
            stop_calls_.fetch_add(1, std::memory_order_relaxed);
        }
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

    // 最近一次回调的 output（manual 模式时间轴连续性断言用）。
    [[nodiscard]] std::span<const std::byte> last_output() const noexcept
    {
        return output_;
    }

    // 模拟 backend 运行期致命错误：流标记已死 + 带当前世代投递事件
    // （settle 分类以 is_running()==false 为"真的死过"的判据）。
    void simulate_stream_death(audio::AudioError error) noexcept
    {
        error_dispatch_pending_.store(true, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        if (event_callback_) {
            event_callback_(audio::AudioStreamEvent { error,
                generation_.load(std::memory_order_acquire) });
        }
        error_dispatch_pending_.store(false, std::memory_order_release);
    }

    // Deterministic event/tick race: the backend has stopped consuming, but its
    // current-generation error callback is held before manager dispatch. stop()
    // owns/joins this thread, so a premature silent-death restart is observable
    // as a blocked supervision call rather than a use-after-free.
    void defer_stream_death(audio::AudioError error, std::promise<void>& entered,
        std::shared_future<void> release) noexcept
    {
        const auto generation = generation_.load(std::memory_order_acquire);
        error_dispatch_pending_.store(true, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        event_thread_ = std::jthread([this, error, generation, &entered,
                                         release = std::move(release)] {
            entered.set_value();
            release.wait();
            if (event_callback_) {
                event_callback_(audio::AudioStreamEvent { error, generation });
            }
            error_dispatch_pending_.store(false, std::memory_order_release);
        });
    }

    [[nodiscard]] std::uint64_t start_calls() const noexcept
    {
        return start_calls_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t stop_calls() const noexcept
    {
        return stop_calls_.load(std::memory_order_relaxed);
    }
    // >1 = 双重消费（两个回调线程同时存活）——resync join 必须排除它。
    [[nodiscard]] int max_concurrent_callbacks() const noexcept
    {
        return max_concurrent_.load(std::memory_order_relaxed);
    }

private:
    void thread_main() noexcept
    {
        while (!stop_flag_.load(std::memory_order_acquire)) {
            const int entered = ++concurrent_;
            int observed = max_concurrent_.load(std::memory_order_relaxed);
            while (entered > observed
                && !max_concurrent_.compare_exchange_weak(
                    observed, entered, std::memory_order_relaxed)) {
            }
            if (callback_) {
                (void)callback_(std::span<std::byte>(output_));
            }
            --concurrent_;
            std::this_thread::sleep_for(behavior_.pull_interval);
        }
    }

    Behavior behavior_;
    audio::AudioPlaybackConfig config_;
    audio::AudioPlaybackCallback callback_;
    audio::AudioPlaybackEventCallback event_callback_;
    std::vector<std::byte> output_;
    std::jthread thread_;
    std::jthread event_thread_;
    std::atomic<bool> running_ { false };
    std::atomic<bool> error_dispatch_pending_ { false };
    std::atomic<audio::AudioError> rt_pending_error_ { audio::AudioError::None };
    std::atomic<audio::StreamGeneration> generation_counter_ { audio::kNoStreamGeneration };
    std::atomic<audio::StreamGeneration> generation_ { audio::kNoStreamGeneration };
    std::atomic<bool> stop_flag_ { false };
    std::atomic<int> concurrent_ { 0 };
    std::atomic<int> max_concurrent_ { 0 };
    std::atomic<std::uint64_t> start_calls_ { 0 };
    std::atomic<std::uint64_t> stop_calls_ { 0 };
    std::vector<std::pair<std::optional<audio::AudioDeviceId>, audio::AudioError>> fail_rules_;
};

// 真实服务端 fixture：SessionManager + ControlServer（TCP 控制面，端口 0）+
// UdpServer（数据面，端口 0；心跳建关联 + broadcast 注入音频）。IoThread 持续
// run io（UdpServer 与 ClientRuntime 的 UDP 共用）。析构序：控制面 shutdown +
// join → udp stop → io stop + join；测试里的 runtime 先于 fixture 析构。
struct ResyncServerFixture {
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

    // 控制面死亡（Degraded 信号源）：shutdown + join 后**销毁
    // server 对象**——close_all() 只关 acceptor，已建立连接的 socket 由 io
    // 队列里的 handler 持有，对象析构才释放（FIN 发出）。这才等价于真实
    // server 进程死亡（OS 回收全部 socket）；只 shutdown 不析构会让 client
    // 的 ping 写成功、读等满 2s SO_RCVTIMEO，判死节奏失真。UDP 数据面仍活
    // 着（心跳继续被 ACK）——Degraded 纯由控制面 Keepalive 判出。
    void kill_control_plane()
    {
        if (control) {
            control->shutdown();
        }
        control_thread = std::jthread { };
        control.reset();
    }

    ~ResyncServerFixture()
    {
        kill_control_plane();
        udp.stop();
        io_thread.reset();
    }
};

runtime::ClientRuntimeConfig make_runtime_config(std::uint16_t port)
{
    runtime::ClientRuntimeConfig cfg;
    cfg.server_ip = "127.0.0.1";
    cfg.server_port = port;
    cfg.client_name = "f2b-resync-test";
    // 握手期心跳 50ms：关联快速建立（稳态仍是 HEARTBEAT_INTERVAL=1s）。
    cfg.heartbeat_handshake_interval = 50ms;
    // 确定性回调几何：480 帧/拍 → 几何地板 3 槽、初始 T=4 槽。
    cfg.playback.frames_per_buffer = kF;
    return cfg;
}

audio::AudioPlaybackConfig make_playback_config()
{
    audio::AudioPlaybackConfig cfg;
    cfg.format = audio::AudioFormat { audio::AudioEncoding::PCM_S16LE, 1, kRate };
    cfg.frames_per_buffer = kF;
    cfg.route = audio::AudioRoute::follow_system();
    return cfg;
}

// 经真实 UDP 数据面广播一帧音频（server 端点 = client 学到的 peer →  sender
// 检查通过；首帧 pin SSRC）。返回是否送达至少一个会话。
bool broadcast_audio(ResyncServerFixture& fixture, std::uint16_t seq,
    std::uint32_t ts, std::uint32_t ssrc)
{
    const auto payload = audio_payload();
    const auto frame = net::NetworkFrame::audio(seq, ts, ssrc,
        std::span<const std::byte>(payload));
    auto wire = std::make_shared<const std::vector<std::byte>>(frame.encode());
    const auto sent = fixture.udp.broadcast(std::move(wire));
    return sent.has_value() && *sent > 0;
}

bool broadcast_marker(ResyncServerFixture& fixture, std::uint16_t seq,
    std::uint32_t ts, std::uint32_t ssrc)
{
    const auto frame = net::NetworkFrame::clock_marker(seq, ts, ssrc);
    auto wire = std::make_shared<const std::vector<std::byte>>(frame.encode());
    const auto sent = fixture.udp.broadcast(std::move(wire));
    return sent.has_value() && *sent > 0;
}

// 只阻塞 ClientRuntime 的真实 recv strand，不阻塞 server/control io。用于让
// 成功收包 completion 在 stop/析构前排队；RAII 释放避免 ASSERT 早退后 join 挂死。
class ReceiveStrandPause {
public:
    explicit ReceiveStrandPause(runtime::ClientRuntime& rt)
    {
        auto entered = std::make_shared<std::promise<void>>();
        entered_future_ = entered->get_future();
        release_ = std::make_shared<std::promise<void>>();
        auto released = release_->get_future().share();
        posted_ = runtime::ClientRuntimeTestAccess::post_on_receive_strand(rt,
            [entered = std::move(entered), released = std::move(released)] {
                entered->set_value();
                released.wait();
            });
    }

    ~ReceiveStrandPause() { release(); }

    ReceiveStrandPause(const ReceiveStrandPause&) = delete;
    ReceiveStrandPause& operator=(const ReceiveStrandPause&) = delete;

    [[nodiscard]] bool posted() const noexcept { return posted_; }

    [[nodiscard]] bool wait_entered(std::chrono::milliseconds timeout = 3000ms) const
    {
        return entered_future_.wait_for(timeout) == std::future_status::ready;
    }

    void release()
    {
        if (release_) {
            release_->set_value();
            release_.reset();
        }
    }

private:
    std::future<void> entered_future_;
    std::shared_ptr<std::promise<void>> release_;
    bool posted_ = false;
};

bool wait_associated(runtime::ClientRuntime& rt)
{
    return wait_for([&] { return rt.heartbeat_ack_count() >= 1; }, 5000ms);
}

// 旧流注入：seq 0..count-1、ts=seq*F（assembler frame_index=ts/F=seq）、
// 旧 SSRC。等待全部经 recv strand 落进 store（frontier=count-1）。
bool seed_old_stream(ResyncServerFixture& fixture,
    audio::PlayoutController& store, std::uint32_t count)
{
    for (std::uint32_t s = 0; s < count; ++s) {
        if (!broadcast_audio(fixture, static_cast<std::uint16_t>(s), s * kF, kSsrcOld)) {
            return false;
        }
    }
    return wait_for([&] { return store.frontier() >= count - 1; }, 5000ms);
}

// manual backend：驱动回调直到 Content（Prebuffer 攒够 T 即开播）。
bool drive_to_content(MockPlayback& mock, audio::PlayoutController& store, int max_beats = 40)
{
    for (int i = 0; i < max_beats; ++i) {
        mock.invoke_callback();
        if (store.state() == audio::PlayoutState::Content) {
            return true;
        }
    }
    return store.state() == audio::PlayoutState::Content;
}

// 新流身份（test-only）：SSRC 变化 → tracker generation++。生产重发起 =
// 全新 ClientRuntime（UDP SSRC pinning 丢新 SSRC 包），此路径在生产是死代码；
// 合成回归直接驱动 tracker（范式同 playout_controller_test.cpp 的 push_ssrc）。
void bump_source_generation(audio::SourceClockTracker& tracker)
{
    tracker.observe(0, 0, kSsrcNew, now_ns());
    tracker.publish(0, 0, 0, 0);
}

// 新流内容（test-only）：直接 drive store+tracker（测试线程是此刻唯一的
// push 生产者——recv strand 无新包到达；SPSC 契约成立）。ts 从 0 起新基线。
void push_new_stream(audio::PlayoutController& store, audio::SourceClockTracker& tracker,
    std::uint32_t slots)
{
    const auto payload = audio_payload();
    for (std::uint32_t s = 0; s < slots; ++s) {
        const auto r = store.push(static_cast<std::uint64_t>(s),
            static_cast<std::uint64_t>(s) * kF, s * kF, kSsrcNew,
            net::kRtpPayloadTypePcm, std::span<const std::byte>(payload),
            static_cast<std::uint64_t>(now_ns()));
        EXPECT_EQ(r, net::PacketStorePushResult::Accepted) << "new-stream slot " << s;
        tracker.observe(s, s * kF, kSsrcNew, now_ns());
        tracker.publish(store.play_sequence() * kF, 0, 0, 0);
    }
}

// ---- 1. 设备切换 NO-reset（Timeline continuous）----

// PlaybackManager 级：三种 restart 事务（显式切换 / 错误驱动 / 同设备 restart）
// 都不 reset 播放窗口。硬回归口径：若事务误走 service_resync/reset，
// frontier 归零、playhead 重锚、lead 丢失、target 重播种、resync_events++，
// 下面的结转断言与 seq 连续性断言都会失败。
TEST(DeviceSwitchNoResetTest, RestartTransactionsPreserveControllerTimeline)
{
    audio::PlayoutPolicyConfig policy;
    policy.initial_target_ms = 220.0; // 22 槽 @10ms
    policy.pcm_fill_ms = 0.0;
    auto created = audio::PlayoutController::create(30, kF, kFrameBytes,
        std::byte { 0 }, policy, audio::AudioEncoding::PCM_S16LE);
    ASSERT_TRUE(created.has_value());
    auto store = std::move(*created);
    audio::SourceClockTracker tracker(kRate);
    store->set_source_clock(&tracker);

    // 预推 23 槽（>T=22）：首拍即 Content；seq 编码进首 sample 供连续性断言。
    for (std::uint64_t s = 0; s < 23; ++s) {
        const auto payload = seq_payload(s);
        const auto r = store->push(s, s * kF, static_cast<std::uint32_t>(s * kF),
            0xA1u, net::kRtpPayloadTypePcm, std::span<const std::byte>(payload),
            static_cast<std::uint64_t>(now_ns()));
        ASSERT_EQ(r, net::PacketStorePushResult::Accepted);
        tracker.observe(s, static_cast<std::uint32_t>(s * kF), 0xA1u, now_ns());
    }
    tracker.publish(0, 0, 0, 0);

    auto mock_owned = std::make_unique<MockPlayback>(MockPlayback::Behavior { });
    auto* mock = mock_owned.get();
    audio::PlaybackManager manager(std::move(mock_owned), nullptr);
    auto& store_ref = *store;
    ASSERT_TRUE(manager.start(make_playback_config(),
        [&store_ref](std::span<std::byte> output) noexcept {
            return store_ref.pull(output, static_cast<std::uint64_t>(now_ns())).frames_filled;
        },
        [](const audio::AudioStreamEvent&) noexcept { }).has_value());

    // 时间轴快照：reset 的每一个可观测代理都在内。
    struct Timeline {
        std::uint64_t frontier;
        std::uint64_t playhead;
        std::uint64_t play_sequence;
        std::uint64_t epoch;
        std::uint64_t lead_frames;
        std::uint32_t target;
        std::uint64_t resync_events;
        std::uint64_t reanchors;
        std::uint64_t drops;
        std::uint64_t forward_reanchors;
        std::uint64_t stream_restart_reanchors;
    };
    const auto capture = [&] {
        return Timeline { store->frontier(), store->playhead_media(), store->play_sequence(),
            store->epoch(), store->lead_frames(), store->target_slots(),
            store->resync_events(), store->reanchor_count(), store->drop_events(),
            store->forward_reanchors(), store->stream_restart_reanchor_count() };
    };
    const auto expect_same = [&](const Timeline& before, const char* transaction) {
        const auto after = capture();
        EXPECT_EQ(after.frontier, before.frontier) << transaction;
        EXPECT_EQ(after.playhead, before.playhead) << transaction;
        EXPECT_EQ(after.play_sequence, before.play_sequence) << transaction;
        EXPECT_EQ(after.epoch, before.epoch) << transaction;
        EXPECT_EQ(after.lead_frames, before.lead_frames) << transaction;
        EXPECT_EQ(after.target, before.target) << transaction;
        EXPECT_EQ(after.resync_events, before.resync_events) << transaction;
        EXPECT_EQ(after.reanchors, before.reanchors) << transaction;
        EXPECT_EQ(after.drops, before.drops) << transaction;
        EXPECT_EQ(after.forward_reanchors, before.forward_reanchors) << transaction;
        EXPECT_EQ(after.stream_restart_reanchors, before.stream_restart_reanchors) << transaction;
    };

    for (int i = 0; i < 3; ++i) {
        mock->invoke_callback();
    }
    ASSERT_EQ(store->state(), audio::PlayoutState::Content);
    const auto before_switch = capture();
    const std::uint64_t seq_before = decode_seq(mock->last_output()); // 首 sample=seq+1
    ASSERT_GT(seq_before, 0u);
    ASSERT_EQ(mock->start_calls(), 1u);

    // 事务 1：显式设备切换（候选链 target→previous→system，mock 全放行）。
    auto switched = manager.set_playback_device(audio::AudioDeviceId("dev-b"));
    ASSERT_TRUE(switched.has_value());
    EXPECT_EQ(switched->outcome, audio::SwitchOutcome::Switched);
    expect_same(before_switch, "set_playback_device");
    EXPECT_EQ(mock->stop_calls(), 1u); // break-before-make：旧流被 stop
    EXPECT_EQ(mock->start_calls(), 2u);
    EXPECT_EQ(tracker.snapshot().generation, 0u); // 身份不动（SSRC unchanged；首条流 generation=0）
    mock->invoke_callback();
    EXPECT_EQ(decode_seq(mock->last_output()), seq_before + 1) << "timeline must continue across switch";
    EXPECT_EQ(store->playhead_media(), before_switch.playhead + kF);

    // 事务 2：错误驱动 restart（流刚起就死 → settle / 设备丢失预算，两者都
    // 走 switch_to；User sticky 意图推导目标 dev-b）。
    const auto before_error = capture();
    const std::uint64_t seq_before_error = decode_seq(mock->last_output());
    mock->simulate_stream_death(audio::AudioError::DeviceDisconnected);
    auto recovered = manager.restart_on_error();
    ASSERT_TRUE(recovered.has_value());
    EXPECT_EQ(recovered->outcome, audio::SwitchOutcome::Switched);
    expect_same(before_error, "restart_on_error");
    mock->invoke_callback();
    EXPECT_EQ(decode_seq(mock->last_output()), seq_before_error + 1) << "timeline must continue across recovery";

    // 事务 3：同设备 restart（resync 编排复用的原语；这里单独证明它本身不 reset）。
    const auto before_restart = capture();
    const std::uint64_t seq_before_restart = decode_seq(mock->last_output());
    ASSERT_TRUE(manager.restart().has_value());
    expect_same(before_restart, "restart");
    mock->invoke_callback();
    EXPECT_EQ(decode_seq(mock->last_output()), seq_before_restart + 1) << "timeline must continue across restart";

    // 全程零 reset 信号。
    EXPECT_EQ(store->resync_events(), 0u);
    EXPECT_EQ(store->epoch(), 0u);
    EXPECT_EQ(store->reanchor_count(), 0u);
    EXPECT_EQ(store->drop_events(), 0u);
    EXPECT_EQ(store->forward_reanchors(), 0u);
    EXPECT_EQ(mock->start_calls(), 4u);
    EXPECT_EQ(mock->stop_calls(), 2u); // 错误驱动那次流已死，stop 不计数
    manager.stop();
}

// ---- 2. ClientRuntime 级合成 resync e2e ----

// 全编排（manual backend，确定性时序）：真实 UDP 旧流 → Content → 合成
// generation++ → pull 置 pending/Resync → tick1 begin（gate 拦截）→ drain
// Quiesced → 瞬态包被三个 tap 拦截（accepted 涨、frontier/estimator 冻结）→
// tick2 Execute（stop join → service_resync → estimator reset → restart）→
// gate Running → 新流干净 Prebuffer→Content（无假前向重锚）→ 干净 stop。
TEST(ClientRuntimeResyncTest, FullOrchestrationQuiescesResetsAndRecoversCleanly)
{
    ResyncServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto mock_owned = std::make_unique<MockPlayback>(MockPlayback::Behavior { });
    auto* mock = mock_owned.get();
    runtime::ClientRuntime rt(fixture.io, make_runtime_config(fixture.tcp_port));
    runtime::ClientRuntimeTestAccess::set_playback(rt, std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    ASSERT_TRUE(rt.start());
    ASSERT_EQ(rt.state(), runtime::RuntimeState::Running);
    auto gate = runtime::ClientRuntimeTestAccess::push_gate(rt);
    auto* store = runtime::ClientRuntimeTestAccess::playout_controller(rt);
    auto* tracker = runtime::ClientRuntimeTestAccess::source_clock(rt);
    ASSERT_NE(gate, nullptr);
    ASSERT_NE(store, nullptr);
    ASSERT_NE(tracker, nullptr);
    ASSERT_TRUE(wait_associated(rt));

    // 旧流：8 帧经真实 recv strand（pin SSRC / 组装 / gated taps 全在生产路径）。
    ASSERT_TRUE(seed_old_stream(fixture, *store, 8));
    const auto snap_old = rt.take_diagnostics_snapshot();
    EXPECT_GE(snap_old.net_ex.estimator_packets, 8u);
    EXPECT_EQ(snap_old.source_clock.generation, 0u); // 首条流 generation=0（SSRC 变化才 ++）
    EXPECT_TRUE(snap_old.source_clock.valid);
    ASSERT_TRUE(drive_to_content(*mock, *store));
    EXPECT_TRUE(gate->allows_push());
    EXPECT_EQ(store->resync_events(), 0u);
    // 初始 T = max(startup_target 槽, 几何地板+1)；地板由会话几何决定（3 槽）。
    const std::uint32_t expected_initial
        = std::max(1u, audio::geometric_floor_slots(kF, kF, kRate) + 1u);
    EXPECT_EQ(store->target_slots(), expected_initial);
    const std::uint64_t playhead_before = store->playhead_media();

    // 合成新流身份（test-only）：generation 0→1。
    bump_source_generation(*tracker);
    EXPECT_EQ(tracker->snapshot().generation, 1u);
    mock->invoke_callback(); // RT pull 检测 generation 变化
    EXPECT_TRUE(store->resync_pending());
    EXPECT_EQ(store->state(), audio::PlayoutState::Resync);
    EXPECT_EQ(store->resync_events(), 0u); // pull 只置 pending，不 reset
    EXPECT_EQ(store->playhead_media(), playhead_before); // Resync 拍播放头冻结

    // tick1：begin → gate 非 Running（drain 可能已异步置 Quiesced，两者都拦截）。
    EXPECT_EQ(rt.poll_control(), runtime::ClientRuntime::ControlPoll::Continue);
    EXPECT_FALSE(gate->allows_push());
    ASSERT_TRUE(wait_for([&] {
        return gate->state.load(std::memory_order_acquire) == runtime::PushGate::State::Quiesced;
    })) << "recv strand drain must confirm quiescence";

    // 瞬态包：旧 SSRC 续帧被 UDP 接受（pin 匹配），但三个 tap 全被门
    // 拦截——accepted 计数涨（handler 被调用），frontier 与 estimator 冻结。
    const auto accepted_before = rt.udp_audio_frames_accepted();
    const auto frontier_before = store->frontier();
    const auto est_before = rt.take_diagnostics_snapshot().net_ex.estimator_packets;
    for (std::uint16_t s = 8; s < 12; ++s) {
        ASSERT_TRUE(broadcast_audio(fixture, s, s * kF, kSsrcOld));
    }
    ASSERT_TRUE(wait_for([&] { return rt.udp_audio_frames_accepted() >= accepted_before + 4; }, 5000ms));
    EXPECT_EQ(store->frontier(), frontier_before) << "push tap must be gated";
    EXPECT_EQ(rt.take_diagnostics_snapshot().net_ex.estimator_packets, est_before)
        << "arrival observer tap must be gated";

    // tick2：Execute——stop(join pull) → service_resync → estimator reset → restart。
    EXPECT_EQ(rt.poll_control(), runtime::ClientRuntime::ControlPoll::Continue);
    EXPECT_EQ(store->resync_events(), 1u);
    EXPECT_FALSE(store->resync_pending());
    EXPECT_EQ(store->state(), audio::PlayoutState::Prebuffer);
    EXPECT_EQ(store->frontier(), 0u);
    EXPECT_EQ(store->play_sequence(), 0u);
    EXPECT_EQ(store->epoch(), 0u);
    EXPECT_EQ(store->target_slots(), expected_initial) << "target must reseed, not carry stale";
    EXPECT_TRUE(gate->allows_push()) << "gate must restore to Running after Execute";
    EXPECT_TRUE(rt.playback_running());
    EXPECT_EQ(mock->stop_calls(), 1u);
    EXPECT_EQ(mock->start_calls(), 2u);
    const auto snap_reset = rt.take_diagnostics_snapshot();
    EXPECT_EQ(snap_reset.net_ex.estimator_packets, 0u) << "estimator per-stream reset";
    EXPECT_DOUBLE_EQ(snap_reset.net.estimator_jitter_ms, 0.0);
    EXPECT_DOUBLE_EQ(snap_reset.playout.arrival_gap_p99_ms, -1.0) << "p99 → −1";
    EXPECT_EQ(snap_reset.playout.resync_events, 1u);

    // 新流（test-only 直接 drive）：干净 Prebuffer→Content，无假前向重锚。
    push_new_stream(*store, *tracker, store->target_slots() + 1);
    ASSERT_TRUE(drive_to_content(*mock, *store));
    const auto snap_new = rt.take_diagnostics_snapshot();
    EXPECT_EQ(snap_new.playout.resync_events, 1u) << "no second resync on the new stream";
    EXPECT_EQ(snap_new.playout.forward_reanchors, 0u) << "no false forward reanchor";
    EXPECT_EQ(snap_new.playout.reanchor_count, 0u);
    EXPECT_EQ(snap_new.playout.drop_events, 0u);
    EXPECT_EQ(snap_new.playout.late, 0u);
    EXPECT_EQ(snap_new.playout.out_of_window, 0u);
    EXPECT_EQ(store->consecutive_out_of_window(), 0u);
    EXPECT_EQ(snap_new.net_ex.estimator_packets, 0u) << "direct drive does not feed estimator";
    EXPECT_TRUE(gate->allows_push());
    EXPECT_TRUE(rt.playback_running());

    // 干净 teardown。
    rt.stop();
    EXPECT_EQ(rt.state(), runtime::RuntimeState::Stopped);
    EXPECT_TRUE(gate->allows_push());
    EXPECT_EQ(rt.playback_state(), audio::PlaybackState::Inactive);
    EXPECT_EQ(mock->stop_calls(), 2u);
}

// 同设备 restart 失败不能把 runtime 留在 Running + PlaybackManager::Inactive：
// resync 已清空播放窗口，silent-death 兜底只认 Running，二者都不会再驱动恢复。
// 失败必须进入 supervision 可识别的终态，并在同一轮 poll 返回停止裁决。
TEST(ClientRuntimeResyncTest, FailedSameDeviceRestartStopsSupervision)
{
    ResyncServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto mock_owned = std::make_unique<MockPlayback>(MockPlayback::Behavior { });
    auto* mock = mock_owned.get();
    runtime::ClientRuntime rt(fixture.io, make_runtime_config(fixture.tcp_port));
    runtime::ClientRuntimeTestAccess::set_playback(rt, std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    ASSERT_TRUE(rt.start());
    auto gate = runtime::ClientRuntimeTestAccess::push_gate(rt);
    auto* store = runtime::ClientRuntimeTestAccess::playout_controller(rt);
    auto* tracker = runtime::ClientRuntimeTestAccess::source_clock(rt);
    ASSERT_NE(store, nullptr);
    ASSERT_NE(tracker, nullptr);
    ASSERT_TRUE(wait_associated(rt));
    ASSERT_TRUE(seed_old_stream(fixture, *store, 2));
    mock->invoke_callback(); // 锚定旧流 generation

    bump_source_generation(*tracker);
    mock->invoke_callback();
    ASSERT_TRUE(store->resync_pending());

    // restart() 复用 follow-system 配置；让它确定失败，且没有 fallback 链。
    mock->fail_device(std::nullopt, audio::AudioError::FormatUnsupported);
    bool executed = false;
    auto poll = runtime::ClientRuntime::ControlPoll::Continue;
    for (int i = 0; i < 600 && !executed; ++i) {
        poll = rt.poll_control();
        executed = store->resync_events() == 1;
        if (!executed) {
            std::this_thread::sleep_for(5ms);
        }
    }
    ASSERT_TRUE(executed) << "resync restart transaction did not execute";
    EXPECT_EQ(poll, runtime::ClientRuntime::ControlPoll::StopDegraded);
    EXPECT_EQ(rt.state(), runtime::RuntimeState::Degraded);
    EXPECT_EQ(rt.playback_state(), audio::PlaybackState::Inactive);
    EXPECT_NE(rt.last_audio_error(), audio::AudioError::None);
    EXPECT_TRUE(gate->allows_push()) << "失败落定后也不能留下静止门";

    rt.stop();
    EXPECT_EQ(rt.state(), runtime::RuntimeState::Stopped);
    EXPECT_TRUE(gate->allows_push());
    EXPECT_EQ(rt.playback_state(), audio::PlaybackState::Inactive);
}

// threaded backend：Execute 必须 join 真实 RT 回调线程（stop 契约），全程
// 无双重消费（max_concurrent_callbacks==1），编排完成后 gate Running、
// 新流无假前向重锚/二次 resync，stop 干净。断言刻意宽松（threaded 时序不确定）：
// 本用例的判别力在 RT join 与消费者唯一性，不在精确水位。
TEST(ClientRuntimeResyncTest, ThreadedBackendResyncJoinsPullAndRecovers)
{
    ResyncServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    MockPlayback::Behavior behavior;
    behavior.threaded = true;
    behavior.pull_interval = 1ms;
    auto mock_owned = std::make_unique<MockPlayback>(behavior);
    auto* mock = mock_owned.get();
    runtime::ClientRuntime rt(fixture.io, make_runtime_config(fixture.tcp_port));
    runtime::ClientRuntimeTestAccess::set_playback(rt, std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    ASSERT_TRUE(rt.start());
    auto gate = runtime::ClientRuntimeTestAccess::push_gate(rt);
    auto* store = runtime::ClientRuntimeTestAccess::playout_controller(rt);
    auto* tracker = runtime::ClientRuntimeTestAccess::source_clock(rt);
    ASSERT_NE(store, nullptr);
    ASSERT_NE(tracker, nullptr);
    ASSERT_TRUE(wait_associated(rt));

    // 旧流 burst（12 帧一次性注入）：等 frontier 到位 + 开播（play_sequence>0
    // 即 pull 已锚定 generation 0；不要求稳态 Content——threaded 消费会抽空）。
    for (std::uint16_t s = 0; s < 12; ++s) {
        ASSERT_TRUE(broadcast_audio(fixture, s, s * kF, kSsrcOld));
    }
    ASSERT_TRUE(wait_for([&] { return store->frontier() >= 11; }, 5000ms));
    ASSERT_TRUE(wait_for([&] { return store->play_sequence() > 0; }, 5000ms));

    // 先确认 tracker 已有**有效快照**，并给 1ms 节拍的 RT pull 一拍时间消费它。
    // pull 只在 sc.valid 时记录 last_generation_；若 generation 在首个有效快照
    // 之前变化，那一次会被当作"启动基线"吞掉（生产语义上正确：启动即新流），
    // 但会让本用例偶发（实测 Release 1/55）等不到 resync_pending。
    ASSERT_TRUE(wait_for([&] { return tracker->snapshot().valid; }, 5000ms))
        << "tracker must publish a valid snapshot before the generation bump";
    std::this_thread::sleep_for(20ms);
    bump_source_generation(*tracker);
    ASSERT_TRUE(wait_for([&] { return store->resync_pending(); }, 5000ms))
        << "RT pull must detect the generation change";

    // 控制线程 tick 驱动编排（drain 会 wake_control，这里以 5ms 轮询兜底）。
    bool executed = false;
    for (int i = 0; i < 600 && !executed; ++i) {
        EXPECT_EQ(rt.poll_control(), runtime::ClientRuntime::ControlPoll::Continue);
        executed = store->resync_events() == 1;
        if (!executed) {
            std::this_thread::sleep_for(5ms);
        }
    }
    ASSERT_TRUE(executed) << "resync orchestration must complete via poll_control ticks";
    EXPECT_TRUE(gate->allows_push());
    EXPECT_FALSE(store->resync_pending());
    EXPECT_TRUE(rt.playback_running());
    EXPECT_GE(mock->stop_calls(), 1u);
    EXPECT_GE(mock->start_calls(), 2u);
    EXPECT_EQ(mock->max_concurrent_callbacks(), 1) << "Execute must join the old RT thread";

    // 新流 burst：无假前向重锚、无二次 resync（threaded 消费可能合法 Starved/drop，
    // 不在此断言水位终态）。
    push_new_stream(*store, *tracker, store->target_slots() + 2);
    std::this_thread::sleep_for(60ms);
    const auto snap = rt.take_diagnostics_snapshot();
    EXPECT_EQ(snap.playout.resync_events, 1u);
    EXPECT_EQ(snap.playout.forward_reanchors, 0u);
    EXPECT_TRUE(gate->allows_push());

    rt.stop();
    EXPECT_EQ(rt.state(), runtime::RuntimeState::Stopped);
    EXPECT_TRUE(gate->allows_push());
    EXPECT_EQ(rt.playback_state(), audio::PlaybackState::Inactive);
    EXPECT_EQ(mock->max_concurrent_callbacks(), 1) << "no double consumer across the whole session";
}

// runtime 级设备切换 NO-reset：真实数据面旧流在播，显式切换 + 切回
// 跟随——PushGate 全程 Running（resync 门与设备事务正交）、store 时间轴结转、
// source_clock generation 不变（SSRC 身份不动）、resync_events 恒 0。
TEST(ClientRuntimeResyncTest, DeviceSwitchNeverQuiescesOrResets)
{
    ResyncServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto mock_owned = std::make_unique<MockPlayback>(MockPlayback::Behavior { });
    auto* mock = mock_owned.get();
    runtime::ClientRuntime rt(fixture.io, make_runtime_config(fixture.tcp_port));
    runtime::ClientRuntimeTestAccess::set_playback(rt, std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    ASSERT_TRUE(rt.start());
    auto gate = runtime::ClientRuntimeTestAccess::push_gate(rt);
    auto* store = runtime::ClientRuntimeTestAccess::playout_controller(rt);
    ASSERT_NE(store, nullptr);
    ASSERT_TRUE(wait_associated(rt));
    ASSERT_TRUE(seed_old_stream(fixture, *store, 8));
    ASSERT_TRUE(drive_to_content(*mock, *store));

    const auto frontier = store->frontier();
    const auto playhead = store->playhead_media();
    const auto play_sequence = store->play_sequence();
    const auto epoch = store->epoch();
    const auto lead = store->lead_frames();
    const auto target = store->target_slots();
    const auto generation = rt.take_diagnostics_snapshot().source_clock.generation;
    ASSERT_EQ(store->resync_events(), 0u);
    ASSERT_TRUE(gate->allows_push());

    // 显式切换到 dev-b。
    auto switched = rt.set_playback_device(audio::AudioDeviceId("dev-b"));
    ASSERT_TRUE(switched.has_value());
    EXPECT_EQ(switched->outcome, audio::SwitchOutcome::Switched);
    EXPECT_TRUE(gate->allows_push()) << "device switch must never touch the resync gate";
    EXPECT_EQ(store->state(), audio::PlayoutState::Content);
    EXPECT_EQ(store->frontier(), frontier);
    EXPECT_EQ(store->playhead_media(), playhead);
    EXPECT_EQ(store->play_sequence(), play_sequence);
    EXPECT_EQ(store->epoch(), epoch);
    EXPECT_EQ(store->lead_frames(), lead);
    EXPECT_EQ(store->target_slots(), target);
    EXPECT_FALSE(store->resync_pending());
    EXPECT_EQ(store->resync_events(), 0u);
    EXPECT_EQ(rt.take_diagnostics_snapshot().source_clock.generation, generation)
        << "SSRC identity unchanged across device switch";
    EXPECT_TRUE(rt.playback_running());
    EXPECT_EQ(rt.playback_state(), audio::PlaybackState::Running);
    EXPECT_EQ(mock->start_calls(), 2u);
    EXPECT_EQ(mock->stop_calls(), 1u);

    // 时间轴继续：播放头从切换前的位置前进（不是 reset 后从 0 重攒）。
    // 速率执行器按 lead 误差微调每拍帧数（±0.5%），单拍不一定跨整槽——
    // 驱动 3 拍（≥1432 帧 > 2 槽）后 play_sequence 必然前进。
    mock->invoke_callback();
    mock->invoke_callback();
    mock->invoke_callback();
    EXPECT_GT(store->playhead_media(), playhead);
    EXPECT_GT(store->play_sequence(), play_sequence);
    EXPECT_EQ(store->resync_events(), 0u);

    // 切回跟随系统（nullopt）：同样不 reset、不 quiesce。
    const auto playhead2 = store->playhead_media();
    auto followed = rt.set_playback_device(std::nullopt);
    ASSERT_TRUE(followed.has_value());
    EXPECT_EQ(followed->outcome, audio::SwitchOutcome::Switched);
    EXPECT_TRUE(gate->allows_push());
    EXPECT_EQ(store->frontier(), frontier);
    EXPECT_EQ(store->playhead_media(), playhead2);
    EXPECT_EQ(store->resync_events(), 0u);
    EXPECT_EQ(rt.take_diagnostics_snapshot().source_clock.generation, generation);
    EXPECT_EQ(mock->start_calls(), 3u);

    rt.stop();
    EXPECT_EQ(rt.state(), runtime::RuntimeState::Stopped);
    EXPECT_TRUE(gate->allows_push());
}

// ---- 5. silent-death / delayed backend-error handshake ----

void exercise_delayed_playback_error(bool report_pending_error)
{
    ResyncServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    MockPlayback::Behavior behavior;
    behavior.report_pending_error = report_pending_error;
    auto mock_owned = std::make_unique<MockPlayback>(behavior);
    auto* mock = mock_owned.get();
    runtime::ClientRuntime rt(fixture.io, make_runtime_config(fixture.tcp_port));
    runtime::ClientRuntimeTestAccess::set_playback(rt, std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    ASSERT_TRUE(rt.start());

    std::promise<void> entered;
    auto entered_future = entered.get_future();
    std::promise<void> release;
    auto released = release.get_future().share();
    mock->defer_stream_death(audio::AudioError::BackendFailed, entered, released);
    const bool event_entered = entered_future.wait_for(3s) == std::future_status::ready;
    if (!event_entered) {
        release.set_value(); // unblock backend teardown before ASSERT early-return
    }
    ASSERT_TRUE(event_entered);

    // The error is deliberately later than this supervision tick. A premature
    // restart enters mock.stop() and blocks joining the held event thread.
    auto poll = std::async(std::launch::async, [&] { return rt.poll_control(); });
    const auto poll_status = poll.wait_for(1000ms);
    if (report_pending_error) {
        auto second = std::async(std::launch::async, [&] { return rt.poll_control(); });
        const auto second_status = second.wait_for(1000ms);
        release.set_value();
        EXPECT_NE(second_status, std::future_status::timeout)
            << "pending-error fence must survive more than one supervision tick";
        EXPECT_EQ(second.get(), runtime::ClientRuntime::ControlPoll::Continue);
    } else {
        release.set_value();
    }
    const auto poll_result = poll.get();

    EXPECT_NE(poll_status, std::future_status::timeout)
        << "silent-death supervision ran ahead of the backend error callback";
    EXPECT_EQ(poll_result, runtime::ClientRuntime::ControlPoll::Continue);
    EXPECT_EQ(mock->start_calls(), 1u) << "the held error must not be misclassified as silent death";
    ASSERT_TRUE(wait_for([&] {
        return rt.state() == runtime::RuntimeState::Degraded
            && rt.last_audio_error() == audio::AudioError::BackendFailed;
    })) << "the original current-generation error was swallowed";
    EXPECT_EQ(rt.state(), runtime::RuntimeState::Degraded);
    EXPECT_EQ(rt.poll_control(), runtime::ClientRuntime::ControlPoll::StopDegraded);
    EXPECT_EQ(mock->start_calls(), 1u);

    rt.stop();
    EXPECT_EQ(rt.state(), runtime::RuntimeState::Stopped);
}

TEST(ClientRuntimeErrorHandshakeTest, DelayedBackendErrorWinsOverSilentDeathTick)
{
    exercise_delayed_playback_error(false);
}

TEST(ClientRuntimeErrorHandshakeTest, PendingBackendErrorFencesSilentDeath)
{
    exercise_delayed_playback_error(true);
}

TEST(ClientRuntimeErrorHandshakeTest, ControlTickDispatchesRtPendingError)
{
    ResyncServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto mock_owned = std::make_unique<MockPlayback>(MockPlayback::Behavior { });
    auto* mock = mock_owned.get();
    runtime::ClientRuntime rt(fixture.io, make_runtime_config(fixture.tcp_port));
    runtime::ClientRuntimeTestAccess::set_playback(rt, std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    ASSERT_TRUE(rt.start());

    mock->report_rt_error(audio::AudioError::BackendFailed);
    (void)rt.poll_control();
    ASSERT_TRUE(wait_for([&] {
        return rt.state() == runtime::RuntimeState::Degraded
            && rt.last_audio_error() == audio::AudioError::BackendFailed;
    })) << "control tick must deliver an RT error even without a platform error callback";
    EXPECT_EQ(mock->start_calls(), 1u);
    rt.stop();
}

// ---- 3. 干净起步 ----

// fresh start 无残留：快照全零（resync/frontier/estimator/source_clock）、
// gate Running、Prebuffer。stop 后同一对象 start() 拒绝（一次性生命周期）；
// 重发起 = 新对象，新 runtime 在同一 server 上同样全零——estimator /
// tracker / gate / store 都不携带上一会话的任何状态。
TEST(ClientRuntimeCleanStartTest, HandshakeGeometryFailureKeepsSpecificStartError)
{
    ResyncServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto cfg = make_runtime_config(fixture.tcp_port);
    cfg.playout_capacity_ms = 34.0; // 10ms 槽四舍五入为 3 槽，低于 PLAYOUT_MIN_CAPACITY_SLOTS
    runtime::ClientRuntime rt(fixture.io, cfg);
    auto mock = std::make_unique<MockPlayback>(MockPlayback::Behavior { });
    runtime::ClientRuntimeTestAccess::set_playback(rt, std::make_unique<audio::PlaybackManager>(std::move(mock), nullptr));

    EXPECT_FALSE(rt.start());
    EXPECT_EQ(rt.state(), runtime::RuntimeState::Stopped);
    const auto error = rt.last_start_error();
    EXPECT_NE(error.find("播放窗口容量无效"), std::string::npos) << error;
    EXPECT_NE(error.find("3 槽"), std::string::npos) << error;
}

TEST(ClientRuntimeCleanStartTest, FreshStartCarriesNoResidue)
{
    ResyncServerFixture fixture;
    ASSERT_TRUE(fixture.start());

    const auto expect_clean = [](runtime::ClientRuntime& rt) {
        EXPECT_EQ(rt.state(), runtime::RuntimeState::Running);
        const auto snap = rt.take_diagnostics_snapshot();
        EXPECT_EQ(snap.playout.resync_events, 0u);
        EXPECT_EQ(snap.playout.frontier, 0u);
        EXPECT_EQ(snap.playout.play_sequence, 0u);
        EXPECT_EQ(snap.playout.epoch, 0u);
        EXPECT_EQ(snap.playout.drop_events, 0u);
        EXPECT_EQ(snap.playout.reanchor_count, 0u);
        EXPECT_EQ(snap.net_ex.estimator_packets, 0u);
        EXPECT_FALSE(snap.source_clock.valid);
        EXPECT_EQ(snap.source_clock.generation, 0u);
        EXPECT_EQ(snap.playout.playout_state, 0u); // Prebuffer
        EXPECT_TRUE(snap.playback_running);
        EXPECT_TRUE(runtime::ClientRuntimeTestAccess::push_gate(rt)->allows_push());
        EXPECT_FALSE(runtime::ClientRuntimeTestAccess::playout_controller(rt)->resync_pending());
        EXPECT_EQ(rt.last_audio_error(), audio::AudioError::None);
    };

    {
        auto mock_owned = std::make_unique<MockPlayback>(MockPlayback::Behavior { });
        auto* mock = mock_owned.get();
        runtime::ClientRuntime rt(fixture.io, make_runtime_config(fixture.tcp_port));
        runtime::ClientRuntimeTestAccess::set_playback(rt, std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
        ASSERT_TRUE(rt.start());
        expect_clean(rt);
        ASSERT_TRUE(wait_associated(rt));
        ASSERT_TRUE(seed_old_stream(fixture, *runtime::ClientRuntimeTestAccess::playout_controller(rt), 3));
        mock->invoke_callback(); // 留下"用过"的痕迹（frontier/estimator/generation 非零）
        rt.stop();
        EXPECT_EQ(rt.state(), runtime::RuntimeState::Stopped);
        EXPECT_FALSE(rt.start()) << "lifecycle is one-shot: re-initiation = new object";
    }

    // 全新 ClientRuntime（同一 server fixture）——无任何上一会话残留。
    auto mock_owned = std::make_unique<MockPlayback>(MockPlayback::Behavior { });
    runtime::ClientRuntime rt2(fixture.io, make_runtime_config(fixture.tcp_port));
    runtime::ClientRuntimeTestAccess::set_playback(rt2, std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    ASSERT_TRUE(rt2.start());
    expect_clean(rt2);
    rt2.stop();
    EXPECT_EQ(rt2.state(), runtime::RuntimeState::Stopped);
    EXPECT_TRUE(runtime::ClientRuntimeTestAccess::push_gate(rt2)->allows_push());
}

// ---- 4. 干净死亡 ----

// 控制面死亡：keepalive 判死 → Degraded → poll_control=StopDegraded → stop
// 干净（gate Running / playback Inactive / poll_control 事后安全 / stop 幂等）。
// UDP 数据面仍活着（心跳继续 ACK）——Degraded 纯由控制面信号判出。
TEST(ClientRuntimeCleanDeathTest, ControlPlaneDeathDegradesAndTearsDownCleanly)
{
    ResyncServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto mock_owned = std::make_unique<MockPlayback>(MockPlayback::Behavior { });
    auto* mock = mock_owned.get();
    runtime::ClientRuntime rt(fixture.io, make_runtime_config(fixture.tcp_port));
    runtime::ClientRuntimeTestAccess::set_playback(rt, std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    ASSERT_TRUE(rt.start());
    auto gate = runtime::ClientRuntimeTestAccess::push_gate(rt);
    ASSERT_TRUE(wait_associated(rt));

    fixture.kill_control_plane();
    // 判死节奏：3 次 miss × 1s keepalive 间隔（socket 已关 → 读立即 EOF）。
    ASSERT_TRUE(wait_for([&] { return rt.state() == runtime::RuntimeState::Degraded; }, 8000ms))
        << "proto keepalive (1s) must latch Degraded after control-plane death";
    EXPECT_EQ(rt.poll_control(), runtime::ClientRuntime::ControlPoll::StopDegraded);
    EXPECT_NE(rt.last_terminal_reason(), runtime::ClientRuntime::TerminalReason::None);
    EXPECT_STRNE(rt.last_terminal_error(), "");

    rt.stop();
    EXPECT_EQ(rt.state(), runtime::RuntimeState::Stopped);
    EXPECT_TRUE(gate->allows_push()) << "teardown must not leave the push gate quiesced";
    EXPECT_FALSE(rt.playback_running());
    EXPECT_EQ(rt.playback_state(), audio::PlaybackState::Inactive);
    EXPECT_GE(mock->stop_calls(), 1u);
    EXPECT_EQ(mock->max_concurrent_callbacks(), 0); // manual backend：无线程残留
    // 事后安全：Stopped 上 poll_control / 二次 stop 都是 no-op，不崩不挂。
    EXPECT_EQ(rt.poll_control(), runtime::ClientRuntime::ControlPoll::Continue);
    rt.stop();
    EXPECT_EQ(rt.state(), runtime::RuntimeState::Stopped);
}

// 播放链耗尽：设备错误 + 跟随候选 start 恒败（FormatUnsupported 非瞬时）→
// restart_on_error 链耗尽 → Fatal → poll_control=StopFatal → stop 干净。
// Fatal 保留错误通道（停止原因可查）；gate 不残留静止态。
TEST(ClientRuntimeCleanDeathTest, PlaybackChainExhaustionFatalStopsCleanly)
{
    ResyncServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto mock_owned = std::make_unique<MockPlayback>(MockPlayback::Behavior { });
    auto* mock = mock_owned.get();
    runtime::ClientRuntime rt(fixture.io, make_runtime_config(fixture.tcp_port));
    runtime::ClientRuntimeTestAccess::set_playback(rt, std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    ASSERT_TRUE(rt.start());
    auto gate = runtime::ClientRuntimeTestAccess::push_gate(rt);

    // 跟随系统候选（nullopt）恒败：单候选链 → 非瞬时错误 → 立即 Fatal。
    mock->fail_device(std::nullopt, audio::AudioError::FormatUnsupported);
    mock->simulate_stream_death(audio::AudioError::DeviceDisconnected);
    EXPECT_NE(rt.last_audio_error(), audio::AudioError::None);

    EXPECT_EQ(rt.poll_control(), runtime::ClientRuntime::ControlPoll::StopFatal);
    EXPECT_EQ(rt.playback_state(), audio::PlaybackState::Fatal);
    EXPECT_EQ(rt.last_terminal_reason(), runtime::ClientRuntime::TerminalReason::PlaybackFatal);
    EXPECT_STREQ(rt.last_terminal_error(), "播放设备异常");

    rt.stop();
    EXPECT_EQ(rt.state(), runtime::RuntimeState::Stopped);
    EXPECT_TRUE(gate->allows_push());
    EXPECT_EQ(rt.playback_state(), audio::PlaybackState::Inactive);
    EXPECT_NE(rt.last_audio_error(), audio::AudioError::None) << "Fatal keeps the stop reason";
    EXPECT_EQ(rt.poll_control(), runtime::ClientRuntime::ControlPoll::Continue);
    rt.stop(); // 幂等
    EXPECT_EQ(rt.state(), runtime::RuntimeState::Stopped);
}

// WaitDrain 期间 stop：stop_locked 取消静止协议（finish → gate Running），
// 迟到的 recv strand drain 确认 CAS 失败 no-op——teardown 后 gate 不残留
// 静止态（不半活），poll_control 事后安全。
TEST(ClientRuntimeCleanDeathTest, StopDuringQuiesceRestoresGateAndTearsDown)
{
    ResyncServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto mock_owned = std::make_unique<MockPlayback>(MockPlayback::Behavior { });
    auto* mock = mock_owned.get();
    runtime::ClientRuntime rt(fixture.io, make_runtime_config(fixture.tcp_port));
    runtime::ClientRuntimeTestAccess::set_playback(rt, std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    ASSERT_TRUE(rt.start());
    auto gate = runtime::ClientRuntimeTestAccess::push_gate(rt);
    auto* store = runtime::ClientRuntimeTestAccess::playout_controller(rt);
    auto* tracker = runtime::ClientRuntimeTestAccess::source_clock(rt);
    ASSERT_NE(store, nullptr);
    ASSERT_NE(tracker, nullptr);
    ASSERT_TRUE(wait_associated(rt));
    ASSERT_TRUE(seed_old_stream(fixture, *store, 2));
    mock->invoke_callback(); // pull 锚定 generation 0（Prebuffer 拍也锚定）

    bump_source_generation(*tracker);
    mock->invoke_callback();
    ASSERT_TRUE(store->resync_pending());

    // tick1：begin（gate 进入静止等待；drain 可能已异步完成，两者都拦截）。
    EXPECT_EQ(rt.poll_control(), runtime::ClientRuntime::ControlPoll::Continue);
    EXPECT_FALSE(gate->allows_push());
    EXPECT_EQ(store->resync_events(), 0u) << "Execute must not have run yet";

    // WaitDrain/Quiesced 期间直接 stop：取消协议，gate 还原 Running。
    rt.stop();
    EXPECT_EQ(rt.state(), runtime::RuntimeState::Stopped);
    EXPECT_TRUE(gate->allows_push());
    EXPECT_EQ(rt.playback_state(), audio::PlaybackState::Inactive);
    EXPECT_GE(mock->stop_calls(), 1u);

    // 迟到 drain（若尚未跑）此刻 CAS 失败 no-op：gate 保持 Running。
    std::this_thread::sleep_for(30ms);
    EXPECT_TRUE(gate->allows_push());
    EXPECT_EQ(rt.poll_control(), runtime::ClientRuntime::ControlPoll::Continue);
}

// stop 必须排空**已经通过生命门**的 arrival observer，而不是只检查门快照。
// observer 在 estimator/store 更新前确定性阻塞；并发 stop 在 observer 释放前
// 不得返回，释放后只允许这一帧完成更新，此后再投递的帧必须完全冻结。
TEST(ClientRuntimeCleanDeathTest, StopDrainsArrivalObserverThatPassedLifetimeGate)
{
    ResyncServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto mock_owned = std::make_unique<MockPlayback>(MockPlayback::Behavior { });
    runtime::ClientRuntime rt(fixture.io, make_runtime_config(fixture.tcp_port));
    runtime::ClientRuntimeTestAccess::set_playback(rt, std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));

    std::promise<void> entered;
    auto entered_future = entered.get_future();
    std::promise<void> release;
    auto release_future = release.get_future().share();
    runtime::ClientRuntimeTestAccess::set_arrival_observer_hook(rt, [&entered, release_future] {
        entered.set_value();
        release_future.wait();
    });

    ASSERT_TRUE(rt.start());
    auto* store = runtime::ClientRuntimeTestAccess::playout_controller(rt);
    ASSERT_NE(store, nullptr);
    ASSERT_TRUE(wait_associated(rt));
    ASSERT_TRUE(broadcast_audio(fixture, 0, 0, kSsrcOld));
    ASSERT_EQ(entered_future.wait_for(3s), std::future_status::ready)
        << "arrival observer must be parked after passing the lifetime gate";

    // 服务端必须仍认为会话存活，stop 后的投递路径才存在：把控制面标成已死，
    // stop() 跳过 best-effort Disconnect（正常 stop 会真的断开并让服务端删会话）。
    runtime::ClientRuntimeTestAccess::set_control_plane_dead(rt, true);
    auto stopping = std::async(std::launch::async, [&rt] { rt.stop(); });
    struct ReleaseGuard {
        std::promise<void>& promise;
        ~ReleaseGuard()
        {
            try {
                promise.set_value();
            } catch (...) {
            }
        }
    } release_guard { release };

    const auto gate_deadline = std::chrono::steady_clock::now() + 1s;
    while (runtime::ClientRuntimeTestAccess::receive_lifetime_allows_receive(rt)
        && std::chrono::steady_clock::now() < gate_deadline) {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_FALSE(runtime::ClientRuntimeTestAccess::receive_lifetime_allows_receive(rt))
        << "stop must close the lifetime gate before waiting for the observer";
    EXPECT_EQ(stopping.wait_for(0ms), std::future_status::timeout)
        << "stop must wait for the admitted observer";
    EXPECT_EQ(rt.state(), runtime::RuntimeState::Stopping);
    // stop 持 lifecycle mutex 等屏障；此时不得调用同样取该锁的诊断快照。
    EXPECT_EQ(store->frontier(), 0u);

    release.set_value();
    const auto stopped = stopping.wait_for(3s);
    EXPECT_EQ(stopped, std::future_status::ready);
    if (stopped == std::future_status::ready) {
        stopping.get();
    }
    EXPECT_EQ(rt.state(), runtime::RuntimeState::Stopped);
    const auto after = rt.take_diagnostics_snapshot();
    EXPECT_EQ(after.net_ex.estimator_packets, 1u)
        << "the admitted observer completes exactly once before stop returns";
    EXPECT_EQ(store->frontier(), 0u);

    ASSERT_TRUE(broadcast_audio(fixture, 1, kF, kSsrcOld));
    EXPECT_TRUE(rt.drain_receive_strand(1s));
    const auto frozen = rt.take_diagnostics_snapshot();
    EXPECT_EQ(frozen.net_ex.estimator_packets, after.net_ex.estimator_packets);
    EXPECT_EQ(frozen.playout.frontier, after.playout.frontier);
}

// stop 先把 receive lifetime gate 置 Stopped，随后 resync.finish 仍把 PushGate
// 恢复 Running（既有契约）。暂停真实 recv strand 后投递真实音频/marker，再 stop
// 并继续投递：success completion 与 close task 的先后由 io 调度决定，但无论
// handler 是否得到调度，frame/arrival/marker 三个 tap 的诊断与 store 都必须冻结。
TEST(ClientRuntimeCleanDeathTest, StopKeepsPostStopAudioAndMarkerTapsFrozen)
{
    ResyncServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto mock_owned = std::make_unique<MockPlayback>(MockPlayback::Behavior { });
    runtime::ClientRuntime rt(fixture.io, make_runtime_config(fixture.tcp_port));
    runtime::ClientRuntimeTestAccess::set_playback(rt, std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    ASSERT_TRUE(rt.start());
    auto* store = runtime::ClientRuntimeTestAccess::playout_controller(rt);
    auto gate = runtime::ClientRuntimeTestAccess::push_gate(rt);
    ASSERT_NE(store, nullptr);
    ASSERT_TRUE(wait_associated(rt));
    ASSERT_TRUE(seed_old_stream(fixture, *store, 4));
    ASSERT_TRUE(broadcast_marker(fixture, 4, 4 * kF + 7, kSsrcOld));
    ASSERT_TRUE(wait_for([&] {
        const auto snap = rt.take_diagnostics_snapshot();
        return snap.net_ex.estimator_markers_noted >= 1
            && snap.source_clock.source_silence;
    })) << "marker tap must be active before the stop case";

    ReceiveStrandPause pause(rt);
    ASSERT_TRUE(pause.posted());
    ASSERT_TRUE(pause.wait_entered());
    const auto before = rt.take_diagnostics_snapshot();

    // 先投递真实 datagram；大 seq 缺口与新 marker 时间戳若漏进 tap，会显著
    // 改变 estimator/source clock/store。暂停 strand 使 stop 与 completion 竞态
    // 可重复，而不假设 IOCP/strand 对 close 与 success completion 的固定顺序。
    for (std::uint16_t s = 100; s < 132; ++s) {
        ASSERT_TRUE(broadcast_audio(fixture, s, s * kF, kSsrcOld));
    }
    for (std::uint16_t m = 0; m < 8; ++m) {
        ASSERT_TRUE(broadcast_marker(fixture, static_cast<std::uint16_t>(200 + m),
            (1000 + m) * kF, kSsrcOld));
    }
    std::this_thread::sleep_for(30ms); // 给 loopback/IOCP completion 入队时间

    // 同 StopDrainsArrivalObserverThatPassedLifetimeGate：让服务端保留会话，
    // 否则正常 stop 发出的 Disconnect 会立刻删掉投递目标。
    runtime::ClientRuntimeTestAccess::set_control_plane_dead(rt, true);
    rt.stop();
    EXPECT_EQ(rt.state(), runtime::RuntimeState::Stopped);
    EXPECT_TRUE(gate->allows_push()) << "existing post-stop PushGate contract must stay unchanged";

    // stop 后继续投递；此时 socket 的 close 任务仍排在 pause 后，发送路径真实存在。
    for (std::uint16_t s = 132; s < 148; ++s) {
        EXPECT_TRUE(broadcast_audio(fixture, s, s * kF, kSsrcOld));
    }
    for (std::uint16_t m = 8; m < 12; ++m) {
        EXPECT_TRUE(broadcast_marker(fixture, static_cast<std::uint16_t>(200 + m),
            (1000 + m) * kF, kSsrcOld));
    }
    pause.release();
    // stop 后排入的 teardown barrier 必须排在 close 任务后执行；io 仍在运行。
    EXPECT_TRUE(rt.drain_receive_strand(1s));
    // 给已入队的 receive/close handler 一个有界执行窗口；这里不要求 UDP
    // accepted 计数增长，避免把 io 调度顺序误当成 lifetime gate 的契约。
    std::this_thread::sleep_for(50ms);

    const auto after = rt.take_diagnostics_snapshot();
    EXPECT_EQ(after.net.injected_audio_drops, before.net.injected_audio_drops);
    EXPECT_EQ(after.net.estimator_jitter_ms, before.net.estimator_jitter_ms);
    EXPECT_EQ(after.net.estimator_base_delay_ms, before.net.estimator_base_delay_ms);
    EXPECT_EQ(after.net.estimator_transit_ms, before.net.estimator_transit_ms);
    EXPECT_EQ(after.net_ex.estimator_packets, before.net_ex.estimator_packets);
    EXPECT_EQ(after.net_ex.estimator_gap_events, before.net_ex.estimator_gap_events);
    EXPECT_EQ(after.net_ex.estimator_missing_packets, before.net_ex.estimator_missing_packets);
    EXPECT_EQ(after.net_ex.estimator_timeline_gap_events, before.net_ex.estimator_timeline_gap_events);
    EXPECT_EQ(after.net_ex.estimator_markers_noted, before.net_ex.estimator_markers_noted);
    EXPECT_EQ(after.source_clock.valid, before.source_clock.valid);
    EXPECT_EQ(after.source_clock.generation, before.source_clock.generation);
    EXPECT_EQ(after.source_clock.frontier_media, before.source_clock.frontier_media);
    EXPECT_EQ(after.source_clock.exact_source_media, before.source_clock.exact_source_media);
    EXPECT_EQ(after.source_clock.source_silence, before.source_clock.source_silence);
    EXPECT_EQ(after.source_clock.marker_media, before.source_clock.marker_media);
    EXPECT_EQ(after.playout.frontier, before.playout.frontier);
    EXPECT_EQ(after.playout.media_frontier, before.playout.media_frontier);
    EXPECT_EQ(after.playout.play_sequence, before.playout.play_sequence);
    EXPECT_EQ(after.playout.target_slots, before.playout.target_slots);
    EXPECT_EQ(after.playout.target_changes, before.playout.target_changes);
    EXPECT_EQ(after.playout.drop_events, before.playout.drop_events);
    EXPECT_EQ(after.playout.reanchor_count, before.playout.reanchor_count);
    EXPECT_EQ(after.playout.resync_events, before.playout.resync_events);
    EXPECT_EQ(after.playout.consecutive_oow, before.playout.consecutive_oow);
    EXPECT_EQ(store->frontier(), before.playout.frontier) << "frame push tap must stay gated";
}

// 外部 io_context 比 runtime 活得久：recv strand 暂停时 stop 并销毁 runtime，
// 已排队的真实音频/marker completion 与 close 任务仍持有 UdpClient State。
// 回调共享依赖在 runtime 析构后保持存活，strand 排空后必须全部释放。
TEST(ClientRuntimeCleanDeathTest, RuntimeDestructionWithQueuedDatagramsReleasesSharedDependencies)
{
    ResyncServerFixture fixture;
    ASSERT_TRUE(fixture.start());
    auto mock_owned = std::make_unique<MockPlayback>(MockPlayback::Behavior { });
    auto rt = std::make_unique<runtime::ClientRuntime>(
        fixture.io, make_runtime_config(fixture.tcp_port));
    runtime::ClientRuntimeTestAccess::set_playback(*rt, std::make_unique<audio::PlaybackManager>(std::move(mock_owned), nullptr));
    ASSERT_TRUE(rt->start());
    auto* store = runtime::ClientRuntimeTestAccess::playout_controller(*rt);
    auto gate = runtime::ClientRuntimeTestAccess::push_gate(*rt);
    ASSERT_NE(store, nullptr);
    ASSERT_TRUE(wait_associated(*rt));
    ASSERT_TRUE(seed_old_stream(fixture, *store, 2));
    const auto controller_weak = runtime::ClientRuntimeTestAccess::playout_controller_weak(*rt);
    const auto tracker_weak = runtime::ClientRuntimeTestAccess::source_clock_weak(*rt);
    ASSERT_FALSE(controller_weak.expired());
    ASSERT_FALSE(tracker_weak.expired());

    ReceiveStrandPause pause(*rt);
    ASSERT_TRUE(pause.posted());
    ASSERT_TRUE(pause.wait_entered());
    for (std::uint16_t s = 20; s < 36; ++s) {
        ASSERT_TRUE(broadcast_audio(fixture, s, s * kF, kSsrcOld));
    }
    for (std::uint16_t m = 0; m < 4; ++m) {
        ASSERT_TRUE(broadcast_marker(fixture, static_cast<std::uint16_t>(40 + m),
            (500 + m) * kF, kSsrcOld));
    }
    std::this_thread::sleep_for(30ms);

    rt->stop();
    EXPECT_TRUE(gate->allows_push());
    rt.reset(); // io_context 与 recv strand 仍存活

    // pause/close 任务持有的 State 仍持有三个 tap/frame handler 的共享依赖。
    EXPECT_FALSE(controller_weak.expired());
    EXPECT_FALSE(tracker_weak.expired());
    pause.release();
    ASSERT_TRUE(wait_for([&] {
        return controller_weak.expired() && tracker_weak.expired();
    }, 5000ms)) << "receive strand must drain and release captured dependencies";
}

} // namespace
