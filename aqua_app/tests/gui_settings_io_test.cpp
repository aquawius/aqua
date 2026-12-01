#include "server_settings.h"
#include "server_ui_state.h"
#include "settings_io.h"
#include "ui_format.h"
#include "ui_strings.h"
#include "log_buffer.h"

#include <aqua/audio/audio_format.h>
#include <aqua/logger/logger.h>
#include <aqua/runtime/packet_geometry.h>

#include <SDL3/SDL.h>
#include <gtest/gtest.h>

#ifdef _WIN32
#include <Windows.h>
#endif

#include <cstdint>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

TEST(GuiTerminalStatusTest, ClientDistinguishesAudioBackendFromNetworkFailure)
{
    using aqua::audio::AudioError;
    using aqua::gui::client_terminal_status;

    const auto backend = client_terminal_status(false, AudioError::BackendFailed, "");
    EXPECT_NE(backend.find("播放后端错误"), std::string::npos);
    EXPECT_NE(backend.find("backend_failed"), std::string::npos);
    EXPECT_EQ(backend.find("网络"), std::string::npos);

    const auto network = client_terminal_status(false, AudioError::None, "");
    EXPECT_NE(network.find("网络/控制面中断"), std::string::npos);
    EXPECT_EQ(network.find("后端错误"), std::string::npos);

    const auto server_stopped = client_terminal_status(
        false, AudioError::None, "服务器已停止或会话失效");
    EXPECT_NE(server_stopped.find("服务器已停止"), std::string::npos);
    EXPECT_EQ(server_stopped.find("网络/控制面中断"), std::string::npos);

    const auto fatal = client_terminal_status(true, AudioError::FormatUnsupported, "");
    EXPECT_NE(fatal.find("播放链不可恢复"), std::string::npos);
    EXPECT_EQ(fatal.find("网络"), std::string::npos);
}

TEST(GuiTerminalStatusTest, ServerDistinguishesCaptureBackendFromNetworkFailure)
{
    using aqua::audio::AudioError;
    using aqua::gui::server_degraded_status;

    const auto backend = server_degraded_status(AudioError::BackendFailed);
    EXPECT_NE(backend.find("采集/音频后端错误"), std::string::npos);
    EXPECT_NE(backend.find("backend_failed"), std::string::npos);
    EXPECT_EQ(backend.find("网络"), std::string::npos);

    const auto network = server_degraded_status(AudioError::None);
    EXPECT_NE(network.find("网络/控制面死亡"), std::string::npos);
    EXPECT_EQ(network.find("后端错误"), std::string::npos);
}

TEST(GuiStringsTest, AppearanceCatalogIsCompleteAndPreservesWording)
{
    using aqua::gui::ui_text;
    using aqua::gui::UiStringId;
    constexpr UiStringId ids[] = {
        UiStringId::ThemeSection,
        UiStringId::ThemeDark,
        UiStringId::ThemeLight,
        UiStringId::ThemeClassic,
        UiStringId::InterfaceSection,
        UiStringId::Density,
        UiStringId::DensityCompact,
        UiStringId::DensityNormal,
        UiStringId::DensityRoomy,
        UiStringId::DensityTooltip,
        UiStringId::Rounding,
        UiStringId::SquareCorner,
        UiStringId::RoundingTooltipClient,
        UiStringId::RoundingTooltipServer,
        UiStringId::RefreshRate,
        UiStringId::RefreshRateTooltipClient,
        UiStringId::RefreshRateTooltipServer,
        UiStringId::FontSection,
        UiStringId::FontSize,
        UiStringId::FontSizeTooltip,
        UiStringId::FontSizeRange,
    };
    for (const auto id : ids) {
        EXPECT_FALSE(ui_text(id).empty()) << static_cast<int>(id);
    }
    EXPECT_EQ(ui_text(UiStringId::ThemeDark), "深色");
    EXPECT_EQ(ui_text(UiStringId::DensityNormal), "标准");
    // 两端 tooltip 除了"client/server"一词应当完全一致：
    // 旧版 client 文本多一个空格（“表示 方角”），这里按正确文案钉住统一值。
    EXPECT_EQ(ui_text(UiStringId::RoundingTooltipClient),
        "默认 5 px；拖到 0 表示方角。调大后输入框 / tab / 弹窗一起变圆。");
    EXPECT_EQ(ui_text(UiStringId::RoundingTooltipClient),
        ui_text(UiStringId::RoundingTooltipServer));
}

