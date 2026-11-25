// CLI 客户端旋钮 → ClientRuntimeConfig 的契约。
//
// 来由：现场调优旋钮一度只被解析和打印，从未进入播放策略（banner 写 "cli"、
// 行为却是内置值）。本文件钉住三件事：
//   1. 解析结果必须原样落到 RuntimeConfig 的字段（含 0 / 负值的极值语义）；
//   2. 参数面与 RuntimeConfig 一一对应——删掉的旋钮必须变成未知选项；
//   3. 能在解析期判定的非法值必须当场拒绝，不留给运行期。
//
// 另外钉住前端身份：--help 的 usage 行取 argv[0] 的 basename；CLI 与 GUI 共用
// 同一个 parser，所以本文件也用一段用例覆盖 server parser 的 usage。
//
// 只走参数解析：不碰设备、不绑 socket。

#include "cli_parser_client.h"
#include "cli_parser_server.h"

#include "aqua/audio/codec/media_codec.h"

#include <gtest/gtest.h>

#include <format>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct CliOutcome {
    aqua::cli::ParseOutcome outcome = aqua::cli::ParseOutcome::Error;
    std::string stdout_text;
    std::string stderr_text;
    aqua::runtime::ClientRuntimeConfig config;
};

CliOutcome run_client_cli(const std::vector<std::string>& args, const char* program = "aqua_client")
{
    std::vector<std::string> owned;
    owned.emplace_back(program);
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
    out.outcome = aqua::cli::parse_client_cli(
        static_cast<int>(argv.size()), argv.data(), out.config, level, log_file);
    std::cout.rdbuf(previous_out);
    std::cerr.rdbuf(previous_err);
    out.stdout_text = captured_out.str();
    out.stderr_text = captured_err.str();
    return out;
}

// server parser 的 --help 也走同一套 argv[0] → usage 规则；这里只需要 stdout。
aqua::cli::ParseOutcome run_server_help(const char* program, std::string& stdout_text)
{
    std::vector<std::string> owned { program, "--help" };
    std::vector<char*> argv;
    argv.reserve(owned.size());
    for (auto& argument : owned) {
        argv.push_back(argument.data());
    }

    aqua::runtime::ServerRuntimeConfig config;
    aqua::LogLevel level = aqua::default_log_level();
    std::string log_file;
    std::ostringstream captured;
    auto* const previous = std::cout.rdbuf(captured.rdbuf());
    const auto outcome = aqua::cli::parse_server_cli(
        static_cast<int>(argv.size()), argv.data(), config, level, log_file);
    std::cout.rdbuf(previous);
    stdout_text = captured.str();
    return outcome;
}

CliOutcome run_with_defaults(std::vector<std::string> extra = {})
{
    std::vector<std::string> args { "--server-ip", "127.0.0.1" };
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
    EXPECT_DOUBLE_EQ(cfg.playout_capacity_ms, 110.0);
    EXPECT_DOUBLE_EQ(cfg.playout_startup_target_ms, 11.0);
    EXPECT_DOUBLE_EQ(cfg.playout_floor_target_ms, 0.0) << "高级手工下限默认关闭";
    EXPECT_FALSE(cfg.playout_option_provenance.floor_target);
    EXPECT_DOUBLE_EQ(cfg.playout_fixed_target_ms, 0.0) << "0 = 自适应（默认）";
    EXPECT_FALSE(cfg.playout_option_provenance.fixed_target);
    EXPECT_DOUBLE_EQ(cfg.playout_stall_peak_cap_ms, -1.0) << "-1 = 策略默认 44ms";
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_peak_decay_ms_per_sec, 20.0);
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_threshold_ms, -1.0) << "-1 = auto（max(5×ptime, 15ms)）";
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_threshold_packets, 5.0) << "CLI 不写旧包周期字段";
    EXPECT_DOUBLE_EQ(cfg.event_eval_stall_peak_ms, 30.0) << "事件触发评估默认开";
    EXPECT_DOUBLE_EQ(cfg.playout_event_eval_min_interval_ms, 1000.0);
    EXPECT_FALSE(cfg.playout_option_provenance.event_eval_threshold);
    EXPECT_FALSE(cfg.playout_option_provenance.event_eval_interval);
    EXPECT_TRUE(cfg.playout_adaptive_target) << "CLI 不再写旧自适应布尔（C ABI/GUI 兼容字段）";
    EXPECT_TRUE(cfg.playout_concealment);
    EXPECT_TRUE(cfg.playout_splice_enabled);
    EXPECT_TRUE(cfg.playout_rate_control);
    EXPECT_FALSE(cfg.playout_packet_trace);
    EXPECT_EQ(cfg.request_codec, std::nullopt);
    EXPECT_DOUBLE_EQ(cfg.request_packet_ms, 0.0);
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
    EXPECT_DOUBLE_EQ(result.config.request_packet_ms, 2.5);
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

