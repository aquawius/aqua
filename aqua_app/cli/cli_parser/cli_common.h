#ifndef AQUA_CLI_PARSER_COMMON_H
#define AQUA_CLI_PARSER_COMMON_H

// CLI parser 共用：音频参数解析、F 推导、解析结果枚举。

#include "aqua/audio/audio_format.h"
#include "aqua/audio/devices/audio_device_manager.h"
#include "aqua/logger/logger.h"
#include "aqua/net/address/address_utils.h"
#include "aqua/net/address/ip_family.h"
#include "aqua/config/control_config.h"
#include "aqua/config/network_config.h"
#include "aqua/config/runtime_config.h"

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
    // stdout 与 stderr 可以分别重定向：不能只看 stdout，否则
    // `> file 2>&1` 之外的 “stdout 重定向、stderr 接控制台” 会让参数错误乱码。
    // SetConsoleOutputCP 是进程级控制台设置；仅在至少一个输出句柄接控制台时调用，
    // 不改变文件/管道的字节流，也不对 CRT 流调用 _setmode（重定向仍写 UTF-8）。
    const auto is_console = [](DWORD handle_id) {
        const HANDLE handle = ::GetStdHandle(handle_id);
        if (handle == INVALID_HANDLE_VALUE || handle == nullptr) {
            return false;
        }
        DWORD mode = 0;
        return ::GetConsoleMode(handle, &mode) != 0;
    };
    if (is_console(STD_OUTPUT_HANDLE) || is_console(STD_ERROR_HANDLE)) {
        (void)::SetConsoleOutputCP(CP_UTF8);
    }

    // 输入码页独立于输出：即使两个输出流都重定向，交互式 stdin 仍可正确接收 UTF-8。
    if (HANDLE input = ::GetStdHandle(STD_INPUT_HANDLE);
        input != INVALID_HANDLE_VALUE && input != nullptr) {
        DWORD mode = 0;
        if (::GetConsoleMode(input, &mode)) {
            (void)::SetConsoleCP(CP_UTF8);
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
// （取值理由见 network_config.h UDP_AUDIO_PAYLOAD_BYTES）。
inline constexpr std::size_t kMtuPayloadBudget = config::UDP_AUDIO_PAYLOAD_BYTES;
inline constexpr std::uint16_t kDefaultTcpPort = aqua::config::DEFAULT_TCP_PORT;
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

// --list-devices 的表格化输出（client / server 共用一份）：两端此前各有一份
// 逐字相同的实现，server 版只是多了 direction 参数——同一事实两处维护，
// 一端改格式另一端就漂移。这里以 server 的通用形式为准，client 传 OUTPUT。
// 返回 false 表示本次枚举失败（错误已打印到 stderr）。
inline bool print_device_list(const audio::AudioDeviceManager& manager,
    audio::AudioDeviceDirection direction)
{
    const char* label = direction == audio::AudioDeviceDirection::INPUT ? "INPUT" : "OUTPUT";
    const auto devices = manager.enumerate_checked(direction);
    if (!devices) {
        std::cerr << "failed to enumerate " << label << " devices: "
                  << audio::audio_error_name(devices.error()) << "\n";
        return false;
    }
    std::cout << "[" << label << "] devices (" << devices->size() << ")\n";
    for (const auto& device : *devices) {
        std::cout << "  " << (device.is_default ? "* " : "  ")
                  << device.name << "\n"
                  << "      id: " << device.id.value() << "\n";
        const auto format = manager.default_format(direction, device.id);
        if (format) {
            std::cout << "      default format: " << format->channels << "ch/"
                      << format->sample_rate << "Hz/" << audio_encoding_name(format->encoding) << "\n";
        } else {
            std::cout << "      default format: unavailable ("
                      << audio::audio_error_name(format.error()) << ")\n";
        }
    }
    return true;
}

inline const char* family_option_hint(::aqua::net::IpFamily family) noexcept
{
    return family == ::aqua::net::IpFamily::V4 ? "IPv4" : "IPv6";
}

// 解析逐族**绑定**参数（--bind-ipv4 / --bind-ipv6）：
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

} // namespace aqua::cli

#endif // AQUA_CLI_PARSER_COMMON_H
