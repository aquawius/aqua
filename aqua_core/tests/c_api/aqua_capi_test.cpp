// C API host 冒烟测试：不依赖真 server / 真音频设备。
// 覆盖：版本/枚举名、配置校验与装配、JNI 数值负载、生命周期状态机、
// 模块化快照的 field_count 契约与空句柄防护。

#include "aqua/c_api/aqua_capi.h"
#include "aqua/version.h"

// 私有测试缝：与 aqua_capi.cpp 共用同一份配置装配实现（不是测试副本）。
#include "aqua_capi_config.h"
// JNI DoubleArray 负载的装配实现：Android 的 nativeCreate 与 host 测试共用。
#include "aqua_capi_jni_config.h"
#include "aqua_capi_jni_number.h"
// JNI 字符串边界转换：与 Android nativeCreate 共用同一份实现。
#include "aqua/util/utf8_utf16.h"

#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/devices/audio_route.h"
#include "aqua/runtime/client_runtime_config.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>

namespace {

using aqua::capi::detail::ConfigPayloadCheck;
using aqua::capi::detail::ConfigPayloadIndex;
using aqua::capi::detail::kConfigPayloadSize;
using aqua::capi::detail::parse_config_payload;
using aqua::capi::detail::ParsedConfig;
using aqua::capi::detail::read_index;

constexpr std::size_t index(ConfigPayloadIndex value) noexcept
{
    return static_cast<std::size_t>(value);
}

static_assert(aqua::capi::detail::scaled_i64(1.5, 1000.0).value() == 1500);
static_assert(!aqua::capi::detail::scaled_i64(
    std::numeric_limits<double>::quiet_NaN(), 1000.0));

TEST(AquaCapiJniNumberTest, ScaledI64RejectsNonFiniteAndOutOfRangeValues)
{
    using aqua::capi::detail::scaled_i64;
    const auto normal = scaled_i64(1.5, 1000.0);
    ASSERT_TRUE(normal.has_value());
    EXPECT_EQ(*normal, 1500);
    EXPECT_FALSE(scaled_i64(std::numeric_limits<double>::quiet_NaN(), 1000.0));
    EXPECT_FALSE(scaled_i64(std::numeric_limits<double>::infinity(), 1000.0));
    EXPECT_FALSE(scaled_i64(1e100, 1.0));
    EXPECT_FALSE(scaled_i64(0x1p63, 1.0));

    const auto minimum = scaled_i64(-0x1p63, 1.0);
    ASSERT_TRUE(minimum.has_value());
    EXPECT_EQ(*minimum, std::numeric_limits<std::int64_t>::min());
}

aqua_client_config_t make_config(const char* server_ip, uint16_t server_port)
{
    aqua_client_config_t config { };
    config.struct_size = static_cast<uint32_t>(sizeof(aqua_client_config_t));
    config.server_ip = server_ip;
    config.server_port = server_port;
    config.client_name = "capi-smoke";
    config.log_level = -1;
    config.request_codec = AQUA_CODEC_AUTO;
    config.capacity_ms = 110.0;
    config.startup_target_ms = 11.0;
    config.fixed_target_ms = 0.0;
    config.floor_target_ms = 0.0;
    config.stall_peak_cap_ms = -1.0;
    config.stall_peak_decay_ms_per_sec = -1.0;
    config.stall_threshold_ms = -1.0;
    config.stall_event_eval_threshold_ms = 30.0;
    config.stall_event_eval_interval_ms = 1000.0;
    config.prefer_current = 0;
    config.low_latency = 0;
    config.concealment = 1;
    config.splice = 1;
    config.rate_control = 1;
    return config;
}

aqua_client_config_t make_populated_config()
{
    auto config = make_config("127.0.0.1", 59999);
    config.udp_port_override = 50000;
    config.client_name = "smoke-client";
    config.log_level = AQUA_LOG_DEBUG;
    config.request_codec = AQUA_CODEC_OPUS;
    config.request_packet_ms = 10.0;
    config.request_opus_kbps = 96;
    config.capacity_ms = 219.0;
    config.startup_target_ms = 44.0;
    config.fixed_target_ms = 40.0;
    config.floor_target_ms = 0.0;
    config.stall_peak_cap_ms = 58.0;
    config.stall_peak_decay_ms_per_sec = 5.0;
    config.stall_threshold_ms = 25.0;
    config.stall_event_eval_threshold_ms = 40.0;
    config.stall_event_eval_interval_ms = 750.0;
    config.device_buffer_frames = 480;
    config.device_id = "android:7";
    config.prefer_current = 1;
    config.low_latency = 1;
    config.concealment = 0;
    config.splice = 0;
    config.rate_control = 0;
    return config;
}

std::array<double, kConfigPayloadSize> make_payload()
{
    std::array<double, kConfigPayloadSize> values { };
    values[index(ConfigPayloadIndex::ServerPort)] = 50051;
    values[index(ConfigPayloadIndex::UdpPortOverride)] = 0;
    values[index(ConfigPayloadIndex::LogLevel)] = -1;
    values[index(ConfigPayloadIndex::RequestCodec)] = -1;
    values[index(ConfigPayloadIndex::RequestPacketMs)] = 0;
    values[index(ConfigPayloadIndex::RequestOpusKbps)] = 0;
    values[index(ConfigPayloadIndex::CapacityMs)] = 110;
    values[index(ConfigPayloadIndex::StartupTargetMs)] = 11;
    values[index(ConfigPayloadIndex::FixedTargetMs)] = 0;
    values[index(ConfigPayloadIndex::FloorTargetMs)] = 0;
    values[index(ConfigPayloadIndex::StallPeakCapMs)] = -1;
    values[index(ConfigPayloadIndex::StallPeakDecayMsPerSec)] = -1;
    values[index(ConfigPayloadIndex::StallThresholdMs)] = -1;
    values[index(ConfigPayloadIndex::StallEventEvalThresholdMs)] = 30;
    values[index(ConfigPayloadIndex::StallEventEvalIntervalMs)] = 1000;
    values[index(ConfigPayloadIndex::DeviceBufferFrames)] = 0;
    values[index(ConfigPayloadIndex::DeviceId)] = -1;
    values[index(ConfigPayloadIndex::LowLatency)] = 1;
    values[index(ConfigPayloadIndex::PreferCurrent)] = 0;
    values[index(ConfigPayloadIndex::Concealment)] = 1;
    values[index(ConfigPayloadIndex::Splice)] = 1;
    values[index(ConfigPayloadIndex::RateControl)] = 1;
    return values;
}

} // namespace

