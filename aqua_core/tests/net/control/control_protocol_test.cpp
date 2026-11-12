#include "aqua/net/control/control_protocol.h"
#include "aqua/net/control/stream_table.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace {

namespace net = aqua::net;

using Bytes = std::vector<std::byte>;

[[nodiscard]] Bytes to_bytes(std::initializer_list<std::uint8_t> values)
{
    Bytes out;
    out.reserve(values.size());
    for (const auto v : values) {
        out.push_back(static_cast<std::byte>(v));
    }
    return out;
}

// 用一份"手写"的 body 驱动 decode：wire 格式是跨端契约，测试必须能脱离 encode 构造。
[[nodiscard]] std::span<const std::byte> view(const Bytes& bytes)
{
    return std::span<const std::byte>(bytes.data(), bytes.size());
}

// 完整往返：注意 wire 必须是具名变量——split_frame 返回的 body 是**视图**，
// 指向 wire 的存储；把 encode_message(...) 临时量直接喂给 split_frame 会悬垂。
template <typename Message>
[[nodiscard]] bool round_trip(const Message& msg, Message& out)
{
    const auto wire = net::encode_message(msg);
    const auto frame = net::split_frame(view(wire));
    if (!frame.has_value()) {
        return false;
    }
    return net::decode_message(frame->body, out);
}

} // namespace

// ---- 帧头 ----

TEST(ControlProtocolTest, FrameHeaderHasPinnedLittleEndianLayout)
{
    const Bytes body = to_bytes({ 0xAA, 0xBB });
    const auto wire = net::make_frame(net::MessageType::Keepalive, view(body));

    ASSERT_EQ(wire.size(), net::kFrameHeaderBytes + 2);
    EXPECT_EQ(wire[0], std::byte { 0x51 }); // magic 0x4151，小端
    EXPECT_EQ(wire[1], std::byte { 0x41 });
    EXPECT_EQ(wire[2], std::byte { net::kProtocolVersion });
    EXPECT_EQ(wire[3], std::byte { 0x05 }); // Keepalive
    EXPECT_EQ(wire[4], std::byte { 0x02 }); // body_len = 2
    EXPECT_EQ(wire[5], std::byte { 0x00 });
    EXPECT_EQ(wire[6], std::byte { 0x00 });
    EXPECT_EQ(wire[7], std::byte { 0x00 });
    EXPECT_EQ(wire[8], std::byte { 0xAA });
    EXPECT_EQ(wire[9], std::byte { 0xBB });
}

TEST(ControlProtocolTest, SplitFrameRoundTripsTypeAndBody)
{
    const Bytes body = to_bytes({ 1, 2, 3 });
    const auto wire = net::make_frame(net::MessageType::Connect, view(body));
    const auto frame = net::split_frame(view(wire));

    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(frame->type, net::MessageType::Connect);
    EXPECT_EQ(frame->version, net::kProtocolVersion);
    ASSERT_EQ(frame->body.size(), 3);
    EXPECT_EQ(frame->body[0], std::byte { 1 });
    EXPECT_EQ(frame->body[2], std::byte { 3 });
}

TEST(ControlProtocolTest, SplitFrameAcceptsEmptyBody)
{
    const auto wire = net::make_frame(net::MessageType::DisconnectAck, { });
    ASSERT_EQ(wire.size(), net::kFrameHeaderBytes);
    const auto frame = net::split_frame(view(wire));
    ASSERT_TRUE(frame.has_value());
    EXPECT_TRUE(frame->body.empty());
}

TEST(ControlProtocolTest, SplitFrameRejectsBadMagic)
{
    auto wire = net::make_frame(net::MessageType::Connect, { });
    wire[0] = std::byte { 0x00 };
    EXPECT_FALSE(net::split_frame(view(wire)).has_value());
}

TEST(ControlProtocolTest, SplitFrameRejectsBadVersion)
{
    auto wire = net::make_frame(net::MessageType::Connect, { });
    wire[2] = std::byte { 0x7F };
    EXPECT_FALSE(net::split_frame(view(wire)).has_value());
}

