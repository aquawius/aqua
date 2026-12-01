// Server CLI 与 Core 的配置契约（v2 地址模型 + alpha5 硬切命名）。
//
// 钉住五件事：
//   1. 默认值就是"两族都开、两条面各一个端口、pcm 2 ms / opus 10 ms、两种 codec 都允许"；
//   2. `--bind-ipv4/--bind-ipv6` 是**两条面共用的绑定地址**，`none` 关掉整族；
//   3. gRPC 时代的选项（--rpc-ip / --rpc-port / --udp-ipv4 / --udp-advertise-*）
//      以及被本次收编的含糊选项（--codec / --packet-duration-ms）已经不存在——传进来
//      必须是解析期错误，而不是被静默忽略；
//   4. --default-codec 是会话/主 codec，per-codec 默认时长与 allow 旗标在解析期
//      各自独立校验（没有互斥关系）；
//   5. alpha5 的 server 硬切重命名（--bind-* / --request-audio-* / --capture-source /
//      --capture-device）没有别名：旧名字必须以未知选项失败，新名字必须出现在帮助里。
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
    std::string stdout_text;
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
    std::ostringstream captured_out;
    std::ostringstream captured_err;
    auto* const previous_out = std::cout.rdbuf(captured_out.rdbuf());
    auto* const previous_err = std::cerr.rdbuf(captured_err.rdbuf());
    aqua::LogLevel level = aqua::default_log_level();
    std::string log_file;
    out.outcome = aqua::cli::parse_server_cli(
        static_cast<int>(argv.size()), argv.data(), out.config, level, log_file);
    std::cout.rdbuf(previous_out);
    std::cerr.rdbuf(previous_err);
    out.stdout_text = captured_out.str();
    out.stderr_text = captured_err.str();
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
    const auto result = run_server_cli({ });
    ASSERT_EQ(result.outcome, aqua::cli::ParseOutcome::Run) << "stderr: " << result.stderr_text;
    EXPECT_EQ(result.config.ipv4, aqua::config::DEFAULT_UDP_IPV4);
    EXPECT_EQ(result.config.ipv6, aqua::config::DEFAULT_UDP_IPV6);
    EXPECT_EQ(result.config.tcp_port, aqua::config::DEFAULT_TCP_PORT);
    EXPECT_EQ(result.config.udp_port, aqua::config::DEFAULT_UDP_PORT);
}

TEST(ServerCliContractTest, AddressesAreSharedByBothPlanes)
{
    const auto result = run_server_cli(
        { "--bind-ipv4", "127.0.0.1", "--bind-ipv6", "none", "--tcp-port", "50151", "--udp-port", "50100" });
    ASSERT_EQ(result.outcome, aqua::cli::ParseOutcome::Run) << "stderr: " << result.stderr_text;
    // 一个地址同时喂给控制面与数据面：配置里只有一个 ipv4 字段。
    EXPECT_EQ(result.config.ipv4, "127.0.0.1");
    EXPECT_TRUE(result.config.ipv6.empty());
    EXPECT_EQ(result.config.tcp_port, 50151);
    EXPECT_EQ(result.config.udp_port, 50100);
}

TEST(ServerCliContractTest, RejectsBothFamiliesDisabled)
{
    expect_rejected({ "--bind-ipv4", "none", "--bind-ipv6", "none" }, "at least one family");
}

TEST(ServerCliContractTest, RejectsFamilyMismatch)
{
    expect_rejected({ "--bind-ipv4", "::1" }, "--bind-ipv4");
    expect_rejected({ "--bind-ipv6", "192.168.1.5" }, "--bind-ipv6");
    expect_rejected({ "--bind-ipv4", "::ffff:127.0.0.1" }, "--bind-ipv4");
}

