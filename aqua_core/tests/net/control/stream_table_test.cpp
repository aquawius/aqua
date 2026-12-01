// 按客户端编码的流表：同配置共享、不同配置各一条、最后订阅者离开即释放。
//
// 这组用例锁的是"共享与隔离"的边界：两个客户端请求同一配置必须拿到同一个 stream_id
// 与 SSRC（否则同一份音频会被编码两次、发两遍），配置不同则必须是两条流。

#include "aqua/net/control/stream_table.h"

#include <format>
#include <gtest/gtest.h>

namespace {

using aqua::audio::AudioEncoding;
using aqua::audio::MediaCodecKind;
using aqua::net::ServerCapabilities;
using aqua::net::StreamKey;
using aqua::net::StreamReject;
using aqua::net::StreamTable;
using aqua::net::validate_stream_key;

ServerCapabilities make_caps()
{
    ServerCapabilities caps;
    caps.max_streams = 4;
    return caps;
}

StreamKey pcm_key(std::uint32_t packet_us = 2000, std::uint32_t channels = 2)
{
    StreamKey key;
    key.codec = MediaCodecKind::Pcm;
    key.sample_rate = 48000;
    key.channels = channels;
    key.encoding = AudioEncoding::PCM_F32LE;
    key.packet_us = packet_us;
    return key;
}

StreamKey opus_key(std::uint32_t packet_us = 5000, std::uint32_t kbps = 64)
{
    StreamKey key;
    key.codec = MediaCodecKind::Opus;
    key.sample_rate = 48000;
    key.channels = 2;
    key.encoding = AudioEncoding::PCM_S16LE;
    key.packet_us = packet_us;
    key.opus_bitrate_kbps = kbps;
    return key;
}

// 发送 worker 只在 generation 变化时重取快照。**新建流也必须推进它**，
// 否则第一条流永远不会被看到——症状是"能连上、完全没声音、服务端 enc=0、
// UDP 只有心跳"（实测事故，2026-11-13）。
TEST(StreamTableTest, CreatingAStreamAdvancesTheGeneration)
{
    StreamTable t(make_caps());
    const auto before = t.generation();

    const auto joined = t.join(pcm_key());
    ASSERT_EQ(joined.reject, aqua::net::StreamReject::None);
    EXPECT_GT(t.generation(), before) << "新建流没推进 generation，worker 看不到它";

    const auto after_create = t.generation();
    // 同配置再来一个订阅者（复用）：也要推进。
    const auto again = t.join(pcm_key());
    ASSERT_EQ(again.reject, aqua::net::StreamReject::None);
    EXPECT_TRUE(again.reused);
    EXPECT_GT(t.generation(), after_create);

    const auto after_reuse = t.generation();
    (void)t.leave(joined.entry.stream_id);
    EXPECT_GT(t.generation(), after_reuse) << "离开也可能释放流，必须推进";
}

TEST(StreamTableTest, SameConfigurationSharesOneStream)
{
    StreamTable table(make_caps());
    const auto first = table.join(pcm_key());
    ASSERT_EQ(first.reject, StreamReject::None);
    EXPECT_FALSE(first.reused);

    const auto second = table.join(pcm_key());
    ASSERT_EQ(second.reject, StreamReject::None);
    EXPECT_TRUE(second.reused);
    // 共享的关键：同一个 stream_id 与 SSRC——一个编码器、一份 datagram。
    EXPECT_EQ(second.entry.stream_id, first.entry.stream_id);
    EXPECT_EQ(second.entry.ssrc, first.entry.ssrc);
    EXPECT_EQ(table.size(), 1u);
    EXPECT_EQ(table.find(first.entry.stream_id)->subscribers, 2u);
}

// opus_bitrate_kbps 对 PCM 没有意义，不能参与流身份；否则客户端带来的
// 残留码率会把同一路 PCM 拆成两条流，白白占用编码器/流表配额。
TEST(StreamTableTest, PcmIgnoresOpusBitrateForLookupAndInsertion)
{
    ServerCapabilities caps = make_caps();
    caps.max_streams = 1;
    StreamTable table(caps);

    auto first_key = pcm_key();
    first_key.opus_bitrate_kbps = 192;
    const auto first = table.join(first_key);
    ASSERT_EQ(first.reject, StreamReject::None);
    EXPECT_EQ(first.entry.key.opus_bitrate_kbps, 0u);

    auto second_key = pcm_key();
    second_key.opus_bitrate_kbps = 64;
    const auto second = table.join(second_key);
    ASSERT_EQ(second.reject, StreamReject::None)
        << "相同 PCM 几何不能因被忽略的 Opus 码率而超过流表上限";
    EXPECT_TRUE(second.reused);
    EXPECT_EQ(second.entry.stream_id, first.entry.stream_id);
    EXPECT_EQ(second.entry.ssrc, first.entry.ssrc);
    EXPECT_EQ(table.size(), 1u);

    const auto found = table.find_by_key(second_key);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->stream_id, first.entry.stream_id);
}

