#ifndef AQUA_NET_UDP_FRAME_ASSEMBLER_H
#define AQUA_NET_UDP_FRAME_ASSEMBLER_H

// 分片重组（V4 P2）。把同一帧的 1..N 个 datagram 拼回一帧，交给 PacketStore。
//
// 规则照 RTP：同一帧的所有分片共享 timestamp；seq 逐 datagram 递增；分片头给出
// frag_index / frag_count。重组键是 (ssrc, timestamp)。
//
// **分片偏移由下标决定**：第 i 个分片放在 i × kMaxFragmentPayloadBytes 处。这要求发送端
// 除最后一片外都发满 kMaxFragmentPayloadBytes——与 RTP payload format 的通行做法一致，
// 代价是分片头不必携带偏移量（省 2 字节/包）。
//
// **帧序号由 timestamp 派生**：frame_index = unwrap(timestamp) / frame_count。
// 不用"首分片的 seq"当帧号，因为丢一整帧会让 seq 跳 N，store 会把 1 个缺口数成 N 个；
// 而 timestamp 是媒体时间线，丢多少帧都算得准。
//
// 线程契约：单线程（收包 strand）。push()/expire() 无分配、无锁；返回的 payload 视图
// 指向本对象内部，下一次 push() 之前有效。

#include "aqua/net/udp/network_frame.h"

// WP-1.5a（#27）早戳测量门控（默认 0 = 生产路径逐位不变）。
#ifndef AQUA_ARRIVAL_EARLY_MEASURE
#define AQUA_ARRIVAL_EARLY_MEASURE 0
#endif

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace aqua::net {

struct FrameAssemblerConfig {
    // 会话的每帧 sample 数（F），由握手给出。用于把 timestamp 换成帧序号。
    std::uint32_t frame_count = 0;
    // 单帧 payload 上限（一帧可能跨多个 datagram）。必须 >= 一个 datagram 的 payload 预算。
    std::uint32_t max_frame_bytes = 0;
    // 未完成帧的存活时间：超过就丢掉并计一次丢帧。默认 max(20ms, 2 × packet_ms) 由调用方算。
    std::uint64_t timeout_ns = 20'000'000;
    // 同时允许的未完成帧数。分片在时间上紧邻，几帧就够；越小内存越省。
    std::uint32_t max_in_flight = 8;
};

struct AssembledFrame {
    std::uint64_t frame_index = 0; // unwrap(timestamp) / frame_count
    // P1.0a：relative exact media = ext_ts − base_timestamp_ext_（采样帧单位）。
    // frame_index = media_frame / F；余数是 P1.1a 采样级播放头要的 sub-slot。
    // 本阶段只存不用。F=0（未配置帧长）时退化为 ext_ts 本身，无 sub-slot 概念。
    std::uint64_t media_frame = 0;
    std::uint32_t timestamp = 0;
    std::uint32_t ssrc = 0;
    std::uint8_t payload_type = 0;
    std::uint64_t arrival_ns = 0; // 首片的到达时间
#if AQUA_ARRIVAL_EARLY_MEASURE
    // WP-1.5a：**末片**（补齐帧的那一片，按到达序）的 early_ns（IOCP dequeue
    // 早戳）。arrival_noise = current_arrival_ns − 本值（帧语义：current 在组装
    // 后取，对应末片到达；不能用首片/逐包戳，否则分片帧口径失真）。
    std::uint64_t last_early_ns = 0;
#endif
    std::span<const std::byte> payload; // 指向内部缓冲，下一次 push 前有效
};

class FrameAssembler final {
public:
    explicit FrameAssembler(const FrameAssemblerConfig& config);

    // 喂一个已解码的音频分片。整帧凑齐时返回它；否则返回 nullopt。
    // WP-1.5a 宏 ON：early_ns = 本片的 IOCP dequeue 早戳（仅诊断记录；默认 0
    // 保持旧调用点兼容）。宏 OFF 签名原样。
    [[nodiscard]] std::optional<AssembledFrame> push(
        const NetworkFrame& frame, std::uint64_t arrival_ns
#if AQUA_ARRIVAL_EARLY_MEASURE
        , std::uint64_t early_ns = 0
#endif
        ) noexcept;

    // 丢弃超时的未完成帧，返回丢弃的帧数（每个 = 一次真实丢帧）。
    [[nodiscard]] std::uint32_t expire(std::uint64_t now_ns) noexcept;

    // 诊断：累计丢弃的帧数 / 因缓冲不足而淘汰的帧数。
    [[nodiscard]] std::uint64_t timeout_dropped() const noexcept { return timeout_dropped_; }
    [[nodiscard]] std::uint64_t evicted() const noexcept { return evicted_; }
    [[nodiscard]] std::uint32_t in_flight() const noexcept { return in_flight_; }

private:
    struct Slot {
        bool used = false;
        std::uint32_t ssrc = 0;
        std::uint32_t timestamp = 0;
        std::uint8_t payload_type = 0;
        std::uint8_t expected = 0; // frag_count
        std::uint64_t first_arrival_ns = 0;
#if AQUA_ARRIVAL_EARLY_MEASURE
        // WP-1.5a：每收到一个新分片就覆盖为本片 early_ns；帧补齐时即"末片戳"。
        std::uint64_t last_early_ns = 0;
#endif
        std::uint32_t received = 0; // 已收到的分片数
        std::uint32_t payload_bytes = 0;
        std::array<std::uint64_t, 4> mask { }; // 256 位分片位图
        std::vector<std::byte> data;
    };

    [[nodiscard]] Slot* find_or_allocate(std::uint32_t ssrc, std::uint32_t timestamp) noexcept;
    [[nodiscard]] bool mark_received(Slot& slot, std::uint8_t index) noexcept;
    void clear(Slot& slot) noexcept;
    // 帧位置：frame_index（量化到槽）+ media_frame（relative exact，余数=sub-slot）。
    struct FramePosition {
        std::uint64_t frame_index = 0;
        std::uint64_t media_frame = 0;
    };
    // nullopt = 这一帧早于本流已交付的首帧（陈旧/乱序），不应上交。
    [[nodiscard]] std::optional<FramePosition> frame_position_for(std::uint32_t timestamp) noexcept;

    FrameAssemblerConfig config_;
    std::vector<Slot> slots_;
    std::uint32_t in_flight_ = 0;
    std::uint64_t timeout_dropped_ = 0;
    std::uint64_t evicted_ = 0;
    // 上次成功重组的 timestamp，用于 32 位回绕展开。
    std::optional<std::uint64_t> last_timestamp_ext_;
    // 首个帧的扩展 timestamp（帧序号的基准）。必须减掉它再用 F 除：RTP timestamp
    // 起点是随机的，直接 t / F 会因为余数而把连续几帧映射到同一个下标。
    std::optional<std::uint64_t> base_timestamp_ext_;
};

} // namespace aqua::net

#endif // AQUA_NET_UDP_FRAME_ASSEMBLER_H