TEST(AquaCapiTest, VersionGitHashAndEnumNames)
{
    EXPECT_NE(aqua_version(), nullptr);
    EXPECT_STRNE(aqua_version(), "");
    EXPECT_STREQ(aqua_version(), AQUA_CORE_VERSION);
    EXPECT_NE(aqua_git_hash(), nullptr);
    EXPECT_STRNE(aqua_git_hash(), "");
    EXPECT_STREQ(aqua_git_hash(), AQUA_CORE_GIT_HASH);
    EXPECT_EQ(AQUA_CAPI_ABI_VERSION, 1u);
    EXPECT_EQ(aqua_client_abi_version(), 1u);

    EXPECT_STREQ(aqua_runtime_state_name(AQUA_STATE_CREATED), "created");
    EXPECT_STREQ(aqua_runtime_state_name(AQUA_STATE_RUNNING), "running");
    EXPECT_STREQ(aqua_runtime_state_name(-1), "unknown");

    EXPECT_STREQ(aqua_audio_error_name(AQUA_AUDIO_NONE), "none");
    EXPECT_STREQ(aqua_audio_error_name(AQUA_AUDIO_FORMAT_UNSUPPORTED), "format_unsupported");
    EXPECT_STREQ(aqua_audio_error_name(999), "unknown");
}

