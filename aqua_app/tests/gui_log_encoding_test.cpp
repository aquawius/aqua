#include "log_buffer.h"
#include "log_sink.h"

#include <aqua/logger/logger.h>

#include "aqua_capi_jni_string.h"

#include <spdlog/details/log_msg.h>
#include <spdlog/logger.h>
#include <spdlog/sinks/null_sink.h>
#include <spdlog/spdlog.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

using aqua::capi::detail::utf16_to_utf8;
using aqua::capi::detail::utf8_to_utf16;
using aqua::gui::LogLine;

bool is_valid_utf8(std::string_view text)
{
    std::size_t i = 0;
    while (i < text.size()) {
        const auto first = static_cast<unsigned char>(text[i]);
        if (first <= 0x7Fu) {
            ++i;
            continue;
        }
        std::size_t length = 0;
        if (first >= 0xC2u && first <= 0xDFu) {
            length = 2;
        } else if (first >= 0xE0u && first <= 0xEFu) {
            length = 3;
        } else if (first >= 0xF0u && first <= 0xF4u) {
            length = 4;
        } else {
            return false;
        }
        if (i + length > text.size()) {
            return false;
        }
        for (std::size_t j = 1; j < length; ++j) {
            if ((static_cast<unsigned char>(text[i + j]) & 0xC0u) != 0x80u) {
                return false;
            }
        }
        const auto second = static_cast<unsigned char>(text[i + 1]);
        if ((first == 0xE0u && second < 0xA0u)
            || (first == 0xEDu && second > 0x9Fu)
            || (first == 0xF0u && second < 0x90u)
            || (first == 0xF4u && second > 0x8Fu)) {
            return false;
        }
        i += length;
    }
    return true;
}

class GuiLogEncodingTest : public testing::Test {
protected:
    void SetUp() override
    {
        previous_logger_ = spdlog::default_logger();
        aqua::gui::log_buffer().clear();
    }

    void TearDown() override
    {
        spdlog::set_default_logger(previous_logger_);
        aqua::gui::log_buffer().clear();
    }

    std::shared_ptr<spdlog::logger> install_sink()
    {
        auto logger = std::make_shared<spdlog::logger>("aqua_core",
            std::make_shared<spdlog::sinks::null_sink_mt>());
        logger->set_level(spdlog::level::trace);
        spdlog::set_default_logger(logger);
        aqua::gui::install_gui_log_sink();
        return logger;
    }

    static void emit_log_msg(const std::shared_ptr<spdlog::logger>& logger,
        std::string_view payload)
    {
        const spdlog::details::log_msg msg(logger->name(), spdlog::level::info, payload);
        ASSERT_NE(logger->sinks().size(), 1u);
        logger->sinks().back()->log(msg); // 直接投递已格式化 log_msg，避免 fmt 改写正文
    }

    static LogLine only_line()
    {
        std::vector<std::uint64_t> sequences;
        aqua::gui::log_buffer().collect_indices(aqua::gui::kLogTrace, sequences);
        EXPECT_EQ(sequences.size(), 1u);
        if (sequences.size() != 1u) {
            return {};
        }
        LogLine line;
        EXPECT_TRUE(aqua::gui::log_buffer().line_at(sequences.front(), line));
        return line;
    }

private:
    std::shared_ptr<spdlog::logger> previous_logger_;
};

TEST_F(GuiLogEncodingTest, LogMsgPayloadCrossesSinkAndBufferAsUtf8Bytes)
{
    const auto logger = install_sink();
    const std::string payload = "系统错误：连接被拒绝 😀（UTF-8 字节透传）";
    emit_log_msg(logger, payload);

    const LogLine line = only_line();
    EXPECT_EQ(line.logger, "aqua_core");
    EXPECT_EQ(line.level, aqua::gui::kLogInfo);
    EXPECT_EQ(line.level_text, "info");
    EXPECT_EQ(line.text, payload);
    EXPECT_TRUE(is_valid_utf8(line.text));
}

TEST_F(GuiLogEncodingTest, SystemErrorAndUtf8ExceptionRoundTripThroughGuiAndJni)
{
    const std::error_code error(std::make_error_code(std::errc::permission_denied));
    const std::string system_error = aqua::format_system_error_message(error);
    ASSERT_FALSE(system_error.empty());
    ASSERT_TRUE(is_valid_utf8(system_error));

    const std::runtime_error exception("设备“默认输出”不可用 😀");
    const std::string exception_error = aqua::format_exception_message(exception);
    ASSERT_EQ(exception_error, "设备“默认输出”不可用 😀");

    const auto logger = install_sink();
    const std::string payload = "系统错误：" + system_error + "；" + exception_error;
    emit_log_msg(logger, payload);
    const std::string buffered = only_line().text;
    EXPECT_EQ(buffered, payload);

    // nativeGetLastError 的返回边界：标准 UTF-8 -> UTF-16 -> 标准 UTF-8。
    const auto utf16 = utf8_to_utf16(buffered);
    std::string returned;
    ASSERT_TRUE(utf16_to_utf8(utf16.data(), utf16.size(), returned));
    EXPECT_EQ(returned, buffered);
    EXPECT_TRUE(is_valid_utf8(returned));
}

