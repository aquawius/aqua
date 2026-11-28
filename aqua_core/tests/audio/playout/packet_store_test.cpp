#include "aqua/audio/playback/playout/packet_store.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <iostream>
#include <limits>
#include <utility>
#include <vector>

using aqua::net::PacketStore;
using aqua::net::PacketStoreCreateError;
using aqua::net::PacketStoreInput;
using aqua::net::PacketStorePullKind;
using aqua::net::PacketStorePushResult;
using aqua::config::UDP_AUDIO_PAYLOAD_BYTES;

namespace {

std::vector<std::byte> make_payload(std::size_t bytes, std::byte fill)
{
    return std::vector<std::byte>(bytes, fill);
}

PacketStoreInput make_input(std::uint16_t seq, std::span<const std::byte> payload,
    std::uint8_t payload_type = aqua::net::kRtpPayloadTypePcm,
    std::uint32_t timestamp = 0)
{
    PacketStoreInput input;
    input.raw_sequence = seq;
    input.timestamp = timestamp;
    input.ssrc = 0x11223344;
    input.payload_type = payload_type;
    input.arrival_ns = 1'000'000 + seq;
    input.payload = payload;
    return input;
}

// pull 直拷调用方缓冲。本文件的用例串行运行（gtest 默认），
// 共用一个帧上限大小的接收缓冲；payload 断言都对着它读。
std::array<std::byte, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES> pull_buf {};

// 一个 push 的内容必须原样出现在 pull 的结果里——包括 raw/ext 双序号。
void expect_same_packet(const PacketStoreInput& in, std::uint64_t expected_ext,
    const aqua::net::PacketStorePullResult& out, std::span<const std::byte> payload)
{
    EXPECT_EQ(out.raw_sequence, in.raw_sequence);
    EXPECT_EQ(out.extended_sequence, expected_ext);
    EXPECT_EQ(out.timestamp, in.timestamp);
    EXPECT_EQ(out.ssrc, in.ssrc);
    EXPECT_EQ(out.payload_type, in.payload_type);
    EXPECT_EQ(out.arrival_ns, in.arrival_ns);
    ASSERT_EQ(out.payload_size, in.payload.size());
    ASSERT_EQ(out.copied_size, out.payload_size) << "缓冲足够时必须整包直拷";
    EXPECT_TRUE(std::equal(in.payload.begin(), in.payload.end(), payload.begin()));
}

} // namespace

TEST(PacketStoreTest, RejectsZeroCapacity)
{
    const auto created = PacketStore::create(0);
    ASSERT_FALSE(created.has_value());
    EXPECT_EQ(created.error(), PacketStoreCreateError::InvalidCapacity);
}

TEST(PacketStoreTest, PushThenPullReturnsTheSamePacket)
{
    auto store = PacketStore::create(8);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(64, std::byte { 0x5A });

    EXPECT_EQ((*store)->push(make_input(7, payload)), PacketStorePushResult::Accepted);

    const auto pulled = (*store)->pull(7, pull_buf);
    ASSERT_EQ(pulled.kind, PacketStorePullKind::Packet);
    expect_same_packet(make_input(7, payload), 7, pulled, pull_buf);
}

TEST(PacketStoreTest, PayloadGeometryIsValidatedPerPayloadType)
{
    auto store = PacketStore::create(8);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(16, std::byte { 1 });

    // 音频不带负载、未知 PT 都是 Invalid，且不占槽。
    EXPECT_EQ((*store)->push(make_input(1, {}, aqua::net::kRtpPayloadTypePcm)),
        PacketStorePushResult::Invalid);
    EXPECT_EQ((*store)->push(make_input(2, payload, 0x55)),
        PacketStorePushResult::Invalid);

    // 上限是**帧**上限（一帧可跨多个 datagram），不是 MTU 预算。
    const auto too_big = make_payload(aqua::config::UDP_AUDIO_MAX_FRAME_BYTES + 1, std::byte { 1 });
    EXPECT_EQ((*store)->push(make_input(3, too_big)), PacketStorePushResult::Oversize);

    // 合法的那一条仍然能取出来，说明前面几次拒绝没有污染槽。
    EXPECT_EQ((*store)->push(make_input(4, payload)), PacketStorePushResult::Accepted);
    EXPECT_EQ((*store)->pull(4, pull_buf).kind, PacketStorePullKind::Packet);
}

