#include "aqua/net/control/control_protocol.h"

#include <cstring>
#include <string_view>

namespace aqua::net {

namespace {

    // 小端定宽写出。不用 memcpy + 主机字节序：协议不依赖运行平台。
    class Writer final {
    public:
        void u8(std::uint8_t v) { buf_.push_back(static_cast<std::byte>(v)); }

        void u16(std::uint16_t v)
        {
            u8(static_cast<std::uint8_t>(v & 0xFF));
            u8(static_cast<std::uint8_t>((v >> 8) & 0xFF));
        }

        void u32(std::uint32_t v)
        {
            u8(static_cast<std::uint8_t>(v & 0xFF));
            u8(static_cast<std::uint8_t>((v >> 8) & 0xFF));
            u8(static_cast<std::uint8_t>((v >> 16) & 0xFF));
            u8(static_cast<std::uint8_t>((v >> 24) & 0xFF));
        }

        // 长度前缀 + 内容。超长时返回 false（调用方据此返回空帧）。
        [[nodiscard]] bool str(std::string_view s, std::size_t max_bytes)
        {
            if (s.size() > max_bytes || s.size() > 0xFFFF) {
                return false;
            }
            u16(static_cast<std::uint16_t>(s.size()));
            for (const char c : s) {
                u8(static_cast<std::uint8_t>(c));
            }
            return true;
        }

        // 原样追加（Media 帧的 body 就是 RTP 字节，不再包一层长度前缀）。
        void raw(std::span<const std::byte> bytes) noexcept
        {
            buf_.insert(buf_.end(), bytes.begin(), bytes.end());
        }

        [[nodiscard]] const std::vector<std::byte>& bytes() const noexcept { return buf_; }

    private:
        std::vector<std::byte> buf_;
    };

    // 严格小端读取：任何越界、长度超限、枚举未知都返回 false，且不修改 out。
    class Reader final {
    public:
        explicit Reader(std::span<const std::byte> body) noexcept
            : body_(body)
        {
        }

        [[nodiscard]] bool u8(std::uint8_t& out) noexcept
        {
            if (pos_ + 1 > body_.size()) {
                return false;
            }
            out = std::to_integer<std::uint8_t>(body_[pos_]);
            ++pos_;
            return true;
        }

        [[nodiscard]] bool u16(std::uint16_t& out) noexcept
        {
            std::uint8_t lo = 0;
            std::uint8_t hi = 0;
            if (!u8(lo) || !u8(hi)) {
                return false;
            }
            out = static_cast<std::uint16_t>(static_cast<std::uint16_t>(lo) | (static_cast<std::uint16_t>(hi) << 8));
            return true;
        }

        [[nodiscard]] bool u32(std::uint32_t& out) noexcept
        {
            std::uint8_t b[4] { };
            if (!u8(b[0]) || !u8(b[1]) || !u8(b[2]) || !u8(b[3])) {
                return false;
            }
            out = static_cast<std::uint32_t>(b[0]) | (static_cast<std::uint32_t>(b[1]) << 8)
                | (static_cast<std::uint32_t>(b[2]) << 16) | (static_cast<std::uint32_t>(b[3]) << 24);
            return true;
        }

        [[nodiscard]] bool str(std::string& out, std::size_t max_bytes)
        {
            std::uint16_t len = 0;
            if (!u16(len)) {
                return false;
            }
            if (len > max_bytes || pos_ + len > body_.size()) {
                return false;
            }
            out.assign(reinterpret_cast<const char*>(body_.data() + pos_), len);
            pos_ += len;
            return true;
        }

        // 取走剩余全部字节（Media 的 body 是裸帧）。
        [[nodiscard]] std::span<const std::byte> rest() noexcept
        {
            const auto out = body_.subspan(pos_);
            pos_ = body_.size();
            return out;
        }

        // 严格消费：尾部有多余字节说明两侧版本/字段不一致，拒绝。
        [[nodiscard]] bool empty() const noexcept { return pos_ == body_.size(); }

    private:
        std::span<const std::byte> body_;
        std::size_t pos_ = 0;
    };

    [[nodiscard]] bool write_format(Writer& w, const audio::AudioFormat& format)
    {
        if (format.channels > 0xFFFF) {
            return false; // 线上 channels 是 u16：越界即编码器/服务端配置错误
        }
        w.u8(static_cast<std::uint8_t>(std::to_underlying(format.encoding)));
        w.u16(static_cast<std::uint16_t>(format.channels));
        w.u32(format.sample_rate);
        return true;
    }