TEST_F(GuiLogEncodingTest, ExportContainsUnmodifiedUtf8Payload)
{
    const auto logger = install_sink();
    const std::string payload = "导出日志：中文 😀 系统错误文本";
    emit_log_msg(logger, payload);
    const LogLine line = only_line();

    const std::filesystem::path path(u8"aqua_gui_日志😀.log");
    std::string utf8_path;
    for (const char8_t byte : path.u8string()) {
        utf8_path.push_back(static_cast<char>(byte));
    }
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    ASSERT_TRUE(aqua::gui::log_buffer().save_to_file(utf8_path));

    std::ifstream input(path, std::ios::binary);
    ASSERT_TRUE(input.good());
    const std::string content((std::istreambuf_iterator<char>(input)),
        std::istreambuf_iterator<char>());
    input.close();

    const std::string expected = "[" + line.stamp + "] [" + line.logger + "] ["
        + line.level_text + "] " + payload;
    EXPECT_NE(content.find(expected), std::string::npos);
    EXPECT_EQ(content.find("\xEF\xBF\xBD"), std::string::npos); // no U+FFFD replacement
    std::filesystem::remove(path, ignored);
}

TEST_F(GuiLogEncodingTest, ExportWritesLengthDelimitedPayload)
{
    const auto logger = install_sink();
    constexpr char payload_bytes[] = "前缀\0后缀😀";
    const std::string payload(payload_bytes, sizeof(payload_bytes) - 1);
    emit_log_msg(logger, payload);
    const LogLine line = only_line();
    ASSERT_EQ(line.text, payload);

    const std::filesystem::path path(u8"aqua_gui_log_length_regression.log");
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    ASSERT_TRUE(aqua::gui::log_buffer().save_to_file(path.string()));
    std::ifstream input(path, std::ios::binary);
    ASSERT_TRUE(input.good());
    const std::string content((std::istreambuf_iterator<char>(input)),
        std::istreambuf_iterator<char>());
    input.close();

    const std::string expected = "[" + line.stamp + "] [" + line.logger + "] ["
        + line.level_text + "] " + payload;
    EXPECT_NE(content.find(expected), std::string::npos);
    std::filesystem::remove(path, ignored);
}

TEST(GuiJniEncodingTest, Utf16ConversionUsesStandardUtf8NotModifiedUtf8)
{
    const std::u16string input = { u'A', u'\u4E2D',
        static_cast<char16_t>(0xD83D), static_cast<char16_t>(0xDE00) };
    std::string output;
    ASSERT_TRUE(utf16_to_utf8(input.data(), input.size(), output));
    EXPECT_EQ(output, std::string("A\xE4\xB8\xAD\xF0\x9F\x98\x80", 8));

    const auto utf16 = utf8_to_utf16(output);
    EXPECT_EQ(utf16, input);
    std::string round_trip;
    ASSERT_TRUE(utf16_to_utf8(utf16.data(), utf16.size(), round_trip));
    EXPECT_EQ(round_trip, output);
}

TEST(GuiJniEncodingTest, InvalidUtf8IsReplacedOnlyAtTheJavaStringBoundary)
{
    const std::string invalid = std::string("A\xFF", 2);
    EXPECT_EQ(utf8_to_utf16(invalid), (std::u16string { u'A', u'\uFFFD' }));
}

#ifdef _WIN32
TEST_F(GuiLogEncodingTest, WindowsAcpExceptionIsNormalizedBeforeGuiAndJni)
{
    constexpr wchar_t text[] = L"提供了一个无效的参数";
    const int required = ::WideCharToMultiByte(CP_ACP, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (required <= 1) {
        GTEST_SKIP() << "current Windows ANSI code page cannot represent the test text";
    }
    std::string narrow(static_cast<std::size_t>(required), '\0');
    ASSERT_GT(::WideCharToMultiByte(CP_ACP, 0, text, -1, narrow.data(), required,
                  nullptr, nullptr),
        0);
    narrow.resize(static_cast<std::size_t>(required - 1));
    const std::runtime_error exception(narrow);
    const std::string normalized = aqua::format_exception_message(exception);
    EXPECT_TRUE(is_valid_utf8(normalized));
    EXPECT_EQ(normalized, "提供了一个无效的参数");

    const auto logger = install_sink();
    emit_log_msg(logger, normalized);
    const std::string buffered = only_line().text;
    EXPECT_EQ(buffered, normalized);
    const auto utf16 = utf8_to_utf16(buffered);
    std::string returned;
    ASSERT_TRUE(utf16_to_utf8(utf16.data(), utf16.size(), returned));
    EXPECT_EQ(returned, normalized);
}
#endif

} // namespace