TEST(PacketStoreTest, DuplicateIsReportedAndDeliveredOnce)
{
    auto store = PacketStore::create(8);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(32, std::byte { 2 });

    EXPECT_EQ((*store)->push(make_input(10, payload)), PacketStorePushResult::Accepted);
    EXPECT_EQ((*store)->push(make_input(10, payload)), PacketStorePushResult::Duplicate);

    EXPECT_EQ((*store)->pull(10, pull_buf).kind, PacketStorePullKind::Packet);
    EXPECT_EQ((*store)->pull(10, pull_buf).kind, PacketStorePullKind::Missing);
}

// 首次 pull 之前按"已存跨度的 min/max"限制乱序，跨度达到 capacity 即拒收。
TEST(PacketStoreTest, PrePlayoutSpanIsBoundedByCapacity)
{
    auto store = PacketStore::create(4);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(8, std::byte { 3 });

    EXPECT_EQ((*store)->push(make_input(0, payload)), PacketStorePushResult::Accepted);
    EXPECT_EQ((*store)->push(make_input(3, payload)), PacketStorePushResult::Accepted);
    // 跨度 4 ≥ capacity：拒收，避免播放头还没建立就吞掉整个窗口。
    EXPECT_EQ((*store)->push(make_input(4, payload)), PacketStorePushResult::OutOfWindow);

    // 从 0 开始按序取，能取到 0 和 3；1/2 是 Missing。
    EXPECT_EQ((*store)->pull(0, pull_buf).kind, PacketStorePullKind::Packet);
    EXPECT_EQ((*store)->pull(1, pull_buf).kind, PacketStorePullKind::Missing);
    EXPECT_EQ((*store)->pull(2, pull_buf).kind, PacketStorePullKind::Missing);
    EXPECT_EQ((*store)->pull(3, pull_buf).kind, PacketStorePullKind::Packet);
}

// 播放 floor 建立之后：低于 floor 是 Late，超出窗口是 OutOfWindow。
TEST(PacketStoreTest, FloorSeparatesLateFromOutOfWindow)
{
    auto store = PacketStore::create(4);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(8, std::byte { 4 });

    ASSERT_EQ((*store)->push(make_input(20, payload)), PacketStorePushResult::Accepted);
    ASSERT_EQ((*store)->pull(20, pull_buf).kind, PacketStorePullKind::Packet); // floor = 21

    EXPECT_EQ((*store)->push(make_input(20, payload)), PacketStorePushResult::Late);
    EXPECT_EQ((*store)->push(make_input(21, payload)), PacketStorePushResult::Accepted);
    EXPECT_EQ((*store)->push(make_input(25, payload)), PacketStorePushResult::OutOfWindow);
}

// 同模不同包的槽只有在该槽已落到 floor 之后才可回收；否则报 SlotConflict。
TEST(PacketStoreTest, SameModuloSlotIsNotOverwrittenInsideTheWindow)
{
    auto store = PacketStore::create(4);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(8, std::byte { 5 });

    ASSERT_EQ((*store)->push(make_input(0, payload)), PacketStorePushResult::Accepted);
    // 0 与 4 同模。floor 未建立时跨度检查先触发（0..4 = capacity）→ OutOfWindow；
    // floor 建立且 0 已被消费后，槽可以回收 → Accepted。
    EXPECT_EQ((*store)->push(make_input(4, payload)), PacketStorePushResult::OutOfWindow);

    // 取走 0（floor = 1）之后，0 已落后，槽可以回收给 4。
    ASSERT_EQ((*store)->pull(0, pull_buf).kind, PacketStorePullKind::Packet);
    EXPECT_EQ((*store)->push(make_input(4, payload)), PacketStorePushResult::Accepted);
    EXPECT_EQ((*store)->pull(4, pull_buf).kind, PacketStorePullKind::Packet);
}

