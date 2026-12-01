#include <gtest/gtest.h>

#include <algorithm>
#include <asio/error.hpp>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

#include <spdlog/spdlog.h>

#include "aqua/logger/logger.h"

#ifdef _WIN32
#include <cwchar>
#include <winsock2.h>
#endif

TEST(LogTest, DefaultLevelAndParsing)
{
    EXPECT_EQ(aqua::default_log_level(), aqua::LogLevel::Info);

    const auto fatal = aqua::string_to_log_level_enum("fatal");
    ASSERT_TRUE(fatal.has_value());
    EXPECT_EQ(*fatal, aqua::LogLevel::Fatal);
    EXPECT_EQ(*aqua::string_to_log_level_enum("critical"), aqua::LogLevel::Fatal);
    EXPECT_EQ(*aqua::string_to_log_level_enum("warning"), aqua::LogLevel::Warn);
    EXPECT_EQ(*aqua::string_to_log_level_enum("warn"), aqua::LogLevel::Warn);
    EXPECT_FALSE(aqua::string_to_log_level_enum("verbose").has_value());
}

TEST(LogTest, LogLevelNames)
{
    EXPECT_STREQ(aqua::log_level_name(aqua::LogLevel::Trace), "trace");
    EXPECT_STREQ(aqua::log_level_name(aqua::LogLevel::Debug), "debug");
    EXPECT_STREQ(aqua::log_level_name(aqua::LogLevel::Info), "info");
    EXPECT_STREQ(aqua::log_level_name(aqua::LogLevel::Warn), "warn");
    EXPECT_STREQ(aqua::log_level_name(aqua::LogLevel::Error), "error");
    EXPECT_STREQ(aqua::log_level_name(aqua::LogLevel::Fatal), "fatal");
}

TEST(LogTest, LogQuoteEscapesControlCharactersAndPreservesUtf8)
{
    EXPECT_EQ(aqua::log_quote("plain UTF-8: \xE4\xB8\xAD\xE6\x96\x87 \xF0\x9F\x8E\xA7"),
        "plain UTF-8: \xE4\xB8\xAD\xE6\x96\x87 \xF0\x9F\x8E\xA7");
    EXPECT_EQ(aqua::log_quote("quote=\" slash=\\ line=\n return=\r tab=\t esc=\x1B"),
        "quote=\\\" slash=\\\\ line=\\n return=\\r tab=\\t esc=\\x1B");
    EXPECT_EQ(aqua::log_quote(std::string("\0\b\f\v\x1F\x7F", 6)), "\\x00\\x08\\x0C\\x0B\\x1F\\x7F");
    // U+0080..U+009F 也是控制字符，但正常 UTF-8 的续字节不能被当成单字节控制字符。
    EXPECT_EQ(aqua::log_quote("\xC2\x85\xC2\x9F"), "\\x85\\x9F");
    EXPECT_EQ(aqua::log_quote("\xC4\xB8\xE4\xB8\xAD"), "\xC4\xB8\xE4\xB8\xAD");
}

TEST(LogTest, MaliciousClientNameCannotForgeLogLines)
{
    const auto path = (std::filesystem::current_path() / "aqua_log_quote_regression.log").string();
    std::error_code ec;
    std::filesystem::remove(path, ec);

    // 模拟远端 client_name：引号、日志字段、换行、TAB、ANSI 转义及 NUL。
    const char malicious[] = "evil\"\r\n level=error\t\x1B[31mforged\x00";
    const std::string malicious_text(malicious, sizeof(malicious) - 1);
    const std::string quoted = aqua::log_quote(malicious_text);
    EXPECT_EQ(quoted, "evil\\\"\\r\\n level=error\\t\\x1B[31mforged\\x00");
    aqua::init_logger(path);
    aqua::set_log_level(aqua::LogLevel::Info);
    aqua::log_info(std::string("client_name=\"") + quoted + "\"");

    std::ifstream in(path, std::ios::binary);
    ASSERT_TRUE(in.good()) << "file was not created: " << path;
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();

    EXPECT_EQ(std::count(content.begin(), content.end(), '\n'), 1);
#ifdef _WIN32
    ASSERT_FALSE(content.empty());
    EXPECT_EQ(content.back(), '\n');
    content.pop_back(); // Windows 文件 sink 的行尾是 CRLF，不属于被记录消息。
    if (!content.empty() && content.back() == '\r') {
        content.pop_back();
    }
#endif
    EXPECT_EQ(content.find('\r'), std::string::npos);
    EXPECT_EQ(content.find('\t'), std::string::npos);
    EXPECT_EQ(content.find('\x1B'), std::string::npos);
    EXPECT_NE(content.find("client_name=\"evil\\\"\\r\\n level=error\\t\\x1B[31mforged\\x00\""),
        std::string::npos);

    aqua::init_logger();
    std::filesystem::remove(path, ec);
}

