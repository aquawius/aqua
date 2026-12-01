#ifndef AQUA_NET_UDP_NETWORK_FRAME_H
#define AQUA_NET_UDP_NETWORK_FRAME_H

// NetworkFrame：UDP 数据面统一的 wire 帧（Audio / Heartbeat / HeartbeatAck）。
//
// client→server 只有一种包：Heartbeat（association 建立 + NAT/endpoint 续命，
// 同一包型；server 按 session 状态区分：Created→建立并回 ACK，Connected→只刷新）。
// 建连是 server 端状态机的一次性跃迁，不是第二种包类型。
//
// 三层类型边界（audio 域 → net 域）：
//   AudioBlock   (audio 域，capture 产出)    —— 变长纯 PCM 块
//   AudioFrame   (audio 域，packetizer 产出) —— 定长帧（sequence + frame_count + data）
//   NetworkFrame (net 域)                   —— AudioFrame 打上网络包头后的 wire 帧
//
// Audio wire 布局（RTP 12-byte header，大端序，RFC 3550 §5.1）：
//   [0]         V=2, P/X/CC=0               (0x80)
//   [1]         M=0, PT                     (PT=96 PCM-LE；M 恒 0，置位即非法)
//   [2..3]      sequence           (u16 BE) 包排序/乱序/丢包检测专用
//   [4..7]      timestamp          (u32 BE) 媒体时钟，单位=会话采样率
//   [8..11]     SSRC               (u32 BE) 发送流随机 ID
//   [12]        frag_index      (u8)          本 datagram 在该帧内的下标（0 起）
//   [13]        frag_count      (u8)          该帧被拆成几个 datagram（>=1；单分片为 (0,1)）
//   [14..]     payload                        该帧 payload 的一个分片（<= UDP_AUDIO_PAYLOAD_BYTES）
//
// 分片：一个音频帧允许超过一个 datagram。规则照 RTP 的做法——**seq 逐 datagram +1**，
// 同帧的所有分片共享 timestamp，接收端按 (ssrc, timestamp) 重组。这样"一包多长"由音频域决定，
// 而"一个 datagram 多大"由网络域决定，两者不再互相绑架。
// Heartbeat/HeartbeatAck wire 布局（5-byte，小端；控制面包沿用既有 convention）：
//   [0]         type              (1B) PacketType
//   [1..4]      session_id (u32 LE) Connect 下发的 session id
//
// 说明：
// - wire sequence 是 16-bit（回绕由接收端按 RFC 3550 附录 A 展开成 u64 extended
//   sequence；JB 内部一律 u64，不感知回绕）；timestamp 是 media timeline，
//   sequence 只做 ordering——二者职责分离，timestamp 不做单调/连续性判定。
// - SSRC 由 server 每 run 随机生成；client 钉住首包 SSRC（learned_peer_endpoint 同模型），
//   不等即丢（计入 malformed）。
// - `F`（每 AudioFrame 的 sample frame 数）由控制面下发、不进包。
// - M 恒 0：不断流语义，不用 M 位做任何带外信令。

#include "aqua/config/network_config.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace aqua::net {

enum class PacketType : std::uint8_t {
    Invalid = 0,
    Heartbeat = 1,
    HeartbeatAck = 2,
    Audio = 3,
};

// RTP 音频负载类型（动态区）：96 = PCM-LE 裸流；97 预留给 Opus。
inline constexpr std::uint8_t kRtpPayloadTypePcm = 96;
// 97 = Opus 编码包（变长：媒体时长恒为 F，字节数由 codec 决定）。
inline constexpr std::uint8_t kRtpPayloadTypeOpus = 97;
// 98 = 时钟 marker：零负载，只携带媒体时钟位置（timestamp）。源跳变/静默时由
// dispatch 发出，告诉接收端"源时钟走到这里、此处无音频内容"。它**不占内容 seq
// 空间**：接收端把它当时钟注解路由，不进 PacketStore、不喂抖动估计。
inline constexpr std::uint8_t kRtpPayloadTypeClockMarker = 98;