// --request-packet-ms 的毫秒值必须**原样**进入 ClientRuntimeConfig：CLI 不再做
// 毫秒→微秒换算，唯一换算点移到控制客户端的 wire 边界。2.5/5/10 的档位、0 的
// “不表态”哨兵与 100ms 上界都要逐值保持，不能出现 2500us 之类的中间整数。
TEST(CliClientOptionsContractTest, RequestPacketMsReachesConfigUnconverted)
{
    const double cases[] { 0.0, 2.5, 5.0, 10.0, 100.0, 2.499 };
    for (const double ms : cases) {
        SCOPED_TRACE(ms);
        const auto result = run_with_defaults({ "--request-packet-ms", std::format("{:g}", ms) });
        ASSERT_EQ(result.outcome, aqua::cli::ParseOutcome::Run) << result.stderr_text;
        EXPECT_DOUBLE_EQ(result.config.request_packet_ms, ms);
    }
}

// NaN/±Inf 没有“默认值/关闭”语义：任何浮点选项都必须当场报错，不能落成默认值
// 或未定义转换（此前只有 floor/event-eval 显式检查有限性，其余会静默接受）。
TEST(CliClientOptionsContractTest, NonFiniteNumericOptionsAreRejected)
{
    const std::vector<std::string> numeric_options {
        "--request-packet-ms",
        "--capacity-ms",
        "--startup-target-ms",
        "--floor-target-ms",
        "--stall-peak-cap-ms",
        "--stall-decay-ms-per-s",
        "--stall-threshold-ms",
        "--stall-event-eval-threshold-ms", "--stall-event-eval-interval-ms",
        "--fixed-target-ms",
        "--test-drop-audio-percent",
        "--endpoint-padding-periods",
    };
    for (const auto& option : numeric_options) {
        for (const char* value : { "nan", "inf", "-inf" }) {
            SCOPED_TRACE(option + " " + value);
            const auto out = run_with_defaults({ option, value });
            EXPECT_EQ(out.outcome, aqua::cli::ParseOutcome::Error) << out.stderr_text;
            EXPECT_FALSE(out.stderr_text.empty())
                << "非有限值必须报错，不能静默接受或落成默认值";
        }
    }
}

TEST(CliClientOptionsContractTest, PlaybackKnobsReachTheConfigWithTheirExtremeValues)
{
    const auto result = run_with_defaults({ "--capacity-ms", "88", "--startup-target-ms", "22",
        "--floor-target-ms", "20",
        "--stall-peak-cap-ms", "0", "--stall-decay-ms-per-s", "0", "--stall-threshold-ms", "0",
        "--stall-event-eval-threshold-ms", "0", "--stall-event-eval-interval-ms", "250",
        "--disable-concealment", "--disable-splice", "--disable-rate-control" });
    ASSERT_EQ(result.outcome, aqua::cli::ParseOutcome::Run) << result.stderr_text;

    const auto& cfg = result.config;
    EXPECT_DOUBLE_EQ(cfg.playout_capacity_ms, 88.0);
    EXPECT_DOUBLE_EQ(cfg.playout_startup_target_ms, 22.0);
    EXPECT_DOUBLE_EQ(cfg.playout_floor_target_ms, 20.0);
    EXPECT_DOUBLE_EQ(cfg.playout_stall_peak_cap_ms, 0.0) << "0 = 关闭 stall 项";
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_peak_decay_ms_per_sec, 0.0) << "0 = 峰值永久保持";
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_threshold_ms, 0.0) << "0 = 关检测";
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_threshold_packets, 5.0)
        << "CLI 的 0 只写毫秒字段，旧包周期字段保持默认";
    EXPECT_DOUBLE_EQ(cfg.event_eval_stall_peak_ms, 0.0) << "0 = 关闭事件评估";
    EXPECT_DOUBLE_EQ(cfg.playout_event_eval_min_interval_ms, 250.0) << "显式间隔原样保留";
    EXPECT_TRUE(cfg.playout_adaptive_target) << "CLI 不写旧自适应布尔";
    EXPECT_DOUBLE_EQ(cfg.playout_fixed_target_ms, 0.0) << "本用例没有固定 target";
    EXPECT_FALSE(cfg.playout_concealment);
    EXPECT_FALSE(cfg.playout_splice_enabled);
    EXPECT_FALSE(cfg.playout_rate_control);

    const auto& prov = cfg.playout_option_provenance;
    EXPECT_TRUE(prov.capacity) << "显式传 --capacity-ms 必须置位";
    EXPECT_TRUE(prov.startup_target) << "显式传 --startup-target-ms 必须置位";
    EXPECT_TRUE(prov.floor_target) << "显式传 --floor-target-ms 必须置位";
    EXPECT_TRUE(prov.stall_peak_cap);
    EXPECT_TRUE(prov.stall_decay);
    EXPECT_TRUE(prov.stall_threshold_ms);
    EXPECT_TRUE(prov.event_eval_threshold);
    EXPECT_TRUE(prov.event_eval_interval);
    EXPECT_TRUE(prov.splice);
}

