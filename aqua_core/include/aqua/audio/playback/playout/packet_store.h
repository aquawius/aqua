#ifndef AQUA_AUDIO_PLAYBACK_PLAYOUT_PACKET_STORE_H
#define AQUA_AUDIO_PLAYBACK_PLAYOUT_PACKET_STORE_H

// Client-side, fixed-capacity ownership for RTP-like audio packets.
//
// 它**是**客户端的默认播放路径（`--playout-store`，见 PlayoutController）：UDP 接收
// 线程 push、设备回调 pull，按"帧"排序与持时。早期的"尚未接入"注释已过时。

#include "aqua/net/udp/network_frame.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>

namespace aqua::net {

// Borrowed input. push() copies payload synchronously before returning.
struct PacketStoreInput {
    std::uint16_t raw_sequence = 0; // wire 诊断用；u64 路径下不做扩展依据
    std::uint32_t timestamp = 0;
    std::uint32_t ssrc = 0;
    std::uint8_t payload_type = kRtpPayloadTypePcm;
    std::uint64_t arrival_ns = 0;
    std::span<const std::byte> payload;
    // u64 媒体序号（frame_index）。有值时直接作 extended，**不走
    // extend_rtp_sequence**（修 wrap）；nullopt 时退回 raw_sequence 的 u16 扩展路径。
    // **0 是合法首帧，不用 0 当哨兵**，故用 optional。
    std::optional<std::uint64_t> media_sequence;
    // relative exact media（assembler ext_ts − base），frame_index=media_frame/F，
    // 余数由 controller 的采样级播放头消费。
    std::uint64_t media_frame = 0;
};

enum class PacketStorePushResult : std::uint8_t {
    Accepted,
    Duplicate,
    Late,
    OutOfWindow,
    Invalid,
    Oversize,
    SlotConflict,
};

enum class PacketStoreCreateError : std::uint8_t {
    InvalidCapacity,
    AllocationFailed,
};

enum class PacketStorePullKind : std::uint8_t {
    Packet,
    Missing,
};

// pull 的瘦结果——kind + 元数据，**不再按值携带 8KB payload**。
// payload 由 pull(expected, out_payload) 一次 memcpy 直达调用方缓冲（播放 RT 的
// current_slot_），消除旧 StoredPacket 中间结构的每调用 8KB 清零 + 双拷贝。
//
// 尺寸语义（槽协议不变）：
//   payload_size = 槽内实际 payload 字节数（恒 ≤ UDP_AUDIO_MAX_FRAME_BYTES）。
//   copied_size  = 实际写入 out_payload 的字节数。out_payload 装得下整个 payload
//                  时 copied_size == payload_size；装不下时**整包不拷**
//                  （copied_size = 0），调用方按几何错误分类丢弃——槽仍按协议
//                  推进 floor 并释放（消费已完成，只是内容被调用方拒收）。
// Missing 时所有字段为 0。
struct PacketStorePullResult {
    PacketStorePullKind kind = PacketStorePullKind::Missing;
    std::uint16_t raw_sequence = 0; // wire 诊断用
    std::uint64_t extended_sequence = 0;
    std::uint64_t media_frame = 0; // relative exact media（亚槽余数）
    std::uint32_t timestamp = 0;
    std::uint32_t ssrc = 0;
    std::uint8_t payload_type = 0;
    std::uint64_t arrival_ns = 0;
    std::uint16_t payload_size = 0;
    std::uint16_t copied_size = 0;
};

// Fixed-capacity SPSC packet store. One producer may call push() concurrently
// with one consumer calling pull(); multiple producers or consumers require
// external serialization. pull() copies a matched packet into the caller's
// out_payload buffer before releasing the slot. reset() is only valid after
// both sides are quiescent.
//
// Result classification, and why SlotConflict is rare:
//   - Before any pull, the window is "the span of stored sequences", so a packet
//     far ahead is OutOfWindow rather than a conflict - the store refuses to fill
//     an unbounded receive span before the playout floor exists.
//   - After the floor exists, in-window means [floor, floor + capacity), whose
//     residues are all distinct, so two in-window packets can never map to the
//     same slot. A same-sequence duplicate leaves a Ready slot untouched;
//     SlotConflict can still arise for a different sequence in the window or
//     while the consumer holds that slot in Reading.
//   - Late is strictly below the floor; OutOfWindow is at or beyond floor+capacity.
//
// Payload size is bounded by the MTU limit and by the payload-type rule (a
// timeline marker carries nothing, audio carries something). It is deliberately
// NOT checked against a frame count: the store does not know the profile, and a
// wrong size is a sender error that the decoder/playout side must classify.
//
// The store owns ordering and bounded storage only. It does not wait, reanchor,
// conceal, schedule playback, or infer timestamp from sequence. An out-of-window
// packet is reported to the caller; only an explicit reset starts a new epoch.
class PacketStore final {
public:
    PacketStore(const PacketStore&) = delete;
    PacketStore& operator=(const PacketStore&) = delete;
    PacketStore(PacketStore&&) = delete;
    PacketStore& operator=(PacketStore&&) = delete;
    ~PacketStore();