TEST(ServerCliContractTest, HelpAdvertisesOnlyTheNewNamingContract)
{
    const auto result = run_server_cli({ "--help" });
    ASSERT_EQ(result.outcome, aqua::cli::ParseOutcome::Help);
    for (const char* option : { "--default-codec", "--default-pcm-packet-duration-ms",
             "--default-opus-packet-duration-ms", "--allow-pcm-connection",
             "--allow-opus-connection", "--audio-packet-frames", "--bind-ipv4", "--bind-ipv6",
             "--request-audio-encoding", "--request-audio-channels", "--request-audio-sample-rate",
             "--capture-source", "--capture-device" }) {
        EXPECT_NE(result.stdout_text.find(option), std::string::npos)
            << option << " missing from help";
    }
    // 含糊的旧名字必须从帮助里消失（不是"还列着但解析拒绝"）。
    EXPECT_EQ(result.stdout_text.find("--codec"), std::string::npos)
        << "old --codec still advertised";
    EXPECT_EQ(result.stdout_text.find("--packet-duration-ms"), std::string::npos)
        << "old --packet-duration-ms still advertised";
    // alpha5 硬切重命名：旧名字一个都不能出现在帮助里。
    for (const char* option : { "--ipv4", "--ipv6", "--audio-encoding", "--audio-channels",
             "--audio-sample-rate", "--capture-device-id", "--force-audio-encoding",
             "--force-audio-channels", "--force-audio-sample-rate" }) {
        EXPECT_EQ(result.stdout_text.find(option), std::string::npos)
            << "old " << option << " still advertised";
    }
    // `--capture` 是新名字 `--capture-source` / `--capture-device` 的前缀，必须连空格
    // 一起查，避免把新名字误判成旧名字。
    EXPECT_EQ(result.stdout_text.find("--capture "), std::string::npos)
        << "old --capture still advertised";
    // 默认值也是帮助契约的一部分。
    EXPECT_NE(result.stdout_text.find("default: pcm"), std::string::npos);
    EXPECT_NE(result.stdout_text.find("default: 2"), std::string::npos);
    EXPECT_NE(result.stdout_text.find("default: 5"), std::string::npos);
    EXPECT_NE(result.stdout_text.find("default: true"), std::string::npos);
    // 布尔选项的取值必须写成 cxxopts 真正接受的 true|false，而不是 yes|no。
    EXPECT_NE(result.stdout_text.find("true|false"), std::string::npos);
    EXPECT_EQ(result.stdout_text.find("yes|no"), std::string::npos);
}

TEST(ServerCliContractTest, RemovedAmbiguousServerFlagsAreRejected)
{
    // alpha 期硬切：不存在别名或兼容层。
    EXPECT_EQ(run_server_cli({ "--codec", "pcm" }).outcome, aqua::cli::ParseOutcome::Error);
    EXPECT_EQ(run_server_cli({ "--codec", "opus" }).outcome, aqua::cli::ParseOutcome::Error);
    EXPECT_EQ(run_server_cli({ "--packet-duration-ms", "2" }).outcome,
        aqua::cli::ParseOutcome::Error);
    EXPECT_EQ(run_server_cli({ "--packet-duration-ms", "0" }).outcome,
        aqua::cli::ParseOutcome::Error);

    // alpha5 硬切重命名：旧名字必须是未知选项，不能被当成位置参数或新名字的别名。
    const std::vector<std::vector<std::string>> renamed_old_args {
        { "--ipv4", "0.0.0.0" },
        { "--ipv6", "::" },
        { "--audio-encoding", "f32" },
        { "--audio-channels", "2" },
        { "--audio-sample-rate", "48000" },
        { "--capture", "input" },
        { "--capture-device-id", "device" },
    };
    for (const auto& args : renamed_old_args) {
        const auto result = run_server_cli(args);
        EXPECT_EQ(result.outcome, aqua::cli::ParseOutcome::Error) << args.front();
        // cxxopts 的未知选项消息写作 "Option 'capture' does not exist"（不带 -- 前缀），
        // 这里同时确认失败原因就是这个旧名字，而不是别的解析错误。
        EXPECT_NE(result.stderr_text.find(args.front().substr(2)), std::string::npos)
            << args.front() << " was not reported as the offending option; stderr: "
            << result.stderr_text;
        EXPECT_NE(result.stderr_text.find("does not exist"), std::string::npos)
            << args.front() << " did not fail as an unknown option; stderr: "
            << result.stderr_text;
    }
}

TEST(ServerCliContractTest, DefaultCodecOptionIsParsedAndValidated)
{
    const auto pcm = run_server_cli({ });
    ASSERT_EQ(pcm.outcome, aqua::cli::ParseOutcome::Run);
    EXPECT_EQ(pcm.config.default_codec, aqua::audio::MediaCodecKind::Pcm);

    const auto opus = run_server_cli({ "--default-codec", "opus" });
    ASSERT_EQ(opus.outcome, aqua::cli::ParseOutcome::Run) << "stderr: " << opus.stderr_text;
    EXPECT_EQ(opus.config.default_codec, aqua::audio::MediaCodecKind::Opus);

    expect_rejected({ "--default-codec", "flac" }, "invalid --default-codec");
}