TEST(AquaCapiTest, CreateRejectsInvalidArguments)
{
    EXPECT_EQ(aqua_client_create(nullptr), nullptr);

    auto config = make_config("127.0.0.1", 50052);
    config.server_ip = nullptr;
    EXPECT_EQ(aqua_client_create(&config), nullptr);

    config = make_config("", 50052);
    EXPECT_EQ(aqua_client_create(&config), nullptr);

    config = make_config("127.0.0.1", 50052);
    config.struct_size = static_cast<uint32_t>(sizeof(aqua_client_config_t) - 1);
    EXPECT_EQ(aqua_client_create(&config), nullptr);

    config = make_config("127.0.0.1", 50052);
    config.request_codec = AQUA_CODEC_OPUS + 1;
    EXPECT_EQ(aqua_client_create(&config), nullptr);
}

TEST(AquaCapiTest, ConfigMappingCarriesEveryField)
{
    const auto config = make_populated_config();
    const auto core = aqua::capi::detail::build_runtime_config(config);

    EXPECT_EQ(core.server_ip, "127.0.0.1");
    EXPECT_EQ(core.server_port, 59999);
    EXPECT_EQ(core.udp_force_port, 50000);
    EXPECT_EQ(core.client_name, "smoke-client");
    ASSERT_TRUE(core.request_codec.has_value());
    EXPECT_EQ(*core.request_codec, aqua::audio::MediaCodecKind::Opus);
    EXPECT_DOUBLE_EQ(core.request_packet_ms, 10.0);
    EXPECT_EQ(core.request_opus_bitrate_kbps, 96U);

    EXPECT_DOUBLE_EQ(core.playout_capacity_ms, 219.0);
    EXPECT_DOUBLE_EQ(core.playout_startup_target_ms, 44.0);
    EXPECT_DOUBLE_EQ(core.playout_fixed_target_ms, 40.0);
    EXPECT_TRUE(aqua::runtime::resolve_playout_target_mode(core).fixed);
    EXPECT_DOUBLE_EQ(core.playout_floor_target_ms, 0.0);
    EXPECT_DOUBLE_EQ(core.playout_stall_peak_cap_ms, 58.0);
    EXPECT_DOUBLE_EQ(core.estimator_stall_peak_decay_ms_per_sec, 5.0);
    EXPECT_DOUBLE_EQ(core.estimator_stall_threshold_ms, 25.0);
    EXPECT_DOUBLE_EQ(core.event_eval_stall_peak_ms, 40.0);
    EXPECT_DOUBLE_EQ(core.playout_event_eval_min_interval_ms, 750.0);

    EXPECT_EQ(core.playback.frames_per_buffer, 480U);
    EXPECT_TRUE(core.playback.low_latency);
    EXPECT_EQ(core.playback.route.device.value().value(), "android:7");
    EXPECT_EQ(core.playback.route.authority, aqua::audio::AudioRouteAuthority::Application);
    EXPECT_TRUE(core.playback_prefer_current);

    EXPECT_FALSE(core.playout_concealment);
    EXPECT_FALSE(core.playout_splice_enabled);
    EXPECT_FALSE(core.playout_rate_control);
}

