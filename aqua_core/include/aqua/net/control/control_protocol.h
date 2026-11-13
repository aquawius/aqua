#ifndef AQUA_NET_CONTROL_CONTROL_PROTOCOL_H
#define AQUA_NET_CONTROL_CONTROL_PROTOCOL_H

// 控制面 wire 协议（v2）：自有二进制协议，替代 gRPC / protobuf。
//
// 为什么不用 gRPC：vcpkg 在 30GB 的 CI runner 上构建 grpc 会把磁盘打满，而且控制面
// 只有三个请求/响应。协议自己写的好处是：无代码生成、可用小端定宽字段直接断言、
// 版本号是我们自己的、Android 交叉编译不再需要 grpc/abseil。
//
// 帧格式（全部小端、定宽）：
//   [0..1]  magic   = 0x4151 ('A''Q')
//   [2]     version = 2（v2 起 UDP 音频带分片头）
//   [3]     type    = MessageType
//   [4..7]  body_len（不含 8 字节帧头，上限 kMaxBodyBytes）
//   [8..]   body
// 字符串编码 = u16 长度 + UTF-8 字节（长度不含长度字段本身）。
//
// 连接模型：一个 TCP 连接承载一个客户端；**请求/响应严格交替**（发一条、收一条），
// 因此不需要消息 id、不支持服务端主动推送。连接断开 = 控制面死亡；会话存活由
// Keepalive（应用层）判定，与 UDP 数据面的 heartbeat 分层负责。
//
// 本文件是**纯编解码**：不做 IO、不认识 socket、不持有时钟。服务端/客户端实现见
// control_server.h / control_client.h。

#include "aqua/audio/audio_format.h"
#include "aqua/net/address/ip_family.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace aqua::net {

inline constexpr std::uint16_t kProtocolMagic = 0x4151; // 'A''Q'
inline constexpr std::uint8_t kProtocolVersion = 3;
inline constexpr std::size_t kFrameHeaderBytes = 8;
inline constexpr std::size_t kMaxBodyBytes = 4096;
inline constexpr std::size_t kMaxClientNameBytes = 128;
inline constexpr std::size_t kMaxAddressBytes = 64;
inline constexpr std::size_t kMaxDetailBytes = 256;
// 握手协商的上限：候选格式最多 4 个（desired + 3 个次选），能力清单最多 4 条。
inline constexpr std::size_t kMaxStreamCandidates = 4;
inline constexpr std::size_t kMaxServerCanEntries = 4;
inline constexpr std::size_t kMaxCapabilityEntryBytes = 96;

enum class MessageType : std::uint8_t {
    Invalid = 0,
    Connect = 1,
    ConnectAck = 2,
    Disconnect = 3,
    DisconnectAck = 4,
    Keepalive = 5,
    KeepaliveAck = 6,
    Error = 7,
    // ---- TCP 媒体通道（S8）----
    // MediaSubscribe：客户端在**第二条** TCP 连接（同一 tcp_port）上的首帧，
    //   声明自己属于哪个会话；之后这条连接只承载 Media 帧。
    // MediaReady：服务端确认订阅，并告知单帧上限（与 UDP 的 payload 预算同源）。
    // Media：服务端 → 客户端推送的媒体帧，body 就是与 UDP 完全相同的 RTP 帧字节
    //   （12 字节头 + payload，含 PT 96/97/98）。因此 NetworkFrame 的解析/语义
    //   在两种传输上完全一致，只有"送信的方式"不同。
    MediaSubscribe = 8,
    MediaReady = 9,
    Media = 10,
};

[[nodiscard]] constexpr const char* message_type_name(MessageType type) noexcept
{
    switch (type) {
    case MessageType::Connect:
        return "connect";
    case MessageType::ConnectAck:
        return "connect_ack";
    case MessageType::Disconnect:
        return "disconnect";
    case MessageType::DisconnectAck:
        return "disconnect_ack";
    case MessageType::Keepalive:
        return "keepalive";
    case MessageType::KeepaliveAck:
        return "keepalive_ack";
    case MessageType::Error:
        return "error";
    case MessageType::MediaSubscribe:
        return "media_subscribe";
    case MessageType::MediaReady:
        return "media_ready";
    case MessageType::Media:
        return "media";
    case MessageType::Invalid:
        break;
    }
    return "invalid";
}