inline constexpr std::size_t kPacketTypeBytes = 1;
inline constexpr std::size_t kRtpHeaderBytes = aqua::config::RTP_HEADER_BYTES;
inline constexpr std::size_t kRtpSequenceOffset = 2;
inline constexpr std::size_t kRtpTimestampOffset = 4;
inline constexpr std::size_t kRtpSsrcOffset = 8;
// 分片头：2 字节，恒存在（单分片为 (0,1)），保证解析路径唯一。
inline constexpr std::size_t kFragmentHeaderBytes = aqua::config::AUDIO_FRAGMENT_HEADER_BYTES;
inline constexpr std::size_t kAudioHeaderBytes = kRtpHeaderBytes + kFragmentHeaderBytes;
inline constexpr std::size_t kFragmentIndexOffset = kRtpHeaderBytes;
inline constexpr std::size_t kFragmentCountOffset = kRtpHeaderBytes + 1;
inline constexpr std::size_t kRtpPayloadOffset = kAudioHeaderBytes;
inline constexpr std::size_t kHeartbeatPacketBytes = 1 + sizeof(std::uint32_t); // 5
inline constexpr std::size_t kHeartbeatSessionIdOffset = 1;
// RTP/分片头尺寸的唯一来源是 config/network_config.h；与 UDP_MAX_DATAGRAM_BYTES
// 的推导共用同一组常量，不再维护第二份数字。

// 「单个 datagram 不触发 IP 分片」不变量，锁死 UDP_AUDIO_PAYLOAD_BYTES 的推导
// （network_config.h 里的 1500 − 40(IPv6) − 8(UDP) − 12(RTP) = 1440，再让 40B
// 隧道/封装余量 = 1400）。音频帧本身可以跨多个 datagram（分片头见上），但每个
// datagram 必须装得进路径 MTU——IP 层分片在实时路径上要付一个额外的重组往返，
// 且丢任一片就丢整个 datagram。写成 static_assert 后，加 CSRC/扩展头或改 payload
// 预算会直接编译失败。kHeartbeatPacketBytes 也一并锁住（心跳走同一 socket）。
inline constexpr std::size_t kMaxIpDatagramBytes = 1500;
inline constexpr std::size_t kIpv6HeaderBytes = 40;
inline constexpr std::size_t kUdpHeaderBytes = 8;
static_assert(kAudioHeaderBytes + aqua::config::UDP_AUDIO_PAYLOAD_BYTES + kUdpHeaderBytes
            + kIpv6HeaderBytes
        <= kMaxIpDatagramBytes,
    "UDP audio payload + RTP/UDP/IPv6 headers exceed the path MTU: audio datagrams would be fragmented");
static_assert(kPacketTypeBytes + kHeartbeatSessionIdOffset + sizeof(std::uint32_t)
            + kUdpHeaderBytes + kIpv6HeaderBytes
        <= kMaxIpDatagramBytes,
    "heartbeat datagram exceeds the path MTU");

// wire 16-bit sequence → u64 extended sequence（RFC 3550 附录 A）。
// last_ext 无值 = 首包，直接采用 raw；否则按 0x8000 半窗判定回绕/乱序。
// 纯函数，收包 strand 外也可独立单测。
//
// 第三分支的 `base >= 0x10000` 是**有意的保守取舍**，不是缺陷：
// 单凭 16 位 raw 值无法区分"大幅前跳"与"倒退超过半窗的迟到包"——这是 RFC 3550
// 附录 A 本身的歧义，只有在扩展序列已经跨过一个周期（base 含 0x10000 位）时，
// 周期数信息才存在、才能判为上一周期的包。base < 0x10000（扩展序列还在第一个
// 周期内）时该信息不存在，此时选择**按前跳处理**：把一个真正的迟到包误判成
// 大 gap，代价只是诊断计数虚高一次；反过来（误判为迟到而丢弃）会丢掉真实音频。
// 方向选错代价不对称，所以固定选保守的一侧。
//
// 现实可达性：误判要求"扩展序列尚在第一个 65536 周期内 + 收到一个倒退超半窗
// （>32768 包）的包"。首个周期内服务端根本不存在"上一周期"的包，要构造该场景
// 需要 >32768 个包的延迟（远超任何局域网重排深度）。已知代价是入会初期可能
// 一次虚假的 gap 计数（udp_client 与 jitter_estimator 各一对计数器），JB 按
// sanity 拒绝陈旧包，放音不受影响。测试 network_frame_test.cpp 锁定该行为。
[[nodiscard]] inline std::uint64_t extend_rtp_sequence(
    std::optional<std::uint64_t> last_ext, std::uint16_t raw) noexcept
{
    if (!last_ext.has_value()) {
        return raw;
    }
    const std::uint64_t base = (*last_ext & ~std::uint64_t { 0xFFFF }) | raw;
    const std::uint16_t last_raw = static_cast<std::uint16_t>(*last_ext & 0xFFFF);
    if (raw < last_raw && static_cast<std::uint16_t>(last_raw - raw) > 0x8000) {
        return base + 0x10000; // 前向回绕
    }
    if (raw > last_raw && static_cast<std::uint16_t>(raw - last_raw) > 0x8000 && base >= 0x10000) {
        return base - 0x10000; // 回绕边界附近的迟到乱序
    }
    return base;
}

