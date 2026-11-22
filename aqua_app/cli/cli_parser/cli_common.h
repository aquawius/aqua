#ifndef AQUA_CLI_PARSER_COMMON_H
#define AQUA_CLI_PARSER_COMMON_H

// CLI parser 共用：音频参数解析、F 推导、解析结果枚举。

#include "aqua/audio/audio_format.h"
#include "aqua/logger/logger.h"
#include "aqua/net/address/address_utils.h"
#include "aqua/net/address/ip_family.h"
#include "aqua/net/control/control_config.h"
#include "aqua/net/udp/udp_config.h"
#include "aqua/runtime/runtime_config.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <windows.h>
#endif

namespace aqua::cli {

// CLI 文本输出统一使用 UTF-8。必须在参数解析前调用，因为 --help/--list-devices
// 可能在 init_logger() 之前直接写入 stdout/stderr。
inline void configure_console_utf8() noexcept
{
#ifdef _WIN32
    if (HANDLE console = ::GetStdHandle(STD_OUTPUT_HANDLE);
        console != INVALID_HANDLE_VALUE && console != nullptr) {
        DWORD mode = 0;
        if (::GetConsoleMode(console, &mode)) {
            (void)::SetConsoleOutputCP(CP_UTF8);
        }
    }
#endif
}

// 解析结果：Run = 成功（config 已填充）；Help = 已打印 usage，应退出(0)；
// ListDevices = 已列出设备，应退出(0)；Version = 已打印版本，应退出(0)；
// Error = 参数错误，应退出(1)。
enum class ParseOutcome {
    Run,
    Help,
    ListDevices,
    Version,
    Error,
};

// --help 的 usage 行显示用户实际调用的入口名：取 argv[0] 的 basename
// （POSIX '/' 与 Windows '\\' 分隔符都认）。argv[0] 缺失或为空时回退到产品名，
// 保证被宿主以空 argv 复用时 usage 仍然可读；--version 不受影响，仍打印短产品名。
[[nodiscard]] inline std::string program_name_from_argv(int argc, char** argv, std::string_view fallback)
{
    if (argc <= 0 || argv == nullptr || argv[0] == nullptr) {
        return std::string(fallback);
    }
    std::string_view program(argv[0]);
    if (const auto separator = program.find_last_of("/\\"); separator != std::string_view::npos) {
        program.remove_prefix(separator + 1);
    }
    if (program.empty()) {
        return std::string(fallback);
    }
    return std::string(program);
}

// 解析结果 → main 的退出码。Run 返回 nullopt（继续执行），
// Help/ListDevices/Version 返回 0，Error 返回 1。供两个 CLI main 共用，避免重复 switch。
[[nodiscard]] inline std::optional<int> cli_exit_code(ParseOutcome outcome)
{
    switch (outcome) {
    case ParseOutcome::Run:
        return std::nullopt;
    case ParseOutcome::Help:
    case ParseOutcome::ListDevices:
    case ParseOutcome::Version:
        return 0;
    case ParseOutcome::Error:
        return 1;
    }
    return 1;
}

// --log-level 的公共解析（client / server 共用）：成功时写入 log_level；
// 失败时打印同一条错误信息并返回 false，调用方只需返回 ParseOutcome::Error。
[[nodiscard]] inline bool apply_log_level_option(std::string_view name, LogLevel& log_level)
{
    const auto parsed = string_to_log_level_enum(name);
    if (!parsed) {
        std::cerr << "invalid --log-level: expected trace|debug|info|warn|error|fatal\n";
        return false;
    }
    log_level = *parsed;
    return true;
}

// encoding 字符串 → AudioEncoding；无法识别返回 nullopt。
inline std::optional<audio::AudioEncoding> parse_encoding(std::string_view name)
{
    if (name == "s16") {
        return audio::AudioEncoding::PCM_S16LE;
    }
    if (name == "s24") {
        return audio::AudioEncoding::PCM_S24LE;
    }
    if (name == "s32") {
        return audio::AudioEncoding::PCM_S32LE;
    }
    if (name == "f32") {
        return audio::AudioEncoding::PCM_F32LE;
    }
    if (name == "u8") {
        return audio::AudioEncoding::PCM_U8;
    }
    return std::nullopt;
}

inline audio::AudioFormat make_format(audio::AudioEncoding enc, std::uint32_t channels,
    std::uint32_t sample_rate)
{
    audio::AudioFormat fmt;
    fmt.encoding = enc;
    fmt.channels = channels;
    fmt.sample_rate = sample_rate;
    return fmt;
}

// MTU 净荷预算：IPv6-safe 1500 − 40 − 8 − 12 = 1440，再让 40B 隧道/封装余量 = 1400
// （取值理由见 udp_config.h UDP_AUDIO_PAYLOAD_BYTES）。
inline constexpr std::size_t kMtuPayloadBudget = config::UDP_AUDIO_PAYLOAD_BYTES;
inline constexpr std::uint16_t kDefaultRpcPort = aqua::config::DEFAULT_TCP_PORT;
inline constexpr std::uint16_t kDefaultUdpPort = aqua::config::DEFAULT_UDP_PORT;

inline std::string_view audio_encoding_name(audio::AudioEncoding encoding) noexcept
{
    switch (encoding) {
    case audio::AudioEncoding::PCM_S16LE:
        return "s16";
    case audio::AudioEncoding::PCM_S32LE:
        return "s32";
    case audio::AudioEncoding::PCM_F32LE:
        return "f32";
    case audio::AudioEncoding::PCM_S24LE:
        return "s24";
    case audio::AudioEncoding::PCM_U8:
        return "u8";
    case audio::AudioEncoding::INVALID:
        return "invalid";
    }
    return "invalid";
}
inline constexpr std::uint32_t kMinPacketFrames = aqua::config::MIN_FRAMES_PER_SLOT;

inline bool validate_ip_literal(const std::string& value, const char* option_name, bool allow_wildcard = true)
{
    if (value.empty()) {
        std::cerr << "invalid " << option_name << ": value must not be empty\n";
        return false;
    }
    try {
        const auto address = ::aqua::net::parse_ip_address(value);
        if (!allow_wildcard && address.is_unspecified()) {
            std::cerr << "invalid " << option_name << ": address must be a concrete reachable IP\n";
            return false;
        }
    } catch (const std::exception& e) {
        std::cerr << "invalid " << option_name << ": " << format_exception_message(e) << "\n";
        return false;
    }
    return true;
}

inline const char* family_option_hint(::aqua::net::IpFamily family) noexcept
{
    return family == ::aqua::net::IpFamily::V4 ? "IPv4" : "IPv6";
}

// 解析逐族数据面**绑定**参数（--udp-ipv4 / --udp-ipv6）：
//   - `none`          → 返回空字符串（= 关闭该族数据面）；
//   - 该族原生字面量  → 原样返回（通配允许：表示监听本族所有接口）。
// 返回 nullopt = 参数非法（错误已打印）。注意 v4-mapped（::ffff:a.b.c.d）**不**
// 算原生 v4：它语义上是 v4 但文本是 v6，原样交给套接字层会开出 AF_INET6 socket。
[[nodiscard]] inline std::optional<std::string> parse_family_bind_address(
    const std::string& value, const char* option_name, ::aqua::net::IpFamily family)
{
    if (value == "none") {
        return std::string { };
    }
    try {
        const auto address = ::aqua::net::parse_ip_address(value);
        if (!::aqua::net::is_native_family(address, family)) {
            std::cerr << "invalid " << option_name << ": must be an " << family_option_hint(family)
                      << " address or 'none'\n";
            return std::nullopt;
        }
    } catch (const std::exception& e) {
        std::cerr << "invalid " << option_name << ": " << format_exception_message(e)
                  << " (use a " << family_option_hint(family) << " IP literal or 'none')\n";
        return std::nullopt;
    }
    return value;
}

// 校验逐族数据面**通告**参数（--udp-advertise-ipv4 / -ipv6）：
//   必须是与本族同族的**具体**（非通配）原生字面量；v6 不得带 zone id（INV-10：
//   zone 是逐主机本地的接口索引，跨主机传递没有意义）。
// 要让客户端改用它自己的地址，留空该参数即可（绑定为通配时服务端自然下发 sentinel）。
inline bool validate_family_advertise_address(
    const std::string& value, const char* option_name, ::aqua::net::IpFamily family)
{
    try {
        const auto address = ::aqua::net::parse_ip_address(value);
        if (!::aqua::net::is_native_family(address, family)) {
            std::cerr << "invalid " << option_name << ": must be an " << family_option_hint(family)
                      << " address (same family as the matching --udp-ipv4 / --udp-ipv6)\n";
            return false;
        }
        if (address.is_unspecified()) {
            std::cerr << "invalid " << option_name
                      << ": must be a concrete reachable IP (omit it to advertise the wildcard sentinel)\n";
            return false;
        }
        if (family == ::aqua::net::IpFamily::V6 && value.find('%') != std::string::npos) {
            std::cerr << "invalid " << option_name
                      << ": a zone id ('%') is host-local and must not be advertised\n";
            return false;
        }
    } catch (const std::exception& e) {
        std::cerr << "invalid " << option_name << ": " << format_exception_message(e) << "\n";
        return false;
    }
    return true;
}

} // namespace aqua::cli

#endif // AQUA_CLI_PARSER_COMMON_H