TEST(AquaCapiTest, JniPayloadMapsEveryField)
{
    auto values = make_payload();
    values[index(ConfigPayloadIndex::ServerPort)] = 60001;
    values[index(ConfigPayloadIndex::UdpPortOverride)] = 50000;
    values[index(ConfigPayloadIndex::LogLevel)] = AQUA_LOG_WARN;
    values[index(ConfigPayloadIndex::RequestCodec)] = AQUA_CODEC_OPUS;
    values[index(ConfigPayloadIndex::RequestPacketMs)] = 10.0;
    values[index(ConfigPayloadIndex::RequestOpusKbps)] = 128;
    values[index(ConfigPayloadIndex::CapacityMs)] = 219.0;
    values[index(ConfigPayloadIndex::StartupTargetMs)] = 44.0;
    values[index(ConfigPayloadIndex::FixedTargetMs)] = 0.0;
    values[index(ConfigPayloadIndex::FloorTargetMs)] = 20.0;
    values[index(ConfigPayloadIndex::StallPeakCapMs)] = 0.0;
    values[index(ConfigPayloadIndex::StallPeakDecayMsPerSec)] = 0.0;
    values[index(ConfigPayloadIndex::StallThresholdMs)] = 0.0;
    values[index(ConfigPayloadIndex::StallEventEvalThresholdMs)] = 0.0;
    values[index(ConfigPayloadIndex::StallEventEvalIntervalMs)] = 500.0;
    values[index(ConfigPayloadIndex::DeviceBufferFrames)] = 192;
    values[index(ConfigPayloadIndex::DeviceId)] = 7;
    values[index(ConfigPayloadIndex::LowLatency)] = 0;
    values[index(ConfigPayloadIndex::PreferCurrent)] = 1;
    values[index(ConfigPayloadIndex::Concealment)] = 0;
    values[index(ConfigPayloadIndex::Splice)] = 0;
    values[index(ConfigPayloadIndex::RateControl)] = 0;

    ParsedConfig parsed;
    ASSERT_EQ(parse_config_payload(values.data(), values.size(), "10.0.0.2", "phone", parsed),
        ConfigPayloadCheck::Ok);
    const auto& config = parsed.config;
    EXPECT_EQ(config.struct_size, sizeof(aqua_client_config_t));
    EXPECT_STREQ(config.server_ip, "10.0.0.2");
    EXPECT_STREQ(config.client_name, "phone");
    EXPECT_EQ(config.server_port, 60001);
    EXPECT_EQ(config.udp_port_override, 50000);
    EXPECT_EQ(config.log_level, AQUA_LOG_WARN);
    EXPECT_EQ(config.request_codec, AQUA_CODEC_OPUS);
    EXPECT_DOUBLE_EQ(config.request_packet_ms, 10.0);
    EXPECT_EQ(config.request_opus_kbps, 128U);
    EXPECT_DOUBLE_EQ(config.capacity_ms, 219.0);
    EXPECT_DOUBLE_EQ(config.startup_target_ms, 44.0);
    EXPECT_DOUBLE_EQ(config.floor_target_ms, 20.0);
    EXPECT_DOUBLE_EQ(config.stall_peak_cap_ms, 0.0);
    EXPECT_DOUBLE_EQ(config.stall_peak_decay_ms_per_sec, 0.0);
    EXPECT_DOUBLE_EQ(config.stall_threshold_ms, 0.0);
    EXPECT_DOUBLE_EQ(config.stall_event_eval_threshold_ms, 0.0);
    EXPECT_DOUBLE_EQ(config.stall_event_eval_interval_ms, 500.0);
    EXPECT_EQ(config.device_buffer_frames, 192U);
    EXPECT_EQ(config.low_latency, 0);
    EXPECT_EQ(config.prefer_current, 1);
    EXPECT_EQ(config.concealment, 0);
    EXPECT_EQ(config.splice, 0);
    EXPECT_EQ(config.rate_control, 0);

    // 设备 id 编码："android:N"，且指针指向 parsed 自己的存储。
    ASSERT_NE(config.device_id, nullptr);
    EXPECT_STREQ(config.device_id, "android:7");
    EXPECT_STREQ(parsed.device_storage, "android:7");
}

TEST(AquaCapiTest, JniPayloadRejectsMalformed)
{
    ParsedConfig parsed;
    auto values = make_payload();

    EXPECT_EQ(parse_config_payload(nullptr, kConfigPayloadSize, "127.0.0.1", "x", parsed),
        ConfigPayloadCheck::WrongLength);
    EXPECT_EQ(parse_config_payload(values.data(), kConfigPayloadSize - 1, "127.0.0.1", "x",
                  parsed),
        ConfigPayloadCheck::WrongLength);

    values = make_payload();
    values[index(ConfigPayloadIndex::ServerPort)] = 50051.5;
    EXPECT_EQ(parse_config_payload(values.data(), values.size(), "127.0.0.1", "x", parsed),
        ConfigPayloadCheck::NotInteger);

    values = make_payload();
    values[index(ConfigPayloadIndex::ServerPort)] = 70000;
    EXPECT_EQ(parse_config_payload(values.data(), values.size(), "127.0.0.1", "x", parsed),
        ConfigPayloadCheck::OutOfRange);

    values = make_payload();
    values[index(ConfigPayloadIndex::RequestCodec)] = 2;
    EXPECT_EQ(parse_config_payload(values.data(), values.size(), "127.0.0.1", "x", parsed),
        ConfigPayloadCheck::OutOfRange);

    values = make_payload();
    values[index(ConfigPayloadIndex::Concealment)] = 2;
    EXPECT_EQ(parse_config_payload(values.data(), values.size(), "127.0.0.1", "x", parsed),
        ConfigPayloadCheck::OutOfRange);

    values = make_payload();
    values[index(ConfigPayloadIndex::CapacityMs)] = std::nan("");
    // 浮点字段不做 finite 检查：交给 Core 的 validate_client_playout_config。
    ASSERT_EQ(parse_config_payload(values.data(), values.size(), "127.0.0.1", "x", parsed),
        ConfigPayloadCheck::Ok);
    EXPECT_TRUE(std::isnan(parsed.config.capacity_ms));
}