TEST(StreamTableTest, DifferentConfigurationsGetDifferentStreams)
{
    StreamTable table(make_caps());
    const auto pcm = table.join(pcm_key());
    const auto opus = table.join(opus_key());
    ASSERT_EQ(pcm.reject, StreamReject::None);
    ASSERT_EQ(opus.reject, StreamReject::None);
    EXPECT_NE(pcm.entry.stream_id, opus.entry.stream_id);
    EXPECT_NE(pcm.entry.ssrc, opus.entry.ssrc);
    EXPECT_EQ(table.size(), 2u);
}

TEST(StreamTableTest, PacketDurationIsPartOfTheIdentity)
{
    StreamTable table(make_caps());
    const auto two = table.join(pcm_key(2000));
    const auto five = table.join(pcm_key(5000));
    EXPECT_NE(two.entry.stream_id, five.entry.stream_id);
    // 2 ms @48k = 96 帧，5 ms = 240 帧。
    EXPECT_EQ(two.entry.packet_frames, 96u);
    EXPECT_EQ(five.entry.packet_frames, 240u);
}

TEST(StreamTableTest, LastSubscriberLeavingReleasesTheStream)
{
    StreamTable table(make_caps());
    const auto first = table.join(pcm_key());
    (void)table.join(pcm_key()); // 第二个订阅者
    ASSERT_EQ(table.size(), 1u);

    EXPECT_TRUE(table.leave(first.entry.stream_id)); // 还剩一个
    EXPECT_EQ(table.size(), 1u);
    EXPECT_TRUE(table.leave(first.entry.stream_id)); // 最后一个
    EXPECT_EQ(table.size(), 0u);
    EXPECT_FALSE(table.find(first.entry.stream_id).has_value());

    // 释放之后再加入：新流（新 id / 新 SSRC），不能复活旧身份。
    const auto again = table.join(pcm_key());
    ASSERT_EQ(again.reject, StreamReject::None);
    EXPECT_FALSE(again.reused);
    EXPECT_NE(again.entry.stream_id, first.entry.stream_id);
}

TEST(StreamTableTest, LeavingAnUnknownStreamIsRejected)
{
    StreamTable table(make_caps());
    EXPECT_FALSE(table.leave(999));
}

TEST(StreamTableTest, StreamCountIsBounded)
{
    ServerCapabilities caps = make_caps();
    caps.max_streams = 2;
    StreamTable table(caps);
    ASSERT_EQ(table.join(pcm_key(2000)).reject, StreamReject::None);
    ASSERT_EQ(table.join(pcm_key(5000)).reject, StreamReject::None);
    // 第三种配置：超出上限。
    EXPECT_EQ(table.join(opus_key()).reject, StreamReject::StreamLimitReached);
    // 但同配置仍然可以共享——上限只挡"新流"，不挡"多一个订阅者"。
    EXPECT_EQ(table.join(pcm_key(2000)).reject, StreamReject::None);
}

// ---- 键校验：这些是编码器/几何的硬约束，不是策略 ----

TEST(StreamKeyValidationTest, PcmFrameOverTheFrameCeilingIsRejected)
{
    ServerCapabilities caps = make_caps();
    caps.max_frame_bytes = 4096;
    // 2ch f32 @48k，5 ms = 1920 B（可以）；20 ms = 7680 B（超过 4096）。
    EXPECT_TRUE(validate_stream_key(caps, pcm_key(5000)).ok());
    const auto too_big = validate_stream_key(caps, pcm_key(20000));
    EXPECT_FALSE(too_big.ok());
    EXPECT_EQ(too_big.reject, StreamReject::FrameTooLarge);
}