// 调用方缓冲装不下整个 payload 时整包不拷（copied_size=0，
// 不写半包），但槽协议照常走完：floor 前进、槽释放、同模新包可被接受。
TEST(PacketStoreTest, UndersizedOutBufferStillConsumesSlot)
{
    auto store = PacketStore::create(4);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(64, std::byte { 0x77 });
    ASSERT_EQ((*store)->push(make_input(0, payload)), PacketStorePushResult::Accepted);

    std::array<std::byte, 16> small {};
    const auto pulled = (*store)->pull(0, small);
    ASSERT_EQ(pulled.kind, PacketStorePullKind::Packet);
    EXPECT_EQ(pulled.payload_size, 64u);
    EXPECT_EQ(pulled.copied_size, 0u) << "装不下整包就不拷，也不写半包";
    EXPECT_EQ(pulled.extended_sequence, 0u);

    // floor 已前进到 1：槽 0 已释放，同模的 seq 4 可被接受并完整取回。
    EXPECT_EQ((*store)->push(make_input(4, payload)), PacketStorePushResult::Accepted);
    const auto next = (*store)->pull(4, pull_buf);
    ASSERT_EQ(next.kind, PacketStorePullKind::Packet);
    EXPECT_EQ(next.copied_size, 64u);
    EXPECT_TRUE(std::equal(payload.begin(), payload.end(), pull_buf.begin()));
}

// 16 位序号回绕：ext 必须跨过 65535 → 0 的边界，且 pull 按 ext 匹配。
TEST(PacketStoreTest, SequenceWrapsFromSixtyFiveThousandFiveHundredThirtyFive)
{
    auto store = PacketStore::create(8);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(8, std::byte { 6 });

    ASSERT_EQ((*store)->push(make_input(65534, payload)), PacketStorePushResult::Accepted);
    ASSERT_EQ((*store)->push(make_input(65535, payload)), PacketStorePushResult::Accepted);
    ASSERT_EQ((*store)->push(make_input(0, payload)), PacketStorePushResult::Accepted);

    const auto a = (*store)->pull(65534, pull_buf);
    ASSERT_EQ(a.kind, PacketStorePullKind::Packet);
    EXPECT_EQ(a.extended_sequence, 65534u);

    const auto b = (*store)->pull(65535, pull_buf);
    ASSERT_EQ(b.kind, PacketStorePullKind::Packet);
    EXPECT_EQ(b.extended_sequence, 65535u);

    // 65535 的下一个是 65536，raw 是 0。
    const auto c = (*store)->pull(65536, pull_buf);
    ASSERT_EQ(c.kind, PacketStorePullKind::Packet);
    EXPECT_EQ(c.raw_sequence, 0u);
    EXPECT_EQ(c.extended_sequence, 65536u);
}

// reset 显式开启新 epoch：旧的 floor 与扩展基准都不再影响新流。
TEST(PacketStoreTest, ResetStartsANewEpoch)
{
    auto store = PacketStore::create(4);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(8, std::byte { 7 });

    ASSERT_EQ((*store)->push(make_input(100, payload)), PacketStorePushResult::Accepted);
    ASSERT_EQ((*store)->pull(100, pull_buf).kind, PacketStorePullKind::Packet);
    EXPECT_EQ((*store)->push(make_input(50, payload)), PacketStorePushResult::Late);

    (*store)->reset();

    // floor 与 max 都清空：小序号重新可用。
    EXPECT_EQ((*store)->push(make_input(50, payload)), PacketStorePushResult::Accepted);
    EXPECT_EQ((*store)->pull(50, pull_buf).kind, PacketStorePullKind::Packet);
}