TEST(AquaCapiTest, JniReadIndexRejectsValuesBeforeSizeTCast)
{
    constexpr auto max = static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max());
    std::array<double, kConfigPayloadSize> values { };
    constexpr auto field = ConfigPayloadIndex::DeviceBufferFrames;
    std::size_t out = 7;

    const std::array<double, 4> out_of_range {
        1e100,
        std::numeric_limits<double>::max(),
        std::ldexp(1.0, 64), // 2^64：在常见 64 位 size_t 上也不可转换。
        static_cast<double>(max) + 1.0,
    };
    for (const double value : out_of_range) {
        values[index(field)] = value;
        EXPECT_EQ(read_index(values.data(), field, max, out),
            ConfigPayloadCheck::OutOfRange);
        EXPECT_EQ(out, 7U); // 失败不得写入输出。
    }

    const std::array<double, 4> not_integer {
        -1.0,
        1.5,
        std::numeric_limits<double>::infinity(),
        std::nan(""),
    };
    for (const double value : not_integer) {
        values[index(field)] = value;
        EXPECT_EQ(read_index(values.data(), field, max, out),
            ConfigPayloadCheck::NotInteger);
        EXPECT_EQ(out, 7U);
    }

    values[index(field)] = static_cast<double>(max);
    ASSERT_EQ(read_index(values.data(), field, max, out), ConfigPayloadCheck::Ok);
    EXPECT_EQ(out, max);
}

TEST(AquaCapiTest, JniPayloadRejectsHugeIntegerFieldsAsOutOfRange)
{
    const struct {
        ConfigPayloadIndex field;
        double value;
    } cases[] = {
        { ConfigPayloadIndex::ServerPort, std::ldexp(1.0, 64) },
        { ConfigPayloadIndex::UdpPortOverride, std::numeric_limits<double>::max() },
        { ConfigPayloadIndex::RequestOpusKbps, 1e100 },
        { ConfigPayloadIndex::DeviceBufferFrames, std::ldexp(1.0, 64) },
    };
    for (const auto& test_case : cases) {
        SCOPED_TRACE(index(test_case.field));
        auto values = make_payload();
        values[index(test_case.field)] = test_case.value;
        ParsedConfig parsed;
        EXPECT_EQ(parse_config_payload(values.data(), values.size(), "127.0.0.1", "x", parsed),
            ConfigPayloadCheck::OutOfRange);
    }
}

TEST(AquaCapiTest, JniPayloadWithoutInitialDeviceFollowsSystem)
{
    auto values = make_payload();
    ParsedConfig parsed;
    ASSERT_EQ(parse_config_payload(values.data(), values.size(), "127.0.0.1", "x", parsed),
        ConfigPayloadCheck::Ok);
    EXPECT_EQ(parsed.config.device_id, nullptr);
    EXPECT_STREQ(parsed.device_storage, "");
}

TEST(AquaCapiTest, JniUtf16ConversionUsesStandardUtf8)
{
    const std::u16string input = { u'A', u'\u4E2D',
        static_cast<char16_t>(0xD83D), static_cast<char16_t>(0xDE00) };
    std::string output;
    ASSERT_TRUE(aqua::util::utf16_to_utf8(
        input.data(), input.size(), output));
    EXPECT_EQ(output, std::string("A\xE4\xB8\xAD\xF0\x9F\x98\x80", 8));
}