TEST(StreamKeyValidationTest, OpusOnlyAcceptsItsOwnFrameDurations)
{
    const auto caps = make_caps();
    EXPECT_TRUE(validate_stream_key(caps, opus_key(2500)).ok());
    EXPECT_TRUE(validate_stream_key(caps, opus_key(5000)).ok());
    EXPECT_TRUE(validate_stream_key(caps, opus_key(10000)).ok());
    // 2 ms（PCM 的默认档）在 Opus 上不合法。
    const auto bad = validate_stream_key(caps, opus_key(2000));
    EXPECT_FALSE(bad.ok());
    EXPECT_EQ(bad.reject, StreamReject::PacketDurationUnsupported);
}

TEST(StreamKeyValidationTest, OpusIsNative48kOnly)
{
    const auto caps = make_caps();
    StreamKey key = opus_key();
    key.sample_rate = 44100;
    const auto out = validate_stream_key(caps, key);
    EXPECT_FALSE(out.ok());
    EXPECT_EQ(out.reject, StreamReject::RateUnsupported);
}

TEST(StreamKeyValidationTest, OpusStereoLimitAndBitrateRange)
{
    const auto caps = make_caps();
    StreamKey surround = opus_key();
    surround.channels = 8;
    EXPECT_EQ(validate_stream_key(caps, surround).reject, StreamReject::ChannelsUnsupported);

    StreamKey slow = opus_key();
    slow.opus_bitrate_kbps = 1;
    EXPECT_EQ(validate_stream_key(caps, slow).reject, StreamReject::BitrateUnsupported);
}

TEST(StreamKeyValidationTest, UnknownCodecIsRejectedInsteadOfFallingThroughToPcm)
{
    // 线上/配置里出现第三种 codec 值时，绝不能按 PCM 直通接受。
    StreamKey key = pcm_key();
    key.codec = static_cast<MediaCodecKind>(7);
    const auto out = validate_stream_key(make_caps(), key);
    EXPECT_FALSE(out.ok());
    EXPECT_EQ(out.reject, StreamReject::CodecUnsupported);
    EXPECT_NE(out.detail.find("unknown codec"), std::string::npos) << out.detail;
}

TEST(StreamKeyValidationTest, DisabledCodecIsRejected)
{
    ServerCapabilities caps = make_caps();
    caps.allow_opus = false;
    EXPECT_EQ(validate_stream_key(caps, opus_key()).reject, StreamReject::CodecUnsupported);

    caps = make_caps();
    caps.allow_pcm = false;
    EXPECT_EQ(validate_stream_key(caps, pcm_key()).reject, StreamReject::CodecUnsupported);
}

// 能力默认值只能来自 aqua::config；这里防止“stream_table 又写回一份 48000/2/6/512”。
TEST(ServerCapabilitiesTest, DefaultsComeFromAquaConfig)
{
    const ServerCapabilities caps;
    const StreamKey key;
    EXPECT_EQ(key.sample_rate, aqua::config::DEFAULT_AUDIO_SAMPLE_RATE);
    EXPECT_EQ(key.channels, aqua::config::DEFAULT_AUDIO_CHANNELS);
    EXPECT_EQ(caps.opus_rate, aqua::config::DEFAULT_AUDIO_SAMPLE_RATE);
    EXPECT_EQ(caps.opus_max_channels, aqua::config::DEFAULT_AUDIO_CHANNELS);
    EXPECT_EQ(caps.opus_min_kbps, aqua::config::OPUS_MIN_BITRATE_KBPS);
    EXPECT_EQ(caps.opus_max_kbps, aqua::config::OPUS_MAX_BITRATE_KBPS);
    EXPECT_EQ(caps.default_opus_bitrate_kbps, aqua::config::DEFAULT_OPUS_BITRATE_KBPS);
    EXPECT_EQ(caps.default_packet_us(MediaCodecKind::Pcm),
        static_cast<std::uint32_t>(aqua::config::DEFAULT_PCM_PACKET_MS * 1000.0));
    EXPECT_EQ(caps.default_packet_us(MediaCodecKind::Opus),
        static_cast<std::uint32_t>(aqua::config::DEFAULT_OPUS_PACKET_MS * 1000.0));
}