// 后退重锚：长停顿恢复后播放头领先于发送端，新到的包全是 Late。允许消费者把
// floor 放回去，让同一条连续时间线上的包重新进入窗口（否则流永久静音）。
TEST(PacketStoreTest, FloorCanMoveBackwardToRecoverFromALateBurst)
{
    auto store = PacketStore::create(8);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(32, std::byte { 0x11 });

    ASSERT_EQ((*store)->push(make_input(0, payload)), PacketStorePushResult::Accepted);
    ASSERT_EQ((*store)->pull(0, pull_buf).kind, PacketStorePullKind::Packet);
    ASSERT_EQ((*store)->push(make_input(2, payload)), PacketStorePushResult::Accepted);
    ASSERT_EQ((*store)->pull(2, pull_buf).kind, PacketStorePullKind::Packet);
    // floor 现在是 3：seq 1 已经落在后面。
    EXPECT_EQ((*store)->push(make_input(1, payload)), PacketStorePushResult::Late);

    (*store)->reanchor_play_floor_to(1);
    EXPECT_EQ((*store)->push(make_input(1, payload)), PacketStorePushResult::Accepted);
    const auto pulled = (*store)->pull(1, pull_buf);
    ASSERT_EQ(pulled.kind, PacketStorePullKind::Packet);
    EXPECT_EQ(pulled.raw_sequence, 1);
}

// first_available：最早实存可播包（只扫 Ready 槽），nullopt=无包；与 play_floor 解耦
// （floor 可能停在空洞上）。低频路径，供重锚 clamp / 诊断用。
TEST(PacketStoreTest, FirstAvailableScansReadySlots)
{
    auto store = PacketStore::create(16);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(32, std::byte { 0x22 });

    // 空 store：没有任何可播包。
    EXPECT_FALSE((*store)->first_available().has_value());

    // 乱序推 5/9/7（留空洞，尚未 pull → 无 floor）：最早实存包是 5，证明不依赖 floor。
    ASSERT_EQ((*store)->push(make_input(5, payload)), PacketStorePushResult::Accepted);
    ASSERT_EQ((*store)->push(make_input(9, payload)), PacketStorePushResult::Accepted);
    ASSERT_EQ((*store)->push(make_input(7, payload)), PacketStorePushResult::Accepted);
    auto first = (*store)->first_available();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(*first, 5u);

    // 消费 5：最早变 7。
    ASSERT_EQ((*store)->pull(5, pull_buf).kind, PacketStorePullKind::Packet);
    first = (*store)->first_available();
    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(*first, 7u);

    // reset 后无包。
    (*store)->reset();
    EXPECT_FALSE((*store)->first_available().has_value());
}

// u64 直通修 wrap。原 u16 截断 + store 重扩展在 gap>半窗（32768 槽）时选错
// wrap（110000→44464，独立潜在缺陷，**非**切歌杂音触发器）；u64 媒体序号直通不再重扩展，
// 正确映射 110000。原 DISABLED_ 前缀去除转绿。
TEST(PacketStoreTest, SequenceWrapLatchOnLargeGap)
{
    auto store = PacketStore::create(64);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(64, std::byte { 0x33 });
    std::uint64_t ext = 0;
    // 建立 max=70000（已过一个 wrap），再推 110000（40000 槽 gap > 半窗）。
    ASSERT_EQ((*store)->push_u64(70000, 70000 * 96, payload,
                  aqua::net::kRtpPayloadTypePcm, 1, ext),
        PacketStorePushResult::Accepted);
    ASSERT_EQ(ext, 70000u);
    // 大 gap 包：u64 直通应映射 110000（超容量故 OOW，但 extended 正确）。
    (void)(*store)->push_u64(110000, 110000 * 96, payload,
        aqua::net::kRtpPayloadTypePcm, 2, ext);
    EXPECT_EQ(ext, 110000u) << "u64 直通修 wrap：110000 不应被重扩展成 44464";
}

