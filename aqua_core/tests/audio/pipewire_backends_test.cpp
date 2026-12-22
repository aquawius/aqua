#include "audio/capture/pipewire/pipewire_audio_capture.h"
#include "audio/devices/pipewire/pipewire_device_manager.h"
#include "audio/playback/pipewire/pipewire_audio_playback.h"

#include "aqua/audio/devices/audio_device_manager.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

namespace aqua::audio {
namespace {

using namespace std::chrono_literals;

class StubDeviceManager final : public AudioDeviceManager {
public:
    explicit StubDeviceManager(AudioDevice device) noexcept
        : device_(std::move(device))
    {
    }

    [[nodiscard]] std::vector<AudioDevice> enumerate(AudioDeviceDirection direction) const override
    {
        return direction == device_.direction ? std::vector<AudioDevice> { device_ }
                                              : std::vector<AudioDevice> { };
    }

    [[nodiscard]] std::optional<AudioDevice> default_device(AudioDeviceDirection direction) const override
    {
        return direction == device_.direction ? std::optional<AudioDevice> { device_ } : std::nullopt;
    }

    [[nodiscard]] std::expected<AudioFormat, AudioError> default_format(
        AudioDeviceDirection, const std::optional<AudioDeviceId>&) const override
    {
        return AudioFormat { AudioEncoding::PCM_F32LE, 2, 48000 };
    }