TEST(ControlProtocolTest, SplitFrameRejectsTruncatedAndPaddedDatagrams)
{
    auto wire = net::make_frame(net::MessageType::Keepalive, to_bytes({ 1, 2 }));
    wire.pop_back(); // 头声明 2 字节，实际只有 1
    EXPECT_FALSE(net::split_frame(view(wire)).has_value());

    wire = net::make_frame(net::MessageType::Keepalive, to_bytes({ 1, 2 }));
    wire.push_back(std::byte { 0 }); // 尾部多了 1 字节
    EXPECT_FALSE(net::split_frame(view(wire)).has_value());
}

TEST(ControlProtocolTest, SplitFrameRejectsOversizeBody)
{
    // 头部声明 4097 字节（超过 kMaxBodyBytes）：不分配、直接拒绝。
    Bytes wire(net::kFrameHeaderBytes, std::byte { 0 });
    wire[0] = std::byte { 0x51 };
    wire[1] = std::byte { 0x41 };
    wire[2] = std::byte { net::kProtocolVersion };
    wire[3] = std::byte { 0x01 };
    wire[4] = std::byte { 0x01 };
    wire[5] = std::byte { 0x10 }; // 0x1001 = 4097
    EXPECT_FALSE(net::split_frame(view(wire)).has_value());
}

TEST(ControlProtocolTest, SplitFrameKeepsUnknownTypeForCallerToReject)
{
    // 帧头合法但类型未知：split_frame 不替调用方决定（它要能回 Error），
    // 由 is_known_message_type 判定。
    auto wire = net::make_frame(net::MessageType::Connect, { });
    wire[3] = std::byte { 0x7E };
    const auto frame = net::split_frame(view(wire));
    ASSERT_TRUE(frame.has_value());
    EXPECT_FALSE(net::is_known_message_type(frame->type));
}

TEST(ControlProtocolTest, ParseHeaderReadsTypeAndBodyLength)
{
    const Bytes body = to_bytes({ 9, 8, 7, 6 });
    const auto wire = net::make_frame(net::MessageType::Keepalive, view(body));
    ASSERT_GE(wire.size(), net::kFrameHeaderBytes);
    const auto header = net::parse_header(
        std::span<const std::byte, net::kFrameHeaderBytes>(wire.data(), net::kFrameHeaderBytes));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header->type, net::MessageType::Keepalive);
    EXPECT_EQ(header->version, net::kProtocolVersion);
    EXPECT_EQ(header->body_len, 4u);
}

TEST(ControlProtocolTest, ParseHeaderRejectsBadMagicVersionAndOversizeLength)
{
    auto wire = net::make_frame(net::MessageType::Connect, { });
    ASSERT_EQ(wire.size(), net::kFrameHeaderBytes);

    auto header_of = [](const Bytes& w) {
        return net::parse_header(
            std::span<const std::byte, net::kFrameHeaderBytes>(w.data(), net::kFrameHeaderBytes));
    };

    EXPECT_TRUE(header_of(wire).has_value());

    auto bad_magic = wire;
    bad_magic[0] = std::byte { 0 };
    EXPECT_FALSE(header_of(bad_magic).has_value());

    auto bad_version = wire;
    bad_version[2] = std::byte { 0x7F };
    EXPECT_FALSE(header_of(bad_version).has_value());

    auto oversize = wire;
    oversize[4] = std::byte { 0xFF };
    oversize[5] = std::byte { 0xFF }; // 65535 > kMaxBodyBytes
    EXPECT_FALSE(header_of(oversize).has_value());
}

// ---- Connect ----