    [[nodiscard]] bool read_format(Reader& r, audio::AudioFormat& format) noexcept
    {
        std::uint8_t encoding = 0;
        std::uint16_t channels = 0;
        std::uint32_t sample_rate = 0;
        if (!r.u8(encoding) || !r.u16(channels) || !r.u32(sample_rate)) {
            return false;
        }
        if (encoding > static_cast<std::uint8_t>(audio::AudioEncoding::PCM_U8)) {
            return false;
        }
        format.encoding = static_cast<audio::AudioEncoding>(encoding);
        format.channels = channels;
        format.sample_rate = sample_rate;
        return true;
    }

    void write_status(Writer& w, StatusCode status) noexcept
    {
        w.u8(static_cast<std::uint8_t>(status));
    }

    [[nodiscard]] bool read_status(Reader& r, StatusCode& status) noexcept
    {
        std::uint8_t raw = 0;
        if (!r.u8(raw)) {
            return false;
        }
        if (raw > static_cast<std::uint8_t>(StatusCode::UnsupportedVersion)) {
            return false;
        }
        status = static_cast<StatusCode>(raw);
        return true;
    }

    [[nodiscard]] std::vector<std::byte> finish(MessageType type, const Writer& w,
        bool body_ok)
    {
        if (!body_ok) {
            return { };
        }
        return make_frame(type, w.bytes());
    }

} // namespace

std::vector<std::byte> make_frame(MessageType type, std::span<const std::byte> body)
{
    if (body.size() > kMaxBodyBytes) {
        return { };
    }
    std::vector<std::byte> wire(kFrameHeaderBytes + body.size());
    wire[0] = static_cast<std::byte>(kProtocolMagic & 0xFF);
    wire[1] = static_cast<std::byte>((kProtocolMagic >> 8) & 0xFF);
    wire[2] = static_cast<std::byte>(kProtocolVersion);
    wire[3] = static_cast<std::byte>(static_cast<std::uint8_t>(type));
    const auto len = static_cast<std::uint32_t>(body.size());
    wire[4] = static_cast<std::byte>(len & 0xFF);
    wire[5] = static_cast<std::byte>((len >> 8) & 0xFF);
    wire[6] = static_cast<std::byte>((len >> 16) & 0xFF);
    wire[7] = static_cast<std::byte>((len >> 24) & 0xFF);
    if (!body.empty()) {
        std::memcpy(wire.data() + kFrameHeaderBytes, body.data(), body.size());
    }
    return wire;
}

std::optional<FrameHeader> parse_header(
    std::span<const std::byte, kFrameHeaderBytes> header) noexcept
{
    const auto magic = static_cast<std::uint16_t>(
        std::to_integer<std::uint8_t>(header[0])
        | (std::to_integer<std::uint8_t>(header[1]) << 8));
    if (magic != kProtocolMagic) {
        return std::nullopt;
    }
    if (std::to_integer<std::uint8_t>(header[2]) != kProtocolVersion) {
        return std::nullopt;
    }
    const auto len = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(header[4]))
        | (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(header[5])) << 8)
        | (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(header[6])) << 16)
        | (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(header[7])) << 24);
    if (len > kMaxBodyBytes) {
        return std::nullopt;
    }
    FrameHeader parsed;
    parsed.type = static_cast<MessageType>(std::to_integer<std::uint8_t>(header[3]));
    parsed.version = std::to_integer<std::uint8_t>(header[2]);
    parsed.body_len = len;
    return parsed;
}

std::optional<FrameView> split_frame(std::span<const std::byte> wire) noexcept
{
    if (wire.size() < kFrameHeaderBytes) {
        return std::nullopt;
    }
    const auto header = parse_header(
        std::span<const std::byte, kFrameHeaderBytes>(wire.data(), kFrameHeaderBytes));
    if (!header) {
        return std::nullopt;
    }
    if (wire.size() != kFrameHeaderBytes + header->body_len) {
        return std::nullopt;
    }
    FrameView view;
    view.type = header->type;
    view.version = header->version;
    view.body = wire.subspan(kFrameHeaderBytes);
    return view;
}

// ---- Connect ----

namespace {

    // WireStreamKey 的线格式：codec u8、encoding u8、rate u32、channels u32、packet_us u32、
    // opus kbps u32（固定 18 字节，顺序即协议）。
    void write_key(Writer& w, const WireStreamKey& key)
    {
        w.u8(key.codec);
        w.u8(key.encoding);
        w.u32(key.sample_rate);
        w.u32(key.channels);
        w.u32(key.packet_us);
        w.u32(key.opus_bitrate_kbps);
    }