TEST(LogTest, SetLevelAndLog)
{
    aqua::set_log_level(aqua::LogLevel::Warn);

    EXPECT_FALSE(aqua::log_level_enabled(aqua::LogLevel::Debug));
    EXPECT_TRUE(aqua::log_level_enabled(aqua::LogLevel::Warn));
    EXPECT_TRUE(aqua::log_level_enabled(aqua::LogLevel::Fatal));

    aqua::log_trace("trace message");
    aqua::log_debug("debug message");
    aqua::log_info("info message");
    aqua::log_warn("warn message");
    aqua::log_error("error message");
    aqua::log_fatal("fatal message");

    aqua::log_info_fmt("formatted {}", "info");
    aqua::log_error_fmt("formatted {}", "error");

    aqua::set_log_level(aqua::LogLevel::Info);
}

namespace {
bool is_valid_utf8(std::string_view text)
{
    std::size_t i = 0;
    while (i < text.size()) {
        const auto c = static_cast<unsigned char>(text[i]);
        std::size_t extra = 0;
        if (c <= 0x7F) {
            extra = 0;
        } else if ((c & 0xE0u) == 0xC0u) {
            extra = 1;
            if (c < 0xC2u)
                return false;
        } else if ((c & 0xF0u) == 0xE0u) {
            extra = 2;
            if (c == 0xE0u && i + 1 < text.size()
                && static_cast<unsigned char>(text[i + 1]) < 0xA0u)
                return false;
            if (c == 0xEDu && i + 1 < text.size()
                && static_cast<unsigned char>(text[i + 1]) >= 0xA0u)
                return false;
        } else if ((c & 0xF8u) == 0xF0u) {
            extra = 3;
            if (c > 0xF4u)
                return false;
        } else {
            return false;
        }
        if (i + extra >= text.size())
            return false;
        for (std::size_t j = 1; j <= extra; ++j) {
            const auto continuation = static_cast<unsigned char>(text[i + j]);
            if ((continuation & 0xC0u) != 0x80u)
                return false;
        }
        i += extra + 1;
    }
    return true;
}
} // namespace

TEST(LogTest, SystemErrorMessageIsUtf8)
{
#ifdef _WIN32
    // asio 的 system category 保存 Win32/WSA 码；message() 是 ACP 窄字符，
    // 中文 Windows 上必须经 FormatMessageW 转成 UTF-8，log_quote 再原样保留中文。
    const std::error_code ec(WSAEADDRINUSE, asio::error::get_system_category());
#else
    const std::error_code ec = std::make_error_code(std::errc::address_in_use);
#endif
    const auto message = aqua::format_system_error_message(ec);
    EXPECT_FALSE(message.empty());
    EXPECT_TRUE(is_valid_utf8(message));
    EXPECT_EQ(aqua::log_quote(message), message)
        << "log_quote must preserve UTF-8 Chinese system text byte-for-byte";
#ifdef _WIN32
    // system_category 的值是 Win32/WSA 码，必须走 FormatMessageW 的可读文本，
    // 不能退化成 code-only 兜底（asio 的 "asio.system" 类别同理——其值也是
    // WSA 码，其 message() 是 ACP 窄字符，不能直接用）。
    EXPECT_EQ(message.rfind("system error ", 0), std::string::npos);
    if (::GetACP() == 936) {
        EXPECT_NE(message.find("地址"), std::string::npos)
            << "Simplified-Chinese Windows must exercise a real Chinese system message";
    }
#endif
}

TEST(LogTest, EmptySystemErrorMessageForSuccessCode)
{
    EXPECT_TRUE(aqua::format_system_error_message({ }).empty());
}

#ifdef _WIN32
TEST(LogTest, GenericCategoryErrorDoesNotUseWin32MessageTable)
{
    // EAGAIN=11 在 Win32 表里是 ERROR_BAD_FORMAT（"…incorrect format"），
    // 与 errno 语义完全错位。generic_category 必须走 CRT strerror 的 errno
    // 文本，而不是 FormatMessageW 的 Win32 文本。
    const std::error_code ec(static_cast<int>(std::errc::resource_unavailable_try_again),
        std::generic_category());
    const auto message = aqua::format_system_error_message(ec);
    EXPECT_FALSE(message.empty());
    EXPECT_TRUE(is_valid_utf8(message));
    EXPECT_EQ(message.find("incorrect format"), std::string::npos);
}
#endif