TEST(ControlProtocolTest, ConnectRoundTripsPinnedBytes)
{
    net::ConnectRequest request;
    request.client_name = "abc";
    request.capabilities = 0x00000005;

    const auto wire = net::encode_message(request);
    // 手算（v3）：8B 头 + [u16 len=3]["abc"] + [u32 caps=5]
    //   + desired 键 18B（全零 = 不要求）
    //   + [u8 acceptable_count=0] + [u32 max_datagram_bytes=0]
    ASSERT_EQ(wire.size(), 8u + 2u + 3u + 4u + 18u + 1u + 4u);
    EXPECT_EQ(wire[3], std::byte { 0x01 }); // Connect
    EXPECT_EQ(wire[8], std::byte { 0x03 });
    EXPECT_EQ(wire[9], std::byte { 0x00 });
    EXPECT_EQ(wire[10], std::byte { 'a' });
    EXPECT_EQ(wire[13], std::byte { 0x05 });
    // desired 键的第一字节 = codec（全零 = 客户端没提要求）。
    EXPECT_EQ(wire[16], std::byte { 0x00 });

    const auto frame = net::split_frame(view(wire));
    ASSERT_TRUE(frame.has_value());
    net::ConnectRequest decoded;
    ASSERT_TRUE(net::decode_message(frame->body, decoded));
    EXPECT_EQ(decoded.client_name, "abc");
    EXPECT_EQ(decoded.capabilities, 0x00000005u);
}

TEST(ControlProtocolTest, ConnectKeepsUnknownCapabilityBits)
{
    // 能力位前向兼容：新客户端报的未知位不得丢失（服务端自己 mask）。
    net::ConnectRequest request;
    request.client_name = "c";
    request.capabilities = 0x80000000u;

    net::ConnectRequest decoded;
    ASSERT_TRUE(round_trip(request, decoded));
    EXPECT_EQ(decoded.capabilities, 0x80000000u);
}

TEST(ControlProtocolTest, ConnectRejectsOverlongClientName)
{
    net::ConnectRequest request;
    request.client_name = std::string(net::kMaxClientNameBytes + 1, 'x');
    EXPECT_TRUE(net::encode_message(request).empty());
}

TEST(ControlProtocolTest, ConnectDecodeRejectsTrailingBytes)
{
    net::ConnectRequest request;
    request.client_name = "a";
    auto wire = net::encode_message(request);
    wire.push_back(std::byte { 0 });
    // 帧头长度不变 → split_frame 先拒绝；
    const auto frame = net::split_frame(view(wire));
    EXPECT_FALSE(frame.has_value());

    // 直接喂 body（含尾随字节）也必须拒绝。
    const Bytes body = to_bytes({ 0x01, 0x00, 'a', 0x00, 0x00, 0x00, 0x00, 0xFF });
    net::ConnectRequest decoded;
    EXPECT_FALSE(net::decode_message(view(body), decoded));
}

// ---- ConnectAck ----

TEST(ControlProtocolTest, ConnectAckRoundTripsHandshakeFields)
{
    net::ConnectAck ack;
    ack.status = net::StatusCode::Ok;
    ack.session_id = 0xDEADBEEF;
    ack.udp_port = 50000;
    ack.format = aqua::audio::AudioFormat { aqua::audio::AudioEncoding::PCM_F32LE, 2, 48000 };
    ack.frame_count = 175;
    ack.codec = 1; // Opus（仅验证字段透传，不代表已实现）
    ack.timeline_filler = true;

    net::ConnectAck decoded;
    ASSERT_TRUE(round_trip(ack, decoded));
    EXPECT_EQ(decoded.status, net::StatusCode::Ok);
    EXPECT_EQ(decoded.session_id, 0xDEADBEEFu);
    EXPECT_EQ(decoded.udp_port, 50000);
    EXPECT_EQ(decoded.format, ack.format);
    EXPECT_EQ(decoded.frame_count, 175u);
    EXPECT_EQ(decoded.codec, 1);
    EXPECT_TRUE(decoded.timeline_filler);
    EXPECT_TRUE(decoded.detail.empty());
}

TEST(ControlProtocolTest, ConnectAckCarriesFailureDetail)
{
    net::ConnectAck ack;
    ack.status = net::StatusCode::PreconditionFailed;
    ack.detail = "data plane unavailable";

    net::ConnectAck decoded;
    ASSERT_TRUE(round_trip(ack, decoded));
    EXPECT_EQ(decoded.status, net::StatusCode::PreconditionFailed);
    EXPECT_EQ(decoded.detail, "data plane unavailable");
    EXPECT_EQ(decoded.session_id, 0u);
}

