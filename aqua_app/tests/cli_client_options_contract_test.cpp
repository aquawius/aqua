// CLI 客户端旋钮 → ClientRuntimeConfig 的契约。
//
// 来由：现场调优旋钮一度只被解析和打印，从未进入播放策略（banner 写 "cli"、
// 行为却是内置值）。本文件钉住三件事：
//   1. 解析结果必须原样落到 RuntimeConfig 的字段（含 0 / 负值的极值语义）；
//   2. 参数面与 RuntimeConfig 一一对应——删掉的旋钮必须变成未知选项；
//   3. 能在解析期判定的非法值必须当场拒绝，不留给运行期。
//
// 只走参数解析：不碰设备、不绑 socket。

#include "cli_parser_client.h"

#include "aqua/audio/codec/media_codec.h"

#include <gtest/gtest.h>

#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct CliOutcome {
    aqua::cli::ParseOutcome outcome = aqua::cli::ParseOutcome::Error;
    std::string stderr_text;
    aqua::runtime::ClientRuntimeConfig config;
};

CliOutcome run_client_cli(const std::vector<std::string>& args)
{
    std::vector<std::string> owned;
    owned.emplace_back("aqua_client");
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
    out.outcome = aqua::cli::parse_client_cli(
        static_cast<int>(argv.size()), argv.data(), out.config, level, log_file);
    std::cerr.rdbuf(previous);
    out.stderr_text = captured.str();
    return out;
}

CliOutcome run_with_defaults(std::vector<std::string> extra = {})
{
    std::vector<std::string> args { "--rpc-ip", "127.0.0.1" };
    args.insert(args.end(), extra.begin(), extra.end());
    return run_client_cli(args);
}

void expect_error(const CliOutcome& out, const char* needle)
{
    EXPECT_EQ(out.outcome, aqua::cli::ParseOutcome::Error) << "stderr: " << out.stderr_text;
    EXPECT_NE(out.stderr_text.find(needle), std::string::npos) << "stderr: " << out.stderr_text;
}

} // namespace

TEST(CliClientOptionsContractTest, DefaultsMatchTheDocumentedPlaybackWindow)
{
    const auto result = run_with_defaults();
    ASSERT_EQ(result.outcome, aqua::cli::ParseOutcome::Run) << result.stderr_text;

    const auto& cfg = result.config;
    EXPECT_DOUBLE_EQ(cfg.jb_capacity_ms, 110.0);
    EXPECT_DOUBLE_EQ(cfg.jb_min_target_ms, 11.0);
    EXPECT_DOUBLE_EQ(cfg.jb_stall_peak_cap_slots, -1.0) << "-1 = 策略默认 44ms";
    EXPECT_DOUBLE_EQ(cfg.jb_stall_peak_decay_ms_per_sec, 20.0);
    EXPECT_DOUBLE_EQ(cfg.jb_stall_threshold_packets, 5.0);
    EXPECT_TRUE(cfg.jb_adaptive_target);
    EXPECT_TRUE(cfg.jb_pcm_concealment);
    EXPECT_TRUE(cfg.jb_splice_enabled);
    EXPECT_TRUE(cfg.jb_rate_control);
    EXPECT_FALSE(cfg.jb_packet_trace);
    EXPECT_EQ(cfg.request_codec, std::nullopt);
    EXPECT_EQ(cfg.request_packet_us, 0u);
    EXPECT_EQ(cfg.request_opus_bitrate_kbps, 0u);
    EXPECT_DOUBLE_EQ(cfg.drop_audio_percent, 0.0);
}

TEST(CliClientOptionsContractTest, NegotiationFieldsReachTheConfig)
{
    const auto result = run_with_defaults(
        { "--request-codec", "opus", "--request-packet-ms", "2.5", "--request-opus-kbps", "96" });
    ASSERT_EQ(result.outcome, aqua::cli::ParseOutcome::Run) << result.stderr_text;
    ASSERT_TRUE(result.config.request_codec.has_value());
    EXPECT_EQ(*result.config.request_codec, aqua::audio::MediaCodecKind::Opus);
    EXPECT_EQ(result.config.request_packet_us, 2500u);
    EXPECT_EQ(result.config.request_opus_bitrate_kbps, 96u);

    const auto pcm = run_with_defaults({ "--request-codec", "pcm" });
    ASSERT_EQ(pcm.outcome, aqua::cli::ParseOutcome::Run) << pcm.stderr_text;
    ASSERT_TRUE(pcm.config.request_codec.has_value());
    EXPECT_EQ(*pcm.config.request_codec, aqua::audio::MediaCodecKind::Pcm);
}