TEST(ServerCaptureDeviceSnapshotTest, SuccessReplacesSnapshotAndClearsError)
{
    using aqua::audio::AudioDevice;
    using aqua::audio::AudioDeviceDirection;
    using aqua::audio::AudioDeviceId;
    using aqua::gui::refresh_capture_device_snapshot;
    using aqua::gui::ServerUiState;

    ServerUiState state;
    state.devices.push_back({ "old", "old device", false });
    state.enumeration_error = "previous failure";

    const bool refreshed = refresh_capture_device_snapshot(state, []() -> std::optional<std::vector<AudioDevice>> {
        return std::vector<AudioDevice> {
            { AudioDeviceId("new-input"), "new microphone", AudioDeviceDirection::INPUT, true },
        };
    });

    EXPECT_TRUE(refreshed);
    EXPECT_TRUE(state.enumeration_error.empty());
    ASSERT_EQ(state.devices.size(), 1u);
    EXPECT_EQ(state.devices[0].id, "new-input");
    EXPECT_EQ(state.devices[0].name, "new microphone");
    EXPECT_TRUE(state.devices[0].is_default);
}

TEST(ServerCaptureDeviceSnapshotTest, FailuresPreserveSnapshotAndUserSelection)
{
    using aqua::audio::AudioDevice;
    using aqua::gui::refresh_capture_device_snapshot;
    using aqua::gui::ServerUiState;

    ServerUiState state;
    state.devices.push_back({ "selected", "selected device", false });
    state.pin_device = true;
    state.pinned_device_id = "selected";

    const auto fail_creation = [&]() -> std::optional<std::vector<AudioDevice>> {
        throw std::runtime_error("create_device_manager failed");
    };
    EXPECT_FALSE(refresh_capture_device_snapshot(state, fail_creation));
    EXPECT_EQ(state.enumeration_error, "create_device_manager failed");

    const auto fail_enumeration = [&]() -> std::optional<std::vector<AudioDevice>> {
        throw std::runtime_error("enumerate failed");
    };
    EXPECT_FALSE(refresh_capture_device_snapshot(state, fail_enumeration));
    EXPECT_EQ(state.enumeration_error, "enumerate failed");

    const auto no_backend = [&]() -> std::optional<std::vector<AudioDevice>> {
        return std::nullopt;
    };
    EXPECT_FALSE(refresh_capture_device_snapshot(state, no_backend));
    EXPECT_EQ(state.enumeration_error, "当前平台没有可用的音频设备后端");

    ASSERT_EQ(state.devices.size(), 1u);
    EXPECT_EQ(state.devices[0].id, "selected");
    EXPECT_TRUE(state.pin_device);
    EXPECT_EQ(state.pinned_device_id, "selected");
}

TEST(ServerSessionStreamSnapshotTest, CreatedPcmUsesActualFramesAt44Point1Khz)
{
    using aqua::audio::AudioEncoding;
    using aqua::audio::MediaCodecKind;
    using aqua::gui::make_session_row;
    using aqua::net::StreamEntry;
    using aqua::net::StreamKey;
    using aqua::session::SessionManager;

    const auto now = std::chrono::steady_clock::now();
    SessionManager::SessionInfo info;
    info.session_id = 7;
    info.name = "pcm-client";
    info.stream_id = 41;
    info.created_at = now - std::chrono::seconds(3);
    info.state = SessionManager::SessionState::Created;

    StreamEntry stream;
    stream.stream_id = info.stream_id;
    stream.ssrc = UINT32_C(0x1234ABCD);
    stream.key = StreamKey {
        .codec = MediaCodecKind::Pcm,
        .sample_rate = 44100,
        .channels = 2,
        .encoding = AudioEncoding::PCM_S16LE,
        .packet_us = 2000, // 请求 2 ms，但实际 88 帧在 44.1 kHz 下不是 2 ms
        .opus_bitrate_kbps = 0,
    };
    stream.packet_frames = 88;

    const auto row = make_session_row(info, stream, now);
    EXPECT_FALSE(row.connected); // Created 不应隐藏已经协商好的流
    EXPECT_TRUE(row.stream_known);
    EXPECT_EQ(row.codec, MediaCodecKind::Pcm);
    EXPECT_EQ(row.sample_rate, 44100u);
    EXPECT_EQ(row.channels, 2u);
    EXPECT_EQ(row.encoding, AudioEncoding::PCM_S16LE);
    EXPECT_EQ(row.packet_frames, 88u);
    EXPECT_DOUBLE_EQ(row.packet_ms, 88.0 * 1000.0 / 44100.0);
    EXPECT_NEAR(row.packet_ms, 1.99546485260771, 1e-12);
    EXPECT_EQ(row.opus_bitrate_kbps, 0u);
    EXPECT_EQ(row.stream_id, 41u);
    EXPECT_EQ(row.ssrc, UINT32_C(0x1234ABCD));
    EXPECT_DOUBLE_EQ(row.age_s, 3.0);
}

