#include "app_settings.h"
#include "settings_io.h"
#include "ui_state.h"

#include <SDL3/SDL.h>
#include <gtest/gtest.h>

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
        : environment_(SDL_GetEnvironment()), name_(name)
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

    void write_capacity(std::string_view value)
    {
        const std::string text = "log_capacity=" + std::string(value) + "\n";
        std::string error;
        ASSERT_TRUE(aqua::gui::write_settings_atomic(
            aqua::gui::settings_file_path("aqua-client"), text, &error)) << error;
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
    std::string error;
    ASSERT_TRUE(aqua::gui::write_settings_atomic(
        aqua::gui::settings_file_path("aqua-client"), "theme=0\n", &error)) << error;

    aqua::gui::UiState state;
    state.log_capacity = 7777;
    aqua::gui::load_settings(state);
    EXPECT_EQ(state.log_capacity, aqua::gui::kLogCapacityDefault);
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

} // namespace