// stall 事件触发评估旋钮的边界：阈值 >=0（0 = 关闭）；事件启用时间隔必须 >0。
// 阈值 0 + 间隔 0 表示"彻底关闭"，必须被接受而不是报错。
TEST(CliClientOptionsContractTest, EventEvalThresholdAndIntervalAreValidated)
{
    const auto threshold_zero = run_with_defaults(
        { "--stall-event-eval-threshold-ms", "0", "--stall-event-eval-interval-ms", "0" });
    ASSERT_EQ(threshold_zero.outcome, aqua::cli::ParseOutcome::Run)
        << threshold_zero.stderr_text;
    EXPECT_DOUBLE_EQ(threshold_zero.config.event_eval_stall_peak_ms, 0.0);
    EXPECT_DOUBLE_EQ(threshold_zero.config.playout_event_eval_min_interval_ms, 0.0);

    const auto tuned = run_with_defaults(
        { "--stall-event-eval-threshold-ms", "35", "--stall-event-eval-interval-ms", "500" });
    ASSERT_EQ(tuned.outcome, aqua::cli::ParseOutcome::Run) << tuned.stderr_text;
    EXPECT_DOUBLE_EQ(tuned.config.event_eval_stall_peak_ms, 35.0);
    EXPECT_DOUBLE_EQ(tuned.config.playout_event_eval_min_interval_ms, 500.0);

    expect_error(run_with_defaults({ "--stall-event-eval-threshold-ms", "-1" }),
        "stall-event-eval-threshold-ms");
    expect_error(
        run_with_defaults({ "--stall-event-eval-interval-ms", "0" }),
        "stall-event-eval-interval-ms");
    expect_error(
        run_with_defaults({ "--stall-event-eval-interval-ms", "-5" }),
        "stall-event-eval-interval-ms");
}