// 能力里的 per-codec 默认打包时长是协商补齐的唯一来源；默认值必须与产品口径一致。
TEST(ServerCapabilitiesTest, PerCodecDefaultPacketDurationsFollowTheProductDefaults)
{
    const ServerCapabilities caps;
    EXPECT_EQ(caps.default_packet_us(MediaCodecKind::Pcm), 2000u);
    EXPECT_EQ(caps.default_packet_us(MediaCodecKind::Opus), 5000u);

    ServerCapabilities custom = caps;
    custom.default_pcm_packet_us = 2500;
    custom.default_opus_packet_us = 10000;
    EXPECT_EQ(custom.default_packet_us(MediaCodecKind::Pcm), 2500u);
    EXPECT_EQ(custom.default_packet_us(MediaCodecKind::Opus), 10000u);
    // 未知 codec 没有"PCM 默认值"可借用：返回 0，交由 validate_stream_key 拒绝。
    EXPECT_EQ(custom.default_packet_us(static_cast<MediaCodecKind>(9)), 0u);
}

// Opus 编码器的原生输入只有 s16 / f32。s24/s32/u8 在编码器内部就是一次隐式
// 位深转换，而被音频格式契约明确禁止——必须在协商层拒绝，而不是靠
// StreamProfile::is_valid 在更晚的地方兜底。
TEST(StreamKeyValidationTest, OpusRejectsNonNativeSampleEncodings)
{
    const auto caps = make_caps();
    for (const auto encoding : { AudioEncoding::PCM_S24LE, AudioEncoding::PCM_S32LE,
             AudioEncoding::PCM_U8, AudioEncoding::INVALID }) {
        StreamKey key = opus_key();
        key.encoding = encoding;
        EXPECT_EQ(validate_stream_key(caps, key).reject, StreamReject::CodecUnsupported)
            << "encoding=" << static_cast<int>(std::to_underlying(encoding));
    }
    for (const auto encoding : { AudioEncoding::PCM_S16LE, AudioEncoding::PCM_F32LE }) {
        StreamKey key = opus_key();
        key.encoding = encoding;
        EXPECT_TRUE(validate_stream_key(caps, key).ok())
            << "encoding=" << static_cast<int>(std::to_underlying(encoding));
    }
}

TEST(StreamKeyValidationTest, ZeroChannelsIsAChannelProblemNotARateProblem)
{
    const auto caps = make_caps();
    StreamKey no_channels = pcm_key();
    no_channels.channels = 0;
    EXPECT_EQ(validate_stream_key(caps, no_channels).reject, StreamReject::ChannelsUnsupported);

    StreamKey too_many = pcm_key();
    too_many.channels = aqua::audio::AUDIO_FORMAT_MAX_CHANNELS + 1;
    EXPECT_EQ(validate_stream_key(caps, too_many).reject, StreamReject::ChannelsUnsupported);

    StreamKey absurd_rate = pcm_key();
    absurd_rate.sample_rate = aqua::audio::AUDIO_FORMAT_MAX_SAMPLE_RATE + 1;
    EXPECT_EQ(validate_stream_key(caps, absurd_rate).reject, StreamReject::RateUnsupported);
}