// UDP 数据面的一帧（值语义）。payload 是非拥有视图：
//   - 工厂构造时指向调用方传入的 AudioFrame.data，仅在 encode() 返回前有效；
//   - decode() 后指向传入 wire 缓冲内部，仅在 wire 存活期间有效。
class NetworkFrame {
public:
    // 工厂：构造各类型帧。
    // fragment_count = 1（默认）表示整帧装进一个 datagram；>1 时由调用方逐个下标构造。
    [[nodiscard]] static NetworkFrame audio(std::uint16_t sequence, std::uint32_t timestamp,
        std::uint32_t ssrc, std::span<const std::byte> payload,
        std::uint8_t payload_type = kRtpPayloadTypePcm,
        std::uint8_t fragment_index = 0, std::uint8_t fragment_count = 1);
    // 时钟 marker：零负载、单分片，timestamp = 源媒体时钟位置（已含 RTP offset）。
    // sequence 取跳变后的内容 seq（仅作注解，接收端不据此推进内容序号）。
    [[nodiscard]] static NetworkFrame clock_marker(std::uint16_t sequence,
        std::uint32_t timestamp, std::uint32_t ssrc);
    [[nodiscard]] static NetworkFrame heartbeat(std::uint32_t session_id);
    [[nodiscard]] static NetworkFrame heartbeat_ack(std::uint32_t session_id);

    // 编码为完整 wire datagram（拷贝 payload）。Invalid 帧返回空向量。
    [[nodiscard]] std::vector<std::byte> encode() const;

    // 从 wire datagram 解码；长度不足 / 版本-PT-M 非法返回 std::nullopt。
    [[nodiscard]] static std::optional<NetworkFrame> decode(std::span<const std::byte> wire) noexcept;

    [[nodiscard]] PacketType type() const noexcept { return type_; }
    // Audio 帧有效：RTP 包序号 / 时间戳 / SSRC / PT。
    [[nodiscard]] std::uint16_t rtp_sequence() const noexcept { return rtp_sequence_; }
    [[nodiscard]] std::uint32_t timestamp() const noexcept { return timestamp_; }
    [[nodiscard]] std::uint32_t ssrc() const noexcept { return ssrc_; }
    [[nodiscard]] std::uint8_t payload_type() const noexcept { return payload_type_; }
    // 时钟 marker（零负载时钟注解）：接收端据此把它从内容/估计路径分流出去。
    [[nodiscard]] bool is_clock_marker() const noexcept
    {
        return type_ == PacketType::Audio && payload_type_ == kRtpPayloadTypeClockMarker;
    }
    // Heartbeat/HeartbeatAck 帧有效：session id。
    [[nodiscard]] std::uint32_t session_id() const noexcept { return session_id_; }
    // Audio 帧有效：PCM payload（非拥有视图）。
    [[nodiscard]] std::span<const std::byte> payload() const noexcept { return payload_; }
    [[nodiscard]] std::uint8_t fragment_index() const noexcept { return fragment_index_; }
    [[nodiscard]] std::uint8_t fragment_count() const noexcept { return fragment_count_; }
    // 整帧是否已由这一个 datagram 完整承载。
    [[nodiscard]] bool is_whole_frame() const noexcept { return fragment_count_ == 1; }

private:
    NetworkFrame() = default;

    PacketType type_ = PacketType::Invalid;
    std::uint16_t rtp_sequence_ = 0;
    std::uint32_t timestamp_ = 0;
    std::uint32_t ssrc_ = 0;
    std::uint8_t payload_type_ = 0;
    std::uint32_t session_id_ = 0;
    std::span<const std::byte> payload_;
    std::uint8_t fragment_index_ = 0;
    std::uint8_t fragment_count_ = 1;
};

} // namespace aqua::net

#endif // AQUA_NET_UDP_NETWORK_FRAME_H