    [[nodiscard]] static std::expected<std::unique_ptr<PacketStore>, PacketStoreCreateError>
    create(std::size_t capacity_slots) noexcept;

    [[nodiscard]] std::size_t capacity_slots() const noexcept { return capacity_slots_; }

    [[nodiscard]] PacketStorePushResult push(const PacketStoreInput& packet) noexcept;

    // 同上，但把这次落点（扩展后的序号）通过 extended_sequence 返回。
    // 调用方需要知道"这个包被算作哪一号"时用这个重载——例如把 store 的序号扩展
    // 与传输层自己的扩展做对账。Late/Duplicate/OutOfWindow 等拒绝时它仍是按当前基准算出的落点；
    // Invalid/Oversize 在算序号之前就返回，此时该值为 0。
    [[nodiscard]] PacketStorePushResult push(const PacketStoreInput& packet,
        std::uint64_t& extended_sequence) noexcept;

    // u64 媒体序号直通（不走 extend_rtp_sequence，修 wrap）。media_sequence 直接
    // 作 extended；media_frame 是 relative exact media，由 controller 消费。raw_sequence 仅诊断。
    [[nodiscard]] PacketStorePushResult push_u64(std::uint64_t media_sequence,
        std::uint64_t media_frame, std::span<const std::byte> payload,
        std::uint8_t payload_type, std::uint64_t arrival_ns,
        std::uint64_t& extended_sequence) noexcept;

    // expected_sequence must advance monotonically within an epoch. Missing is
    // immediate: no waiting, PLC, playback-clock decision, or water-level policy.
    //
    // 命中时 payload 一次 memcpy 直拷 out_payload（调用方缓冲），
    // 返回瘦结果（kind + 元数据 + payload_size/copied_size）。槽协议不变：
    // CAS 占 Reading → 拷贝完成 → advance_play_floor → 置 Empty；拷贝/消费完成前
    // floor 不前进、槽不释放，生产者期间见 Reading 返回 SlotConflict（丢重复包）。
    // out_payload 装不下整个 payload 时整包不拷（copied_size=0），槽协议照常走完。
    [[nodiscard]] PacketStorePullResult pull(std::uint64_t expected_sequence,
        std::span<std::byte> out_payload) noexcept;

    // 消费者侧的重锚：把播放 floor 单调推进到 sequence（只前进，不回退）。
    // 这是为"时间线跳过一段"准备的：推进之后，落后于 floor 的槽由生产者按
    // 既有规则回收/拒收，**不需要 reset()**，因此不要求双方静止，也不碰任何
    // 生产者状态。比 floor 更早的槽不会再被 pull 取到。
    void advance_play_floor_to(std::uint64_t sequence) noexcept;

    // 消费者侧的后退重锚：把 floor 放到 sequence（**允许回退**）。
    //
    // 用途：发送端在长停顿后从原媒体时钟继续，而本地播放头已经越过它——此时
    // 新到的包全部被判为 Late，`advance_play_floor_to` 又只前进，流会永久静音。
    // 回退只让更多"迟到"包重新进入窗口，不会让任何已接受的包失效。与 advance
    // 一样不 reset、不碰生产者状态，因此不要求双方静止。
    // 只允许消费者线程调用（与 pull 同线程）。
    void reanchor_play_floor_to(std::uint64_t sequence) noexcept;

    // 最早实存可播包的扩展序号（只扫 Ready 且不早于 play_floor 的槽；Reading 是
    // 消费者自己的、Writing 未发布）。nullopt = 当前没有任何可播包。O(capacity)，
    // 只在重锚/诊断等低频路径调用。注意 play_floor_ 不等于它（floor 可能停在空洞上）。
    // state + generation 复查保证 metadata 不跨槽代混合；并发下仍可能读到整体陈旧
    // 但同一代的快照，调用方只把它当 clamp/诊断参考，不当强一致真值。
    [[nodiscard]] std::optional<std::uint64_t> first_available() const noexcept;

    // 最早实存可播包的**精确媒体起点** media_frame（与 first_available 同槽）。
    // 供 Missing 洞按下一已知 m 定洞长（store 权威，不用 m+=F 猜测）。nullopt = 无可播包。
    // 有 floor 时从 floor 的逻辑序号开始、每个模槽只访问一次，命中对应 Ready 即返回；
    // 无 floor 时仍全扫描。后向重锚露出新窗口外的晚包时，会在这轮模槽扫描中取最小值。
    // state + generation 复查与并发快照语义同 first_available()。
    [[nodiscard]] std::optional<std::uint64_t> first_available_media() const noexcept;

