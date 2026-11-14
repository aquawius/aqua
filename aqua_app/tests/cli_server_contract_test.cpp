// Server CLI 与 Core 的配置契约（v2 地址模型）。
//
// 钉住三件事：
//   1. 默认值就是"两族都开、两条面各一个端口"；
//   2. `--ipv4/--ipv6` 是**两条面共用的绑定地址**（D8），`none` 关掉整族；
//   3. gRPC 时代的选项（--rpc-ip / --rpc-port / --udp-ipv4 / --udp-advertise-*）
//      已经不存在——传进来必须是解析期错误，而不是被静默忽略。
//
// 用例只走参数解析：不碰音频设备、不绑 socket。

#include "cli_parser_server.h"

#include "aqua/logger/logger.h"
#include "aqua/runtime/server_runtime.h"

#include <gtest/gtest.h>

#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct CliOutcome {
    aqua::cli::ParseOutcome outcome = aqua::cli::ParseOutcome::Error;
    std::string stderr_text;
    aqua::runtime::ServerRuntimeConfig config;
};

CliOutcome run_server_cli(const std::vector<std::string>& args)
{
    std::vector<std::string> owned;
    owned.emplace_back("aqua_server");
    owned.insert(owned.end(), args.begin(), args.end());

    std::vector<char*> argv;
    argv.reserve(owned.size());
    for (auto& argument : owned) {
        argv.push_back(argument.data());
    }

    CliOutcome out;
    std::ostringstream captured;
    auto* const previous = std::cerr.rdbuf(captured.rdbuf());
    aqua::LogLevel level = aqua::default_log_level();
    std::string log_file;
    out.outcome = aqua::cli::parse_server_cli(
        static_cast<int>(argv.size()), argv.data(), out.config, level, log_file);
    std::cerr.rdbuf(previous);
    out.stderr_text = captured.str();
    return out;
}

void expect_rejected(const std::vector<std::string>& args, const char* expected_substring)
{
    const auto result = run_server_cli(args);
    EXPECT_EQ(result.outcome, aqua::cli::ParseOutcome::Error) << "stderr: " << result.stderr_text;
    EXPECT_NE(result.stderr_text.find(expected_substring), std::string::npos)
        << "stderr: " << result.stderr_text;
}

} // namespace

TEST(ServerCliContractTest, DefaultsAreTwoFamiliesAndTwoPorts)
{
    const auto result = run_server_cli({});
    ASSERT_EQ(result.outcome, aqua::cli::ParseOutcome::Run) << "stderr: " << result.stderr_text;
    EXPECT_EQ(result.config.ipv4, aqua::config::DEFAULT_UDP_IPV4);
    EXPECT_EQ(result.config.ipv6, aqua::config::DEFAULT_UDP_IPV6);
    EXPECT_EQ(result.config.tcp_port, aqua::config::DEFAULT_TCP_PORT);
    EXPECT_EQ(result.config.udp_port, aqua::config::DEFAULT_UDP_PORT);
}

TEST(ServerCliContractTest, AddressesAreSharedByBothPlanes)
{
    const auto result = run_server_cli(
        { "--ipv4", "127.0.0.1", "--ipv6", "none", "--tcp-port", "50151", "--udp-port", "50100" });
    ASSERT_EQ(result.outcome, aqua::cli::ParseOutcome::Run) << "stderr: " << result.stderr_text;
    // 一个地址同时喂给控制面与数据面：配置里只有一个 ipv4 字段。
    EXPECT_EQ(result.config.ipv4, "127.0.0.1");
    EXPECT_TRUE(result.config.ipv6.empty());
    EXPECT_EQ(result.config.tcp_port, 50151);
    EXPECT_EQ(result.config.udp_port, 50100);
}

TEST(ServerCliContractTest, RejectsBothFamiliesDisabled)
{
    expect_rejected({ "--ipv4", "none", "--ipv6", "none" }, "at least one family");
}

TEST(ServerCliContractTest, RejectsFamilyMismatch)
{
    expect_rejected({ "--ipv4", "::1" }, "--ipv4");
    expect_rejected({ "--ipv6", "192.168.1.5" }, "--ipv6");
    expect_rejected({ "--ipv4", "::ffff:127.0.0.1" }, "--ipv4");
}

TEST(ServerCliContractTest, CodecOptionIsParsedAndValidated)
{
    const auto pcm = run_server_cli({});
    ASSERT_EQ(pcm.outcome, aqua::cli::ParseOutcome::Run);
    EXPECT_EQ(pcm.config.codec, aqua::audio::MediaCodecKind::Pcm);

    const auto opus = run_server_cli({ "--codec", "opus" });
    ASSERT_EQ(opus.outcome, aqua::cli::ParseOutcome::Run) << "stderr: " << opus.stderr_text;
    EXPECT_EQ(opus.config.codec, aqua::audio::MediaCodecKind::Opus);

    expect_rejected({ "--codec", "flac" }, "--codec");
}

TEST(ServerCliContractTest, OpusOnlyOpensTheProductPacketDurations)
{
    // 产品档位 = 2.5/5/10/20 ms（architecture.md §6.4）。40/60 ms 是编码器能力，
    // 但不在产品选项里：必须在解析期拒绝，而不是启动后才在协商里失败。
    for (const char* ms : { "2.5", "5", "10", "20" }) {
        const auto ok = run_server_cli({ "--codec", "opus", "--packet-duration-ms", ms });
        EXPECT_EQ(ok.outcome, aqua::cli::ParseOutcome::Run)
            << ms << " stderr: " << ok.stderr_text;
    }
    expect_rejected({ "--codec", "opus", "--packet-duration-ms", "40" },
        "--packet-duration-ms");
    expect_rejected({ "--codec", "opus", "--packet-duration-ms", "60" },
        "--packet-duration-ms");
    // 显式 F 走同一张菜单（48k：120/240/480/960）。
    const auto frames_ok = run_server_cli({ "--codec", "opus", "--audio-packet-frames", "960" });
    EXPECT_EQ(frames_ok.outcome, aqua::cli::ParseOutcome::Run)
        << frames_ok.stderr_text;
    expect_rejected({ "--codec", "opus", "--audio-packet-frames", "1920" },
        "--audio-packet-frames");
    // PCM 不受这张菜单限制。
    const auto pcm = run_server_cli({ "--codec", "pcm", "--packet-duration-ms", "40" });
    EXPECT_EQ(pcm.outcome, aqua::cli::ParseOutcome::Run) << pcm.stderr_text;
}

TEST(ServerCliContractTest, RejectsZeroPorts)
{
    expect_rejected({ "--tcp-port", "0" }, "--tcp-port");
    expect_rejected({ "--udp-port", "0" }, "--udp-port");
}

TEST(ServerCliContractTest, RemovedGrpcOptionsAreRejected)
{
    // 旧选项必须响亮失败：静默忽略会让人以为"设了 rpc-ip 就一定生效"。
    for (const char* option : { "--rpc-ip", "--rpc-port", "--udp-ipv4", "--udp-advertise-ipv4",
             "--udp-advertise-port" }) {
        const auto result = run_server_cli({ option, "127.0.0.1" });
        EXPECT_EQ(result.outcome, aqua::cli::ParseOutcome::Error) << option;
    }
}