TEST(CliClientOptionsContractTest, StallCapIsMillisecondsAndTheLegacySlotPathIsStillResolved)
{
    // CLI 只写毫秒字段：默认 -1（策略默认 44ms）、0 = 关闭、正值 = 原样毫秒。
    const auto defaults = run_with_defaults();
    ASSERT_EQ(defaults.outcome, aqua::cli::ParseOutcome::Run) << defaults.stderr_text;
    EXPECT_DOUBLE_EQ(defaults.config.playout_stall_peak_cap_ms, -1.0) << "-1 = 策略默认 44ms";
    EXPECT_DOUBLE_EQ(defaults.config.playout_stall_peak_cap_slots, -1.0) << "CLI 不再写槽口径";

    const auto zero = run_with_defaults({ "--stall-peak-cap-ms", "0" });
    ASSERT_EQ(zero.outcome, aqua::cli::ParseOutcome::Run) << zero.stderr_text;
    EXPECT_DOUBLE_EQ(zero.config.playout_stall_peak_cap_ms, 0.0) << "0 = 关闭 stall 项";
    EXPECT_TRUE(zero.config.playout_option_provenance.stall_peak_cap);

    const auto negative = run_with_defaults({ "--stall-peak-cap-ms", "-5" });
    ASSERT_EQ(negative.outcome, aqua::cli::ParseOutcome::Run) << negative.stderr_text;
    EXPECT_DOUBLE_EQ(negative.config.playout_stall_peak_cap_ms, -5.0);

    const auto twelve = run_with_defaults({ "--stall-peak-cap-ms", "12" });
    ASSERT_EQ(twelve.outcome, aqua::cli::ParseOutcome::Run) << twelve.stderr_text;
    EXPECT_DOUBLE_EQ(twelve.config.playout_stall_peak_cap_ms, 12.0);

    // 回归：毫秒口径不得再乘 packet_ms。12ms 在 2ms/5ms ptime 下都必须是 12ms
    // （旧槽口径会得到 24ms / 60ms）。
    auto resolved = twelve.config;
    EXPECT_DOUBLE_EQ(aqua::runtime::resolve_playout_stall_cap_ms(resolved, 2.0), 12.0);
    EXPECT_DOUBLE_EQ(aqua::runtime::resolve_playout_stall_cap_ms(resolved, 5.0), 12.0);

    // 毫秒字段优先于旧槽字段（C ABI/GUI 的槽口径只在新字段 <0 时生效）。
    resolved.playout_stall_peak_cap_slots = 12.0;
    EXPECT_DOUBLE_EQ(aqua::runtime::resolve_playout_stall_cap_ms(resolved, 2.0), 12.0);
    EXPECT_DOUBLE_EQ(aqua::runtime::resolve_playout_stall_cap_ms(resolved, 5.0), 12.0);

    // 新字段 <0 时保留旧槽口径：>0 => slots × packet_ms；0 => 关闭；<0 => 策略默认 44ms。
    auto legacy = run_with_defaults().config;
    legacy.playout_stall_peak_cap_slots = 12.0;
    EXPECT_DOUBLE_EQ(aqua::runtime::resolve_playout_stall_cap_ms(legacy, 2.0), 24.0);
    EXPECT_DOUBLE_EQ(aqua::runtime::resolve_playout_stall_cap_ms(legacy, 5.0), 60.0);
    legacy.playout_stall_peak_cap_slots = 0.0;
    EXPECT_DOUBLE_EQ(aqua::runtime::resolve_playout_stall_cap_ms(legacy, 2.0), 0.0);
    legacy.playout_stall_peak_cap_slots = -5.0;
    EXPECT_DOUBLE_EQ(aqua::runtime::resolve_playout_stall_cap_ms(legacy, 2.0), 44.0);
}

// stall 门硬切到毫秒权威口径：默认 -1 = auto；0 = 关检测；>0 = 精确物理门
// （不套 15ms 下限，10 就是 10ms）；旧包周期选项彻底消失，而不是被静默忽略。
TEST(CliClientOptionsContractTest, StallThresholdIsAnAuthoritativeMillisecondGate)
{
    const auto defaults = run_with_defaults();
    ASSERT_EQ(defaults.outcome, aqua::cli::ParseOutcome::Run) << defaults.stderr_text;
    EXPECT_DOUBLE_EQ(defaults.config.estimator_stall_threshold_ms, -1.0) << "-1 = auto 哨兵";
    EXPECT_DOUBLE_EQ(defaults.config.estimator_stall_threshold_packets, 5.0)
        << "CLI 绝不写旧包周期字段（C ABI/GUI 兼容字段保持默认）";
    EXPECT_FALSE(defaults.config.playout_option_provenance.stall_threshold_ms);

    for (const double ms : { 0.0, 10.0, 15.0, 50.0 }) {
        SCOPED_TRACE(ms);
        const auto result = run_with_defaults(
            { "--stall-threshold-ms", std::format("{:g}", ms) });
        ASSERT_EQ(result.outcome, aqua::cli::ParseOutcome::Run) << result.stderr_text;
        EXPECT_DOUBLE_EQ(result.config.estimator_stall_threshold_ms, ms);
        EXPECT_DOUBLE_EQ(result.config.estimator_stall_threshold_packets, 5.0)
            << "毫秒字段是唯一写入点";
        EXPECT_TRUE(result.config.playout_option_provenance.stall_threshold_ms);
        // Core 的解析结果原样保留：0 = 关检测，其余（含 <15ms 的 10）是精确门。
        EXPECT_DOUBLE_EQ(
            aqua::runtime::resolve_estimator_stall_threshold_ms(result.config, 2.0), ms);
    }

    // 任意负值都是 auto 哨兵（不只是 -1）。
    const auto negative = run_with_defaults({ "--stall-threshold-ms", "-5" });
    ASSERT_EQ(negative.outcome, aqua::cli::ParseOutcome::Run) << negative.stderr_text;
    EXPECT_DOUBLE_EQ(
        aqua::runtime::resolve_estimator_stall_threshold_ms(negative.config, 2.0), 15.0)
        << "-5 = auto，2ms ptime 下 auto = 15ms";

    // NaN/±Inf 没有哨兵语义：解析期显式报错，绝不落成 auto/默认值。
    // cxxopts 的数值词法转换会在进入 parse_client_cli 之前就拒绝它们（错误文本是
    // "Argument 'nan' failed to parse"），所以这里只钉"必须 Error + 有错误输出"。
    for (const char* value : { "nan", "inf", "-inf" }) {
        const auto out = run_with_defaults({ "--stall-threshold-ms", value });
        EXPECT_EQ(out.outcome, aqua::cli::ParseOutcome::Error) << value;
        EXPECT_FALSE(out.stderr_text.empty()) << value;
    }

    // 旧包周期拼写硬切：未知选项失败，而不是被忽略或映射到新字段。
    expect_error(run_with_defaults({ "--playback-stall-threshold", "5" }),
        "playback-stall-threshold");
}