TEST(ControlProtocolTest, ConnectAckEncodeRejectsOverlongDetail)
{
    net::ConnectAck ack;
    ack.detail = std::string(net::kMaxDetailBytes + 1, 'x');
    EXPECT_TRUE(net::encode_message(ack).empty());
}

TEST(ControlProtocolTest, ConnectAckDecodeRejectsUnknownEncoding)
{
    net::ConnectAck ack;
    ack.session_id = 1;
    ack.format = aqua::audio::AudioFormat { aqua::audio::AudioEncoding::PCM_S16LE, 2, 48000 };
    const auto wire = net::encode_message(ack);
    const auto frame = net::split_frame(view(wire));
    ASSERT_TRUE(frame.has_value());

    Bytes body(frame->body.begin(), frame->body.end());
    // body 布局：status(1) session(4) udp4(1) udp6(1) encoding(1) ...
    ASSERT_GE(body.size(), 8u);
    body[7] = std::byte { 0x7F };
    net::ConnectAck decoded;
    EXPECT_FALSE(net::decode_message(view(body), decoded));
}

// ---- Disconnect / Keepalive / Error ----

TEST(ControlProtocolTest, DisconnectRoundTrips)
{
    net::DisconnectRequest request;
    request.session_id = 0x12345678;
    net::DisconnectRequest decoded;
    ASSERT_TRUE(round_trip(request, decoded));
    EXPECT_EQ(decoded.session_id, 0x12345678u);

    net::DisconnectAck ack;
    ack.status = net::StatusCode::SessionNotFound;
    net::DisconnectAck decoded_ack;
    ASSERT_TRUE(round_trip(ack, decoded_ack));
    EXPECT_EQ(decoded_ack.status, net::StatusCode::SessionNotFound);
}

TEST(ControlProtocolTest, KeepaliveRoundTripsValidityFlag)
{
    net::KeepaliveRequest request;
    request.session_id = 42;
    net::KeepaliveRequest decoded;
    ASSERT_TRUE(round_trip(request, decoded));
    EXPECT_EQ(decoded.session_id, 42u);

    for (const bool valid : { true, false }) {
        net::KeepaliveAck ack;
        ack.status = net::StatusCode::Ok;
        ack.session_valid = valid;
        const auto wire = net::encode_message(ack);
        ASSERT_EQ(wire.size(), net::kFrameHeaderBytes + 2);
        net::KeepaliveAck decoded_ack;
        ASSERT_TRUE(round_trip(ack, decoded_ack));
        EXPECT_EQ(decoded_ack.session_valid, valid);
    }
}

TEST(ControlProtocolTest, ErrorMessageRoundTrips)
{
    net::ErrorMessage err;
    err.status = net::StatusCode::PreconditionFailed;
    err.detail = "family not served";
    net::ErrorMessage decoded;
    ASSERT_TRUE(round_trip(err, decoded));
    EXPECT_EQ(decoded.status, net::StatusCode::PreconditionFailed);
    EXPECT_EQ(decoded.detail, "family not served");
}

TEST(ControlProtocolTest, DecodeRejectsUnknownStatusAndTruncatedBodies)
{
    net::DisconnectAck ack;
    const Bytes bad_status = to_bytes({ 0x7F });
    EXPECT_FALSE(net::decode_message(view(bad_status), ack));

    net::KeepaliveAck keepalive;
    EXPECT_FALSE(net::decode_message({ }, keepalive)); // 空 body
    const Bytes only_status = to_bytes({ 0x00 });
    EXPECT_FALSE(net::decode_message(view(only_status), keepalive)); // 缺 valid 位
}

