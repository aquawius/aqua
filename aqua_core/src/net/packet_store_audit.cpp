#include "aqua/net/packet_store_audit.h"

#include <algorithm>
#include <new>

namespace aqua::net {

namespace {

bool payload_equal(std::span<const std::byte> a, std::span<const std::byte> b) noexcept
{
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin());
}

} // namespace

PacketStoreAudit::PacketStoreAudit(std::unique_ptr<PacketStore> store) noexcept
    : store_(std::move(store))
{
}

PacketStoreAudit::~PacketStoreAudit() = default;

std::expected<std::unique_ptr<PacketStoreAudit>, PacketStoreCreateError>
PacketStoreAudit::create(std::size_t capacity_slots) noexcept
{
    auto store = PacketStore::create(capacity_slots);
    if (!store) {
        return std::unexpected(store.error());
    }
    try {
        return std::unique_ptr<PacketStoreAudit>(new PacketStoreAudit(std::move(*store)));
    } catch (const std::bad_alloc&) {
        return std::unexpected(PacketStoreCreateError::AllocationFailed);
    }
}

// 对齐期望序号并比较：先向前跳过空洞，再比对目标包。
// 返回 false 表示"这一包没有被比较"（洞、或者取回的不是 Packet）。
bool PacketStoreAudit::pull_and_compare(std::uint64_t expected,
    std::span<const std::byte> expected_payload, std::uint8_t expected_payload_type) noexcept
{
    const bool wants_marker = expected_payload_type == kRtpPayloadTypeTimelineMarker;

    // 洞里可能有更早的乱序包被 store 保存着：取到就计数，但不比较字节，
    // 因为到达时的原始字节已经不在手里了。
    while (expected_ < expected) {
        const auto result = store_->pull(expected_);
        if (result.kind != PacketStorePullKind::Missing) {
            out_of_order_.fetch_add(1, std::memory_order_relaxed);
        }
        else {
            holes_.fetch_add(1, std::memory_order_relaxed);
        }
        ++expected_;
    }

    const auto result = store_->pull(expected_);
    ++expected_;
    if (result.kind == PacketStorePullKind::Missing) {
        holes_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    const bool got_marker = result.kind == PacketStorePullKind::TimelineMarker;
    if (got_marker != wants_marker) {
        kind_mismatch_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (result.packet.extended_sequence != expected) {
        // store 交付的包序号与请求的不一致 —— 槽复用错误会以这个形式出现。
        mismatch_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!payload_equal(result.packet.payload(), expected_payload)) {
        mismatch_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    if (wants_marker) {
        markers_verified_.fetch_add(1, std::memory_order_relaxed);
    }
    else {
        verified_.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
}

void PacketStoreAudit::observe(std::uint16_t raw_sequence, std::uint8_t payload_type,
    std::span<const std::byte> payload, std::uint64_t transport_extended_sequence,
    std::uint64_t arrival_ns) noexcept
{
    pushes_.fetch_add(1, std::memory_order_relaxed);

    PacketStoreInput input;
    input.raw_sequence = raw_sequence;
    input.payload_type = payload_type;
    input.payload = payload;
    input.arrival_ns = arrival_ns;
    // timestamp/ssrc 不在这一层对账的范围内：这里验证的是序号落点、payload
    // 归属和分类，不是 RTP 头字段的保真度。

    std::uint64_t extended = 0;
    const auto pushed = store_->push(input, extended);

    if (extended != 0 && extended != transport_extended_sequence) {
        extension_mismatch_.fetch_add(1, std::memory_order_relaxed);
    }

    switch (pushed) {
    case PacketStorePushResult::Accepted:
        accepted_.fetch_add(1, std::memory_order_relaxed);
        break;
    case PacketStorePushResult::Duplicate:
        duplicate_.fetch_add(1, std::memory_order_relaxed);
        return; // 重复包不进比对队列，store 里那一份已经验过或待验
    case PacketStorePushResult::Late:
        late_.fetch_add(1, std::memory_order_relaxed);
        return;
    case PacketStorePushResult::OutOfWindow:
        out_of_window_.fetch_add(1, std::memory_order_relaxed);
        return;
    case PacketStorePushResult::Invalid:
        invalid_.fetch_add(1, std::memory_order_relaxed);
        return;
    case PacketStorePushResult::Oversize:
        oversize_.fetch_add(1, std::memory_order_relaxed);
        return;
    case PacketStorePushResult::SlotConflict:
        slot_conflict_.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    if (!have_expected_) {
        expected_ = extended;
        have_expected_ = true;
    }
    (void)pull_and_compare(extended, payload, payload_type);
}

PacketStoreAuditStats PacketStoreAudit::take() noexcept
{
    PacketStoreAuditStats stats;
    stats.pushes = pushes_.exchange(0, std::memory_order_relaxed);
    stats.verified = verified_.exchange(0, std::memory_order_relaxed);
    stats.mismatch = mismatch_.exchange(0, std::memory_order_relaxed);
    stats.out_of_order = out_of_order_.exchange(0, std::memory_order_relaxed);
    stats.holes = holes_.exchange(0, std::memory_order_relaxed);
    stats.extension_mismatch = extension_mismatch_.exchange(0, std::memory_order_relaxed);
    stats.accepted = accepted_.exchange(0, std::memory_order_relaxed);
    stats.duplicate = duplicate_.exchange(0, std::memory_order_relaxed);
    stats.late = late_.exchange(0, std::memory_order_relaxed);
    stats.out_of_window = out_of_window_.exchange(0, std::memory_order_relaxed);
    stats.invalid = invalid_.exchange(0, std::memory_order_relaxed);
    stats.oversize = oversize_.exchange(0, std::memory_order_relaxed);
    stats.slot_conflict = slot_conflict_.exchange(0, std::memory_order_relaxed);
    stats.markers_verified = markers_verified_.exchange(0, std::memory_order_relaxed);
    stats.kind_mismatch = kind_mismatch_.exchange(0, std::memory_order_relaxed);
    return stats;
}

} // namespace aqua::net
