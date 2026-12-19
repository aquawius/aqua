#include "aqua/audio/playback/playout/packet_store.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>

namespace aqua::net {

PacketStore::PacketStore(std::size_t capacity_slots)
    : capacity_slots_(capacity_slots)
    , slots_(std::make_unique<Slot[]>(capacity_slots))
{
}

PacketStore::~PacketStore() = default;

std::expected<std::unique_ptr<PacketStore>, PacketStoreCreateError>
PacketStore::create(std::size_t capacity_slots) noexcept
{
    if (capacity_slots == 0) {
        return std::unexpected(PacketStoreCreateError::InvalidCapacity);
    }
    try {
        return std::unique_ptr<PacketStore>(new PacketStore(capacity_slots));
    } catch (const std::bad_alloc&) {
        return std::unexpected(PacketStoreCreateError::AllocationFailed);
    }
}

bool PacketStore::is_valid_payload(const PacketStoreInput& packet) const noexcept
{
    switch (packet.payload_type) {
    case kRtpPayloadTypePcm:
    case kRtpPayloadTypeOpus:
        return !packet.payload.empty();
    default:
        return false;
    }
}

PacketStorePushResult PacketStore::push(const PacketStoreInput& packet) noexcept
{
    std::uint64_t ignored = 0;
    return push(packet, ignored);
}

PacketStorePushResult PacketStore::push(const PacketStoreInput& packet,
    std::uint64_t& out_extended_sequence) noexcept
{
    out_extended_sequence = 0; // Invalid/Oversize 在算序号之前就返回，落点未知
    // 上限是**帧**上限而不是 MTU 预算：一帧可能来自多个 datagram 的重组。
    // 这里判错的表现很隐蔽——包全被拒、播放头永远起不来、一直播静音，
    // 而 wire 层计数（rx/af）看起来完全正常。
    if (packet.payload.size() > config::UDP_AUDIO_MAX_FRAME_BYTES) {
        return PacketStorePushResult::Oversize;
    }
    if (!is_valid_payload(packet)) {
        return PacketStorePushResult::Invalid;
    }

    // media_sequence 有值 → u64 直通作 extended（不走 extend_rtp_sequence，修
    // wrap）；否则退回 raw_sequence 的 u16 扩展路径（旧 controller 仍用）。
    const std::uint64_t extended_sequence = packet.media_sequence.has_value()
        ? *packet.media_sequence
        : extend_rtp_sequence(
              have_max_sequence_ ? std::optional<std::uint64_t> { max_extended_sequence_ }
                                 : std::nullopt,
              packet.raw_sequence);
    out_extended_sequence = extended_sequence;

    // Match the existing UDP/estimator policy: every syntactically valid
    // arrival can advance the extension reference, even when storage later
    // classifies it late or out of window. The helper's documented half-window
    // ambiguity is intentionally unchanged here.
    if (!have_max_sequence_ || extended_sequence > max_extended_sequence_) {
        max_extended_sequence_ = extended_sequence;
        have_max_sequence_ = true;
    }

    const bool have_floor = have_play_floor_.load(std::memory_order_acquire);
    const std::uint64_t floor = play_floor_.load(std::memory_order_acquire);
    if (have_floor) {
        if (extended_sequence < floor) {
            return PacketStorePushResult::Late;
        }
        if (extended_sequence - floor >= capacity_slots_) {
            return PacketStorePushResult::OutOfWindow;
        }
    } else if (have_preplayout_span_) {
        const auto low = std::min(preplayout_min_sequence_, extended_sequence);
        const auto high = std::max(preplayout_max_sequence_, extended_sequence);
        if (high - low >= capacity_slots_) {
            return PacketStorePushResult::OutOfWindow;
        }
    }

    Slot& slot = slots_[static_cast<std::size_t>(extended_sequence % capacity_slots_)];
    auto state = slot.state.load(std::memory_order_acquire);
    bool claimed = false;
    if (state == SlotState::Empty) {
        claimed = slot.state.compare_exchange_strong(state, SlotState::Writing,
            std::memory_order_acquire, std::memory_order_relaxed);
    } else if (state == SlotState::Ready) {
        // 重复包不能先把 Ready 改成 Writing：消费者若在此窄窗内 pull，会把
        // 仍然完好的原包当成 Missing 并推进 floor。Ready 的 metadata 已发布，
        // 同序号直接判重；不同序号才需要申请复用槽。
        if (slot.extended_sequence.load(std::memory_order_acquire) == extended_sequence) {
            return PacketStorePushResult::Duplicate;
        }
        if (!slot.state.compare_exchange_strong(state, SlotState::Writing,
                std::memory_order_acquire, std::memory_order_relaxed)) {
            return PacketStorePushResult::SlotConflict;
        }

        // A different packet may be retired only after the consumer has
        // advanced past it. Never overwrite a packet still inside the window.
        const bool floor_now_valid = have_play_floor_.load(std::memory_order_acquire);
        const std::uint64_t floor_now = play_floor_.load(std::memory_order_acquire);
        if (!floor_now_valid || slot.extended_sequence.load(std::memory_order_acquire) >= floor_now) {
            slot.state.store(SlotState::Ready, std::memory_order_release);
            return PacketStorePushResult::SlotConflict;
        }
        claimed = true;
    } else {
        return PacketStorePushResult::SlotConflict;
    }

    if (!claimed) {
        return PacketStorePushResult::SlotConflict;
    }

    slot.generation.fetch_add(1, std::memory_order_acq_rel);
    slot.raw_sequence.store(packet.raw_sequence, std::memory_order_relaxed);
    slot.extended_sequence.store(extended_sequence, std::memory_order_relaxed);
    slot.media_frame.store(packet.media_frame, std::memory_order_relaxed);
    slot.timestamp.store(packet.timestamp, std::memory_order_relaxed);
    slot.ssrc.store(packet.ssrc, std::memory_order_relaxed);
    slot.payload_type.store(packet.payload_type, std::memory_order_relaxed);
    slot.arrival_ns.store(packet.arrival_ns, std::memory_order_relaxed);
    slot.payload_size.store(static_cast<std::uint16_t>(packet.payload.size()),
        std::memory_order_relaxed);
    std::ranges::copy(packet.payload, slot.payload.begin());

    // Recheck the consumer floor after copying. A pull may have advanced while
    // this slot was Writing; in that case publish nothing stale.
    const bool floor_after_copy_valid = have_play_floor_.load(std::memory_order_acquire);
    const std::uint64_t floor_after_copy = play_floor_.load(std::memory_order_acquire);
    if (floor_after_copy_valid) {
        if (extended_sequence < floor_after_copy) {
            slot.state.store(SlotState::Empty, std::memory_order_release);
            return PacketStorePushResult::Late;
        }
        if (extended_sequence - floor_after_copy >= capacity_slots_) {
            slot.state.store(SlotState::Empty, std::memory_order_release);
            return PacketStorePushResult::OutOfWindow;
        }
    }

    if (!have_play_floor_.load(std::memory_order_acquire)) {
        if (!have_preplayout_span_) {
            preplayout_min_sequence_ = extended_sequence;
            preplayout_max_sequence_ = extended_sequence;
            have_preplayout_span_ = true;
        } else {
            preplayout_min_sequence_ = std::min(preplayout_min_sequence_, extended_sequence);
            preplayout_max_sequence_ = std::max(preplayout_max_sequence_, extended_sequence);
        }
    }
    slot.state.store(SlotState::Ready, std::memory_order_release);

    // A pull may have observed Writing, advanced the floor, and returned Missing
    // after the pre-publish floor check above. Recheck after publication and
    // retract a packet that became late or moved beyond the new window before
    // reporting it stored. If the consumer has claimed it, that consumer owns
    // the outcome and will deliver the exact expected sequence or clear the
    // stale/out-of-window modulo slot.
    const bool floor_after_publish_valid = have_play_floor_.load(std::memory_order_acquire);
    const std::uint64_t floor_after_publish = play_floor_.load(std::memory_order_acquire);
    const bool became_late = floor_after_publish_valid
        && extended_sequence < floor_after_publish;
    const bool became_out_of_window = floor_after_publish_valid
        && !became_late
        && extended_sequence - floor_after_publish >= capacity_slots_;
    auto result = PacketStorePushResult::Accepted;
    if (became_late || became_out_of_window) {
        auto ready = SlotState::Ready;
        if (slot.state.compare_exchange_strong(ready, SlotState::Writing,
                std::memory_order_acquire, std::memory_order_relaxed)) {
            slot.state.store(SlotState::Empty, std::memory_order_release);
            result = became_late ? PacketStorePushResult::Late
                                 : PacketStorePushResult::OutOfWindow;
        }
        // Reading/Empty means pull claimed this publication; do not touch the
        // slot or report a rejected packet that the consumer may actually emit.
    }
    // 诊断：只记真正被接受的 u64 包的 exact media 前沿（单调）。
    if (result == PacketStorePushResult::Accepted && packet.media_sequence.has_value()) {
        have_u64_media_.store(true, std::memory_order_relaxed);
        if (packet.media_frame > media_frontier_.load(std::memory_order_relaxed)) {
            media_frontier_.store(packet.media_frame, std::memory_order_relaxed);
        }
    }
    return result;
}

PacketStorePushResult PacketStore::push_u64(std::uint64_t media_sequence,
    std::uint64_t media_frame, std::span<const std::byte> payload,
    std::uint8_t payload_type, std::uint64_t arrival_ns,
    std::uint64_t& extended_sequence) noexcept
{
    PacketStoreInput input;
    input.raw_sequence = static_cast<std::uint16_t>(media_sequence & 0xFFFF); // 仅 wire 诊断
    input.media_sequence = media_sequence;
    input.media_frame = media_frame;
    input.payload_type = payload_type;
    input.arrival_ns = arrival_ns;
    input.payload = payload;
    return push(input, extended_sequence);
}

PacketStorePullResult PacketStore::copy_packet(const Slot& slot,
    std::span<std::byte> out_payload) const noexcept
{
    // 瘦结果 + payload 直拷调用方缓冲。不再构造 8KB 中间结构
    // （旧实现每次 pull 值初始化清零 8KB，命中再双拷贝）。
    PacketStorePullResult result;
    result.kind = PacketStorePullKind::Packet;
    result.raw_sequence = slot.raw_sequence.load(std::memory_order_relaxed);
    result.extended_sequence = slot.extended_sequence.load(std::memory_order_relaxed);
    result.media_frame = slot.media_frame.load(std::memory_order_relaxed);
    result.timestamp = slot.timestamp.load(std::memory_order_relaxed);
    result.ssrc = slot.ssrc.load(std::memory_order_relaxed);
    result.payload_type = slot.payload_type.load(std::memory_order_relaxed);
    result.arrival_ns = slot.arrival_ns.load(std::memory_order_relaxed);
    result.payload_size = slot.payload_size.load(std::memory_order_relaxed);
    // 调用方缓冲装不下整个 payload：整包不拷（copied_size=0），由调用方按几何
    // 错误分类。槽协议（floor 前进 + 释放）在 pull 里照常走完，不受影响。
    if (static_cast<std::size_t>(result.payload_size) <= out_payload.size()) {
        std::memcpy(out_payload.data(), slot.payload.data(), result.payload_size);
        result.copied_size = result.payload_size;
    }
    return result;
}

void PacketStore::advance_play_floor(std::uint64_t expected_sequence) noexcept
{
    const std::uint64_t next_floor = expected_sequence == std::numeric_limits<std::uint64_t>::max()
        ? std::numeric_limits<std::uint64_t>::max()
        : expected_sequence + 1;
    if (!have_play_floor_.load(std::memory_order_acquire)) {
        play_floor_.store(next_floor, std::memory_order_relaxed);
        have_play_floor_.store(true, std::memory_order_release);
        return;
    }

    auto observed = play_floor_.load(std::memory_order_relaxed);
    while (observed < next_floor
        && !play_floor_.compare_exchange_weak(observed, next_floor,
            std::memory_order_release, std::memory_order_relaxed)) {
    }
}

PacketStorePullResult PacketStore::pull(std::uint64_t expected_sequence,
    std::span<std::byte> out_payload) noexcept
{
    // 瘦结果（kind + 元数据）：Missing 路径不再零初始化 8KB 中间结构。
    PacketStorePullResult result;
    const bool have_floor = have_play_floor_.load(std::memory_order_acquire);
    const std::uint64_t floor = play_floor_.load(std::memory_order_acquire);
    if (have_floor && expected_sequence < floor) {
        return result; // caller attempted to move the playout cursor backward
    }
    // 越窗上界同样拒收：expected 超出 [floor, floor+capacity) 时，模槽里躺着的
    // 可能是一个**在窗**包；若继续按模槽处理，下面的"槽内序号 < expected"分支
    // 会把它清掉并把 floor 一次推到 expected —— 整段窗口被静默作废且不计任何
    // 计数。生产路径的 expected 恒由 PlayoutClock 给出（永远在窗内），这里是
    // 给 pull_sequence 直通口与未来跳槽路径的护栏：越界只报 Missing，不改状态。
    if (have_floor && expected_sequence - floor >= capacity_slots_) {
        return result;
    }

    Slot& slot = slots_[static_cast<std::size_t>(expected_sequence % capacity_slots_)];
    auto state = SlotState::Ready;
    if (slot.state.compare_exchange_strong(state, SlotState::Reading,
            std::memory_order_acquire, std::memory_order_relaxed)) {
        if (slot.extended_sequence.load(std::memory_order_relaxed) == expected_sequence) {
            // 槽协议：CAS 占 Reading → 直拷调用方缓冲 → advance_play_floor →
            // Empty。拷贝完成前 floor 不前进、槽不释放；生产者期间见 Reading
            // 返回 SlotConflict（丢重复包）。零拷贝改造只缩短 Reading 窗口。
            result = copy_packet(slot, out_payload);
            // Keep Reading ownership until the new floor is visible. A producer
            // cannot reclaim/rewrite this slot between packet copy and floor.
            advance_play_floor(expected_sequence);
            slot.state.store(SlotState::Empty, std::memory_order_release);
        } else if (slot.extended_sequence.load(std::memory_order_relaxed) < expected_sequence) {
            // This packet is now behind the explicitly requested playout point.
            advance_play_floor(expected_sequence);
            slot.state.store(SlotState::Empty, std::memory_order_release);
        } else {
            // A future packet can share this modulo index only after the caller
            // requests a lower sequence. Keep it only if it remains inside the
            // new floor window; a first pull may establish a floor far behind
            // a packet that was stored before any floor existed.
            advance_play_floor(expected_sequence);
            const std::uint64_t new_floor = play_floor_.load(std::memory_order_acquire);
            if (slot.extended_sequence.load(std::memory_order_relaxed) - new_floor >= capacity_slots_) {
                slot.state.store(SlotState::Empty, std::memory_order_release);
            } else {
                slot.state.store(SlotState::Ready, std::memory_order_release);
            }
        }
    } else {
        // Empty/Writing/Reading at the deadline is a nonblocking miss. Advancing
        // the floor ensures an in-progress producer rejects this sequence on
        // its post-copy/publish floor rechecks instead of leaving stale storage.
        advance_play_floor(expected_sequence);
    }

    return result;
}

void PacketStore::advance_play_floor_to(std::uint64_t sequence) noexcept
{
    // 只前进：并发下用 CAS 取最大值，避免与 pull 的推进互相覆盖。
    std::uint64_t current = play_floor_.load(std::memory_order_relaxed);
    while (sequence > current
        && !play_floor_.compare_exchange_weak(current, sequence,
            std::memory_order_release, std::memory_order_relaxed)) {
    }
    have_play_floor_.store(true, std::memory_order_release);
}

void PacketStore::reanchor_play_floor_to(std::uint64_t sequence) noexcept
{
    play_floor_.store(sequence, std::memory_order_relaxed);
    have_play_floor_.store(true, std::memory_order_release);
}

std::optional<std::uint64_t> PacketStore::first_available() const noexcept
{
    const bool have_floor = have_play_floor_.load(std::memory_order_acquire);
    const std::uint64_t floor = play_floor_.load(std::memory_order_acquire);
    std::optional<std::uint64_t> first;
    for (std::size_t i = 0; i < capacity_slots_; ++i) {
        const auto& slot = slots_[i];
        if (slot.state.load(std::memory_order_acquire) != SlotState::Ready) {
            continue;
        }
        const auto generation = slot.generation.load(std::memory_order_acquire);
        const auto seq = slot.extended_sequence.load(std::memory_order_relaxed);
        // producer 复用时先 Writing → generation++ → 写 metadata → Ready。
        // state 与 generation 同时复查，拒绝“旧 state + 新 metadata”或反向混合；
        // 全程只做原子读，不把诊断扫描变成 RT 阻塞锁。
        if (slot.generation.load(std::memory_order_acquire) != generation
            || slot.state.load(std::memory_order_acquire) != SlotState::Ready) {
            continue;
        }
        // floor 前的 Ready 槽尚未被生产者回收，但已不是可播内容。
        if (have_floor && seq < floor) {
            continue;
        }
        if (!first || seq < *first) {
            first = seq;
        }
    }
    return first;
}

std::optional<std::uint64_t> PacketStore::first_available_media() const noexcept
{
    const bool have_floor = have_play_floor_.load(std::memory_order_acquire);
    const std::uint64_t floor = play_floor_.load(std::memory_order_acquire);
    std::optional<std::uint64_t> first_seq;
    std::uint64_t media = 0;
    if (have_floor) {
        // 每个模槽恰好访问一次，但顺序从 floor 的逻辑序号开始。正常窗口中
        // 候选槽的 Ready 包就是最早可播包，可立即返回；空洞则继续下一逻辑序号。
        // 后向重锚可能暴露出新 floor+capacity 之外的晚包：候选序号虽不匹配，
        // 仍记录其同代快照，遍历完一轮后返回最小值，保持旧全扫描语义。
        for (std::size_t offset = 0; offset < capacity_slots_; ++offset) {
            if (static_cast<std::uint64_t>(offset)
                > std::numeric_limits<std::uint64_t>::max() - floor) {
                break; // 逻辑序号已到 u64 末尾，不能回绕成小序号
            }
            const auto candidate = floor + static_cast<std::uint64_t>(offset);
            const auto& slot = slots_[static_cast<std::size_t>(candidate % capacity_slots_)];
            if (slot.state.load(std::memory_order_acquire) != SlotState::Ready) {
                continue;
            }
            const auto generation = slot.generation.load(std::memory_order_acquire);
            const auto seq = slot.extended_sequence.load(std::memory_order_relaxed);
            const auto mf = slot.media_frame.load(std::memory_order_relaxed);
            // producer 复用时先 Writing → generation++ → 写 metadata → Ready。
            // state 与 generation 同时复查，拒绝“旧 state + 新 metadata”或反向混合；
            // 全程只做原子读，不把诊断扫描变成 RT 阻塞锁。
            if (slot.generation.load(std::memory_order_acquire) != generation
                || slot.state.load(std::memory_order_acquire) != SlotState::Ready) {
                continue;
            }
            if (seq < floor) {
                continue; // floor 前的 Ready 槽尚未回收，但已不是可播内容
            }
            if (seq == candidate) {
                return mf;
            }
            if (!first_seq || seq < *first_seq) {
                first_seq = seq;
                media = mf;
            }
        }
    } else {
        // 无 floor 时没有逻辑起点，保持旧的全槽扫描与最小序号选择。
        for (std::size_t i = 0; i < capacity_slots_; ++i) {
            const auto& slot = slots_[i];
            if (slot.state.load(std::memory_order_acquire) != SlotState::Ready) {
                continue;
            }
            const auto generation = slot.generation.load(std::memory_order_acquire);
            const auto seq = slot.extended_sequence.load(std::memory_order_relaxed);
            const auto mf = slot.media_frame.load(std::memory_order_relaxed);
            if (slot.generation.load(std::memory_order_acquire) != generation
                || slot.state.load(std::memory_order_acquire) != SlotState::Ready) {
                continue;
            }
            if (!first_seq || seq < *first_seq) {
                first_seq = seq;
                media = mf;
            }
        }
    }
    if (!first_seq) {
        return std::nullopt;
    }
    return media;
}

bool PacketStore::has_ready_sequence_in_range(std::uint64_t first_sequence,
    std::uint64_t last_sequence) const noexcept
{
    if (first_sequence >= last_sequence) {
        return false;
    }
    for (std::size_t i = 0; i < capacity_slots_; ++i) {
        const auto& slot = slots_[i];
        if (slot.state.load(std::memory_order_acquire) != SlotState::Ready) {
            continue;
        }
        const auto generation = slot.generation.load(std::memory_order_acquire);
        const auto sequence = slot.extended_sequence.load(std::memory_order_relaxed);
        if (slot.generation.load(std::memory_order_acquire) != generation
            || slot.state.load(std::memory_order_acquire) != SlotState::Ready) {
            continue;
        }
        if (sequence >= first_sequence && sequence < last_sequence) {
            return true;
        }
    }
    return false;
}

void PacketStore::reset() noexcept
{
    for (std::size_t i = 0; i < capacity_slots_; ++i) {
        slots_[i].state.store(SlotState::Empty, std::memory_order_relaxed);
        slots_[i].raw_sequence = 0;
        slots_[i].extended_sequence = 0;
        slots_[i].media_frame = 0;
        slots_[i].timestamp = 0;
        slots_[i].ssrc = 0;
        slots_[i].payload_type = 0;
        slots_[i].arrival_ns = 0;
        slots_[i].payload_size = 0;
    }
    have_max_sequence_ = false;
    max_extended_sequence_ = 0;
    have_preplayout_span_ = false;
    preplayout_min_sequence_ = 0;
    preplayout_max_sequence_ = 0;
    play_floor_.store(0, std::memory_order_relaxed);
    have_play_floor_.store(false, std::memory_order_release);
    media_frontier_.store(0, std::memory_order_relaxed);
    have_u64_media_.store(false, std::memory_order_relaxed);
}

} // namespace aqua::net