TEST(AquaCapiTest, JniUtf16ConversionRejectsEmbeddedNul)
{
    const std::u16string input = { u'a', u'b', u'\0', u'c', u'd' };
    std::string output = "old";
    EXPECT_FALSE(aqua::util::utf16_to_utf8(
        input.data(), input.size(), output));
    EXPECT_TRUE(output.empty());
}

TEST(AquaCapiTest, JniUtf16ConversionReplacesUnpairedSurrogates)
{
    const std::u16string input = { u'A', static_cast<char16_t>(0xD800), u'B',
        static_cast<char16_t>(0xDC00), u'C' };
    std::string output;
    ASSERT_TRUE(aqua::util::utf16_to_utf8(
        input.data(), input.size(), output));
    EXPECT_EQ(output, std::string("A\xEF\xBF\xBD"
                                  "B\xEF\xBF\xBD"
                                  "C",
                          9));
}

TEST(AquaCapiTest, JniUtf8ConversionRoundTripsSupplementaryCharacters)
{
    const std::string utf8 = "A\xE4\xB8\xAD\xF0\x9F\x98\x80";
    const auto utf16 = aqua::util::utf8_to_utf16(utf8);
    EXPECT_EQ(utf16, (std::u16string { u'A', u'\u4E2D', static_cast<char16_t>(0xD83D), static_cast<char16_t>(0xDE00) }));
}

TEST(AquaCapiTest, JniUtf16ConversionMatchesStandardUtf8Boundaries)
{
    const struct {
        std::u16string utf16;
        std::string utf8;
    } cases[] = {
        { std::u16string { u'\u007F' }, std::string("\x7F", 1) },
        { std::u16string { u'\u0080' }, std::string("\xC2\x80", 2) },
        { std::u16string { u'\u07FF' }, std::string("\xDF\xBF", 2) },
        { std::u16string { u'\u0800' }, std::string("\xE0\xA0\x80", 3) },
        { std::u16string { u'\uD7FF' }, std::string("\xED\x9F\xBF", 3) },
        { std::u16string { u'\uE000' }, std::string("\xEE\x80\x80", 3) },
        { std::u16string { u'\uFFFF' }, std::string("\xEF\xBF\xBF", 3) },
        { std::u16string { static_cast<char16_t>(0xD800), static_cast<char16_t>(0xDC00) },
            std::string("\xF0\x90\x80\x80", 4) }, // U+10000
        { std::u16string { static_cast<char16_t>(0xDBFF), static_cast<char16_t>(0xDFFF) },
            std::string("\xF4\x8F\xBF\xBF", 4) }, // U+10FFFF
    };
    for (const auto& test_case : cases) {
        std::string output;
        ASSERT_TRUE(aqua::util::utf16_to_utf8(
            test_case.utf16.data(), test_case.utf16.size(), output));
        EXPECT_EQ(output, test_case.utf8);
    }
}

