#include "app_settings.h"
#include "settings_io.h"
#include "ui_state.h"

#include <SDL3/SDL.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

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
        SDL_DestroyEnvironment(environment_);
    }

private:
    SDL_Environment* environment_;
    std::string name_;
    std::string old_value_;
    bool had_old_value_ = false;
};

class ClientSettingsPersistenceTest : public ::testing::Test {
protected:
    static void SetUpTestSuite()
    {
        root_ = std::filesystem::current_path() / "aqua_gui_client_settings_regression";
        environment_ = std::make_unique<ScopedEnvironment>(
            "AQUA_GUI_DATA_DIR", root_.string());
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
            aqua::gui::settings_file_path("aqua-client"), std::string(value), &error))
            << error;
    }

    void write_capacity(std::string_view value)
    {
        write_text("settings_version=1\nlog_capacity=" + std::string(value) + "\n");
    }

    static std::string read_file()
    {
        std::ifstream input(aqua::gui::settings_file_path("aqua-client"), std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(input)),
            std::istreambuf_iterator<char>());
    }

    static void remove_tree(const std::filesystem::path& path)
    {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }

    static std::filesystem::path root_;
    static std::unique_ptr<ScopedEnvironment> environment_;
};

std::filesystem::path ClientSettingsPersistenceTest::root_;
std::unique_ptr<ScopedEnvironment> ClientSettingsPersistenceTest::environment_;

TEST_F(ClientSettingsPersistenceTest, MissingLogCapacityUsesSharedDefault)
{
    write_text("settings_version=1\n");

    aqua::gui::UiState state;
    state.log_capacity = 7777;
    aqua::gui::load_settings(state);
    EXPECT_EQ(state.log_capacity, aqua::gui::kLogCapacityDefault);
}

TEST_F(ClientSettingsPersistenceTest, SaveWritesSchemaV1)
{
    aqua::gui::UiState state;
    ASSERT_TRUE(aqua::gui::save_settings(state));
    EXPECT_NE(read_file().find("settings_version=1\n"), std::string::npos);
}

TEST_F(ClientSettingsPersistenceTest, AppearanceRoundTripAndClamp)
{
    write_text("settings_version=1\ntheme=1\ndensity=2\nrounding=7.5\n"
               "font_size=20\nframe_rate=3\n");
    aqua::gui::UiState state;
    aqua::gui::load_settings(state);
    EXPECT_EQ(state.appearance.theme, aqua::gui::Theme::Light);
    EXPECT_EQ(state.appearance.density, aqua::gui::Density::Roomy);
    EXPECT_FLOAT_EQ(state.appearance.rounding, 7.5f);
    EXPECT_EQ(state.appearance.font_size, 20);
    EXPECT_EQ(state.appearance.frame_rate_mode, 3);

    state.appearance.theme = aqua::gui::Theme::Classic;
    state.appearance.density = aqua::gui::Density::Compact;
    state.appearance.rounding = 2.5f;
    state.appearance.font_size = 18;
    state.appearance.frame_rate_mode = 2;
    ASSERT_TRUE(aqua::gui::save_settings(state));
    aqua::gui::UiState loaded;
    aqua::gui::load_settings(loaded);
    EXPECT_EQ(loaded.appearance.theme, aqua::gui::Theme::Classic);
    EXPECT_EQ(loaded.appearance.density, aqua::gui::Density::Compact);
    EXPECT_FLOAT_EQ(loaded.appearance.rounding, 2.5f);
    EXPECT_EQ(loaded.appearance.font_size, 18);
    EXPECT_EQ(loaded.appearance.frame_rate_mode, 2);
}