TEST(ServerSessionStreamSnapshotTest, ConnectedOpusUsesNegotiatedBitrateAndIdentity)
{
    using aqua::audio::AudioEncoding;
    using aqua::audio::MediaCodecKind;
    using aqua::gui::make_session_row;
    using aqua::net::IpFamily;
    using aqua::net::StreamEntry;
    using aqua::net::StreamKey;
    using aqua::session::SessionManager;

    const auto now = std::chrono::steady_clock::now();
    SessionManager::SessionInfo info;
    info.session_id = 8;
    info.name = "opus-client";
    info.stream_id = 42;
    info.state = SessionManager::SessionState::Connected;
    info.family = IpFamily::V6;
    info.endpoint = asio::ip::udp::endpoint(asio::ip::make_address("2001:db8::1"), 9000);

    StreamEntry stream;
    stream.stream_id = info.stream_id;
    stream.ssrc = 0x76543210;
    stream.key = StreamKey {
        .codec = MediaCodecKind::Opus,
        .sample_rate = 48000,
        .channels = 1,
        .encoding = AudioEncoding::PCM_F32LE,
        .packet_us = 10000,
        .opus_bitrate_kbps = 128,
    };
    stream.packet_frames = 480;

    const auto row = make_session_row(info, stream, now);
    EXPECT_TRUE(row.connected);
    EXPECT_TRUE(row.stream_known);
    EXPECT_EQ(row.family, 6);
    EXPECT_EQ(row.endpoint, "[2001:db8::1]:9000");
    EXPECT_EQ(row.codec, MediaCodecKind::Opus);
    EXPECT_EQ(row.sample_rate, 48000u);
    EXPECT_EQ(row.channels, 1u);
    EXPECT_EQ(row.encoding, AudioEncoding::PCM_F32LE);
    EXPECT_EQ(row.packet_frames, 480u);
    EXPECT_DOUBLE_EQ(row.packet_ms, 10.0);
    EXPECT_EQ(row.opus_bitrate_kbps, 128u);
    EXPECT_EQ(row.stream_id, 42u);
    EXPECT_EQ(row.ssrc, 0x76543210u);
}

TEST(ServerSessionStreamSnapshotTest, MissingReleasedOrMismatchedStreamStaysUnknown)
{
    using aqua::gui::make_session_row;
    using aqua::net::StreamEntry;
    using aqua::session::SessionManager;

    const auto now = std::chrono::steady_clock::now();
    SessionManager::SessionInfo info;
    info.session_id = 9;
    info.stream_id = 43;

    for (const std::optional<StreamEntry> stream : {
             std::optional<StreamEntry> { }, std::optional<StreamEntry> { StreamEntry { } } }) {
        const auto row = make_session_row(info, stream, now);
        EXPECT_EQ(row.stream_id, 43u); // 保留 session 的绑定 id 供排障
        EXPECT_FALSE(row.stream_known); // 但格式字段不能被默认值冒充
        EXPECT_EQ(row.sample_rate, 0u);
        EXPECT_EQ(row.channels, 0u);
        EXPECT_EQ(row.packet_frames, 0u);
        EXPECT_DOUBLE_EQ(row.packet_ms, 0.0);
        EXPECT_EQ(row.ssrc, 0u);
    }

    StreamEntry stale;
    stale.stream_id = 99;
    stale.ssrc = 0xDEADBEEF;
    stale.packet_frames = 480;
    const auto row = make_session_row(info, stale, now);
    EXPECT_FALSE(row.stream_known);
    EXPECT_EQ(row.ssrc, 0u);
    EXPECT_EQ(row.packet_frames, 0u);
}

std::filesystem::path make_test_root(std::string_view test_name)
{
    return std::filesystem::current_path()
        / ("aqua-gui-settings-" + std::string(test_name) + "-"
            + std::to_string(SDL_GetTicksNS()));
}

std::string read_file(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input),
        std::istreambuf_iterator<char>());
}