TEST(CliClientOptionsContractTest, RetiredOptionNamesAreRejectedAsUnknownOptions)
{
    // 旧 --jb-* 词族、早前硬切的槽口径/包周期/布尔拼写，以及本次 P5 客户端
    // 命名整理硬切掉的旧名，都必须彻底消失，而不是被静默忽略——否则用户会
    // 以为它在生效。未知选项在解析期就抛，布尔 flag 不必补值。
    const std::vector<std::string> retired {
        "--jb-capacity-ms",
        "--jb-min-target-ms",
        "--jb-stall-peak-cap",
        "--jb-stall-decay",
        "--jb-stall-threshold",
        "--jb-fixed-target",
        "--jb-no-conceal",
        "--jb-no-splice",
        "--jb-rate-control",
        "--jb-no-rate-control",
        "--jb-trace",
        "--jb-test-force-target-slots",
        "--jb-underrun-penalty",
        "--playback-stall-peak-cap",
        "--playback-stall-threshold",
        "--playback-fixed-target",
        // P5：连接 / 播放 / 输出 / 测试钩子的旧拼写（没有别名）。
        "--rpc-ip",
        "--rpc-port",
        "--udp-force-port",
        "--playback-capacity-ms",
        "--playback-startup-target-ms",
        "--playback-floor-target-ms",
        "--playback-stall-peak-cap-ms",
        "--playback-stall-decay",
        "--playback-stall-threshold-ms",
        "--playback-event-eval-threshold-ms",
        "--playback-event-eval-interval-ms",
        "--playback-fixed-target-ms",
        "--playback-no-rate-control",
        "--playback-rate-control",
        "--playback-no-conceal",
        "--disable-conceal",
        "--playback-no-splice",
        "--playback-trace",
        "--playback-buffer-frames",
        "--playback-endpoint-padding-periods",
        "--playback-device-id",
        "--drop-audio-percent",
        "--playback-test-force-target-slots",
    };
    for (const auto& flag : retired) {
        SCOPED_TRACE(flag);
        expect_error(run_with_defaults({ flag }), flag.c_str() + 2);
    }
}

TEST(CliClientOptionsContractTest, DropAudioPercentIsBounded)
{
    ASSERT_EQ(run_with_defaults({ "--test-drop-audio-percent", "0" }).outcome,
        aqua::cli::ParseOutcome::Run);
    ASSERT_EQ(run_with_defaults({ "--test-drop-audio-percent", "100" }).outcome,
        aqua::cli::ParseOutcome::Run);
    expect_error(run_with_defaults({ "--test-drop-audio-percent", "101" }), "test-drop-audio-percent");
    expect_error(run_with_defaults({ "--test-drop-audio-percent", "-1" }), "test-drop-audio-percent");
}

