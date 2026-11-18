#ifndef AQUA_NET_PACKET_STORE_AUDIT_H
#define AQUA_NET_PACKET_STORE_AUDIT_H

// 影子对账：让 PacketStore 跑在真实接收流量旁边，但**不接管播放**。
//
// 目的不是"再实现一遍 JB"，而是回答 P1 必须先回答的问题：把存储换成
// PacketStore 之后，包的序号落点、payload 归属、乱序/重复分类和 marker
// 语义是否与今天观察到的一致。因此这里只做三件事：
//
//   1. 把每个到达的包交给 store（push），记录它被归为哪一类；
//   2. 用 store 自己算出的落点与传输层给出的扩展序号对账（两者必须相等）；
//   3. 按递增的期望序号 pull，把取回的 payload 与到达时的原始字节逐字节比较。
//
// 第 3 步只在"这个包就是期望的下一个"时做逐字节比较。乱序到达、或者中间有
// 洞时，它会向前推进并按洞计数——那样无法再拿回原始字节，所以只计数、不比较。
// 这是刻意的：对账要如实报告"验证了多少、跨过了多少"，而不是假装全都比过。
//
// 该组件只用于开启的调试/验收会话；默认关闭，不影响播放路径的任何决定。

#include "aqua/net/packet_store.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>

namespace aqua::net {

struct PacketStoreAuditStats {
    std::uint64_t pushes = 0;
    // 逐字节比对通过 / 失败的包数。失败即 store 交付的内容与到达内容不符。
    std::uint64_t verified = 0;
    std::uint64_t mismatch = 0;
    // 向前推进期望序号时，**意外**在洞里发现了已存的包。立即对账的模型下正常应为 0；
    // 非 0 说明 store 把包放进了它不该在的位置。
    std::uint64_t out_of_order = 0;
    // 向前推进时跨过的空洞数（该序号从未被 store 接受）。
    std::uint64_t holes = 0;
    // 落点与传输层给出的扩展序号不一致的次数。
    std::uint64_t extension_mismatch = 0;
    // push 的分类分布。
    std::uint64_t accepted = 0;
    // 立即对账会把每个 Accepted 的包当场取走，所以 Duplicate 在正常流量下恒为 0；
    // 重传包到达时通常已落到 floor 之后，会被归为 Late。
    std::uint64_t duplicate = 0;
    std::uint64_t late = 0;
    std::uint64_t out_of_window = 0;
    std::uint64_t invalid = 0;
    std::uint64_t oversize = 0;
    std::uint64_t slot_conflict = 0;
    // marker：零负载包取回时必须仍是 TimelineMarker。
    std::uint64_t markers_verified = 0;
    // marker 被识别成普通包或普通包被识别成 marker 的次数。
    std::uint64_t kind_mismatch = 0;
};

// 单生产者（接收线程）调用 observe()，诊断线程调用 take()。
class PacketStoreAudit final {
public:
    PacketStoreAudit(const PacketStoreAudit&) = delete;
    PacketStoreAudit& operator=(const PacketStoreAudit&) = delete;
    PacketStoreAudit(PacketStoreAudit&&) = delete;
    PacketStoreAudit& operator=(PacketStoreAudit&&) = delete;
    ~PacketStoreAudit();

    [[nodiscard]] static std::expected<std::unique_ptr<PacketStoreAudit>, PacketStoreCreateError>
    create(std::size_t capacity_slots) noexcept;

    // transport_extended_sequence 是传输层自己扩展出的序号（UDP/TCP 都已经有），
    // 用来核对 store 的扩展结果与它一致。payload_type 决定 marker 还是音频。
    void observe(std::uint16_t raw_sequence, std::uint8_t payload_type,
        std::span<const std::byte> payload, std::uint64_t transport_extended_sequence,
        std::uint64_t arrival_ns) noexcept;

    // 窗口统计：读后清零。
    [[nodiscard]] PacketStoreAuditStats take() noexcept;

    [[nodiscard]] std::size_t capacity_slots() const noexcept { return store_->capacity_slots(); }

private:
    explicit PacketStoreAudit(std::unique_ptr<PacketStore> store) noexcept;

    [[nodiscard]] bool pull_and_compare(std::uint64_t expected,
        std::span<const std::byte> expected_payload, std::uint8_t expected_payload_type) noexcept;

    std::unique_ptr<PacketStore> store_;
    // P1 C6：pull 直拷调用方缓冲。对账用的 8KB 接收缓冲是对象成员（create() 时
    // 一次性堆分配），不在每次 pull 的栈上清零；observe 单线程串行使用。
    std::array<std::byte, config::UDP_AUDIO_MAX_FRAME_BYTES> pull_buffer_ {};
    // 单生产者私有状态：期望的下一个序号，以及是否已建立。
    std::uint64_t expected_ = 0;
    bool have_expected_ = false;

    std::atomic<std::uint64_t> pushes_ { 0 };
    std::atomic<std::uint64_t> verified_ { 0 };
    std::atomic<std::uint64_t> mismatch_ { 0 };
    std::atomic<std::uint64_t> out_of_order_ { 0 };
    std::atomic<std::uint64_t> holes_ { 0 };
    std::atomic<std::uint64_t> extension_mismatch_ { 0 };
    std::atomic<std::uint64_t> accepted_ { 0 };
    std::atomic<std::uint64_t> duplicate_ { 0 };
    std::atomic<std::uint64_t> late_ { 0 };
    std::atomic<std::uint64_t> out_of_window_ { 0 };
    std::atomic<std::uint64_t> invalid_ { 0 };
    std::atomic<std::uint64_t> oversize_ { 0 };
    std::atomic<std::uint64_t> slot_conflict_ { 0 };
    std::atomic<std::uint64_t> markers_verified_ { 0 };
    std::atomic<std::uint64_t> kind_mismatch_ { 0 };
};

} // namespace aqua::net

#endif // AQUA_NET_PACKET_STORE_AUDIT_H