std::string utf8_text(const std::filesystem::path& path)
{
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

void remove_tree(const std::filesystem::path& path)
{
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
}

bool has_temporary_file(const std::filesystem::path& path)
{
    for (const auto& entry : std::filesystem::directory_iterator(path)) {
        if (entry.path().filename().string().find(".tmp.") != std::string::npos) {
            return true;
        }
    }
    return false;
}

class ScopedEnvironment {
public:
    ScopedEnvironment(const char* name, const std::string& value)
        : environment_(SDL_GetEnvironment())
        , name_(name)
    {
        if (environment_ == nullptr) {
            return;
        }
        if (const char* old = SDL_GetEnvironmentVariable(environment_, name)) {
            had_old_value_ = true;
            old_value_ = old;
        }
        EXPECT_TRUE(SDL_SetEnvironmentVariable(environment_, name, value.c_str(), true));
    }

    ~ScopedEnvironment()
    {
        if (environment_ == nullptr) {
            return;
        }
        if (had_old_value_) {
            SDL_SetEnvironmentVariable(environment_, name_.c_str(), old_value_.c_str(), true);
        } else {
            SDL_UnsetEnvironmentVariable(environment_, name_.c_str());
        }
        // 不调用 SDL_DestroyEnvironment：environment_ 是进程全局共享环境
        // （SDL_GetEnvironment），销毁会殃及后续用例与 SDL 自身，这里只恢复键值。
    }

private:
    SDL_Environment* environment_;
    std::string name_;
    std::string old_value_;
    bool had_old_value_ = false;
};

class ServerSettingsPersistenceTest : public ::testing::Test {
protected:
    static void SetUpTestSuite()
    {
        root_ = make_test_root("server-settings");
        environment_ = std::make_unique<ScopedEnvironment>("AQUA_GUI_DATA_DIR", utf8_text(root_));
    }

    static void TearDownTestSuite()
    {
        environment_.reset();
        remove_tree(root_);
    }

    void SetUp() override
    {
        remove_tree(root_);
    }

    void write_text(std::string_view value)
    {
        std::string error;
        ASSERT_TRUE(aqua::gui::write_settings_atomic(
            aqua::gui::settings_file_path("aqua-server"), std::string(value), &error))
            << error;
    }

    void write_capture_settings(int saved_source)
    {
        write_text("settings_version=1\ncapture_source=" + std::to_string(saved_source)
            + "\npin_device=1\npinned_device_id=saved-device\n");
    }

    void write_log_capacity(std::string_view value)
    {
        write_text("settings_version=1\nlog_capacity=" + std::string(value) + "\n");
    }

    static std::filesystem::path root_;
    static std::unique_ptr<ScopedEnvironment> environment_;
};

std::filesystem::path ServerSettingsPersistenceTest::root_;
std::unique_ptr<ScopedEnvironment> ServerSettingsPersistenceTest::environment_;

TEST(ServerCliOverridesTest, ExplicitEmptyLogFileIsStillAnOverride)
{
    std::string executable = "aqua_server_gui";
    std::string option = "--log-file=";
    char* argv[] = { executable.data(), option.data(), nullptr };
    const auto overrides = aqua::gui::detect_server_cli_overrides(2, argv);
    EXPECT_TRUE(overrides.log_file);
}

TEST_F(ServerSettingsPersistenceTest, UnspecifiedCaptureGroupRestoresSavedPair)
{
    using aqua::gui::ServerCliOverrides;
    using aqua::gui::ServerUiState;
    using aqua::runtime::ServerRuntimeConfig;

    write_capture_settings(1);
    ServerUiState state;
    ServerRuntimeConfig cli;
    ServerCliOverrides overrides;

    aqua::gui::load_server_settings(state, cli, overrides, aqua::LogLevel::Info);

    EXPECT_EQ(state.capture_source, 1);
    EXPECT_TRUE(state.pin_device);
    EXPECT_EQ(state.pinned_device_id, "saved-device");
}

TEST_F(ServerSettingsPersistenceTest, ExplicitCaptureGroupKeepsCliPair)
{
    using aqua::audio::AudioCaptureSource;
    using aqua::audio::AudioDeviceId;
    using aqua::audio::AudioRoute;
    using aqua::gui::ServerCliOverrides;
    using aqua::gui::ServerUiState;
    using aqua::runtime::ServerRuntimeConfig;

    write_capture_settings(0);
    ServerUiState state;
    ServerRuntimeConfig cli;
    cli.capture.source = AudioCaptureSource::INPUT_DEVICE;
    cli.capture.route = AudioRoute::pin(AudioDeviceId("cli-device"));
    state.capture_source = 1;
    state.pin_device = true;
    state.pinned_device_id = "cli-device";
    ServerCliOverrides overrides;
    overrides.capture_source = true;
    overrides.capture_device = true;

    aqua::gui::load_server_settings(state, cli, overrides, aqua::LogLevel::Info);

    EXPECT_EQ(state.capture_source, 1);
    EXPECT_TRUE(state.pin_device);
    EXPECT_EQ(state.pinned_device_id, "cli-device");
}

TEST_F(ServerSettingsPersistenceTest, ExplicitSourceDoesNotRestoreSavedDevice)
{
    using aqua::audio::AudioCaptureSource;
    using aqua::gui::ServerCliOverrides;
    using aqua::gui::ServerUiState;
    using aqua::runtime::ServerRuntimeConfig;

    write_capture_settings(0);
    ServerUiState state;
    ServerRuntimeConfig cli;
    cli.capture.source = AudioCaptureSource::INPUT_DEVICE;
    state.capture_source = 1;
    ServerCliOverrides overrides;
    overrides.capture_source = true;

    aqua::gui::load_server_settings(state, cli, overrides, aqua::LogLevel::Info);

    EXPECT_EQ(state.capture_source, 1);
    EXPECT_FALSE(state.pin_device);
    EXPECT_TRUE(state.pinned_device_id.empty());
}

TEST_F(ServerSettingsPersistenceTest, ExplicitDeviceDoesNotRestoreSavedSource)
{
    using aqua::audio::AudioCaptureSource;
    using aqua::audio::AudioDeviceId;
    using aqua::audio::AudioRoute;
    using aqua::gui::ServerCliOverrides;
    using aqua::gui::ServerUiState;
    using aqua::runtime::ServerRuntimeConfig;

    write_capture_settings(1);
    ServerUiState state;
    ServerRuntimeConfig cli;
    cli.capture.source = AudioCaptureSource::OUTPUT_LOOPBACK;
    cli.capture.route = AudioRoute::pin(AudioDeviceId("cli-device"));
    state.capture_source = 0;
    state.pin_device = true;
    state.pinned_device_id = "cli-device";
    ServerCliOverrides overrides;
    overrides.capture_device = true;

    aqua::gui::load_server_settings(state, cli, overrides, aqua::LogLevel::Info);

    EXPECT_EQ(state.capture_source, 0);
    EXPECT_TRUE(state.pin_device);
    EXPECT_EQ(state.pinned_device_id, "cli-device");
}

TEST_F(ServerSettingsPersistenceTest, MissingLogCapacityUsesServerDefault)
{
    using aqua::gui::ServerUiState;
    using aqua::runtime::ServerRuntimeConfig;

    write_text("settings_version=1\n");
    ServerUiState state;
    state.log_capacity = 7777;
    ServerRuntimeConfig cli;

    aqua::gui::load_server_settings(state, cli, { }, aqua::LogLevel::Info);

    EXPECT_EQ(state.log_capacity, 2000);
    EXPECT_EQ(aqua::gui::kLogCapacityDefault, 2000);
}

TEST_F(ServerSettingsPersistenceTest, SaveWritesSchemaV1)
{
    aqua::gui::ServerUiState state;
    ASSERT_TRUE(aqua::gui::save_server_settings(state));
    EXPECT_NE(read_file(aqua::gui::settings_file_path("aqua-server"))
                  .find("settings_version=1\n"),
        std::string::npos);
}

TEST_F(ServerSettingsPersistenceTest, AppearanceRoundTripAndClamp)
{
    using aqua::gui::ServerUiState;
    using aqua::runtime::ServerRuntimeConfig;

    write_text("settings_version=1\ntheme=99\ndensity=-4\nrounding=99\n"
               "font_size=1\nframe_rate=99\n");
    ServerUiState state;
    ServerRuntimeConfig cli;
    aqua::gui::load_server_settings(state, cli, { }, aqua::LogLevel::Info);
    EXPECT_EQ(state.appearance.theme, aqua::gui::Theme::Classic);
    EXPECT_EQ(state.appearance.density, aqua::gui::Density::Compact);
    EXPECT_FLOAT_EQ(state.appearance.rounding, 10.0f);
    EXPECT_EQ(state.appearance.font_size, 12);
    EXPECT_EQ(state.appearance.frame_rate_mode, 4);

    state.appearance.theme = aqua::gui::Theme::Light;
    state.appearance.density = aqua::gui::Density::Roomy;
    state.appearance.rounding = 3.5f;
    state.appearance.font_size = 22;
    state.appearance.frame_rate_mode = 1;
    ASSERT_TRUE(aqua::gui::save_server_settings(state));
    ServerUiState loaded;
    aqua::gui::load_server_settings(loaded, cli, { }, aqua::LogLevel::Info);
    EXPECT_EQ(loaded.appearance.theme, aqua::gui::Theme::Light);
    EXPECT_EQ(loaded.appearance.density, aqua::gui::Density::Roomy);
    EXPECT_FLOAT_EQ(loaded.appearance.rounding, 3.5f);
    EXPECT_EQ(loaded.appearance.font_size, 22);
    EXPECT_EQ(loaded.appearance.frame_rate_mode, 1);
}

TEST_F(ServerSettingsPersistenceTest, MissingOrUnsupportedVersionUsesDefaults)
{
    using aqua::gui::ServerUiState;
    using aqua::runtime::ServerRuntimeConfig;

    const std::string saved = "udp_port=50123\ncapture_source=1\npin_device=1\n"
                              "pinned_device_id=saved-device\nlog_capacity=9000\nlog_file=saved.log\n";
    for (const std::string& version : { std::string { }, std::string("settings_version=0\n"),
             std::string("settings_version=2\n"), std::string("settings_version=3\n"),
             std::string("settings_version=4\n"), std::string("settings_version=invalid\n") }) {
        write_text(version + saved);
        ServerUiState state;
        ServerRuntimeConfig cli;
        aqua::gui::load_server_settings(state, cli, { }, aqua::LogLevel::Info);
        EXPECT_EQ(std::string(state.udp_port),
            std::to_string(aqua::config::DEFAULT_UDP_PORT))
            << version;
        EXPECT_EQ(state.capture_source, 0) << version;
        EXPECT_FALSE(state.pin_device) << version;
        EXPECT_TRUE(state.pinned_device_id.empty()) << version;
        EXPECT_EQ(state.log_capacity, aqua::gui::kLogCapacityDefault) << version;
        EXPECT_TRUE(aqua::gui::server_log_file_setting().empty()) << version;
    }
}

TEST_F(ServerSettingsPersistenceTest, LogCapacityRoundTrip)
{
    using aqua::gui::ServerUiState;
    using aqua::runtime::ServerRuntimeConfig;

    ServerUiState state;
    state.log_capacity = 5000;
    ASSERT_TRUE(aqua::gui::save_server_settings(state));
    const std::string text = read_file(aqua::gui::settings_file_path("aqua-server"));
    EXPECT_NE(text.find("log_capacity=5000\n"), std::string::npos);

    ServerUiState loaded;
    ServerRuntimeConfig cli;
    aqua::gui::load_server_settings(loaded, cli, { }, aqua::LogLevel::Info);
    EXPECT_EQ(loaded.log_capacity, 5000);
}

TEST_F(ServerSettingsPersistenceTest, LogCapacityClampsLoadAndSaveBoundaries)
{
    using aqua::gui::ServerUiState;
    using aqua::runtime::ServerRuntimeConfig;

    ServerUiState state;
    ServerRuntimeConfig cli;
    for (const auto& [saved, expected] : std::vector<std::pair<std::string, int>> {
             { "199", 200 }, { "10001", 10000 }, { "200", 200 }, { "10000", 10000 },
             { "invalid", 2000 } }) {
        write_log_capacity(saved);
        aqua::gui::load_server_settings(state, cli, { }, aqua::LogLevel::Info);
        EXPECT_EQ(state.log_capacity, expected) << saved;
    }

    state.log_capacity = 10001;
    ASSERT_TRUE(aqua::gui::save_server_settings(state));
    const std::string text = read_file(aqua::gui::settings_file_path("aqua-server"));
    EXPECT_NE(text.find("log_capacity=10000\n"), std::string::npos);
    EXPECT_EQ(text.find("log_capacity=10001\n"), std::string::npos);
}

TEST_F(ServerSettingsPersistenceTest, PeriodicSaveSkipsUnchangedContentAndPersistsMainFormChanges)
{
    using aqua::gui::ServerUiState;

    ServerUiState state;
    aqua::gui::copy_cstr_utf8(state.udp_port, sizeof(state.udp_port), "50100");
    state.pinned_device_id = "采集设备-甲";
    ASSERT_TRUE(aqua::gui::save_server_settings(state));

    const auto path = std::filesystem::path(
        aqua::gui::settings_file_path("aqua-server"));
    const auto old_time = std::filesystem::file_time_type::clock::now()
        - std::chrono::hours(24);
    std::filesystem::last_write_time(path, old_time);
    const auto unchanged_time = std::filesystem::last_write_time(path);
    const std::string unchanged_content = read_file(path);
    state.settings_error = "previous save failure";

    ASSERT_TRUE(aqua::gui::save_server_settings(state));
    EXPECT_TRUE(state.settings_error.empty());
    EXPECT_EQ(read_file(path), unchanged_content);
    EXPECT_TRUE(std::filesystem::last_write_time(path) == unchanged_time);

    aqua::gui::copy_cstr_utf8(state.udp_port, sizeof(state.udp_port), "50101");
    state.pinned_device_id = "采集设备-乙";
    ASSERT_TRUE(aqua::gui::save_server_settings(state));
    EXPECT_NE(read_file(path), unchanged_content);
    EXPECT_TRUE(std::filesystem::last_write_time(path) != unchanged_time);
    EXPECT_NE(read_file(path).find("udp_port=50101\n"), std::string::npos);
    EXPECT_NE(read_file(path).find("pinned_device_id=采集设备-乙\n"), std::string::npos);
}

TEST(GuiLogBufferCapacityTest, SharedDefaultsAndBoundaries)
{
    auto& buffer = aqua::gui::log_buffer();
    buffer.set_capacity(aqua::gui::kLogCapacityDefault);
    EXPECT_EQ(buffer.capacity(), static_cast<std::size_t>(aqua::gui::kLogCapacityDefault));

    buffer.set_capacity(0);
    EXPECT_EQ(buffer.capacity(), static_cast<std::size_t>(aqua::gui::kLogCapacityMin));
    buffer.set_capacity(aqua::gui::kLogCapacityMax + 1);
    EXPECT_EQ(buffer.capacity(), static_cast<std::size_t>(aqua::gui::kLogCapacityMax));
    buffer.set_capacity(aqua::gui::kLogCapacityDefault);
}

TEST_F(ServerSettingsPersistenceTest, PacketDurationRoundTripPreservesResolvedFrames)
{
    using aqua::audio::AudioEncoding;
    using aqua::audio::AudioFormat;
    using aqua::audio::MediaCodecKind;
    using aqua::gui::ServerUiState;
    using aqua::runtime::resolve_packet_geometry;
    using aqua::runtime::ServerRuntimeConfig;

    ServerUiState state;
    state.default_pcm_packet_ms = 2.4999;
    state.default_opus_packet_ms = 5.0;
    ASSERT_TRUE(aqua::gui::save_server_settings(state));

    const std::string text = read_file(aqua::gui::settings_file_path("aqua-server"));
    EXPECT_EQ(text.find("default_pcm_packet_ms=2.500\n"), std::string::npos);
    EXPECT_NE(text.find("default_opus_packet_ms=5\n"), std::string::npos);

    ServerUiState loaded;
    ServerRuntimeConfig cli;
    aqua::gui::load_server_settings(loaded, cli, { }, aqua::LogLevel::Info);
    EXPECT_DOUBLE_EQ(loaded.default_pcm_packet_ms, 2.4999);
    EXPECT_DOUBLE_EQ(loaded.default_opus_packet_ms, 5.0);

    const AudioFormat format { AudioEncoding::PCM_F32LE, 2, 48000 };
    const auto before = resolve_packet_geometry(
        format, MediaCodecKind::Pcm, 0, state.default_pcm_packet_ms);
    const auto after = resolve_packet_geometry(
        format, MediaCodecKind::Pcm, 0, loaded.default_pcm_packet_ms);
    ASSERT_TRUE(before.ok());
    ASSERT_TRUE(after.ok());
    EXPECT_EQ(before.frames, 119u);
    EXPECT_EQ(after.frames, before.frames);
    EXPECT_EQ(resolve_packet_geometry(format, MediaCodecKind::Pcm, 0, 2.5).frames, 120u);
}

TEST(GuiSettingsIoTest, AppendfHandlesLongValuesAndEmbeddedNewlines)
{
    std::string value(2048, 'x');
    value += "\nsecond=line";
    std::string out = "prefix\n";

    aqua::gui::appendf(out, "value=%s\ncount=%d\nratio=%.2f\n",
        value.c_str(), 7, 1.25);

    EXPECT_EQ(out, "prefix\nvalue=" + value + "\ncount=7\nratio=1.25\n");
}

TEST(GuiSettingsIoTest, ParseUint32CoversFullCliRangeWithoutSilentClamping)
{
    std::uint32_t value = 0;
    ASSERT_TRUE(aqua::gui::parse_setting_uint32("4294967295", value));
    EXPECT_EQ(value, UINT32_MAX);
    EXPECT_FALSE(aqua::gui::parse_setting_uint32("4294967296", value));
    EXPECT_FALSE(aqua::gui::parse_setting_uint32("-1", value));
    EXPECT_FALSE(aqua::gui::parse_setting_uint32("12ms", value));
    EXPECT_FALSE(aqua::gui::parse_setting_uint32("", value));
}

TEST(GuiSettingsIoTest, AtomicWriteCreatesParentsAndReplacesExistingFile)
{
    const auto root = make_test_root("atomic") / u8"\u7528\u6237\u76ee\u5f55";
    const auto path = root / "nested" / "aqua-client" / "settings.ini";
    std::string error;

    ASSERT_TRUE(aqua::gui::write_settings_atomic(utf8_text(path), "key=first\n", &error)) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(read_file(path), "key=first\n");
    const auto first = aqua::gui::read_settings(utf8_text(path));
    ASSERT_EQ(first.size(), 1u);
    EXPECT_EQ(first[0].value, "first");

    const std::string unicode_content
        = "key=second\nvalue=\xE9\x9F\xB3\xE9\xA2\x91\n"; // value=音频
    ASSERT_TRUE(aqua::gui::write_settings_atomic(
        utf8_text(path), unicode_content, &error))
        << error;
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(read_file(path), unicode_content);
    const auto second = aqua::gui::read_settings(utf8_text(path));
    ASSERT_EQ(second.size(), 2u);
    EXPECT_EQ(second[1].value, "音频");
    EXPECT_FALSE(has_temporary_file(root));

    remove_tree(root.parent_path());
}

TEST(GuiSettingsIoTest, InvalidParentReportsErrorAndPreservesBlocker)
{
    const auto root = make_test_root("invalid-parent");
    std::filesystem::create_directories(root);
    const auto blocker = root / "not-a-directory";
    {
        std::ofstream output(blocker);
        output << "keep me";
    }
    const auto path = blocker / "settings.ini";
    std::string error;

    EXPECT_FALSE(aqua::gui::write_settings_atomic(utf8_text(path), "settings\n", &error));
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(read_file(blocker), "keep me");

    remove_tree(root);
}

TEST(GuiSettingsIoTest, ReplacementFailurePreservesOldFileAndCleansTemporaryFile)
{
    const auto root = make_test_root("rename-failure");
    std::filesystem::create_directories(root);
    const auto path = root / "settings.ini";
    {
        std::ofstream output(path, std::ios::binary);
        output << "old settings\n";
    }
    std::string error;

#ifdef _WIN32
    HANDLE locked = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(locked, INVALID_HANDLE_VALUE);
    EXPECT_FALSE(aqua::gui::write_settings_atomic(utf8_text(path), "new settings\n", &error));
    EXPECT_FALSE(error.empty());
    CloseHandle(locked);
    EXPECT_EQ(read_file(path), "old settings\n");
#else
    std::filesystem::remove(path);
    std::filesystem::create_directory(path);
    {
        std::ofstream output(path / "sentinel");
        output << "keep me";
    }
    EXPECT_FALSE(aqua::gui::write_settings_atomic(utf8_text(path), "new settings\n", &error));
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(read_file(path / "sentinel"), "keep me");
#endif

    EXPECT_FALSE(has_temporary_file(root));
    remove_tree(root);
}

TEST(GuiSettingsIoTest, UnicodeEnvironmentRootUsesUtf8Path)
{
    const auto root = make_test_root("unicode-env") / u8"\u73af\u5883\u76ee\u5f55";
    const ScopedEnvironment environment("AQUA_GUI_DATA_DIR", utf8_text(root));

    EXPECT_EQ(aqua::gui::settings_data_dir("aqua-client"),
        utf8_text(root) + "/aqua-client/");
    EXPECT_TRUE(std::filesystem::is_directory(root / "aqua-client"));

    remove_tree(root.parent_path());
}

} // namespace