[[nodiscard]] constexpr bool is_known_message_type(MessageType type) noexcept
{
    return type >= MessageType::Connect && type <= MessageType::Media;
}

// 失败的语义（成功恒为 Ok）。与旧的 gRPC StatusCode 一一对应，方便移植既有测试：
//   InvalidArgument    client_name 非法 / 消息无法解码
//   PreconditionFailed 客户端地址族未被数据面服务（族准入，INV-7）
//   SessionNotFound    Disconnect/Keepalive 指向不存在的 session（Disconnect 幂等，
//                      该状态只出现在 Keepalive 的 session_valid=false 语义里）
//   UnsupportedVersion 帧头版本不匹配
//   Internal           服务端内部错误（session id 空间耗尽等）
enum class StatusCode : std::uint8_t {
    Ok = 0,
    InvalidArgument = 1,
    PreconditionFailed = 2,
    SessionNotFound = 3,
    Internal = 4,
    // ⚠️ 目前**没有任何代码发出**这个状态：帧头版本不匹配时 parse_header 直接
    // 返回 nullopt，连接被关掉，对端看到的是"网络断了"而不是"版本不对"。
    // 要让它真的可发，需要让 parse_header 区分三种拒绝（magic / version / length），
    // 上层才能在版本错时回一条 Error 再关。在那之前，这里是保留值而非能力。
    UnsupportedVersion = 5,
};

[[nodiscard]] constexpr const char* status_code_name(StatusCode status) noexcept
{
    switch (status) {
    case StatusCode::Ok:
        return "ok";
    case StatusCode::InvalidArgument:
        return "invalid_argument";
    case StatusCode::PreconditionFailed:
        return "precondition_failed";
    case StatusCode::SessionNotFound:
        return "session_not_found";
    case StatusCode::Internal:
        return "internal";
    case StatusCode::UnsupportedVersion:
        return "unsupported_version";
    }
    return "unknown";
}

// 客户端能力位（ConnectRequest.capabilities）。服务端用它们裁剪下发的 StreamProfile，
// 保证"老客户端不会被新特性打到"（例如不发 PT=98 的时间线标记）。
namespace capability {
inline constexpr std::uint32_t kOpus = 1U << 0; // 能解 Opus 包
// 1U << 1 已退休：TCP 媒体通道已删除（音频恒走 UDP，TCP 只承载信令）。
// 位号保留不复用——旧客户端仍可能置这一位，复用会让它被误读成别的新能力。
inline constexpr std::uint32_t kTimelineMarkers = 1U << 2; // 能处理零负载时间线标记
inline constexpr std::uint32_t kKnownMask = kOpus | kTimelineMarkers;
} // namespace capability

// 握手用的流配置（wire 表示）。与 aqua::net::StreamKey 同构，但不引用它：
// control_protocol 是纯编解码，不应依赖 stream_table 的实现类型。
struct WireStreamKey {
    // audio::MediaCodecKind **+1**：0 表示"不指定"，因为 PCM 本身就是枚举的 0，
    // 直接写枚举值会让"我要 PCM"和"我不表态"变成同一个字节（那样一个 Opus 服务端
    // 会把明确要 PCM 的客户端当成没意见，然后给它 Opus）。
    std::uint8_t codec = 0;
    std::uint8_t encoding = 0; // audio::AudioEncoding
    std::uint32_t sample_rate = 0;
    std::uint32_t channels = 0;
    std::uint32_t packet_us = 0;
    std::uint32_t opus_bitrate_kbps = 0;

    [[nodiscard]] bool operator==(const WireStreamKey&) const = default;
};

struct ConnectRequest {
    std::string client_name;
    std::uint32_t capabilities = 0;
    // 按优先级排列：desired 必须成功，否则依次退让到 acceptable。
    // 旧客户端的这两个字段全零（= 什么都不要求），服务端按自己的默认值下发。
    WireStreamKey desired { };
    std::vector<WireStreamKey> acceptable;
    std::uint32_t max_datagram_bytes = 0; // 0 = 客户端不关心
};