// PCM 的 F>=16 不等于产品包时长下限：高采样率下 16 帧可能远小于 0.5 ms。
// 必须按 floor 后的实际时长拒绝，且错误信息同时交代请求值、实际值和产品边界。
TEST(StreamKeyValidationTest, PcmRejectsSubMinimumPacketDurationsAfterFrameRounding)
{
    struct Case {
        std::uint32_t sample_rate;
        std::uint32_t requested_us;
        std::uint32_t frames;
        std::uint32_t actual_us;
    };
    constexpr Case cases[] = {
        { 48000, 335, 16, 333 },  // 0.335 ms
        { 96000, 200, 19, 198 },  // 0.2 ms
        { 768000, 21, 16, 21 },   // 约 0.021 ms
    };
    constexpr auto min_us = static_cast<std::uint32_t>(
        aqua::config::UDP_AUDIO_MIN_PACKET_MS * 1000.0);
    constexpr auto max_us = static_cast<std::uint32_t>(
        aqua::config::UDP_AUDIO_MAX_PACKET_MS * 1000.0);

    for (const auto& item : cases) {
        SCOPED_TRACE(item.sample_rate);
        StreamKey key = pcm_key(item.requested_us, 1);
        key.sample_rate = item.sample_rate;
        const auto out = validate_stream_key(make_caps(), key);
        EXPECT_EQ(out.reject, StreamReject::PacketDurationUnsupported);
        EXPECT_EQ(out.packet_frames, item.frames);
        EXPECT_EQ(out.actual_packet_us, item.actual_us);
        EXPECT_NE(out.detail.find(std::format("requested {} us", item.requested_us)),
            std::string::npos)
            << out.detail;
        EXPECT_NE(out.detail.find(std::format("actual {} us", item.actual_us)),
            std::string::npos)
            << out.detail;
        EXPECT_NE(out.detail.find(std::format("{}..{} us", min_us, max_us)),
            std::string::npos)
            << out.detail;
    }
}

// 上界约束的是请求值，不是取整后的实际值：100001 us @48k 会 floor 成恰好 100 ms，
// 仍必须拒绝。100 ms 边界本身合法（用 mono u8 避免独立的帧字节上限干扰）。
TEST(StreamKeyValidationTest, PcmEnforcesTheRequestedMaximumAndAcceptsBothBoundaries)
{
    StreamKey too_long = pcm_key(100001, 1);
    too_long.encoding = AudioEncoding::PCM_U8;
    const auto rejected = validate_stream_key(make_caps(), too_long);
    EXPECT_EQ(rejected.reject, StreamReject::PacketDurationUnsupported);
    EXPECT_EQ(rejected.packet_frames, 4800u);
    EXPECT_EQ(rejected.actual_packet_us, 100000u);
    EXPECT_NE(rejected.detail.find("requested 100001 us"), std::string::npos)
        << rejected.detail;
    EXPECT_NE(rejected.detail.find("actual 100000 us"), std::string::npos)
        << rejected.detail;
    EXPECT_NE(rejected.detail.find("500..100000 us"), std::string::npos)
        << rejected.detail;

    const auto minimum = validate_stream_key(make_caps(), pcm_key(500));
    ASSERT_TRUE(minimum.ok()) << minimum.detail;
    EXPECT_EQ(minimum.packet_frames, 24u);
    EXPECT_EQ(minimum.actual_packet_us, 500u);

    StreamKey maximum = pcm_key(100000, 1);
    maximum.encoding = AudioEncoding::PCM_U8;
    const auto accepted = validate_stream_key(make_caps(), maximum);
    ASSERT_TRUE(accepted.ok()) << accepted.detail;
    EXPECT_EQ(accepted.packet_frames, 4800u);
    EXPECT_EQ(accepted.actual_packet_us, 100000u);
}

// 采样率不能整除时：帧数是派生的，对外的时长是**实际值**而不是请求值。
// 44.1 kHz 请求 5 ms → 220 帧 → 4989 µs（而不是 5000）。
TEST(StreamKeyValidationTest, NonDivisibleRatesReportTheActualPacketDuration)
{
    StreamKey key = pcm_key(5000, 1);
    key.sample_rate = 44100;
    const auto out = validate_stream_key(make_caps(), key);
    ASSERT_TRUE(out.ok()) << out.detail;
    EXPECT_EQ(out.packet_frames, 220u);
    EXPECT_EQ(out.actual_packet_us, 4989u);
}

// 同一几何的两种表达必须共享一条流：请求 5000 µs 与请求 4989 µs 在 44.1 kHz 上
// 都是 220 帧。若条目里存的是原始请求值，第二次加入会新建一条本应共享的流。
TEST(StreamTableTest, RequestsThatDeriveTheSameGeometryShareTheStream)
{
    ServerCapabilities caps = make_caps();
    caps.max_streams = 1;
    StreamTable table(caps);

    StreamKey five_ms = pcm_key(5000, 1);
    five_ms.sample_rate = 44100;
    const auto first = table.join(five_ms);
    ASSERT_EQ(first.reject, StreamReject::None);
    EXPECT_EQ(first.entry.packet_frames, 220u);
    EXPECT_EQ(first.entry.key.packet_us, 4989u) << "条目里存归一化后的实际时长";

    StreamKey actual_us = pcm_key(4989, 1);
    actual_us.sample_rate = 44100;
    const auto second = table.join(actual_us);
    ASSERT_EQ(second.reject, StreamReject::None);
    EXPECT_TRUE(second.reused);
    EXPECT_EQ(second.entry.stream_id, first.entry.stream_id);
}