    bool read_key(Reader& r, WireStreamKey& key)
    {
        return r.u8(key.codec) && r.u8(key.encoding) && r.u32(key.sample_rate)
            && r.u32(key.channels) && r.u32(key.packet_us) && r.u32(key.opus_bitrate_kbps);
    }

} // namespace

std::vector<std::byte> encode_message(const ConnectRequest& msg)
{
    Writer w;
    // 未知能力位照原样上线：能力位是**前向兼容**的，服务端只取自己认识的位
    // （capability::kKnownMask），不认识的位不得成为编码失败的理由。
    bool ok = w.str(msg.client_name, kMaxClientNameBytes);
    w.u32(msg.capabilities);
    // 协商字段（v3）：候选数量有上限，超出的部分不静默截断，而是编码失败。
    if (msg.acceptable.size() > kMaxStreamCandidates) {
        ok = false;
    }
    write_key(w, msg.desired);
    w.u8(static_cast<std::uint8_t>(
        std::min(msg.acceptable.size(), kMaxStreamCandidates)));
    for (std::size_t i = 0; i < msg.acceptable.size() && i < kMaxStreamCandidates; ++i) {
        write_key(w, msg.acceptable[i]);
    }
    w.u32(msg.max_datagram_bytes);
    return finish(message_type_of(msg), w, ok);
}

bool decode_message(std::span<const std::byte> body, ConnectRequest& out)
{
    Reader r(body);
    ConnectRequest msg;
    if (!r.str(msg.client_name, kMaxClientNameBytes) || !r.u32(msg.capabilities)) {
        return false;
    }
    std::uint8_t acceptable_count = 0;
    if (!read_key(r, msg.desired) || !r.u8(acceptable_count)) {
        return false;
    }
    if (acceptable_count > kMaxStreamCandidates) {
        return false;
    }
    msg.acceptable.resize(acceptable_count);
    for (auto& key : msg.acceptable) {
        if (!read_key(r, key)) {
            return false;
        }
    }
    if (!r.u32(msg.max_datagram_bytes) || !r.empty()) {
        return false;
    }
    out = std::move(msg);
    return true;
}

// ---- ConnectAck ----

std::vector<std::byte> encode_message(const ConnectAck& msg)
{
    Writer w;
    bool ok = true;
    write_status(w, msg.status);
    w.u32(msg.session_id);
    w.u16(msg.udp_port);
    ok = write_format(w, msg.format) && ok;
    w.u32(msg.frame_count);
    w.u8(msg.codec);
    w.u8(msg.timeline_filler ? 1 : 0);
    ok = w.str(msg.detail, kMaxDetailBytes) && ok;
    // 协商结果（v3）。
    w.u32(msg.stream_id);
    w.u32(msg.ssrc);
    w.u32(msg.packet_us);
    w.u32(msg.opus_bitrate_kbps);
    w.u8(msg.reject_reason);
    if (msg.server_can.size() > kMaxServerCanEntries) {
        ok = false;
    }
    w.u8(static_cast<std::uint8_t>(std::min(msg.server_can.size(), kMaxServerCanEntries)));
    for (std::size_t i = 0; i < msg.server_can.size() && i < kMaxServerCanEntries; ++i) {
        ok = w.str(msg.server_can[i], kMaxCapabilityEntryBytes) && ok;
    }
    return finish(message_type_of(msg), w, ok);
}

bool decode_message(std::span<const std::byte> body, ConnectAck& out)
{
    Reader r(body);
    ConnectAck msg;
    std::uint8_t filler = 0;
    if (!read_status(r, msg.status) || !r.u32(msg.session_id) || !r.u16(msg.udp_port)
        || !read_format(r, msg.format) || !r.u32(msg.frame_count) || !r.u8(msg.codec)
        || !r.u8(filler) || !r.str(msg.detail, kMaxDetailBytes)) {
        return false;
    }
    // 协商结果（v3）。
    std::uint8_t server_can_count = 0;
    if (!r.u32(msg.stream_id) || !r.u32(msg.ssrc) || !r.u32(msg.packet_us)
        || !r.u32(msg.opus_bitrate_kbps) || !r.u8(msg.reject_reason)
        || !r.u8(server_can_count) || server_can_count > kMaxServerCanEntries) {
        return false;
    }
    msg.server_can.resize(server_can_count);
    for (auto& entry : msg.server_can) {
        if (!r.str(entry, kMaxCapabilityEntryBytes)) {
            return false;
        }
    }
    if (!r.empty()) {
        return false;
    }
    msg.timeline_filler = filler != 0;
    out = std::move(msg);
    return true;
}