    // Whether any published packet in [first_sequence, last_sequence) is still Ready,
    // including packets hidden below play_floor. Used before a backward playout reanchor
    // to avoid making already-skipped audio playable again. O(capacity), exceptional path.
    [[nodiscard]] bool has_ready_sequence_in_range(std::uint64_t first_sequence,
        std::uint64_t last_sequence) const noexcept;

    // 诊断：已接受 u64 包的最大 media_frame（relative exact media）。
    // 0 = 从未观测（u16 旧路径不推进它）。生产者写、诊断线程读，relaxed 原子。
    // 供 media_frame/F 与扩展序号前沿对账；controller 也用它 + F 计算 exact-media 内容前沿。
    [[nodiscard]] std::uint64_t media_frontier() const noexcept
    {
        return media_frontier_.load(std::memory_order_relaxed);
    }
    // 是否收到过 u64 媒体路径包（media_sequence 有值）。区分 u16 legacy 与 u64
    // 首包 m=0 的歧义（media_frontier==0 不能单独作 u16 哨兵）。供 controller 重锚双路径判定。
    [[nodiscard]] bool has_u64_media() const noexcept
    {
        return have_u64_media_.load(std::memory_order_relaxed);
    }

    // 锁死归因观测：播放 floor 的只读快照（消费者 advance/reanchor 写、诊断线程读）。
    // play_floor() 是**落地 floor**（可能停在空洞上），不等于 first_available()；
    // have_play_floor()==false 时 play_floor() 无意义（diag 取 0 哨兵）。
    [[nodiscard]] std::uint64_t play_floor() const noexcept
    {
        return play_floor_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] bool have_play_floor() const noexcept
    {
        return have_play_floor_.load(std::memory_order_relaxed);
    }

    // Caller owns stream/reanchor policy. Quiesce producer and consumer first;
    // reset never runs implicitly and never silently replaces an in-window slot.
    void reset() noexcept;

private:
    enum class SlotState : std::uint8_t {
        Empty,
        Writing,
        Ready,
        Reading,
    };

    struct Slot {
        std::atomic<SlotState> state { SlotState::Empty };
        // 扫描访问器读元数据时不持有槽；generation 在每次开始改写前递增，
        // 读侧用 before/after 复查拒绝跨发布的混合快照。
        std::atomic<std::uint64_t> generation { 0 };
        std::atomic<std::uint16_t> raw_sequence { 0 };
        std::atomic<std::uint64_t> extended_sequence { 0 };
        std::atomic<std::uint64_t> media_frame { 0 }; // relative exact media
        std::atomic<std::uint32_t> timestamp { 0 };
        std::atomic<std::uint32_t> ssrc { 0 };
        std::atomic<std::uint8_t> payload_type { 0 };
        std::atomic<std::uint64_t> arrival_ns { 0 };
        std::atomic<std::uint16_t> payload_size { 0 };
        // 一槽存一整帧（可能来自多个 datagram 的重组）。定长数组让 pull() 不分配。
        std::array<std::byte, config::UDP_AUDIO_MAX_FRAME_BYTES> payload { };
    };

    explicit PacketStore(std::size_t capacity_slots);

    [[nodiscard]] bool is_valid_payload(const PacketStoreInput& packet) const noexcept;
    // 命中槽 → 瘦结果 + payload 直拷 out_payload（装不下则整包不拷，copied_size=0）。
    [[nodiscard]] PacketStorePullResult copy_packet(const Slot& slot,
        std::span<std::byte> out_payload) const noexcept;
    void advance_play_floor(std::uint64_t expected_sequence) noexcept;

    const std::size_t capacity_slots_;
    std::unique_ptr<Slot[]> slots_;

    // Producer-owned sequence extension and pre-playout receive span.
    bool have_max_sequence_ = false;
    std::uint64_t max_extended_sequence_ = 0;
    bool have_preplayout_span_ = false;
    std::uint64_t preplayout_min_sequence_ = 0;
    std::uint64_t preplayout_max_sequence_ = 0;

    // Consumer advances this monotonically; producer uses it to classify late
    // packets and to reclaim only slots already behind the playout floor.
    std::atomic<bool> have_play_floor_ { false };
    std::atomic<std::uint64_t> play_floor_ { 0 };

    // 诊断观测量（生产者单写者推进，诊断线程 relaxed 读）。
    std::atomic<std::uint64_t> media_frontier_ { 0 };
    std::atomic<bool> have_u64_media_ { false };
};

} // namespace aqua::net

#endif // AQUA_AUDIO_PLAYBACK_PLAYOUT_PACKET_STORE_H