// exact relative media 随包存储/取出（只存不用，sub-slot 由后续消费）。
TEST(PacketStoreTest, MediaFrameStoredAndRetrieved)
{
    auto store = PacketStore::create(8);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(64, std::byte { 0x44 });
    std::uint64_t ext = 0;
    // media_frame=479（亚槽余数 479%96=95），frame_index=479/96=4。
    ASSERT_EQ((*store)->push_u64(4, 479, payload, aqua::net::kRtpPayloadTypePcm, 1, ext),
        PacketStorePushResult::Accepted);
    const auto pulled = (*store)->pull(4, pull_buf);
    ASSERT_EQ(pulled.kind, PacketStorePullKind::Packet);
    EXPECT_EQ(pulled.extended_sequence, 4u);
    EXPECT_EQ(pulled.media_frame, 479u) << "exact relative media 必须原样取出";
}

// reset 必须清 media_frame，避免旧值污染 reset 后的 u16 路径包（media_frame 默认 0）。
TEST(PacketStoreTest, MediaFrameClearedOnReset)
{
    auto store = PacketStore::create(8);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(64, std::byte { 0x55 });
    std::uint64_t ext = 0;
    ASSERT_EQ((*store)->push_u64(4, 479, payload, aqua::net::kRtpPayloadTypePcm, 1, ext),
        PacketStorePushResult::Accepted);
    (*store)->reset();
    // reset 后走 u16 路径（media_sequence=nullopt，media_frame 默认 0）。
    ASSERT_EQ((*store)->push(make_input(4, payload), ext), PacketStorePushResult::Accepted);
    const auto pulled = (*store)->pull(4, pull_buf);
    ASSERT_EQ(pulled.kind, PacketStorePullKind::Packet);
    EXPECT_EQ(pulled.media_frame, 0u) << "reset 后 media_frame 不应残留旧值 479";
}

// 诊断：media_frontier 只记已接受 u64 包的 exact media 前沿（单调）；
// 乱序补洞不回退、越窗拒绝不推进、u16 旧路径不推进；reset 清零。
TEST(PacketStoreTest, MediaFrontierTracksAcceptedU64Only)
{
    auto store = PacketStore::create(8);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(64, std::byte { 0x66 });
    std::uint64_t ext = 0;
    EXPECT_EQ((*store)->media_frontier(), 0u);
    ASSERT_EQ((*store)->push_u64(4, 479, payload, aqua::net::kRtpPayloadTypePcm, 1, ext),
        PacketStorePushResult::Accepted);
    EXPECT_EQ((*store)->media_frontier(), 479u);
    // 乱序补洞（media 更小）：前沿不回退。
    ASSERT_EQ((*store)->push_u64(2, 192, payload, aqua::net::kRtpPayloadTypePcm, 2, ext),
        PacketStorePushResult::Accepted);
    EXPECT_EQ((*store)->media_frontier(), 479u);
    // 越窗拒绝：不推进。
    EXPECT_EQ((*store)->push_u64(100, 9600, payload, aqua::net::kRtpPayloadTypePcm, 3, ext),
        PacketStorePushResult::OutOfWindow);
    EXPECT_EQ((*store)->media_frontier(), 479u);
    // u16 旧路径：不推进（无 media_sequence）。
    ASSERT_EQ((*store)->push(make_input(5, payload), ext), PacketStorePushResult::Accepted);
    EXPECT_EQ((*store)->media_frontier(), 479u);
    (*store)->reset();
    EXPECT_EQ((*store)->media_frontier(), 0u);
}

