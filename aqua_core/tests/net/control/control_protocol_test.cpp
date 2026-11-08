#include "aqua/net/control/control_protocol.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace {

namespace control = aqua::control;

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
    const auto wire = control::encode_message(msg);
    const auto frame = control::split_frame(view(wire));
    if (!frame.has_value()) {
        return false;
    }
    return control::decode_message(frame->body, out);
}

} // namespace

// ---- 帧头 ----

TEST(ControlProtocolTest, FrameHeaderHasPinnedLittleEndianLayout)
{
    const Bytes body = to_bytes({ 0xAA, 0xBB });
    const auto wire = control::make_frame(control::MessageType::Keepalive, view(body));

    ASSERT_EQ(wire.size(), control::kFrameHeaderBytes + 2);
    EXPECT_EQ(wire[0], std::byte { 0x51 }); // magic 0x4151，小端
    EXPECT_EQ(wire[1], std::byte { 0x41 });
    EXPECT_EQ(wire[2], std::byte { control::kProtocolVersion });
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
    const auto wire = control::make_frame(control::MessageType::Connect, view(body));
    const auto frame = control::split_frame(view(wire));

    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(frame->type, control::MessageType::Connect);
    EXPECT_EQ(frame->version, control::kProtocolVersion);
    ASSERT_EQ(frame->body.size(), 3);
    EXPECT_EQ(frame->body[0], std::byte { 1 });
    EXPECT_EQ(frame->body[2], std::byte { 3 });
}

TEST(ControlProtocolTest, SplitFrameAcceptsEmptyBody)
{
    const auto wire = control::make_frame(control::MessageType::DisconnectAck, { });
    ASSERT_EQ(wire.size(), control::kFrameHeaderBytes);
    const auto frame = control::split_frame(view(wire));
    ASSERT_TRUE(frame.has_value());
    EXPECT_TRUE(frame->body.empty());
}

TEST(ControlProtocolTest, SplitFrameRejectsBadMagic)
{
    auto wire = control::make_frame(control::MessageType::Connect, { });
    wire[0] = std::byte { 0x00 };
    EXPECT_FALSE(control::split_frame(view(wire)).has_value());
}

TEST(ControlProtocolTest, SplitFrameRejectsBadVersion)
{
    auto wire = control::make_frame(control::MessageType::Connect, { });
    wire[2] = std::byte { 0x7F };
    EXPECT_FALSE(control::split_frame(view(wire)).has_value());
}

TEST(ControlProtocolTest, SplitFrameRejectsTruncatedAndPaddedDatagrams)
{
    auto wire = control::make_frame(control::MessageType::Keepalive, to_bytes({ 1, 2 }));
    wire.pop_back(); // 头声明 2 字节，实际只有 1
    EXPECT_FALSE(control::split_frame(view(wire)).has_value());

    wire = control::make_frame(control::MessageType::Keepalive, to_bytes({ 1, 2 }));
    wire.push_back(std::byte { 0 }); // 尾部多了 1 字节
    EXPECT_FALSE(control::split_frame(view(wire)).has_value());
}

TEST(ControlProtocolTest, SplitFrameRejectsOversizeBody)
{
    // 头部声明 4097 字节（超过 kMaxBodyBytes）：不分配、直接拒绝。
    Bytes wire(control::kFrameHeaderBytes, std::byte { 0 });
    wire[0] = std::byte { 0x51 };
    wire[1] = std::byte { 0x41 };
    wire[2] = std::byte { control::kProtocolVersion };
    wire[3] = std::byte { 0x01 };
    wire[4] = std::byte { 0x01 };
    wire[5] = std::byte { 0x10 }; // 0x1001 = 4097
    EXPECT_FALSE(control::split_frame(view(wire)).has_value());
}

TEST(ControlProtocolTest, SplitFrameKeepsUnknownTypeForCallerToReject)
{
    // 帧头合法但类型未知：split_frame 不替调用方决定（它要能回 Error），
    // 由 is_known_message_type 判定。
    auto wire = control::make_frame(control::MessageType::Connect, { });
    wire[3] = std::byte { 0x7E };
    const auto frame = control::split_frame(view(wire));
    ASSERT_TRUE(frame.has_value());
    EXPECT_FALSE(control::is_known_message_type(frame->type));
}

