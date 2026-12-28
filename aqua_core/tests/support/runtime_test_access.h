#pragma once

#include "aqua/runtime/client_runtime.h"
#include "aqua/runtime/server_runtime.h"
#include "aqua/net/udp/udp_server.h"
#include "aqua/session/session_manager.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <utility>

namespace aqua::runtime {

class ClientRuntimeTestAccess {
public:
    static void set_playback(ClientRuntime& runtime,
        std::unique_ptr<audio::PlaybackManager> playback) noexcept
    {
        runtime.test_playback_ = std::move(playback);
    }

    // 直接把 PlaybackManager 装进运行槽（不经过 start）：诊断快照测试用它让
    // playback_->stream_info()（例如 engine_resampling）在无设备/无网络下可见。
    static void set_active_playback(ClientRuntime& runtime,
        std::unique_ptr<audio::PlaybackManager> playback) noexcept
    {
        runtime.playback_ = std::move(playback);
    }

    [[nodiscard]] static audio::PlayoutController* playout_controller(
        ClientRuntime& runtime) noexcept
    {
        return runtime.playout_controller_.get();
    }

    [[nodiscard]] static audio::SourceClockTracker* source_clock(
        ClientRuntime& runtime) noexcept
    {
        return runtime.source_clock_.get();
    }

    [[nodiscard]] static std::shared_ptr<PushGate> push_gate(
        ClientRuntime& runtime) noexcept
    {
        return runtime.push_gate_;
    }

    [[nodiscard]] static std::weak_ptr<audio::PlayoutController> playout_controller_weak(
        ClientRuntime& runtime) noexcept
    {
        return runtime.playout_controller_;
    }

    [[nodiscard]] static std::weak_ptr<audio::SourceClockTracker> source_clock_weak(
        ClientRuntime& runtime) noexcept
    {
        return runtime.source_clock_;
    }

    static bool post_on_receive_strand(ClientRuntime& runtime, std::function<void()> task)
    {
        return runtime.udp_.post_on_receive_strand(std::move(task));
    }

    static void set_arrival_observer_hook(ClientRuntime& runtime,
        std::function<void()> hook) noexcept
    {
        runtime.test_arrival_observer_hook_ = std::move(hook);
    }

    [[nodiscard]] static bool receive_lifetime_allows_receive(
        const ClientRuntime& runtime) noexcept
    {
        return runtime.receive_lifetime_gate_->allows_receive();
    }

    static void accumulate_playout_age(ClientRuntime& runtime,
        std::uint64_t age_ns) noexcept
    {
        runtime.accumulate_playout_age(age_ns);
    }

    [[nodiscard]] static double playout_age_p99_ms(
        const ClientRuntime& runtime) noexcept
    {
        return runtime.playout_age_p99_ms();
    }

    // 模拟"控制面已死"：stop() 会跳过 best-effort Disconnect，服务端会话因此
    // 保留到 reaper 超时。停止路径上仍有数据投递的用例需要这个前置状态——
    // 它们验证的是"服务端认为会话还活着时继续发包，客户端三个 tap 必须冻结"。
    // 不设这个标志的话，正常 stop 会真的发出 Disconnect、服务端当场删会话，
    // 用例的投递路径就不存在了（依赖"Disconnect 发不出去"才是错的）。
    static void set_control_plane_dead(ClientRuntime& runtime, bool dead) noexcept
    {
        runtime.control_plane_dead_.store(dead, std::memory_order_release);
    }
};

class ServerRuntimeTestAccess {
public:
    static void set_capture(ServerRuntime& runtime,
        std::unique_ptr<audio::CaptureManager> capture) noexcept
    {
        runtime.test_capture_ = std::move(capture);
    }

    static void record_resample_progress(ServerRuntime& runtime,
        std::span<const std::byte> input, std::size_t input_frame_bytes,
        audio::SampleRateConverter::Progress progress) noexcept
    {
        runtime.record_resample_progress(input, input_frame_bytes, progress);
    }

    static void on_capture_block(ServerRuntime& runtime,
        const audio::AudioBlock& block) noexcept
    {
        runtime.on_capture_block(block);
    }

    // 注入采集 SRC（诊断账本 src 段）：与 start_impl() 一致地同步写入群延迟。
    static void set_resampler(ServerRuntime& runtime,
        std::unique_ptr<audio::SampleRateConverter> resampler) noexcept
    {
        runtime.resampler_ = std::move(resampler);
        runtime.resample_latency_ms_ = runtime.resampler_ ? runtime.resampler_->latency_ms() : 0.0;
    }

    using ReapState = ServerRuntime::ReapState;

    [[nodiscard]] static ReapState make_reap_state(asio::io_context& io)
    {
        return ReapState(io);
    }

    static void check_udp_receive_health(ServerRuntime& runtime, ReapState& reap,
        std::chrono::milliseconds interval)
    {
        runtime.check_udp_receive_health(reap, interval);
    }

    [[nodiscard]] static session::SessionManager& sessions(ServerRuntime& runtime) noexcept
    {
        return *runtime.sessions_;
    }

    [[nodiscard]] static net::UdpServer& udp(ServerRuntime& runtime) noexcept
    {
        return runtime.udp_;
    }
};

} // namespace aqua::runtime