TEST(ServerCliContractTest, OpusDefaultDurationStaysOnTheProductMenu)
{
    // 产品档位 = 2.5/5/10/20 ms（doc/configuration.md §1.2）。40/60 ms 是编码器能力，
    // 但不在产品选项里：必须在解析期拒绝，而不是启动后才在协商里失败。
    for (const char* ms : { "2.5", "5", "10", "20" }) {
        const auto ok = run_server_cli(
            { "--default-codec", "opus", "--default-opus-packet-duration-ms", ms });
        EXPECT_EQ(ok.outcome, aqua::cli::ParseOutcome::Run)
            << ms << " stderr: " << ok.stderr_text;
    }
    expect_rejected(
        { "--default-codec", "opus", "--default-opus-packet-duration-ms", "40" },
        "--default-opus-packet-duration-ms");
    expect_rejected(
        { "--default-codec", "opus", "--default-opus-packet-duration-ms", "60" },
        "--default-opus-packet-duration-ms");
    // 即使会话自己跑 PCM，Opus 的 per-codec 默认时长仍会被逐流协商使用：
    // 非法档位不能留到第一次 Opus 握手才暴露。
    expect_rejected({ "--default-codec", "pcm", "--default-opus-packet-duration-ms", "3" },
        "--default-opus-packet-duration-ms");
    // 显式 F 走同一张菜单（48k：120/240/480/960）。
    const auto frames_ok = run_server_cli(
        { "--default-codec", "opus", "--audio-packet-frames", "960" });
    EXPECT_EQ(frames_ok.outcome, aqua::cli::ParseOutcome::Run)
        << frames_ok.stderr_text;
    expect_rejected({ "--default-codec", "opus", "--audio-packet-frames", "1920" },
        "--audio-packet-frames");
    // PCM 会话的显式 F 不受 Opus 菜单限制。
    const auto pcm = run_server_cli(
        { "--default-codec", "pcm", "--audio-packet-frames", "1920" });
    EXPECT_EQ(pcm.outcome, aqua::cli::ParseOutcome::Run) << pcm.stderr_text;
}

TEST(ServerCliContractTest, PerCodecDefaultDurationsAreParsedAndValidated)
{
    const auto defaults = run_server_cli({ });
    ASSERT_EQ(defaults.outcome, aqua::cli::ParseOutcome::Run);
    EXPECT_DOUBLE_EQ(defaults.config.default_pcm_packet_duration_ms, 2.0);
    EXPECT_DOUBLE_EQ(defaults.config.default_opus_packet_duration_ms, 5.0);
    EXPECT_EQ(defaults.config.packet_frames, 0u);

    const auto configured = run_server_cli({ "--default-pcm-packet-duration-ms", "2.5",
        "--default-opus-packet-duration-ms", "10" });
    ASSERT_EQ(configured.outcome, aqua::cli::ParseOutcome::Run) << configured.stderr_text;
    EXPECT_DOUBLE_EQ(configured.config.default_pcm_packet_duration_ms, 2.5);
    EXPECT_DOUBLE_EQ(configured.config.default_opus_packet_duration_ms, 10.0);

    for (const char* bad : { "0", "-1", "nan", "inf", "101" }) {
        expect_rejected({ "--default-pcm-packet-duration-ms", bad },
            "--default-pcm-packet-duration-ms");
        expect_rejected({ "--default-opus-packet-duration-ms", bad },
            "--default-opus-packet-duration-ms");
    }
    // PCM 只受区间约束（码率档位由启动期几何决定）。
    const auto pcm_long = run_server_cli({ "--default-pcm-packet-duration-ms", "40" });
    EXPECT_EQ(pcm_long.outcome, aqua::cli::ParseOutcome::Run) << pcm_long.stderr_text;
}

TEST(ServerCliContractTest, DefaultOpusBitrateIsParsedAndValidated)
{
    const auto defaults = run_server_cli({ });
    ASSERT_EQ(defaults.outcome, aqua::cli::ParseOutcome::Run);
    EXPECT_EQ(defaults.config.default_opus_bitrate_kbps, 160u);

    const auto configured = run_server_cli({ "--default-opus-bitrate-kbps", "64" });
    ASSERT_EQ(configured.outcome, aqua::cli::ParseOutcome::Run) << configured.stderr_text;
    EXPECT_EQ(configured.config.default_opus_bitrate_kbps, 64u);

    for (const char* bad : { "0", "31", "40", "321", "512" }) {
        expect_rejected({ "--default-opus-bitrate-kbps", bad },
            "--default-opus-bitrate-kbps");
    }
}