    [[nodiscard]] std::expected<AudioDevice, AudioError> resolve(
        AudioDeviceDirection direction, const std::optional<AudioDeviceId>& requested) const override
    {
        if (direction != device_.direction) return std::unexpected(AudioError::DeviceNotFound);
        if (requested && !requested->empty() && *requested != device_.id) {
            return std::unexpected(AudioError::DeviceNotFound);
        }
        return device_;
    }

private:
    AudioDevice device_;
};

bool pipewire_session_available(const pipewire::PipeWireAudioDeviceManager& manager)
{
    return manager.enumerate_checked(AudioDeviceDirection::OUTPUT).has_value();
}

template <typename Predicate>
bool wait_until(Predicate predicate, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(10ms);
    }
    return predicate();
}

TEST(PipeWireBackendTest, PinnedMissingPlaybackTargetFailsQuickly)
{
    pipewire::PipeWireAudioDeviceManager probe;
    if (!pipewire_session_available(probe)) GTEST_SKIP() << "PipeWire session unavailable";

    StubDeviceManager devices(AudioDevice {
        AudioDeviceId("aqua_pipewire_missing_node"), "Missing", AudioDeviceDirection::OUTPUT, true });
    pipewire::PipeWireAudioPlayback playback(devices);
    AudioPlaybackConfig config;
    config.route = AudioRoute::pin(AudioDeviceId("aqua_pipewire_missing_node"));
    config.format = AudioFormat { AudioEncoding::PCM_F32LE, 2, 48000 };

    const auto started = std::chrono::steady_clock::now();
    const auto result = playback.start(config, [](std::span<std::byte>) noexcept -> std::uint32_t { return 0; });
    const auto elapsed = std::chrono::steady_clock::now() - started;

    EXPECT_FALSE(result.has_value());
    EXPECT_LT(elapsed, 2000ms);
    EXPECT_FALSE(playback.is_running());
    EXPECT_EQ(playback.generation(), kNoStreamGeneration);
}

TEST(PipeWireBackendTest, PinnedMissingCaptureTargetFailsQuickly)
{
    pipewire::PipeWireAudioDeviceManager probe;
    if (!pipewire_session_available(probe)) GTEST_SKIP() << "PipeWire session unavailable";

    StubDeviceManager devices(AudioDevice {
        AudioDeviceId("aqua_pipewire_missing_node"), "Missing", AudioDeviceDirection::OUTPUT, true });
    pipewire::PipeWireAudioCapture capture(devices);
    AudioCaptureConfig config;
    config.source = AudioCaptureSource::OUTPUT_LOOPBACK;
    config.route = AudioRoute::pin(AudioDeviceId("aqua_pipewire_missing_node"));
    config.format = AudioFormat { AudioEncoding::PCM_F32LE, 2, 48000 };

    const auto started = std::chrono::steady_clock::now();
    const auto result = capture.start(config, [](const AudioBlock&) noexcept { });
    const auto elapsed = std::chrono::steady_clock::now() - started;

    EXPECT_FALSE(result.has_value());
    EXPECT_LT(elapsed, 2000ms);
    EXPECT_FALSE(capture.is_running());
    EXPECT_EQ(capture.generation(), kNoStreamGeneration);
}

TEST(PipeWireBackendTest, CaptureStartStopCyclesStopCallbacks)
{
    pipewire::PipeWireAudioDeviceManager devices;
    if (!pipewire_session_available(devices)) GTEST_SKIP() << "PipeWire session unavailable";
    const auto default_format = devices.default_format(AudioDeviceDirection::INPUT, std::nullopt);
    if (!default_format) {
        GTEST_SKIP() << "No default input format: " << audio_error_name(default_format.error());
    }

    pipewire::PipeWireAudioCapture capture(devices);
    AudioCaptureConfig config;
    config.source = AudioCaptureSource::INPUT_DEVICE;
    config.format = *default_format;

    for (int cycle = 0; cycle < 2; ++cycle) {
        std::atomic<std::uint64_t> callbacks { 0 };
        const auto started = capture.start(config,
            [&callbacks](const AudioBlock&) noexcept { callbacks.fetch_add(1, std::memory_order_relaxed); });
        ASSERT_TRUE(started.has_value()) << (started ? "ok" : audio_error_name(started.error()));
        EXPECT_EQ(capture.info().format, *default_format);
        ASSERT_TRUE(wait_until([&callbacks] { return callbacks.load(std::memory_order_relaxed) > 0; }, 2s));
        ASSERT_TRUE(wait_until([&capture] { return capture.stats().has_position_sample; }, 2s));
        const auto stats = capture.stats();
        EXPECT_GT(stats.callbacks, 0u);
        EXPECT_GT(stats.captured_frames, 0u);
        EXPECT_TRUE(stats.has_position_sample);
        capture.stop();
        const auto after_stop = callbacks.load(std::memory_order_acquire);
        std::this_thread::sleep_for(50ms);
        EXPECT_EQ(callbacks.load(std::memory_order_acquire), after_stop);
    }
}

TEST(PipeWireBackendTest, CaptureRejectsFormatNotAdvertisedByDevice)
{
    pipewire::PipeWireAudioDeviceManager devices;
    if (!pipewire_session_available(devices)) GTEST_SKIP() << "PipeWire session unavailable";
    const auto default_format = devices.default_format(AudioDeviceDirection::INPUT, std::nullopt);
    if (!default_format) GTEST_SKIP() << "No default input format";

    pipewire::PipeWireAudioCapture capture(devices);
    AudioCaptureConfig config;
    config.source = AudioCaptureSource::INPUT_DEVICE;
    config.format = AudioFormat { AudioEncoding::PCM_U8, 7, 12345 };

    const auto started = capture.start(config, [](const AudioBlock&) noexcept { });
    ASSERT_FALSE(started.has_value());
    EXPECT_EQ(started.error(), AudioError::FormatUnsupported);
    EXPECT_FALSE(capture.is_running());
}

TEST(PipeWireBackendTest, PlaybackStartStopCyclesStopCallbacks)
{
    pipewire::PipeWireAudioDeviceManager devices;
    if (!pipewire_session_available(devices)) GTEST_SKIP() << "PipeWire session unavailable";
    const auto resolved = devices.resolve(AudioDeviceDirection::OUTPUT, std::nullopt);
    if (!resolved) {
        GTEST_SKIP() << "No default output device";
    }

    pipewire::PipeWireAudioPlayback playback(devices);
    AudioPlaybackConfig config;
    config.format = AudioFormat { AudioEncoding::PCM_F32LE, 2, 48000 };

    for (int cycle = 0; cycle < 2; ++cycle) {
        std::atomic<std::uint64_t> callbacks { 0 };
        const auto started = playback.start(config,
            [&callbacks](std::span<std::byte>) noexcept -> std::uint32_t {
                callbacks.fetch_add(1, std::memory_order_relaxed);
                return 0;
            });
        ASSERT_TRUE(started.has_value()) << (started ? "ok" : audio_error_name(started.error()));
        const auto info = playback.stream_info();
        EXPECT_EQ(info.device_id, resolved->id);
        EXPECT_EQ(info.sample_rate, config.format.sample_rate);
        EXPECT_EQ(info.channels, config.format.channels);
        ASSERT_TRUE(wait_until([&callbacks] { return callbacks.load(std::memory_order_relaxed) > 0; }, 2s));
        const auto after_callbacks = playback.stream_info();
        EXPECT_GT(after_callbacks.callback_count, 0u);
        EXPECT_EQ(after_callbacks.current_padding_frames, after_callbacks.output_buffering_frames);
        playback.stop();
        const auto after_stop = callbacks.load(std::memory_order_acquire);
        std::this_thread::sleep_for(50ms);
        EXPECT_EQ(callbacks.load(std::memory_order_acquire), after_stop);
    }
}

} // namespace
} // namespace aqua::audio