namespace {

namespace net = aqua::net;
using net::decode_message;
using net::encode_message;
using net::kFrameHeaderBytes;
using net::MediaFrame;
using net::MediaReadyResponse;
using net::MediaSubscribeRequest;
using net::MessageType;
using net::parse_header;
using net::StatusCode;

// ---- TCP 媒体通道（S8）----

TEST(ControlProtocolTest, MediaSubscribeRoundTrip)
{
    const auto wire = encode_message(MediaSubscribeRequest { 0xC0FFEE01 });
    const auto header = parse_header(std::span<const std::byte, kFrameHeaderBytes>(wire.data(), kFrameHeaderBytes));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header->type, MessageType::MediaSubscribe);

    MediaSubscribeRequest out;
    ASSERT_TRUE(decode_message(std::span<const std::byte>(wire).subspan(kFrameHeaderBytes), out));
    EXPECT_EQ(out.session_id, 0xC0FFEE01u);

    // session_id == 0 没有意义（会话号从 1 开始），必须拒绝。
    MediaSubscribeRequest zero;
    const auto zero_wire = encode_message(MediaSubscribeRequest { 0 });
    EXPECT_FALSE(decode_message(std::span<const std::byte>(zero_wire).subspan(kFrameHeaderBytes), zero));
}

TEST(ControlProtocolTest, MediaReadyRoundTrip)
{
    MediaReadyResponse ready;
    ready.status = StatusCode::Ok;
    ready.max_frame_bytes = 1412;
    ready.detail = "ok";
    const auto wire = encode_message(ready);
    MediaReadyResponse out;
    ASSERT_TRUE(decode_message(std::span<const std::byte>(wire).subspan(kFrameHeaderBytes), out));
    EXPECT_EQ(out.status, StatusCode::Ok);
    EXPECT_EQ(out.max_frame_bytes, 1412);
    EXPECT_EQ(out.detail, "ok");
}

TEST(ControlProtocolTest, MediaFrameBodyIsTheRawRtpFrame)
{
    const std::array<std::byte, 4> rtp { std::byte { 0x80 }, std::byte { 0x60 }, std::byte { 0x01 },
        std::byte { 0x02 } };
    const auto wire = encode_message(MediaFrame { std::vector<std::byte>(rtp.begin(), rtp.end()) });
    const auto header = parse_header(std::span<const std::byte, kFrameHeaderBytes>(wire.data(), kFrameHeaderBytes));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header->type, MessageType::Media);
    EXPECT_EQ(header->body_len, rtp.size()) << "媒体帧的 body 就是 RTP 字节，没有额外封装";

    MediaFrame out;
    ASSERT_TRUE(decode_message(std::span<const std::byte>(wire).subspan(kFrameHeaderBytes), out));
    ASSERT_EQ(out.frame.size(), rtp.size());
    EXPECT_TRUE(out.frame == std::vector<std::byte>(rtp.begin(), rtp.end()));

    // 空媒体帧不成立：源静默由 PT=98 表达，而不是零字节。
    MediaFrame empty;
    EXPECT_FALSE(decode_message({ }, empty));
}

// ---- 握手协商字段（v3）----

TEST(ControlProtocolTest, ConnectCarriesDesiredAndAlternatives)
{
    net::ConnectRequest request;
    request.client_name = "pc";
    request.capabilities = net::capability::kOpus;
    request.desired.codec = 2; // Opus（线上值 = 枚举 +1）
    request.desired.encoding = 1;
    request.desired.sample_rate = 48000;
    request.desired.channels = 2;
    request.desired.packet_us = 5000;
    request.desired.opus_bitrate_kbps = 64;
    request.acceptable.push_back(request.desired);
    request.acceptable.back().packet_us = 10000;
    request.max_datagram_bytes = 1400;

    const auto wire = net::encode_message(request);
    const auto frame = net::split_frame(view(wire));
    ASSERT_TRUE(frame.has_value());
    net::ConnectRequest decoded;
    ASSERT_TRUE(net::decode_message(frame->body, decoded));
    EXPECT_EQ(decoded.desired, request.desired);
    ASSERT_EQ(decoded.acceptable.size(), 1u);
    EXPECT_EQ(decoded.acceptable[0].packet_us, 10000u);
    EXPECT_EQ(decoded.max_datagram_bytes, 1400u);
}