TEST(ServerCliContractTest, ExplicitFramesOverrideOnlyTheSessionDuration)
{
    // 默认时长与显式 F 不再互斥：前者服务客户端默认，后者是会话几何的 dev override。
    const auto result = run_server_cli({ "--default-pcm-packet-duration-ms", "10",
        "--default-opus-packet-duration-ms", "20", "--audio-packet-frames", "240" });
    ASSERT_EQ(result.outcome, aqua::cli::ParseOutcome::Run) << result.stderr_text;
    EXPECT_EQ(result.config.packet_frames, 240u);
    EXPECT_DOUBLE_EQ(result.config.default_pcm_packet_duration_ms, 10.0);
    EXPECT_DOUBLE_EQ(result.config.default_opus_packet_duration_ms, 20.0);
}

TEST(ServerCliContractTest, AllowConnectionFlagsDefaultTrueAndAreEnforced)
{
    const auto defaults = run_server_cli({ });
    ASSERT_EQ(defaults.outcome, aqua::cli::ParseOutcome::Run);
    EXPECT_TRUE(defaults.config.allow_pcm_connection);
    EXPECT_TRUE(defaults.config.allow_opus_connection);

    const auto no_pcm = run_server_cli({ "--default-codec", "opus",
        "--allow-pcm-connection=false" });
    ASSERT_EQ(no_pcm.outcome, aqua::cli::ParseOutcome::Run) << no_pcm.stderr_text;
    EXPECT_FALSE(no_pcm.config.allow_pcm_connection);
    EXPECT_TRUE(no_pcm.config.allow_opus_connection);

    const auto no_opus = run_server_cli({ "--default-codec", "pcm",
        "--allow-opus-connection=false" });
    ASSERT_EQ(no_opus.outcome, aqua::cli::ParseOutcome::Run) << no_opus.stderr_text;
    EXPECT_TRUE(no_opus.config.allow_pcm_connection);
    EXPECT_FALSE(no_opus.config.allow_opus_connection);

    // 一个 codec 都不留：没有可服务的流。
    expect_rejected({ "--allow-pcm-connection=false", "--allow-opus-connection=false" },
        "at least one codec");
    // 默认 codec 被自己禁掉：服务器连自己的流都开不出来。
    expect_rejected({ "--default-codec", "pcm", "--allow-pcm-connection=false" },
        "default-codec");
    expect_rejected({ "--default-codec", "opus", "--allow-opus-connection=false" },
        "default-codec");
    // `--flag false` 不是布尔值语法；必须响亮拒绝而不是静默当成 true。
    expect_rejected({ "--allow-pcm-connection", "false" }, "unexpected argument");
    // cxxopts 布尔值只认 true|false|1|0；`no` 必须解析失败，不能静默当成 true
    // （帮助文案也据此写 true|false，而不是 yes|no）。
    expect_rejected({ "--allow-pcm-connection=no" }, "failed to parse");
    expect_rejected({ "--allow-opus-connection=no" }, "failed to parse");
}

TEST(ServerCliContractTest, RejectsZeroPorts)
{
    expect_rejected({ "--tcp-port", "0" }, "--tcp-port");
    expect_rejected({ "--udp-port", "0" }, "--udp-port");
}

TEST(ServerCliContractTest, RemovedGrpcOptionsAreRejected)
{
    // 旧选项必须响亮失败：静默忽略会让人以为"设了 rpc-ip 就一定生效"。
    // dispatch-source / audio-queue-capacity 随旧帧队列路径一起退役（环是唯一数据源）。
    for (const char* option : { "--rpc-ip", "--rpc-port", "--udp-ipv4", "--udp-advertise-ipv4",
             "--udp-advertise-port", "--dispatch-source", "--audio-queue-capacity" }) {
        const auto result = run_server_cli({ option, "127.0.0.1" });
        EXPECT_EQ(result.outcome, aqua::cli::ParseOutcome::Error) << option;
    }
}

TEST(ServerCliContractTest, AudioDefaultsComeFromTheSelectedDefaultCodec)
{
    const auto result = run_server_cli({ });
    ASSERT_EQ(result.outcome, aqua::cli::ParseOutcome::Run) << result.stderr_text;
    EXPECT_EQ(result.config.default_codec, aqua::audio::MediaCodecKind::Pcm);
    EXPECT_EQ(result.config.packet_frames, 0u);
    EXPECT_EQ(result.config.capture.source, aqua::audio::AudioCaptureSource::OUTPUT_LOOPBACK);
    EXPECT_EQ(result.config.session_timeout.count(),
        aqua::config::SESSION_TIMEOUT.count());
    EXPECT_EQ(result.config.session_reap_interval.count(),
        aqua::config::SESSION_REAP_INTERVAL.count());
}