TEST(ControlProtocolTest, ParseHeaderReadsTypeAndBodyLength)
{
    const Bytes body = to_bytes({ 9, 8, 7, 6 });
    const auto wire = control::make_frame(control::MessageType::Keepalive, view(body));
    ASSERT_GE(wire.size(), control::kFrameHeaderBytes);
    const auto header = control::parse_header(
        std::span<const std::byte, control::kFrameHeaderBytes>(wire.data(), control::kFrameHeaderBytes));
    ASSERT_TRUE(header.has_value());
    EXPECT_EQ(header->type, control::MessageType::Keepalive);
    EXPECT_EQ(header->version, control::kProtocolVersion);
    EXPECT_EQ(header->body_len, 4u);
}

TEST(ControlProtocolTest, ParseHeaderRejectsBadMagicVersionAndOversizeLength)
{
    auto wire = control::make_frame(control::MessageType::Connect, { });
    ASSERT_EQ(wire.size(), control::kFrameHeaderBytes);

    auto header_of = [](const Bytes& w) {
        return control::parse_header(
            std::span<const std::byte, control::kFrameHeaderBytes>(w.data(), control::kFrameHeaderBytes));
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
    control::ConnectRequest request;
    request.client_name = "abc";
    request.capabilities = 0x00000005;

    const auto wire = control::encode_message(request);
    // 手算：8B 头 + [u16 len=3]["abc"] + [u32 caps=5]
    ASSERT_EQ(wire.size(), 8u + 2u + 3u + 4u);
    EXPECT_EQ(wire[3], std::byte { 0x01 }); // Connect
    EXPECT_EQ(wire[8], std::byte { 0x03 });
    EXPECT_EQ(wire[9], std::byte { 0x00 });
    EXPECT_EQ(wire[10], std::byte { 'a' });
    EXPECT_EQ(wire[13], std::byte { 0x05 });
    EXPECT_EQ(wire[16], std::byte { 0x00 });

    const auto frame = control::split_frame(view(wire));
    ASSERT_TRUE(frame.has_value());
    control::ConnectRequest decoded;
    ASSERT_TRUE(control::decode_message(frame->body, decoded));
    EXPECT_EQ(decoded.client_name, "abc");
    EXPECT_EQ(decoded.capabilities, 0x00000005u);
}

TEST(ControlProtocolTest, ConnectKeepsUnknownCapabilityBits)
{
    // 能力位前向兼容：新客户端报的未知位不得丢失（服务端自己 mask）。
    control::ConnectRequest request;
    request.client_name = "c";
    request.capabilities = 0x80000000u;

    control::ConnectRequest decoded;
    ASSERT_TRUE(round_trip(request, decoded));
    EXPECT_EQ(decoded.capabilities, 0x80000000u);
}

TEST(ControlProtocolTest, ConnectRejectsOverlongClientName)
{
    control::ConnectRequest request;
    request.client_name = std::string(control::kMaxClientNameBytes + 1, 'x');
    EXPECT_TRUE(control::encode_message(request).empty());
}

TEST(ControlProtocolTest, ConnectDecodeRejectsTrailingBytes)
{
    control::ConnectRequest request;
    request.client_name = "a";
    auto wire = control::encode_message(request);
    wire.push_back(std::byte { 0 });
    // 帧头长度不变 → split_frame 先拒绝；
    const auto frame = control::split_frame(view(wire));
    EXPECT_FALSE(frame.has_value());

    // 直接喂 body（含尾随字节）也必须拒绝。
    const Bytes body = to_bytes({ 0x01, 0x00, 'a', 0x00, 0x00, 0x00, 0x00, 0xFF });
    control::ConnectRequest decoded;
    EXPECT_FALSE(control::decode_message(view(body), decoded));
}

// ---- ConnectAck ----

TEST(ControlProtocolTest, ConnectAckRoundTripsHandshakeFields)
{
    control::ConnectAck ack;
    ack.status = control::StatusCode::Ok;
    ack.session_id = 0xDEADBEEF;
    ack.udp_port = 50000;
    ack.format = aqua::audio::AudioFormat { aqua::audio::AudioEncoding::PCM_F32LE, 2, 48000 };
    ack.frame_count = 175;
    ack.codec = 1; // Opus（仅验证字段透传，不代表已实现）
    ack.timeline_filler = true;

    control::ConnectAck decoded;
    ASSERT_TRUE(round_trip(ack, decoded));
    EXPECT_EQ(decoded.status, control::StatusCode::Ok);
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
    control::ConnectAck ack;
    ack.status = control::StatusCode::PreconditionFailed;
    ack.detail = "data plane unavailable";

    control::ConnectAck decoded;
    ASSERT_TRUE(round_trip(ack, decoded));
    EXPECT_EQ(decoded.status, control::StatusCode::PreconditionFailed);
    EXPECT_EQ(decoded.detail, "data plane unavailable");
    EXPECT_EQ(decoded.session_id, 0u);
}

TEST(ControlProtocolTest, ConnectAckEncodeRejectsOverlongDetail)
{
    control::ConnectAck ack;
    ack.detail = std::string(control::kMaxDetailBytes + 1, 'x');
    EXPECT_TRUE(control::encode_message(ack).empty());
}

TEST(ControlProtocolTest, ConnectAckDecodeRejectsUnknownEncoding)
{
    control::ConnectAck ack;
    ack.session_id = 1;
    ack.format = aqua::audio::AudioFormat { aqua::audio::AudioEncoding::PCM_S16LE, 2, 48000 };
    const auto wire = control::encode_message(ack);
    const auto frame = control::split_frame(view(wire));
    ASSERT_TRUE(frame.has_value());

    Bytes body(frame->body.begin(), frame->body.end());
    // body 布局：status(1) session(4) udp4(1) udp6(1) encoding(1) ...
    ASSERT_GE(body.size(), 8u);
    body[7] = std::byte { 0x7F };
    control::ConnectAck decoded;
    EXPECT_FALSE(control::decode_message(view(body), decoded));
}

// ---- Disconnect / Keepalive / Error ----

TEST(ControlProtocolTest, DisconnectRoundTrips)
{
    control::DisconnectRequest request;
    request.session_id = 0x12345678;
    control::DisconnectRequest decoded;
    ASSERT_TRUE(round_trip(request, decoded));
    EXPECT_EQ(decoded.session_id, 0x12345678u);

    control::DisconnectAck ack;
    ack.status = control::StatusCode::SessionNotFound;
    control::DisconnectAck decoded_ack;
    ASSERT_TRUE(round_trip(ack, decoded_ack));
    EXPECT_EQ(decoded_ack.status, control::StatusCode::SessionNotFound);
}

TEST(ControlProtocolTest, KeepaliveRoundTripsValidityFlag)
{
    control::KeepaliveRequest request;
    request.session_id = 42;
    control::KeepaliveRequest decoded;
    ASSERT_TRUE(round_trip(request, decoded));
    EXPECT_EQ(decoded.session_id, 42u);

    for (const bool valid : { true, false }) {
        control::KeepaliveAck ack;
        ack.status = control::StatusCode::Ok;
        ack.session_valid = valid;
        const auto wire = control::encode_message(ack);
        ASSERT_EQ(wire.size(), control::kFrameHeaderBytes + 2);
        control::KeepaliveAck decoded_ack;
        ASSERT_TRUE(round_trip(ack, decoded_ack));
        EXPECT_EQ(decoded_ack.session_valid, valid);
    }
}

TEST(ControlProtocolTest, ErrorMessageRoundTrips)
{
    control::ErrorMessage err;
    err.status = control::StatusCode::PreconditionFailed;
    err.detail = "family not served";
    control::ErrorMessage decoded;
    ASSERT_TRUE(round_trip(err, decoded));
    EXPECT_EQ(decoded.status, control::StatusCode::PreconditionFailed);
    EXPECT_EQ(decoded.detail, "family not served");
}

TEST(ControlProtocolTest, DecodeRejectsUnknownStatusAndTruncatedBodies)
{
    control::DisconnectAck ack;
    const Bytes bad_status = to_bytes({ 0x7F });
    EXPECT_FALSE(control::decode_message(view(bad_status), ack));

    control::KeepaliveAck keepalive;
    EXPECT_FALSE(control::decode_message({ }, keepalive)); // 空 body
    const Bytes only_status = to_bytes({ 0x00 });
    EXPECT_FALSE(control::decode_message(view(only_status), keepalive)); // 缺 valid 位
}

namespace {

namespace control = aqua::control;
using control::decode_message;
using control::encode_message;
using control::kFrameHeaderBytes;
using control::MediaFrame;
using control::MediaReadyResponse;
using control::MediaSubscribeRequest;
using control::MessageType;
using control::parse_header;
using control::StatusCode;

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

} // namespace
