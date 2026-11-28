#include "server_ui_state.h"

#include <aqua/audio/devices/audio_device_manager.h>
#include <aqua/logger/logger.h>

#include <gtest/gtest.h>

#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

TEST(ServerCaptureDeviceSnapshotTest, SystemErrorUsesNormalizedUtf8Message)
{
    using aqua::audio::AudioDevice;
    using aqua::gui::refresh_capture_device_snapshot;
    using aqua::gui::ServerUiState;

    const std::system_error error(
        std::make_error_code(std::errc::permission_denied), "raw narrow what()");
    ServerUiState state;
    const auto fail = [&]() -> std::optional<std::vector<AudioDevice>> {
        throw error;
    };

    EXPECT_FALSE(refresh_capture_device_snapshot(state, fail));
    EXPECT_EQ(state.enumeration_error, aqua::format_exception_message(error));
    EXPECT_EQ(state.enumeration_error.find("raw narrow what()"), std::string::npos);
}
