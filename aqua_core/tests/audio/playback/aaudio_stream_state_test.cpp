#include "audio/playback/aaudio/aaudio_stream_state.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <thread>

namespace aqua::audio::aaudio::detail {
namespace {

    AAudioStream* fake_stream(std::uintptr_t address) noexcept
    {
        return reinterpret_cast<AAudioStream*>(address);
    }

    TEST(AAudioStreamStateTest, GenerationRejectsStreamPointerReuse)
    {
        auto& registry = error_callback_registry();
        auto* stream = fake_stream(0x1000);
        auto old_state = std::make_shared<StreamState>(7);
        auto new_state = std::make_shared<StreamState>(8);
        registry.add(stream, old_state);
        registry.remove(stream, old_state->generation);
        registry.add(stream, new_state); // 模拟 close 后同一地址被新流复用

        EXPECT_EQ(registry.find(stream, 7), nullptr);
        EXPECT_EQ(registry.find(stream, 8), new_state);
        registry.remove(stream, new_state->generation);
    }

    TEST(AAudioStreamStateTest, RetiredStateDropsLateError)
    {
        auto& registry = error_callback_registry();
        auto* stream = fake_stream(0x2000);
        auto state = std::make_shared<StreamState>(11);
        std::atomic<int> events { 0 };
        state->set_event_callback([&](const AudioStreamEvent&) noexcept {
            events.fetch_add(1, std::memory_order_relaxed);
        });
        registry.add(stream, state);

        // 模拟回调已经取得 shared_ptr，随后控制线程 stop 并移除注册项。
        auto in_flight = registry.find(stream, state->generation);
        ASSERT_NE(in_flight, nullptr);
        state->retire();
        registry.remove(stream, state->generation);
        state.reset();

        in_flight->report_fatal_once(AudioError::DeviceDisconnected);
        EXPECT_EQ(events.load(std::memory_order_relaxed), 0);
        EXPECT_EQ(in_flight->pending_error.load(std::memory_order_acquire), AudioError::None);
        EXPECT_EQ(in_flight->stale_events_dropped.load(std::memory_order_relaxed), 1U);
    }

    TEST(AAudioStreamStateTest, CallbackOutlivesPlaybackStateOwnership)
    {
        auto& registry = error_callback_registry();
        auto* stream = fake_stream(0x3000);
        auto state = std::make_shared<StreamState>(13);
        std::weak_ptr<StreamState> weak = state;
        std::promise<void> entered;
        std::promise<void> release;
        auto entered_future = entered.get_future();
        auto release_future = release.get_future();
        std::atomic<bool> completed { false };

        state->set_event_callback([&](const AudioStreamEvent&) noexcept {
            entered.set_value();
            release_future.wait();
            completed.store(true, std::memory_order_release);
        });
        registry.add(stream, state);

        std::thread callback([&]() noexcept {
            auto in_flight = registry.find(stream, state->generation);
            if (in_flight) {
                in_flight->report_fatal_once(AudioError::DeviceDisconnected);
            }
        });

        const auto status = entered_future.wait_for(std::chrono::seconds(2));
        if (status == std::future_status::ready) {
            // 模拟播放器析构：移除注册表并交出最后一个 owner 引用。
            registry.remove(stream, state->generation);
            state.reset();
            EXPECT_FALSE(weak.expired()); // 在途 callback 的 shared_ptr 仍保活状态
        }
        // 即使 wait_for 超时也先释放回调，避免 join 因竞态永久阻塞。
        release.set_value();
        callback.join();

        EXPECT_EQ(status, std::future_status::ready);
        EXPECT_TRUE(completed.load(std::memory_order_acquire));
        if (status != std::future_status::ready) {
            registry.remove(stream, 13);
        }
    }

    TEST(AAudioStreamStateTest, RtPendingErrorIsDispatchedOnceByStop)
    {
        auto state = std::make_shared<StreamState>(17);
        std::atomic<int> events { 0 };
        state->set_event_callback([&](const AudioStreamEvent& event) noexcept {
            EXPECT_EQ(event.generation, 17U);
            EXPECT_TRUE(state->error_dispatch_pending.load(std::memory_order_acquire));
            events.fetch_add(1, std::memory_order_relaxed);
        });

        state->report_fatal_rt(AudioError::BackendFailed);
        state->report_fatal_rt(AudioError::BackendFailed);
        EXPECT_FALSE(state->running.load(std::memory_order_acquire));
        EXPECT_TRUE(state->dispatch_pending_error());
        EXPECT_FALSE(state->dispatch_pending_error());
        EXPECT_EQ(events.load(std::memory_order_relaxed), 1);
    }

} // namespace
} // namespace aqua::audio::aaudio::detail