// 握手成功的响应。**只带客户端推不出来的东西**（D9）：
//   - 数据面地址不在这里：客户端用控制连接的 remote_endpoint().address()；
//   - 数据面端口必须带：客户端无法推导服务端的 --udp-port。
// 数据面不可用（UDP 绑定失败）时服务端直接返回失败状态，不下发一个用不了的端点。
struct ConnectAck {
    StatusCode status { StatusCode::Ok };
    std::uint32_t session_id = 0;
    std::uint16_t udp_port = 0;
    audio::AudioFormat format;
    std::uint32_t frame_count = 0;
    // StreamProfile 的编码相关部分：codec 与"源静默用时间线标记"。
    // 客户端必须支持服务端选定的 codec，否则本次连接失败（不静默降级，D12）。
    std::uint8_t codec = 0; // audio::MediaCodecKind 的线上取值
    bool timeline_filler = false;
    std::string detail; // 仅失败时用于诊断（≤ kMaxDetailBytes）
    // ---- 协商结果（v3）----
    // 服务端唯一权威：stream_id/ssrc 由它分配，frame_count 与 packet_us 是**实际**值。
    std::uint32_t stream_id = 0;
    std::uint32_t ssrc = 0;
    std::uint32_t packet_us = 0;
    std::uint32_t opus_bitrate_kbps = 0; // 实际生效值（可能被钳位）
    // 拒绝原因（StreamReject 的线上值）；0 = 接受。
    std::uint8_t reject_reason = 0;
    // 服务端实际能提供的配置（拒绝时填写，供 GUI 让用户改）。
    std::vector<std::string> server_can;
};

// ---- TCP 媒体通道（S8）----

// 客户端在媒体连接上的第一帧：把自己绑定到握手拿到的 session_id。
struct MediaSubscribeRequest {
    std::uint32_t session_id = 0;
};

struct MediaReadyResponse {
    StatusCode status { StatusCode::Ok };
    // 服务端单帧上限（= 12 + UDP_AUDIO_PAYLOAD_BYTES）。客户端据此预分配读缓冲。
    std::uint16_t max_frame_bytes = 0;
    std::string detail; // 仅失败时用于诊断（≤ kMaxDetailBytes）
};

// 服务端下发的媒体帧：body 是完整 RTP 帧（与 UDP datagram 逐字节相同）。
// 不引入第二个帧格式——两种传输共用 NetworkFrame::decode()。
struct MediaFrame {
    std::vector<std::byte> frame;
};
struct DisconnectRequest {
    std::uint32_t session_id = 0;
};

struct DisconnectAck {
    StatusCode status { StatusCode::Ok };
};

struct KeepaliveRequest {
    std::uint32_t session_id = 0;
};

struct KeepaliveAck {
    StatusCode status { StatusCode::Ok };
    // false = 会话已被服务端清理，客户端应停止而不是重试。
    bool session_valid = false;
};

// 无法归属到任何请求的帧（版本不符、类型未知）的通用拒绝。
struct ErrorMessage {
    StatusCode status { StatusCode::Internal };
    std::string detail;
};

// ---- 帧 ----

// 帧头（已校验 magic / 版本）。
struct FrameHeader {
    MessageType type { MessageType::Invalid };
    std::uint8_t version = 0;
    std::uint32_t body_len = 0;
};

// 只解析 8 字节帧头：流式读取（TCP）必须"先读头、再读体"，而 split_frame 需要
// 整帧长度已知。magic / 版本 / 长度越界任一不符返回 nullopt。
[[nodiscard]] std::optional<FrameHeader> parse_header(
    std::span<const std::byte, kFrameHeaderBytes> header) noexcept;

// 把 body 包成完整帧（含 8 字节头）。body 超过 kMaxBodyBytes 时返回空。
[[nodiscard]] std::vector<std::byte> make_frame(MessageType type,
    std::span<const std::byte> body);

struct FrameView {
    MessageType type { MessageType::Invalid };
    std::uint8_t version = 0;
    std::span<const std::byte> body;
};