TEST(CliClientOptionsContractTest, UnknownCodecAndOutOfRangePacketDurationAreRejected)
{
    expect_error(run_with_defaults({ "--request-codec", "flac" }), "expected pcm|opus");
    expect_error(run_with_defaults({ "--request-packet-ms", "-1" }), "request-packet-ms");
    expect_error(run_with_defaults({ "--request-packet-ms", "101" }), "request-packet-ms");
}

TEST(CliClientOptionsContractTest, JbKnobsReachTheConfigWithTheirExtremeValues)
{
    const auto result = run_with_defaults({ "--jb-capacity-ms", "88", "--jb-min-target-ms", "22",
        "--jb-stall-peak-cap", "0", "--jb-stall-decay", "0", "--jb-stall-threshold", "0",
        "--jb-fixed-target", "--jb-no-conceal", "--jb-no-splice", "--jb-no-rate-control" });
    ASSERT_EQ(result.outcome, aqua::cli::ParseOutcome::Run) << result.stderr_text;

    const auto& cfg = result.config;
    EXPECT_DOUBLE_EQ(cfg.jb_capacity_ms, 88.0);
    EXPECT_DOUBLE_EQ(cfg.jb_min_target_ms, 22.0);
    EXPECT_DOUBLE_EQ(cfg.jb_stall_peak_cap_slots, 0.0) << "0 = 关闭 stall 项";
    EXPECT_DOUBLE_EQ(cfg.jb_stall_peak_decay_ms_per_sec, 0.0) << "0 = 峰值永久保持";
    EXPECT_DOUBLE_EQ(cfg.jb_stall_threshold_packets, 0.0) << "0 = 关检测";
    EXPECT_FALSE(cfg.jb_adaptive_target);
    EXPECT_FALSE(cfg.jb_pcm_concealment);
    EXPECT_FALSE(cfg.jb_splice_enabled);
    EXPECT_FALSE(cfg.jb_rate_control);

    const auto& prov = cfg.jb_option_provenance;
    EXPECT_TRUE(prov.stall_peak_cap);
    EXPECT_TRUE(prov.stall_decay);
    EXPECT_TRUE(prov.stall_threshold);
    EXPECT_TRUE(prov.splice);
    EXPECT_FALSE(prov.capacity) << "provenance 只跟踪槽覆盖字段，毫秒旋钮不置位";
}

TEST(CliClientOptionsContractTest, StallCapKeepsTheSlotOverrideAndTheDefaultMarker)
{
    const auto negative = run_with_defaults({ "--jb-stall-peak-cap", "-5" });
    ASSERT_EQ(negative.outcome, aqua::cli::ParseOutcome::Run) << negative.stderr_text;
    EXPECT_DOUBLE_EQ(negative.config.jb_stall_peak_cap_slots, -5.0);

    const auto slots = run_with_defaults({ "--jb-stall-peak-cap", "12" });
    ASSERT_EQ(slots.outcome, aqua::cli::ParseOutcome::Run) << slots.stderr_text;
    EXPECT_DOUBLE_EQ(slots.config.jb_stall_peak_cap_slots, 12.0);
}

TEST(CliClientOptionsContractTest, RemovedUnderrunPenaltyIsNoLongerAnOption)
{
    // 播放策略没有欠载反馈项（architecture §8.3）；旋钮必须彻底消失，
    // 而不是被静默忽略——否则用户会以为它在生效。
    expect_error(run_with_defaults({ "--jb-underrun-penalty", "1" }), "jb-underrun-penalty");
}

TEST(CliClientOptionsContractTest, DropAudioPercentIsBounded)
{
    ASSERT_EQ(run_with_defaults({ "--drop-audio-percent", "0" }).outcome,
        aqua::cli::ParseOutcome::Run);
    ASSERT_EQ(run_with_defaults({ "--drop-audio-percent", "100" }).outcome,
        aqua::cli::ParseOutcome::Run);
    expect_error(run_with_defaults({ "--drop-audio-percent", "101" }), "drop-audio-percent");
    expect_error(run_with_defaults({ "--drop-audio-percent", "-1" }), "drop-audio-percent");
}

TEST(CliClientOptionsContractTest, CapacityAndMinTargetRejectValuesThatCannotBeExpressed)
{
    expect_error(run_with_defaults({ "--jb-capacity-ms", "0" }), "jb-capacity-ms");
    expect_error(run_with_defaults({ "--jb-capacity-ms", "-110" }), "jb-capacity-ms");
    expect_error(run_with_defaults({ "--jb-min-target-ms", "-1" }), "jb-min-target-ms");
}