TEST(ControlProtocolTest, ConnectAckCarriesTheStreamTheServerDecided)
{
    net::ConnectAck ack;
    ack.status = net::StatusCode::Ok;
    ack.session_id = 7;
    ack.udp_port = 50000;
    ack.format = aqua::audio::AudioFormat { aqua::audio::AudioEncoding::PCM_F32LE, 2, 48000 };
    ack.frame_count = 96;
    ack.codec = 0;
    ack.stream_id = 3;
    ack.ssrc = 0xAABBCCDDu;
    ack.packet_us = 2000;
    ack.server_can = { "pcm: any rate", "opus: 48000 Hz" };

    const auto wire = net::encode_message(ack);
    const auto frame = net::split_frame(view(wire));
    ASSERT_TRUE(frame.has_value());
    net::ConnectAck decoded;
    ASSERT_TRUE(net::decode_message(frame->body, decoded));
    EXPECT_EQ(decoded.stream_id, 3u);
    EXPECT_EQ(decoded.ssrc, 0xAABBCCDDu);
    EXPECT_EQ(decoded.packet_us, 2000u);
    EXPECT_EQ(decoded.reject_reason, 0u);
    ASSERT_EQ(decoded.server_can.size(), 2u);
    EXPECT_EQ(decoded.server_can[0], "pcm: any rate");
}

TEST(ControlProtocolTest, ConnectAckCarriesARejectionAndWhatTheServerCanDo)
{
    net::ConnectAck ack;
    ack.status = net::StatusCode::InvalidArgument;
    ack.reject_reason = static_cast<std::uint8_t>(aqua::net::StreamReject::PacketDurationUnsupported);
    ack.detail = "opus accepts 2.5/5/10/20/40/60 ms";
    ack.server_can = { "opus: 2.5/5/10/20/40/60 ms" };

    const auto wire = net::encode_message(ack);
    const auto frame = net::split_frame(view(wire));
    ASSERT_TRUE(frame.has_value());
    net::ConnectAck decoded;
    ASSERT_TRUE(net::decode_message(frame->body, decoded));
    EXPECT_EQ(decoded.status, net::StatusCode::InvalidArgument);
    EXPECT_EQ(decoded.reject_reason,
        static_cast<std::uint8_t>(aqua::net::StreamReject::PacketDurationUnsupported));
    EXPECT_EQ(decoded.detail, "opus accepts 2.5/5/10/20/40/60 ms");
    ASSERT_EQ(decoded.server_can.size(), 1u);
}

// 线上的 codec 字段是"枚举 +1"，0 留给"不指定"。这条用例把它钉死：
// 一旦有人把 PCM 写成 0，"我要 PCM"就会退化成"我不表态"——服务端跑 Opus 时
// 客户端会静默拿到 Opus，而它明明要的是 PCM。
TEST(ControlProtocolTest, CodecOnTheWireIsEnumPlusOneSoZeroMeansUnspecified)
{
    net::ConnectRequest request;
    request.client_name = "c";
    for (std::uint8_t wire_codec : { std::uint8_t { 1 }, std::uint8_t { 2 } }) {
        request.desired.codec = wire_codec;
        const auto wire = net::encode_message(request);
        const auto frame = net::split_frame(view(wire));
        ASSERT_TRUE(frame.has_value());
        net::ConnectRequest decoded;
        ASSERT_TRUE(net::decode_message(frame->body, decoded));
        EXPECT_EQ(decoded.desired.codec, wire_codec) << "线上值必须原样往返（1=PCM、2=Opus）";
    }
    // 全零 = 不指定（服务端按自己的会话配置决定）。
    request.desired = net::WireStreamKey { };
    const auto wire = net::encode_message(request);
    const auto frame = net::split_frame(view(wire));
    ASSERT_TRUE(frame.has_value());
    net::ConnectRequest decoded;
    ASSERT_TRUE(net::decode_message(frame->body, decoded));
    EXPECT_EQ(decoded.desired.codec, 0u);
}

} // namespace