TEST(AquaCapiTest, NullHandleQueriesAreSafe)
{
    EXPECT_EQ(aqua_client_get_state(nullptr), -1);
    EXPECT_EQ(aqua_client_get_last_audio_error(nullptr), -1);
    EXPECT_EQ(aqua_client_get_audio_error_epoch(nullptr), 0U);
    char err_buf[64] { };
    EXPECT_EQ(aqua_client_get_last_error(nullptr, err_buf, sizeof(err_buf)), -1);
    EXPECT_STREQ(err_buf, "");
    EXPECT_EQ(aqua_client_start(nullptr), AQUA_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(aqua_client_stop(nullptr), AQUA_ERR_INVALID_ARGUMENT);
    aqua_client_destroy(nullptr);

    aqua_state_snapshot_t state { };
    EXPECT_EQ(aqua_client_get_state_snapshot(nullptr, &state), AQUA_ERR_INVALID_ARGUMENT);
    aqua_connect_result_t result { };
    EXPECT_EQ(aqua_client_get_connect_result(nullptr, &result), AQUA_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(aqua_client_get_state_snapshot(nullptr, nullptr), AQUA_ERR_INVALID_ARGUMENT);
}

TEST(AquaCapiTest, SnapshotFieldCountContract)
{
    auto config = make_config("127.0.0.1", 59999);
    aqua_client_t* client = aqua_client_create(&config);
    ASSERT_NE(client, nullptr);

    aqua_state_snapshot_t state { };
    ASSERT_EQ(aqua_client_get_state_snapshot(client, &state), AQUA_OK);
    EXPECT_EQ(state.field_count, AQUA_STATE_FIELD_COUNT);
    EXPECT_EQ(state.state, AQUA_STATE_CREATED);
    EXPECT_EQ(state.concealment, 1);
    EXPECT_EQ(state.splice, 1);
    EXPECT_EQ(state.rate_control, 1);

    aqua_stream_snapshot_t stream { };
    ASSERT_EQ(aqua_client_get_stream_snapshot(client, &stream), AQUA_OK);
    EXPECT_EQ(stream.field_count, AQUA_STREAM_FIELD_COUNT);
    EXPECT_EQ(stream.backend, 0U);

    aqua_net_snapshot_t net { };
    ASSERT_EQ(aqua_client_get_net_snapshot(client, &net), AQUA_OK);
    EXPECT_EQ(net.field_count, AQUA_NET_FIELD_COUNT);
    EXPECT_EQ(net.rx_packets, 0U);

    aqua_playout_snapshot_t playout { };
    ASSERT_EQ(aqua_client_get_playout_snapshot(client, &playout), AQUA_OK);
    EXPECT_EQ(playout.field_count, AQUA_PLAYOUT_FIELD_COUNT);
    EXPECT_DOUBLE_EQ(playout.capacity_ms, 0.0);

    aqua_ledger_snapshot_t ledger { };
    ASSERT_EQ(aqua_client_get_ledger_snapshot(client, &ledger), AQUA_OK);
    EXPECT_EQ(ledger.field_count, AQUA_LEDGER_FIELD_COUNT);

    aqua_connect_result_t result { };
    EXPECT_EQ(aqua_client_get_connect_result(client, &result), AQUA_ERR_NOT_CONNECTED);

    aqua_client_destroy(client);
}

TEST(AquaCapiTest, LifecycleCreatedToFailedStartToStopped)
{
    auto config = make_config("127.0.0.1", 59999);
    aqua_client_t* client = aqua_client_create(&config);
    ASSERT_NE(client, nullptr);

    EXPECT_EQ(aqua_client_get_state(client), AQUA_STATE_CREATED);
    EXPECT_EQ(aqua_client_get_last_audio_error(client), AQUA_AUDIO_NONE);
    EXPECT_EQ(aqua_client_get_audio_error_epoch(client), 0U);
    char err_buf[64] { };
    EXPECT_EQ(aqua_client_get_last_error(client, err_buf, sizeof(err_buf)), 0);
    EXPECT_STREQ(err_buf, "");

    // 设备事件推送：未连接为 no-op（快照作基线），不崩溃。
    const char* ids[] = { "android:2", "android:3" };
    aqua_client_notify_devices_changed(client, ids, 2);
    aqua_client_notify_devices_changed(client, nullptr, 0);

    // 控制面连接失败：runtime 一次性，handle 落到 Stopped，只能 destroy 重建。
    // runtime 的结构化失败原因必须原样穿过 C API，供 JNI/App 展示。
    EXPECT_EQ(aqua_client_start(client), AQUA_ERR_START_FAILED);
    EXPECT_EQ(aqua_client_get_state(client), AQUA_STATE_STOPPED);
    EXPECT_GT(aqua_client_get_last_error(client, err_buf, sizeof(err_buf)), 0);
    EXPECT_STRNE(err_buf, "");

    EXPECT_EQ(aqua_client_start(client), AQUA_ERR_START_FAILED);
    EXPECT_EQ(aqua_client_stop(client), AQUA_OK);
    aqua_client_destroy(client);
}

TEST(AquaCapiTest, InvalidLogLevelIsRejectedAtCreate)
{
    auto config = make_config("127.0.0.1", 59999);
    for (const int32_t level : { -2, AQUA_LOG_FATAL + 1 }) {
        config.log_level = level;
        EXPECT_EQ(aqua_client_create(&config), nullptr) << "log_level=" << level;
    }
}

TEST(AquaCapiTest, InvalidConfigReportsReason)
{
    auto config = make_config("127.0.0.1", 59999);
    config.capacity_ms = 0.0; // Core 的 validate_client_playout_config 拒绝
    aqua_client_t* client = aqua_client_create(&config);
    ASSERT_NE(client, nullptr);
    char err_buf[64] { };

    EXPECT_EQ(aqua_client_start(client), AQUA_ERR_START_FAILED);
    EXPECT_EQ(aqua_client_get_state(client), AQUA_STATE_STOPPED);
    EXPECT_GT(aqua_client_get_last_error(client, err_buf, sizeof(err_buf)), 0);
    EXPECT_STRNE(err_buf, "");
    aqua_client_destroy(client);
}

TEST(AquaCapiTest, InvalidFloorIsRejectedByCoreWithLastError)
{
    const std::array<double, 4> invalid_floors {
        -1.0,
        90.0,
        std::numeric_limits<double>::infinity(),
        std::nan(""),
    };
    for (const double floor : invalid_floors) {
        auto config = make_config("127.0.0.1", 59999);
        config.capacity_ms = 110.0; // T_max = 90 ms，floor 必须严格小于它。
        config.floor_target_ms = floor;
        aqua_client_t* client = aqua_client_create(&config);
        ASSERT_NE(client, nullptr);
        std::array<char, 512> err_buf { };

        EXPECT_EQ(aqua_client_start(client), AQUA_ERR_START_FAILED);
        EXPECT_EQ(aqua_client_get_state(client), AQUA_STATE_STOPPED);
        const int required = aqua_client_get_last_error(
            client, err_buf.data(), static_cast<int>(err_buf.size()));
        ASSERT_GT(required, 0);
        EXPECT_NE(std::string(err_buf.data()).find("playout_floor_target_ms"),
            std::string::npos);
        EXPECT_EQ(aqua_client_stop(client), AQUA_OK);
        aqua_client_destroy(client);
    }
}

TEST(AquaCapiTest, LastErrorTruncationReturnsRequiredLengthAndTerminatesBuffer)
{
    const std::string invalid_ip = "not-an-ip-" + std::string(590, 'x') + "无效";
    auto config = make_config(invalid_ip.c_str(), 59999);
    aqua_client_t* client = aqua_client_create(&config);
    ASSERT_NE(client, nullptr);

    EXPECT_EQ(aqua_client_start(client), AQUA_ERR_START_FAILED);
    EXPECT_EQ(aqua_client_get_state(client), AQUA_STATE_STOPPED);

    constexpr std::size_t kBufferSize = 512;
    std::array<char, kBufferSize + 1> storage { };
    storage.fill('#');
    const int required = aqua_client_get_last_error(client, storage.data(),
        static_cast<int>(kBufferSize));
    ASSERT_GT(required, static_cast<int>(kBufferSize));
    EXPECT_EQ(storage[kBufferSize], '#');
    ASSERT_EQ(storage[kBufferSize - 1], '\0');
    const std::string truncated(storage.data(), kBufferSize - 1);

    std::string full(static_cast<std::size_t>(required) + 1, '\0');
    ASSERT_EQ(aqua_client_get_last_error(client, full.data(), required + 1), required);
    ASSERT_EQ(full[static_cast<std::size_t>(required)], '\0');
    const std::string expected(full.c_str());
    EXPECT_EQ(expected.size(), static_cast<std::size_t>(required));
    EXPECT_NE(expected.find(invalid_ip), std::string::npos);
    EXPECT_EQ(truncated, expected.substr(0, kBufferSize - 1));

    aqua_client_destroy(client);
}

TEST(AquaCapiTest, CreateDestroyCycleIsRepeatable)
{
    for (int i = 0; i < 3; ++i) {
        auto config = make_config("127.0.0.1", 59999);
        aqua_client_t* client = aqua_client_create(&config);
        ASSERT_NE(client, nullptr);
        aqua_client_destroy(client);
    }
}
