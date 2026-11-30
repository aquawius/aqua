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