// first_available_media 返回最早实存可播包的精确 media_frame（store 权威，
// 供 Missing 洞按下一已知 m 定洞长，不用 m+=F 猜测）。
TEST(PacketStoreTest, FirstAvailableMediaReturnsEarliestReadyMediaFrame)
{
    auto store = PacketStore::create(8);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(64, std::byte { 0x66 });
    std::uint64_t ext = 0;
    EXPECT_FALSE((*store)->first_available_media().has_value());
    ASSERT_EQ((*store)->push_u64(4, 479, payload, aqua::net::kRtpPayloadTypePcm, 1, ext),
        PacketStorePushResult::Accepted);
    ASSERT_EQ((*store)->push_u64(2, 192, payload, aqua::net::kRtpPayloadTypePcm, 2, ext),
        PacketStorePushResult::Accepted);
    // 最早 Ready 槽 seq2 → media_frame 192（不是 seq4 的 479）。
    ASSERT_TRUE((*store)->first_available_media().has_value());
    EXPECT_EQ(*(*store)->first_available_media(), 192u);
    // 消费 seq2 后最早变 seq4 → 479。
    ASSERT_EQ((*store)->pull(2, pull_buf).kind, PacketStorePullKind::Packet);
    EXPECT_EQ(*(*store)->first_available_media(), 479u);
    (*store)->reset();
    EXPECT_FALSE((*store)->first_available_media().has_value());
}

// floor 前的 Ready 槽只是尚未回收的旧内容，不是“可播包”。扫描必须过滤它们，
// 否则 Missing 长洞跳 / DropToTarget clamp 会被旧 media_frame 拉回过去。
TEST(PacketStoreTest, FirstAvailableMediaSkipsSlotsBehindPlayFloor)
{
    auto store = PacketStore::create(4);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(32, std::byte { 0x67 });
    std::uint64_t ext = 0;
    ASSERT_EQ((*store)->push_u64(10, 1000, payload, aqua::net::kRtpPayloadTypePcm, 1, ext),
        PacketStorePushResult::Accepted);
    ASSERT_EQ((*store)->push_u64(11, 1100, payload, aqua::net::kRtpPayloadTypePcm, 2, ext),
        PacketStorePushResult::Accepted);

    (*store)->advance_play_floor_to(11);
    ASSERT_TRUE((*store)->first_available().has_value());
    EXPECT_EQ(*(*store)->first_available(), 11u);
    ASSERT_TRUE((*store)->first_available_media().has_value());
    EXPECT_EQ(*(*store)->first_available_media(), 1100u);

    (*store)->advance_play_floor_to(12);
    EXPECT_FALSE((*store)->first_available().has_value());
    EXPECT_FALSE((*store)->first_available_media().has_value());
}

// 无 floor 时仍必须全扫描，并按逻辑序号选最小 media_frame；media_frame 本身
// 不要求单调，不能拿它当排序键。
TEST(PacketStoreTest, FirstAvailableMediaWithoutFloorUsesSequenceOrder)
{
    auto store = PacketStore::create(16);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(8, std::byte { 0x68 });
    std::uint64_t ext = 0;
    constexpr std::array<std::pair<std::uint64_t, std::uint64_t>, 3> entries { {
        { 9, 900 }, { 5, 700 }, { 7, 100 } } };
    for (const auto [seq, media] : entries) {
        ASSERT_EQ((*store)->push_u64(seq, media, payload,
                      aqua::net::kRtpPayloadTypePcm, seq, ext),
            PacketStorePushResult::Accepted);
    }
    ASSERT_TRUE((*store)->first_available().has_value());
    EXPECT_EQ(*(*store)->first_available(), 5u);
    EXPECT_EQ(*(*store)->first_available_media(), 700u);
}

// 有 floor 时从 floor 对应模槽开始，但空洞不能跳过：floor 自己没包，下一逻辑
// 序号才是答案。低于 floor 的陈旧 Ready 与更晚的包都不得影响结果。
TEST(PacketStoreTest, FirstAvailableMediaWithFloorChecksLogicalSequenceFromFloor)
{
    auto store = PacketStore::create(8);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(8, std::byte { 0x69 });
    std::uint64_t ext = 0;
    constexpr std::array<std::pair<std::uint64_t, std::uint64_t>, 3> entries { {
        { 9, 900 }, { 12, 1200 }, { 14, 1400 } } };
    for (const auto [seq, media] : entries) {
        ASSERT_EQ((*store)->push_u64(seq, media, payload,
                      aqua::net::kRtpPayloadTypePcm, seq, ext),
            PacketStorePushResult::Accepted);
    }
    (*store)->advance_play_floor_to(11);
    ASSERT_TRUE((*store)->first_available().has_value());
    EXPECT_EQ(*(*store)->first_available(), 12u);
    EXPECT_EQ(*(*store)->first_available_media(), 1200u);
}