TEST_F(ClientSettingsPersistenceTest, MissingOrUnsupportedVersionUsesDefaults)
{
    const std::string saved = "server_ip=192.0.2.50\npreset=8\n"
                              "playout_concealment=0\nplayout_splice=0\nlog_capacity=9000\n";
    for (const std::string& version : { std::string { }, std::string("settings_version=0\n"),
             std::string("settings_version=2\n"), std::string("settings_version=3\n"),
             std::string("settings_version=4\n"), std::string("settings_version=invalid\n") }) {
        write_text(version + saved);
        aqua::gui::UiState state;
        aqua::gui::load_settings(state);
        EXPECT_EQ(std::string(state.server_ip), aqua::config::DEFAULT_SERVER_IP) << version;
        EXPECT_EQ(state.preset_index, 2) << version;
        EXPECT_TRUE(state.playout_concealment) << version;
        EXPECT_TRUE(state.playout_splice) << version;
        EXPECT_EQ(state.log_capacity, aqua::gui::kLogCapacityDefault) << version;
    }
}

TEST_F(ClientSettingsPersistenceTest, SchemaV1DoesNotUseLegacyPresetOrPlayoutFallbacks)
{
    write_text("settings_version=1\npreset=8\njb_conceal=0\njb_splice=0\n");
    aqua::gui::UiState state;
    aqua::gui::load_settings(state);
    EXPECT_EQ(state.preset_index, 8);
    EXPECT_TRUE(state.playout_concealment);
    EXPECT_TRUE(state.playout_splice);
}

TEST_F(ClientSettingsPersistenceTest, LogCapacityClampsLoadBoundaries)
{
    aqua::gui::UiState state;
    for (const auto& [saved, expected] : std::vector<std::pair<std::string, int>> {
             { "199", 200 }, { "10001", 10000 }, { "200", 200 },
             { "10000", 10000 }, { "invalid", 2000 } }) {
        write_capacity(saved);
        aqua::gui::load_settings(state);
        EXPECT_EQ(state.log_capacity, expected) << saved;
    }
}

TEST_F(ClientSettingsPersistenceTest, SaveClampsLogCapacityBoundaries)
{
    aqua::gui::UiState state;
    state.log_capacity = aqua::gui::kLogCapacityMin - 1;
    ASSERT_TRUE(aqua::gui::save_settings(state));
    EXPECT_NE(read_file().find("log_capacity=200\n"), std::string::npos);

    state.log_capacity = aqua::gui::kLogCapacityMax + 1;
    ASSERT_TRUE(aqua::gui::save_settings(state));
    const std::string text = read_file();
    EXPECT_NE(text.find("log_capacity=10000\n"), std::string::npos);
    EXPECT_EQ(text.find("log_capacity=10001\n"), std::string::npos);
}

TEST_F(ClientSettingsPersistenceTest, PeriodicSaveSkipsUnchangedContentAndPersistsMainFormChanges)
{
    aqua::gui::UiState state;
    aqua::gui::copy_cstr_utf8(
        state.server_ip, sizeof(state.server_ip), "192.168.1.20");
    aqua::gui::copy_cstr_utf8(
        state.client_name, sizeof(state.client_name), "客户端-甲");
    ASSERT_TRUE(aqua::gui::save_settings(state));

    const auto path = std::filesystem::path(aqua::gui::settings_path());
    const auto old_time = std::filesystem::file_time_type::clock::now()
        - std::chrono::hours(24);
    std::filesystem::last_write_time(path, old_time);
    const auto unchanged_time = std::filesystem::last_write_time(path);
    const std::string unchanged_content = read_file();
    state.settings_error = "previous save failure";

    ASSERT_TRUE(aqua::gui::save_settings(state));
    EXPECT_TRUE(state.settings_error.empty());
    EXPECT_EQ(read_file(), unchanged_content);
    EXPECT_TRUE(std::filesystem::last_write_time(path) == unchanged_time);

    aqua::gui::copy_cstr_utf8(
        state.server_ip, sizeof(state.server_ip), "192.168.1.21");
    aqua::gui::copy_cstr_utf8(
        state.client_name, sizeof(state.client_name), "客户端-乙");
    ASSERT_TRUE(aqua::gui::save_settings(state));
    EXPECT_NE(read_file(), unchanged_content);
    EXPECT_TRUE(std::filesystem::last_write_time(path) != unchanged_time);

    aqua::gui::UiState loaded;
    aqua::gui::load_settings(loaded);
    EXPECT_STREQ(loaded.server_ip, "192.168.1.21");
    EXPECT_STREQ(loaded.client_name, "客户端-乙");
}

} // namespace