// 只做帧头校验与切分，不解释 body。magic / 版本 / 长度任一不符返回 nullopt。
[[nodiscard]] std::optional<FrameView> split_frame(std::span<const std::byte> wire) noexcept;

// ---- 消息编解码（encode 返回**完整帧**；decode 接收**body**）----
//
// decode 严格校验：字段不足、长度越界、枚举未知、尾部有多余字节都返回 false。
// 这是控制面唯一的输入边界，宁可拒绝也不做宽松解析。

[[nodiscard]] std::vector<std::byte> encode_message(const ConnectRequest& msg);
[[nodiscard]] bool decode_message(std::span<const std::byte> body, ConnectRequest& out);

[[nodiscard]] std::vector<std::byte> encode_message(const ConnectAck& msg);
[[nodiscard]] std::vector<std::byte> encode_message(const MediaSubscribeRequest& msg);
[[nodiscard]] std::vector<std::byte> encode_message(const MediaReadyResponse& msg);
[[nodiscard]] std::vector<std::byte> encode_message(const MediaFrame& msg);
[[nodiscard]] bool decode_message(std::span<const std::byte> body, ConnectAck& out);
[[nodiscard]] bool decode_message(std::span<const std::byte> body, MediaSubscribeRequest& out);
[[nodiscard]] bool decode_message(std::span<const std::byte> body, MediaReadyResponse& out);
[[nodiscard]] bool decode_message(std::span<const std::byte> body, MediaFrame& out);

[[nodiscard]] std::vector<std::byte> encode_message(const DisconnectRequest& msg);
[[nodiscard]] bool decode_message(std::span<const std::byte> body, DisconnectRequest& out);

[[nodiscard]] std::vector<std::byte> encode_message(const DisconnectAck& msg);
[[nodiscard]] bool decode_message(std::span<const std::byte> body, DisconnectAck& out);

[[nodiscard]] std::vector<std::byte> encode_message(const KeepaliveRequest& msg);
[[nodiscard]] bool decode_message(std::span<const std::byte> body, KeepaliveRequest& out);

[[nodiscard]] std::vector<std::byte> encode_message(const KeepaliveAck& msg);
[[nodiscard]] bool decode_message(std::span<const std::byte> body, KeepaliveAck& out);

[[nodiscard]] std::vector<std::byte> encode_message(const ErrorMessage& msg);
[[nodiscard]] bool decode_message(std::span<const std::byte> body, ErrorMessage& out);

// 该消息类型对应的帧类型（encode 用；对称于 decode 的模板选择）。
[[nodiscard]] constexpr MessageType message_type_of(const ConnectRequest&) noexcept
{
    return MessageType::Connect;
}
[[nodiscard]] constexpr MessageType message_type_of(const ConnectAck&) noexcept
{
    return MessageType::ConnectAck;
}
[[nodiscard]] constexpr MessageType message_type_of(const DisconnectRequest&) noexcept
{
    return MessageType::Disconnect;
}
[[nodiscard]] constexpr MessageType message_type_of(const DisconnectAck&) noexcept
{
    return MessageType::DisconnectAck;
}
[[nodiscard]] constexpr MessageType message_type_of(const KeepaliveRequest&) noexcept
{
    return MessageType::Keepalive;
}
[[nodiscard]] constexpr MessageType message_type_of(const KeepaliveAck&) noexcept
{
    return MessageType::KeepaliveAck;
}
[[nodiscard]] constexpr MessageType message_type_of(const MediaSubscribeRequest&) noexcept
{
    return MessageType::MediaSubscribe;
}

[[nodiscard]] constexpr MessageType message_type_of(const MediaReadyResponse&) noexcept
{
    return MessageType::MediaReady;
}

[[nodiscard]] constexpr MessageType message_type_of(const MediaFrame&) noexcept
{
    return MessageType::Media;
}

[[nodiscard]] constexpr MessageType message_type_of(const ErrorMessage&) noexcept
{
    return MessageType::Error;
}

} // namespace aqua::net

#endif // AQUA_NET_CONTROL_CONTROL_PROTOCOL_H