// 后向重锚后，候选模槽可能仍装着较晚一代的包；它既不是 stale 错误答案，
// 也不能挡住后面逻辑序号上的最早 Ready。该用例同时覆盖被 floor 隐藏的旧槽。
TEST(PacketStoreTest, FirstAvailableMediaAfterBackwardReanchorSkipsMismatchedModuloSlot)
{
    auto store = PacketStore::create(4);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(8, std::byte { 0x6A });
    std::uint64_t ext = 0;
    for (std::uint64_t seq = 0; seq < 4; ++seq) {
        ASSERT_EQ((*store)->push_u64(seq, seq * 100, payload,
                      aqua::net::kRtpPayloadTypePcm, seq, ext),
            PacketStorePushResult::Accepted);
    }
    (*store)->advance_play_floor_to(4);
    ASSERT_EQ((*store)->push_u64(4, 400, payload,
                  aqua::net::kRtpPayloadTypePcm, 4, ext),
        PacketStorePushResult::Accepted); // 回收 seq0 的模槽

    (*store)->reanchor_play_floor_to(0);
    ASSERT_TRUE((*store)->first_available().has_value());
    EXPECT_EQ(*(*store)->first_available(), 1u);
    EXPECT_EQ(*(*store)->first_available_media(), 100u);

    (*store)->advance_play_floor_to(3);
    (*store)->reanchor_play_floor_to(2);
    EXPECT_EQ(*(*store)->first_available(), 2u);
    EXPECT_EQ(*(*store)->first_available_media(), 200u);

    // 更极端：后退后的新窗口完全够不到旧 Ready。旧全扫描仍返回它，模槽轮转
    // 必须在一轮末尾保留该同代快照，不能误报无可播包。
    auto distant = PacketStore::create(4);
    ASSERT_TRUE(distant.has_value());
    ASSERT_EQ((*distant)->push_u64(40, 4000, payload,
                  aqua::net::kRtpPayloadTypePcm, 40, ext),
        PacketStorePushResult::Accepted);
    (*distant)->advance_play_floor_to(41);
    (*distant)->reanchor_play_floor_to(0);
    EXPECT_EQ(*(*distant)->first_available(), 40u);
    EXPECT_EQ(*(*distant)->first_available_media(), 4000u);
}

// 随机乱序 push、前进/后退重锚与 reset 后，media 结果必须始终等于仍保持
// 旧全扫描语义的 first_available() 所选序号。media 与序号一一映射，避免测试
// 自己复制一套扫描逻辑。容量同时覆盖 55 与较大的 1024。
TEST(PacketStoreTest, FirstAvailableMediaMatchesFullScanOracleUnderReanchor)
{
    const auto payload = make_payload(1, std::byte { 0x6D });
    for (const std::size_t capacity : { std::size_t { 8 }, std::size_t { 55 },
             std::size_t { 1024 } }) {
        auto store = PacketStore::create(capacity);
        ASSERT_TRUE(store.has_value());
        std::uint32_t random = 0x9E3779B9u;
        const auto next = [&] {
            random ^= random << 13;
            random ^= random >> 17;
            random ^= random << 5;
            return random;
        };
        for (int step = 0; step < 3000; ++step) {
            const auto seq = static_cast<std::uint64_t>(next() % 400);
            std::uint64_t ext = 0;
            switch (next() % 5) {
            case 0:
            case 1:
                (void)(*store)->push_u64(seq, seq * 96 + 7, payload,
                    aqua::net::kRtpPayloadTypePcm, seq, ext);
                break;
            case 2:
                (*store)->advance_play_floor_to(seq);
                break;
            case 3:
                (*store)->reanchor_play_floor_to(seq);
                break;
            default:
                (*store)->reset();
                break;
            }
            const auto first = (*store)->first_available();
            const auto media = (*store)->first_available_media();
            ASSERT_EQ(media.has_value(), first.has_value())
                << "capacity=" << capacity << " step=" << step;
            if (first) {
                EXPECT_EQ(*media, *first * 96 + 7)
                    << "capacity=" << capacity << " step=" << step << " seq=" << *first;
            }
        }
    }
}