TEST(CliClientOptionsContractTest, CapacityAndMinTargetRejectValuesThatCannotBeExpressed)
{
    expect_error(run_with_defaults({ "--capacity-ms", "0" }), "capacity-ms");
    expect_error(run_with_defaults({ "--capacity-ms", "-110" }), "capacity-ms");
    expect_error(run_with_defaults({ "--startup-target-ms", "-1" }), "startup-target-ms");
}

// 高级手工下限：默认 0（off）；正值原样进入 config 并标记来源；负值/非有限值
// 解析期拒绝；>= T_max（capacity − 20ms headroom）也解析期拒绝，绝不静默钳制。
TEST(CliClientOptionsContractTest, FloorTargetIsOptInAndMustStayBelowTMax)
{
    const auto defaults = run_with_defaults();
    ASSERT_EQ(defaults.outcome, aqua::cli::ParseOutcome::Run) << defaults.stderr_text;
    EXPECT_DOUBLE_EQ(defaults.config.playout_floor_target_ms, 0.0);
    EXPECT_FALSE(defaults.config.playout_option_provenance.floor_target);

    const auto positive = run_with_defaults({ "--floor-target-ms", "20" });
    ASSERT_EQ(positive.outcome, aqua::cli::ParseOutcome::Run) << positive.stderr_text;
    EXPECT_DOUBLE_EQ(positive.config.playout_floor_target_ms, 20.0);
    EXPECT_TRUE(positive.config.playout_option_provenance.floor_target);

    // 默认 110ms capacity => T_max = 90ms。89.9 合法、90 及以上拒绝。
    const auto below = run_with_defaults({ "--floor-target-ms", "89.9" });
    ASSERT_EQ(below.outcome, aqua::cli::ParseOutcome::Run) << below.stderr_text;
    EXPECT_DOUBLE_EQ(below.config.playout_floor_target_ms, 89.9);
    expect_error(run_with_defaults({ "--floor-target-ms", "90" }), "T_max");
    expect_error(run_with_defaults({ "--floor-target-ms", "120" }), "T_max");

    // 显式 capacity 同样影响 T_max：160ms capacity => 140ms 起拒绝。
    expect_error(run_with_defaults({ "--capacity-ms", "160",
                                      "--floor-target-ms", "140" }),
        "T_max");
    const auto big = run_with_defaults(
        { "--capacity-ms", "160", "--floor-target-ms", "139.9" });
    ASSERT_EQ(big.outcome, aqua::cli::ParseOutcome::Run) << big.stderr_text;
    EXPECT_DOUBLE_EQ(big.config.playout_floor_target_ms, 139.9);

    expect_error(run_with_defaults({ "--floor-target-ms", "-1" }),
        "floor-target-ms");
    // 非有限值必须显式报错：CLI 的 finite 检查与 Core 的
    // validate_playout_floor_target 都会拒绝，绝不静默接受。
    for (const auto* non_finite : { "inf", "nan" }) {
        const auto out = run_with_defaults({ "--floor-target-ms", non_finite });
        EXPECT_EQ(out.outcome, aqua::cli::ParseOutcome::Error) << out.stderr_text;
        EXPECT_FALSE(out.stderr_text.empty()) << "非有限值必须报错而不是静默接受";
    }
}

