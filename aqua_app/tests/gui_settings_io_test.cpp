#include "settings_io.h"

#include <SDL3/SDL.h>
#include <gtest/gtest.h>

#ifdef _WIN32
#include <Windows.h>
#endif

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

namespace {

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

    ASSERT_TRUE(aqua::gui::write_settings_atomic(utf8_text(path), "key=second\n", &error)) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(read_file(path), "key=second\n");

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