TEST(ServerCliContractTest, ExplicitFramesMustFitTheFrameCeiling)
{
    // 2000 帧 stereo f32 = 16000B > 8 KiB 帧上限（分片前的硬约束）。
    expect_rejected({ "--audio-packet-frames", "2000", "--request-audio-encoding", "f32",
                        "--request-audio-channels", "2", "--request-audio-sample-rate", "48000" },
        "frame ceiling");
    expect_rejected({ "--audio-packet-frames", "8" }, "audio-packet-frames");

    const auto ok = run_server_cli({ "--audio-packet-frames", "200",
        "--request-audio-encoding", "f32", "--request-audio-channels", "2",
        "--request-audio-sample-rate", "48000" });
    ASSERT_EQ(ok.outcome, aqua::cli::ParseOutcome::Run) << ok.stderr_text;
    EXPECT_EQ(ok.config.packet_frames, 200u);
}

TEST(ServerCliContractTest, CaptureSourceAndDeviceAreValidated)
{
    const auto input = run_server_cli({ "--capture-source", "input" });
    ASSERT_EQ(input.outcome, aqua::cli::ParseOutcome::Run) << input.stderr_text;
    EXPECT_EQ(input.config.capture.source, aqua::audio::AudioCaptureSource::INPUT_DEVICE);
    expect_rejected({ "--capture-source", "mix" }, "invalid --capture-source");
    // 空 device id 在解析期就拒绝（这一条不枚举设备，符合本文件"不碰音频设备"的约束）。
    expect_rejected({ "--capture-device", "" }, "invalid --capture-device");
}

TEST(ServerCliContractTest, SessionTimersAreBounded)
{
    expect_rejected({ "--session-timeout-ms", "0" }, "session-timeout-ms");
    expect_rejected({ "--session-reap-interval-ms", "0" }, "session-reap-interval-ms");
    expect_rejected({ "--session-timeout-ms", "4294967296" }, "failed to parse");
    expect_rejected({ "--session-reap-interval-ms", "4294967296" }, "failed to parse");

    const auto max = run_server_cli({ "--session-timeout-ms", "4294967295",
        "--session-reap-interval-ms", "4294967295" });
    ASSERT_EQ(max.outcome, aqua::cli::ParseOutcome::Run) << "stderr: " << max.stderr_text;
    EXPECT_EQ(max.config.session_timeout.count(), 4'294'967'295LL);
    EXPECT_EQ(max.config.session_reap_interval.count(), 4'294'967'295LL);
}

TEST(ServerCliContractTest, UnknownCodecAndInvalidAudioFormatAreRejected)
{
    expect_rejected({ "--default-codec", "flac" }, "invalid --default-codec");
    expect_rejected({ "--force-audio-encoding", "f32", "--force-audio-channels", "2",
                        "--force-audio-sample-rate", "48000" },
        "force-audio-encoding");
    // 请求格式三项必须成组出现：任何"只给一部分"的组合都拒绝，错误信息列出三项。
    expect_rejected({ "--request-audio-encoding", "f32" }, "must be specified together");
    expect_rejected({ "--request-audio-channels", "2" }, "must be specified together");
    expect_rejected({ "--request-audio-sample-rate", "48000" }, "must be specified together");
    expect_rejected({ "--request-audio-encoding", "f32", "--request-audio-channels", "2" },
        "must be specified together");
    expect_rejected({ "--request-audio-encoding", "f32", "--request-audio-sample-rate", "48000" },
        "must be specified together");
    expect_rejected({ "--request-audio-channels", "2", "--request-audio-sample-rate", "48000" },
        "must be specified together");
    // 三项里的编码值本身也要校验。
    expect_rejected({ "--request-audio-encoding", "s8", "--request-audio-channels", "2",
                        "--request-audio-sample-rate", "48000" },
        "invalid --request-audio-encoding");
    // 三项齐全 = 合法格式（这是"精确会话格式"的合法形态）。
    const auto ok = run_server_cli({ "--request-audio-encoding", "f32",
        "--request-audio-channels", "2", "--request-audio-sample-rate", "48000" });
    ASSERT_EQ(ok.outcome, aqua::cli::ParseOutcome::Run) << ok.stderr_text;
    ASSERT_TRUE(ok.config.format.has_value());
    EXPECT_EQ(ok.config.format->channels, 2u);
    EXPECT_EQ(ok.config.format->sample_rate, 48000u);
}