// --fixed-target-ms：毫秒是权威口径（旧的布尔 --playback-fixed-target 已硬切）。
// 0 = 自适应（默认）；2.5/5/10/20/40/80 原样保留为 ms（不换算成槽、不乘/除 ptime）；
// 负值/非有限值/>= T_max 解析期拒绝；与 --floor-target-ms 互斥；
// CLI 不写旧布尔 playout_adaptive_target（C ABI/GUI 的 4 槽兼容路径）。
TEST(CliClientOptionsContractTest, FixedTargetMsIsTheAuthoritativeMillisecondOption)
{
    const auto defaults = run_with_defaults();
    ASSERT_EQ(defaults.outcome, aqua::cli::ParseOutcome::Run) << defaults.stderr_text;
    EXPECT_DOUBLE_EQ(defaults.config.playout_fixed_target_ms, 0.0);
    EXPECT_FALSE(defaults.config.playout_option_provenance.fixed_target);
    EXPECT_TRUE(aqua::runtime::playout_target_is_adaptive(defaults.config));

    const double cases[] { 2.5, 5.0, 10.0, 20.0, 40.0, 80.0 };
    for (const double ms : cases) {
        SCOPED_TRACE(ms);
        const auto result = run_with_defaults(
            { "--fixed-target-ms", std::format("{:g}", ms) });
        ASSERT_EQ(result.outcome, aqua::cli::ParseOutcome::Run) << result.stderr_text;
        EXPECT_DOUBLE_EQ(result.config.playout_fixed_target_ms, ms)
            << "毫秒必须原样进入 config";
        EXPECT_TRUE(result.config.playout_option_provenance.fixed_target);
        EXPECT_TRUE(result.config.playout_adaptive_target) << "CLI 不写旧布尔";
        const auto mode = aqua::runtime::resolve_playout_target_mode(result.config);
        EXPECT_TRUE(mode.fixed);
        EXPECT_FALSE(mode.legacy_four_slots);
        EXPECT_DOUBLE_EQ(mode.fixed_ms, ms);
        EXPECT_FALSE(aqua::runtime::playout_target_is_adaptive(result.config));
    }

    // 显式 0 与默认等价（来源标记为 cli，但不改变行为）。
    const auto explicit_zero = run_with_defaults({ "--fixed-target-ms", "0" });
    ASSERT_EQ(explicit_zero.outcome, aqua::cli::ParseOutcome::Run) << explicit_zero.stderr_text;
    EXPECT_TRUE(explicit_zero.config.playout_option_provenance.fixed_target);
    EXPECT_DOUBLE_EQ(explicit_zero.config.playout_fixed_target_ms, 0.0);
    EXPECT_TRUE(aqua::runtime::playout_target_is_adaptive(explicit_zero.config));

    // 默认 capacity 110ms => T_max = 90ms：89.9 合法，90 起拒绝（不静默钳制）。
    const auto below = run_with_defaults({ "--fixed-target-ms", "89.9" });
    ASSERT_EQ(below.outcome, aqua::cli::ParseOutcome::Run) << below.stderr_text;
    EXPECT_DOUBLE_EQ(below.config.playout_fixed_target_ms, 89.9);
    expect_error(run_with_defaults({ "--fixed-target-ms", "90" }), "T_max");
    expect_error(run_with_defaults({ "--fixed-target-ms", "120" }), "T_max");
    expect_error(run_with_defaults({ "--fixed-target-ms", "-1" }),
        "fixed-target-ms");

    // 固定 target 与 floor 互斥：floor 只在自适应评估里生效，固定模式会静默忽略它。
    expect_error(run_with_defaults(
                     { "--fixed-target-ms", "20", "--floor-target-ms", "20" }),
        "playout_floor_target_ms");

    // 旧布尔拼写硬切：未知选项失败（不映射成 4 槽、也不映射到毫秒）。
    expect_error(run_with_defaults({ "--playback-fixed-target" }), "playback-fixed-target");
}

TEST(CliClientOptionsContractTest, BooleanValuesMustUseEquals)
{
    expect_error(run_with_defaults({ "--disable-rate-control", "false" }),
        "unexpected argument 'false'");
    expect_error(run_with_defaults({ "--disable-concealment", "false" }),
        "unexpected argument 'false'");
    expect_error(run_with_defaults({ "--list-devices", "false" }),
        "unexpected argument 'false'");
}

// 速率控制只有一个否定开关：默认开，--disable-rate-control 关；旧的
// 正向 / 否定拼写都已硬切，没有“两者同时出现谁赢”的真值表了。
TEST(CliClientOptionsContractTest, RateControlIsEnabledByDefaultAndTheDisableFlagTurnsItOff)
{
    const auto defaulted = run_with_defaults();
    ASSERT_EQ(defaulted.outcome, aqua::cli::ParseOutcome::Run) << defaulted.stderr_text;
    EXPECT_TRUE(defaulted.config.playout_rate_control) << "不传：速率控制默认开";

    const auto disabled = run_with_defaults({ "--disable-rate-control" });
    ASSERT_EQ(disabled.outcome, aqua::cli::ParseOutcome::Run) << disabled.stderr_text;
    EXPECT_FALSE(disabled.config.playout_rate_control)
        << "--disable-rate-control 必须落到与旧 --playback-no-rate-control 相同的配置";

    // 布尔选项显式 =false 仍表示“不关闭”；这不是正向形式，也不改变默认。
    const auto explicit_false = run_with_defaults({ "--disable-rate-control=false" });
    ASSERT_EQ(explicit_false.outcome, aqua::cli::ParseOutcome::Run) << explicit_false.stderr_text;
    EXPECT_TRUE(explicit_false.config.playout_rate_control);

    // 旧正向 / 否定拼写都按未知选项失败：新名字没有正向形式。
    expect_error(run_with_defaults({ "--playback-rate-control=true" }), "playback-rate-control");
    expect_error(run_with_defaults({ "--playback-no-rate-control" }), "playback-no-rate-control");
}