// 配置非法时，原因必须是"配置哪里不对"，而不是"表满了"——
// 否则用户看到的是流数量上限，去调整了一个无关的旋钮。
TEST(StreamTableTest, AnInvalidKeyIsReportedAsInvalidEvenWhenTheTableIsFull)
{
    ServerCapabilities caps = make_caps();
    caps.max_streams = 1;
    StreamTable table(caps);
    ASSERT_EQ(table.join(pcm_key()).reject, StreamReject::None);

    StreamKey bad = opus_key(2000); // Opus 不接受 2 ms
    EXPECT_EQ(table.join(bad).reject, StreamReject::PacketDurationUnsupported);
}

// ---- 握手裁决：desired 优先，失败按 acceptable 退让 ----

TEST(StreamNegotiationTest, DesiredIsAcceptedWhenValid)
{
    StreamTable table(make_caps());
    aqua::net::StreamRequest request;
    request.desired = pcm_key(2000);
    const auto out = aqua::net::negotiate(table, request);
    ASSERT_TRUE(out.ok());
    EXPECT_EQ(out.chosen, 0u);
    EXPECT_FALSE(out.reused);
    EXPECT_EQ(out.entry.packet_frames, 96u);
}

TEST(StreamNegotiationTest, FallsBackToAnAcceptableAlternative)
{
    StreamTable table(make_caps());
    aqua::net::StreamRequest request;
    request.desired = opus_key(2000); // Opus 不接受 2 ms：非法
    request.acceptable.push_back(opus_key(5000));
    const auto out = aqua::net::negotiate(table, request);
    ASSERT_TRUE(out.ok());
    // 命中的是第一个次选（chosen = 1），而且是 Opus 5 ms（240 帧）。
    EXPECT_EQ(out.chosen, 1u);
    EXPECT_EQ(out.entry.key.packet_us, 5000u);
    EXPECT_EQ(out.entry.packet_frames, 240u);
}

TEST(StreamNegotiationTest, RejectionReportsTheRequestedReasonAndWhatTheServerCanDo)
{
    StreamTable table(make_caps());
    aqua::net::StreamRequest request;
    request.desired = opus_key(2000);
    request.acceptable.push_back(opus_key(2000)); // 次选同样非法
    const auto out = aqua::net::negotiate(table, request);
    ASSERT_FALSE(out.ok());
    // 报的是 **desired** 的原因（用户最先表达的那个），不是最后一个次选。
    EXPECT_EQ(out.reject, StreamReject::PacketDurationUnsupported);
    EXPECT_FALSE(out.detail.empty());
    EXPECT_FALSE(out.server_can.empty()) << "拒绝必须带上服务端能提供什么";
}

TEST(StreamNegotiationTest, SharedConfigurationReusesTheStream)
{
    StreamTable table(make_caps());
    aqua::net::StreamRequest request;
    request.desired = pcm_key(2000);
    const auto first = aqua::net::negotiate(table, request);
    const auto second = aqua::net::negotiate(table, request);
    ASSERT_TRUE(first.ok());
    ASSERT_TRUE(second.ok());
    EXPECT_FALSE(first.reused);
    EXPECT_TRUE(second.reused);
    EXPECT_EQ(second.entry.stream_id, first.entry.stream_id);
    EXPECT_EQ(table.size(), 1u);
}

TEST(StreamNegotiationTest, ValidButFullTableIsReportedAsLimit)
{
    ServerCapabilities caps = make_caps();
    caps.max_streams = 1;
    StreamTable table(caps);
    (void)table.join(pcm_key(2000));

    aqua::net::StreamRequest request;
    request.desired = pcm_key(5000); // 合法，但没有流槽位
    const auto out = aqua::net::negotiate(table, request);
    ASSERT_FALSE(out.ok());
    EXPECT_EQ(out.reject, StreamReject::StreamLimitReached);
}

} // namespace