// ---- Disconnect ----

std::vector<std::byte> encode_message(const DisconnectRequest& msg)
{
    Writer w;
    w.u32(msg.session_id);
    return finish(message_type_of(msg), w, true);
}

bool decode_message(std::span<const std::byte> body, DisconnectRequest& out)
{
    Reader r(body);
    DisconnectRequest msg;
    if (!r.u32(msg.session_id) || !r.empty()) {
        return false;
    }
    out = msg;
    return true;
}

std::vector<std::byte> encode_message(const DisconnectAck& msg)
{
    Writer w;
    write_status(w, msg.status);
    return finish(message_type_of(msg), w, true);
}

bool decode_message(std::span<const std::byte> body, DisconnectAck& out)
{
    Reader r(body);
    DisconnectAck msg;
    if (!read_status(r, msg.status) || !r.empty()) {
        return false;
    }
    out = msg;
    return true;
}

// ---- Keepalive ----

std::vector<std::byte> encode_message(const KeepaliveRequest& msg)
{
    Writer w;
    w.u32(msg.session_id);
    return finish(message_type_of(msg), w, true);
}

bool decode_message(std::span<const std::byte> body, KeepaliveRequest& out)
{
    Reader r(body);
    KeepaliveRequest msg;
    if (!r.u32(msg.session_id) || !r.empty()) {
        return false;
    }
    out = msg;
    return true;
}

std::vector<std::byte> encode_message(const KeepaliveAck& msg)
{
    Writer w;
    write_status(w, msg.status);
    w.u8(msg.session_valid ? 1 : 0);
    return finish(message_type_of(msg), w, true);
}

bool decode_message(std::span<const std::byte> body, KeepaliveAck& out)
{
    Reader r(body);
    KeepaliveAck msg;
    std::uint8_t valid = 0;
    if (!read_status(r, msg.status) || !r.u8(valid) || !r.empty()) {
        return false;
    }
    msg.session_valid = valid != 0;
    out = msg;
    return true;
}

// ---- Error ----

std::vector<std::byte> encode_message(const ErrorMessage& msg)
{
    Writer w;
    write_status(w, msg.status);
    const bool ok = w.str(msg.detail, kMaxDetailBytes);
    return finish(message_type_of(msg), w, ok);
}

bool decode_message(std::span<const std::byte> body, ErrorMessage& out)
{
    Reader r(body);
    ErrorMessage msg;
    if (!read_status(r, msg.status) || !r.str(msg.detail, kMaxDetailBytes) || !r.empty()) {
        return false;
    }
    out = std::move(msg);
    return true;
}

// ---- TCP 媒体通道（S8）----

std::vector<std::byte> encode_message(const MediaSubscribeRequest& msg)
{
    Writer w;
    w.u32(msg.session_id);
    return finish(message_type_of(msg), w, true);
}

bool decode_message(std::span<const std::byte> body, MediaSubscribeRequest& out)
{
    Reader r(body);
    MediaSubscribeRequest msg;
    if (!r.u32(msg.session_id) || msg.session_id == 0 || !r.empty()) {
        return false;
    }
    out = msg;
    return true;
}

std::vector<std::byte> encode_message(const MediaReadyResponse& msg)
{
    Writer w;
    write_status(w, msg.status);
    w.u16(msg.max_frame_bytes);
    const bool ok = w.str(msg.detail, kMaxDetailBytes);
    return finish(message_type_of(msg), w, ok);
}

bool decode_message(std::span<const std::byte> body, MediaReadyResponse& out)
{
    Reader r(body);
    MediaReadyResponse msg;
    if (!read_status(r, msg.status) || !r.u16(msg.max_frame_bytes)
        || !r.str(msg.detail, kMaxDetailBytes) || !r.empty()) {
        return false;
    }
    out = std::move(msg);
    return true;
}

std::vector<std::byte> encode_message(const MediaFrame& msg)
{
    Writer w;
    w.raw(msg.frame);
    return finish(message_type_of(msg), w, !msg.frame.empty());
}

bool decode_message(std::span<const std::byte> body, MediaFrame& out)
{
    if (body.empty()) {
        return false; // 媒体帧不允许空 body（源静默由 PT=98 表达，而不是零字节）
    }
    MediaFrame msg;
    msg.frame.assign(body.begin(), body.end());
    out = std::move(msg);
    return true;
}
} // namespace aqua::net