TEST(LogTest, ExceptionMessageUsesUtf8SafeSystemErrorFormatting)
{
#ifdef _WIN32
    const std::system_error error(WSAEADDRINUSE, std::system_category(), "ignored narrow message");
#else
    const std::system_error error(std::make_error_code(std::errc::address_in_use), "ignored narrow message");
#endif
    const auto message = aqua::format_exception_message(error);
    EXPECT_FALSE(message.empty());
    EXPECT_TRUE(is_valid_utf8(message));
    EXPECT_EQ(aqua::log_quote(message), message)
        << "CLI fatal logs quote, and parser stderr writes, this normalized exception text";
}

TEST(LogTest, ExceptionMessagePreservesUtf8Text)
{
    const std::runtime_error error("UTF-8: \xE4\xB8\xAD\xE6\x96\x87");
    EXPECT_EQ(aqua::format_exception_message(error), "UTF-8: \xE4\xB8\xAD\xE6\x96\x87");
}

TEST(LogTest, ExceptionMessageEscapesUndecodableBytes)
{
    constexpr char raw[] = "prefix\xFF suffix\xC0\xAF end";
#ifdef _WIN32
    if (::MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, raw,
            static_cast<int>(sizeof(raw) - 1), nullptr, 0)
        > 0) {
        GTEST_SKIP() << "current Windows ANSI code page can decode every test byte";
    }
#endif
    const std::runtime_error error(std::string(raw, sizeof(raw) - 1));
    const auto message = aqua::format_exception_message(error);
    EXPECT_TRUE(is_valid_utf8(message));
    EXPECT_EQ(message, "prefix\\xFF suffix\\xC0\\xAF end");
}

#ifdef _WIN32
TEST(LogTest, ExceptionMessageConvertsWindowsAcpWhenNeeded)
{
    constexpr wchar_t kText[] = L"提供了一个无效的参数";
    const int required = ::WideCharToMultiByte(CP_ACP, 0, kText, -1, nullptr, 0, nullptr, nullptr);
    if (required <= 1) {
        GTEST_SKIP() << "current Windows ANSI code page cannot represent the test text";
    }
    std::string narrow(static_cast<std::size_t>(required - 1), '\0');
    // 用显式长度转换（不含结尾空字符），否则 cchWideChar=-1 需要 required 字节，
    // 而这里缓冲只有 required-1 字节，会返回 0。
    ASSERT_GT(::WideCharToMultiByte(CP_ACP, 0, kText,
                  static_cast<int>(::wcslen(kText)), narrow.data(), required - 1, nullptr, nullptr),
        0);
    const std::runtime_error error(narrow);
    const auto message = aqua::format_exception_message(error);
    EXPECT_TRUE(is_valid_utf8(message));
    EXPECT_EQ(message, "提供了一个无效的参数")
        << "ACP input must become UTF-8, not merely pass a validity check";
}
#endif

// --log-file 的 tee 契约：**不依赖优雅退出**。现场常见的用法是跑一会儿之后
// Ctrl+C / taskkill 硬杀，或进程被 _Exit 掉；那种路径不会走 shutdown_logger()。
// 因此文件 sink 必须"每条日志即刻落盘"，否则低音量运行（server 启动十几行 < 4KB）
// 会整段留在 libc 缓冲里丢掉——线上观测到的现象就是"tee 文件 0 字节"。
// 本测试**刻意不调用 aqua::shutdown_logger()**，用来钉住这条契约。
TEST(LogTeeTest, FileSinkFlushesWithoutGracefulShutdown)
{
    // 写到**当前工作目录**而不是 %TEMP%：某些受限环境（沙箱/CI）会拒绝子进程在系统
    // 临时目录创建文件，症状是"文件不存在却报 permission denied"，把一条本来与文件
    // 权限无关的用例变成环境假红。ctest 的工作目录可写，且这份文件用完即删。
    const auto path = (std::filesystem::current_path() / "aqua_log_tee_regression.log").string();
    std::error_code ec;
    std::filesystem::remove(path, ec);

    aqua::init_logger(path);
    aqua::set_log_level(aqua::LogLevel::Info);
    const auto flush_level = spdlog::default_logger_raw()->flush_level();
    aqua::log_info("tee-regression-marker");

    std::ifstream in(path, std::ios::binary);
    ASSERT_TRUE(in.good()) << "file was not created: " << path;
    const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();

    EXPECT_NE(content.find("tee-regression-marker"), std::string::npos)
        << "flush_level=" << static_cast<int>(flush_level) << " size=" << content.size()
        << " (file sink content must not wait for shutdown_logger)";

    aqua::init_logger(); // 还原为纯控制台
    std::filesystem::remove(path, ec);
}