// floor + offset 不能回绕；u64 末尾的合法包仍按逻辑顺序可见。
TEST(PacketStoreTest, FirstAvailableMediaHandlesFloorAtSequenceLimit)
{
    auto store = PacketStore::create(4);
    ASSERT_TRUE(store.has_value());
    const auto payload = make_payload(8, std::byte { 0x6B });
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t ext = 0;
    for (const auto seq : { max - 2, max - 1, max }) {
        ASSERT_EQ((*store)->push_u64(seq, seq, payload,
                      aqua::net::kRtpPayloadTypePcm, seq, ext),
            PacketStorePushResult::Accepted);
    }
    (*store)->advance_play_floor_to(max - 2);
    EXPECT_EQ(*(*store)->first_available(), max - 2);
    EXPECT_EQ(*(*store)->first_available_media(), max - 2);
}

// 微基准只记录数据，不设性能通过门。floor 指向一个有包的模槽，旧全扫描仍会
// 访问全部 capacity 个槽；用于优化前后同条件复跑。每个样本独立计时并预热。
TEST(PacketStoreBenchmark, FirstAvailableMediaCapacity55And1024)
{
    constexpr std::size_t kIterations = 50'000;
    constexpr int kSamples = 7;
    constexpr std::uint64_t kBase = 1000;
    const auto payload = make_payload(1, std::byte { 0x6C });

    for (const std::size_t capacity : { std::size_t { 55 }, std::size_t { 1024 } }) {
        auto store = PacketStore::create(capacity);
        ASSERT_TRUE(store.has_value());
        std::uint64_t ext = 0;
        for (std::uint64_t i = 0; i < capacity; ++i) {
            ASSERT_EQ((*store)->push_u64(kBase + i, (kBase + i) * 96, payload,
                          aqua::net::kRtpPayloadTypePcm, i, ext),
                PacketStorePushResult::Accepted);
        }
        (*store)->advance_play_floor_to(kBase + 1);
        const auto expected = (*store)->first_available_media();
        ASSERT_TRUE(expected.has_value());
        EXPECT_EQ(*expected, (kBase + 1) * 96);

        for (int warmup = 0; warmup < 1000; ++warmup) {
            if ((*store)->first_available_media() != expected) {
                FAIL() << "benchmark fixture changed during warmup";
            }
        }
        std::vector<double> samples;
        samples.reserve(kSamples);
        std::uint64_t checksum = 0;
        for (int sample = 0; sample < kSamples; ++sample) {
            const auto start = std::chrono::steady_clock::now();
            for (std::size_t i = 0; i < kIterations; ++i) {
                checksum += *(*store)->first_available_media();
            }
            const auto elapsed = std::chrono::steady_clock::now() - start;
            samples.push_back(static_cast<double>(
                                  std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count())
                / static_cast<double>(kIterations));
        }
        if (checksum != *expected * kIterations * kSamples) {
            FAIL() << "benchmark result checksum mismatch";
        }
        std::ranges::sort(samples);
        const auto median = samples[samples.size() / 2];
        std::cout << "BENCH PacketStore.first_available_media capacity=" << capacity
                  << " median_ns=" << median << " min_ns=" << samples.front()
                  << " max_ns=" << samples.back() << " iterations=" << kIterations
                  << " samples=" << kSamples << '\n';
    }
}