// 两个前端的 usage 都取 argv[0] 的 basename：CLI 与 GUI 复用同一个 parser 时，
// 帮助行显示各自真实的入口名；--version 的短产品名与 usage 行互不影响。
// P5 还钉住 client 帮助只广告新名字，并按 cxxopts 的 HelpGroup 分节。
TEST(CliUsageContractTest, HelpUsesExecutableBasenameAndAdvertisesOnlyTheNewNamingContract)
{
    const auto client_help = run_client_cli({ "--help" }, "C:/tools/aqua_client_cli.exe");
    ASSERT_EQ(client_help.outcome, aqua::cli::ParseOutcome::Help) << client_help.stderr_text;
    EXPECT_NE(client_help.stdout_text.find("Usage:\n  aqua_client_cli.exe [OPTION...]"),
        std::string::npos)
        << "client usage 未采用 argv[0]: " << client_help.stdout_text;

    // 新名字必须全部出现在帮助里（帮助是用户的唯一发现入口）。
    const std::vector<std::string> advertised {
        "--server-ip",
        "--server-port",
        "--udp-port-override",
        "--capacity-ms",
        "--startup-target-ms",
        "--floor-target-ms",
        "--stall-peak-cap-ms",
        "--stall-decay-ms-per-s",
        "--stall-threshold-ms",
        "--stall-event-eval-threshold-ms",
        "--stall-event-eval-interval-ms",
        "--fixed-target-ms",
        "--disable-rate-control",
        "--disable-concealment",
        "--disable-splice",
        "--packet-trace",
        "--device-buffer-frames",
        "--endpoint-padding-periods",
        "--output-device",
        "--test-drop-audio-percent",
        "--test-force-target-slots",
    };
    for (const auto& option : advertised) {
        EXPECT_NE(client_help.stdout_text.find(option), std::string::npos)
            << option << " missing from client help";
    }

    // 旧名字必须从帮助里消失（不是“还列着但解析拒绝”）。
    const std::vector<std::string> removed {
        "--rpc-ip",
        "--rpc-port",
        "--udp-force-port",
        "--playback-capacity-ms",
        "--playback-startup-target-ms",
        "--playback-floor-target-ms",
        "--playback-stall-peak-cap-ms",
        "--playback-stall-decay",
        "--playback-stall-threshold-ms",
        "--playback-event-eval-threshold-ms",
        "--playback-event-eval-interval-ms",
        "--playback-fixed-target-ms",
        "--playback-no-rate-control",
        "--playback-rate-control",
        "--playback-no-conceal",
        "--playback-no-splice",
        "--playback-trace",
        "--playback-buffer-frames",
        "--playback-endpoint-padding-periods",
        "--playback-device-id",
        "--drop-audio-percent",
        "--playback-test-force-target-slots",
    };
    for (const auto& option : removed) {
        EXPECT_EQ(client_help.stdout_text.find(option), std::string::npos)
            << "old " << option << " still advertised in client help";
    }

    // cxxopts 原生 HelpGroup：分组标题必须是稳定、可读的，不引入自定义帮助打印器。
    for (const char* heading : { "General options:", "Connection options:",
             "Stream request options:", "Playout options:", "Feature options:",
             "Output options:", "Test only options:" }) {
        EXPECT_NE(client_help.stdout_text.find(heading), std::string::npos)
            << "help group heading missing: " << heading;
    }

    std::string server_stdout;
    const auto server_help = run_server_help("C:\\Aqua\\aqua_server_gui.exe", server_stdout);
    ASSERT_EQ(server_help, aqua::cli::ParseOutcome::Help);
    EXPECT_NE(server_stdout.find("Usage:\n  aqua_server_gui.exe [OPTION...]"), std::string::npos)
        << "server/GUI usage 未采用 argv[0]: " << server_stdout;
}
