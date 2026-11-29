#include "aqua/audio/playback/playout/packet_store.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

using aqua::net::PacketStore;
using aqua::net::PacketStoreInput;
using aqua::net::PacketStorePullKind;
using aqua::net::PacketStorePushResult;

namespace {

constexpr std::uint16_t kPayloadBytes = 24;
constexpr std::size_t kCapacity = 32;

// 每个序号有唯一可辨认的负载：任何"串包 / 陈旧槽"都会立刻暴露。
std::vector<std::byte> payload_for(std::uint64_t extended_sequence)
{
    std::vector<std::byte> bytes(kPayloadBytes);
    for (std::uint16_t i = 0; i < kPayloadBytes; ++i) {
        bytes[i] = static_cast<std::byte>((extended_sequence + i) & 0xFF);
    }
    return bytes;
}

PacketStoreInput input_for(std::uint64_t extended_sequence)
{
    PacketStoreInput input;
    input.raw_sequence = static_cast<std::uint16_t>(extended_sequence & 0xFFFF);
    input.payload_type = aqua::net::kRtpPayloadTypePcm;
    input.timestamp = static_cast<std::uint32_t>(extended_sequence * 480ull);
    input.ssrc = 0xAABBCCDD;
    input.arrival_ns = extended_sequence;
    return input;
}

// 线程内不做 gtest 断言（ASSERT 失败会 return 出线程，对端会永远等下去）。
// 只记计数器，join 之后在主线程断言。
struct PayloadMismatch {
    std::atomic<std::uint64_t> count { 0 };
    std::atomic<std::uint64_t> first_sequence { 0 };
};

// payload 由 pull 直拷消费者自己的缓冲；瘦结果只带元数据。
bool payload_matches(const aqua::net::PacketStorePullResult& result,
    std::span<const std::byte> payload, std::uint64_t extended)
{
    if (result.extended_sequence != extended || result.payload_size != kPayloadBytes
        || result.copied_size != kPayloadBytes) {
        return false;
    }
    const auto expected = payload_for(extended);
    for (std::uint16_t i = 0; i < kPayloadBytes; ++i) {
        if (payload[i] != expected[i]) {
            return false;
        }
    }
    return true;
}

void record_mismatch(PayloadMismatch& mismatch, std::uint64_t extended)
{
    if (mismatch.count.fetch_add(1, std::memory_order_relaxed) == 0) {
        mismatch.first_sequence.store(extended, std::memory_order_relaxed);
    }
}

} // namespace

// producer 被 consumer 的进度节流，始终停在窗口内；consumer 落后一个 lag 再取，
// 所以每次 pull 都必须命中，且内容必须属于该序号。
// 这条覆盖的是"槽复用 / 发布顺序"这类会串包的错误。
TEST(PacketStoreConcurrencyTest, LaggedConsumerNeverLosesOrMixesPackets)
{
    auto created = PacketStore::create(kCapacity);
    ASSERT_TRUE(created.has_value());
    PacketStore& store = **created;

    constexpr std::uint64_t kTotal = 20000;
    // 落后量必须小于容量，且 producer 的窗口上界要留出余量。
    constexpr std::uint64_t kLag = 8;

    std::atomic<std::uint64_t> consumer_expected { 0 };
    std::atomic<std::uint64_t> produced { 0 };
    std::atomic<std::uint64_t> misfires { 0 };
    std::atomic<std::uint64_t> rejected { 0 };
    std::atomic<bool> producer_done { false };
    PayloadMismatch mismatch;

    std::thread producer([&] {
        std::vector<std::byte> payload;
        for (std::uint64_t seq = 0; seq < kTotal; ++seq) {
            // 节流：不让自己跑到窗口之外（窗口 = [floor, floor+capacity)）。
            while (seq + 1 >= consumer_expected.load(std::memory_order_acquire) + kCapacity - 1) {
                std::this_thread::yield();
            }
            payload = payload_for(seq);
            auto input = input_for(seq);
            input.payload = payload;
            if (store.push(input) != PacketStorePushResult::Accepted) {
                rejected.fetch_add(1, std::memory_order_relaxed);
            }
            produced.store(seq + 1, std::memory_order_release);
        }
        producer_done.store(true, std::memory_order_release);
    });

    std::thread consumer([&] {
        // 消费者独占的接收缓冲（pull 直拷这里，不再按值返回 8KB）。
        std::array<std::byte, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES> buf {};
        std::uint64_t expected = 0;
        while (expected < kTotal) {
            // 等 producer 至少领先 kLag 个，保证该序号已经发布。
            const auto need = expected + kLag;
            while (produced.load(std::memory_order_acquire) < need
                && !producer_done.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            const auto result = store.pull(expected, buf);
            if (result.kind == PacketStorePullKind::Packet) {
                if (!payload_matches(result, buf, expected)) {
                    record_mismatch(mismatch, expected);
                }
            }
            else {
                misfires.fetch_add(1, std::memory_order_relaxed);
            }
            consumer_expected.store(expected + 1, std::memory_order_release);
            ++expected;
        }
    });

    producer.join();
    consumer.join();

    EXPECT_EQ(rejected.load(), 0u) << "producer 节流后不应被拒收";
    EXPECT_EQ(mismatch.count.load(), 0u)
        << "首个不匹配序号: " << mismatch.first_sequence.load();
    EXPECT_EQ(misfires.load(), 0u) << "落后 kLag 时不应缺包";
}

// consumer 与 producer 同速（lag = 1）：窗口内每包都必须命中，且跨 16 位回绕。
TEST(PacketStoreConcurrencyTest, ConcurrentAccessAcrossWrapKeepsPayloadsIntact)
{
    auto created = PacketStore::create(kCapacity);
    ASSERT_TRUE(created.has_value());
    PacketStore& store = **created;

    // 从 65500 起，跨过 65535 → 0 的回绕点。
    constexpr std::uint64_t kBase = 65500;
    constexpr std::uint64_t kTotal = 20000;

    std::atomic<std::uint64_t> consumer_expected { kBase };
    std::atomic<std::uint64_t> produced { kBase };
    std::atomic<std::uint64_t> misfires { 0 };
    std::atomic<std::uint64_t> rejected { 0 };
    std::atomic<bool> producer_done { false };
    PayloadMismatch mismatch;

    std::thread producer([&] {
        std::vector<std::byte> payload;
        for (std::uint64_t i = 0; i < kTotal; ++i) {
            const auto seq = kBase + i;
            while (seq + 1 >= consumer_expected.load(std::memory_order_acquire) + kCapacity - 1) {
                std::this_thread::yield();
            }
            payload = payload_for(seq);
            auto input = input_for(seq);
            input.payload = payload;
            if (store.push(input) != PacketStorePushResult::Accepted) {
                rejected.fetch_add(1, std::memory_order_relaxed);
            }
            produced.store(seq + 1, std::memory_order_release);
        }
        producer_done.store(true, std::memory_order_release);
    });

    std::thread consumer([&] {
        std::array<std::byte, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES> buf {};
        std::uint64_t expected = kBase;
        const auto last = kBase + kTotal;
        while (expected < last) {
            while (produced.load(std::memory_order_acquire) <= expected
                && !producer_done.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            const auto result = store.pull(expected, buf);
            if (result.kind == PacketStorePullKind::Packet) {
                if (!payload_matches(result, buf, expected)) {
                    record_mismatch(mismatch, expected);
                }
            }
            else {
                misfires.fetch_add(1, std::memory_order_relaxed);
            }
            consumer_expected.store(expected + 1, std::memory_order_release);
            ++expected;
        }
    });

    producer.join();
    consumer.join();

    EXPECT_EQ(rejected.load(), 0u);
    EXPECT_EQ(mismatch.count.load(), 0u)
        << "首个不匹配序号: " << mismatch.first_sequence.load();
    // lag=1 且 producer 已被看到，因此不允许缺包。
    EXPECT_EQ(misfires.load(), 0u);
}

// consumer 明显快于 producer：缺包合法（它不等待），但任何命中都必须内容正确。
TEST(PacketStoreConcurrencyTest, FastConsumerSeesOnlyConsistentPackets)
{
    auto created = PacketStore::create(kCapacity);
    ASSERT_TRUE(created.has_value());
    PacketStore& store = **created;

    constexpr std::uint64_t kTotal = 20000;
    constexpr std::uint64_t kInitialMisses = 16;
    std::atomic<std::uint64_t> delivered { 0 };
    std::atomic<std::uint64_t> missed { 0 };
    PayloadMismatch mismatch;
    std::array<std::byte, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES> buf {};

    // 先确定制造一段缺口，再预发布一个可校验的包；避免调度器让某一方跑完后
    // 出现“零命中”或“零缺口”，使内容校验空跑或误红。
    for (std::uint64_t expected = 0; expected < kInitialMisses; ++expected) {
        if (store.pull(expected, buf).kind == PacketStorePullKind::Packet) {
            delivered.fetch_add(1, std::memory_order_relaxed);
        } else {
            missed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    auto seed = input_for(kInitialMisses);
    auto seed_payload = payload_for(kInitialMisses);
    seed.payload = seed_payload;
    ASSERT_EQ(store.push(seed), PacketStorePushResult::Accepted);
    const auto seeded = store.pull(kInitialMisses, buf);
    ASSERT_EQ(seeded.kind, PacketStorePullKind::Packet);
    if (!payload_matches(seeded, buf, kInitialMisses)) {
        record_mismatch(mismatch, kInitialMisses);
    }
    delivered.fetch_add(1, std::memory_order_relaxed);

    std::thread producer([&] {
        std::vector<std::byte> payload;
        for (std::uint64_t seq = kInitialMisses + 1; seq < kTotal; ++seq) {
            payload = payload_for(seq);
            auto input = input_for(seq);
            input.payload = payload;
            // 这里不节流：consumer 可能已经把 floor 推过它，Late/OutOfWindow 合法。
            (void)store.push(input);
        }
    });

    std::thread consumer([&] {
        std::uint64_t expected = kInitialMisses + 1;
        while (expected < kTotal) {
            const auto result = store.pull(expected, buf);
            if (result.kind == PacketStorePullKind::Packet) {
                if (!payload_matches(result, buf, expected)) {
                    record_mismatch(mismatch, expected);
                }
                delivered.fetch_add(1, std::memory_order_relaxed);
            }
            else {
                missed.fetch_add(1, std::memory_order_relaxed);
            }
            ++expected;
        }
    });

    producer.join();
    consumer.join();

    EXPECT_EQ(mismatch.count.load(), 0u)
        << "首个不匹配序号: " << mismatch.first_sequence.load();
    EXPECT_EQ(delivered.load() + missed.load(), kTotal);
    EXPECT_GE(missed.load(), kInitialMisses);
    EXPECT_GE(delivered.load(), 1u) << "内容校验至少必须命中一个包";
}

TEST(PacketStoreConcurrencyTest, DuplicatePushCannotTurnOriginalIntoMiss)
{
    auto created = PacketStore::create(1);
    ASSERT_TRUE(created.has_value());
    PacketStore& store = **created;
    constexpr std::uint64_t kRounds = 20000;
    std::atomic<std::uint64_t> start_round { 0 };
    std::atomic<std::uint64_t> completed { 0 };
    std::atomic<std::uint64_t> duplicate_errors { 0 };
    std::atomic<std::uint64_t> duplicate_hits { 0 };
    std::atomic<std::uint64_t> pull_errors { 0 };
    std::atomic<std::uint64_t> mismatch_errors { 0 };
    std::atomic<std::uint64_t> setup_errors { 0 };

    std::thread duplicate([&] {
        for (std::uint64_t seq = 0; seq < kRounds; ++seq) {
            while (completed.load(std::memory_order_acquire) < 2 * seq) {
                std::this_thread::yield();
            }
            auto input = input_for(seq);
            auto payload = payload_for(seq);
            input.payload = payload;
            if (store.push(input) != PacketStorePushResult::Accepted) {
                setup_errors.fetch_add(1, std::memory_order_relaxed);
            }
            const auto record_duplicate = [&](PacketStorePushResult result) {
                if (result == PacketStorePushResult::Accepted) {
                    duplicate_errors.fetch_add(1, std::memory_order_relaxed);
                } else if (result == PacketStorePushResult::Duplicate) {
                    duplicate_hits.fetch_add(1, std::memory_order_relaxed);
                }
            };
            // 第一轮先确定命中 Ready 重复分支；后续轮次才与 consumer 并发交错。
            if (seq == 0) {
                record_duplicate(store.push(input));
            }
            start_round.store(seq + 1, std::memory_order_release);
            if (seq != 0) {
                record_duplicate(store.push(input));
            }
            completed.fetch_add(1, std::memory_order_release);
        }
    });
    std::thread consumer([&] {
        std::array<std::byte, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES> buf { };
        for (std::uint64_t seq = 0; seq < kRounds; ++seq) {
            while (start_round.load(std::memory_order_acquire) < seq + 1) {
                std::this_thread::yield();
            }
            const auto result = store.pull(seq, buf);
            if (result.kind != PacketStorePullKind::Packet) {
                pull_errors.fetch_add(1, std::memory_order_relaxed);
            } else if (!payload_matches(result, buf, seq)) {
                mismatch_errors.fetch_add(1, std::memory_order_relaxed);
            }
            completed.fetch_add(1, std::memory_order_release);
        }
    });

    for (std::uint64_t seq = 0; seq < kRounds; ++seq) {
        while (completed.load(std::memory_order_acquire) < 2 * (seq + 1)) {
            std::this_thread::yield();
        }
    }
    duplicate.join();
    consumer.join();

    EXPECT_EQ(setup_errors.load(), 0u);
    EXPECT_EQ(duplicate_errors.load(), 0u);
    EXPECT_GT(duplicate_hits.load(), 0u) << "必须实际命中 Ready 重复包分支";
    EXPECT_EQ(pull_errors.load(), 0u)
        << "duplicate push must not expose a transient Writing state to the consumer";
    EXPECT_EQ(mismatch_errors.load(), 0u);
}

// floor 固定推进，producer 在后台反复回收/复用同一组槽。诊断扫描必须把
// state + generation + metadata 当作同一代快照；任何跨代混合都会返回低于
// 当前 floor 的旧序号或旧 media_frame。
TEST(PacketStoreConcurrencyTest, FirstAvailableNeverMixesReusedSlotGenerations)
{
    constexpr std::uint64_t kFramesPerSlot = 96;
    auto created = PacketStore::create(kCapacity);
    ASSERT_TRUE(created.has_value());
    PacketStore& store = **created;
    const auto payload = payload_for(0);

    for (std::uint64_t sequence = 0; sequence < kCapacity; ++sequence) {
        std::uint64_t extended = 0;
        ASSERT_EQ(store.push_u64(sequence, sequence * kFramesPerSlot, payload,
                      aqua::net::kRtpPayloadTypePcm, sequence, extended),
            PacketStorePushResult::Accepted);
    }

    std::atomic<std::uint64_t> floor { kCapacity };
    std::atomic<bool> start { false };
    std::atomic<bool> done { false };
    std::atomic<std::uint64_t> stale_sequences { 0 };
    std::atomic<std::uint64_t> stale_media { 0 };
    std::atomic<std::uint64_t> rejected { 0 };
    store.advance_play_floor_to(floor.load(std::memory_order_relaxed));

    std::thread reader([&] {
        while (!start.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        while (!done.load(std::memory_order_acquire)) {
            const auto current_floor = floor.load(std::memory_order_acquire);
            if (const auto first = store.first_available();
                first && *first < current_floor) {
                stale_sequences.fetch_add(1, std::memory_order_relaxed);
            }
            if (const auto media = store.first_available_media();
                media && *media < current_floor * kFramesPerSlot) {
                stale_media.fetch_add(1, std::memory_order_relaxed);
            }
            std::this_thread::yield();
        }
    });

    start.store(true, std::memory_order_release);
    constexpr std::uint64_t kWaves = 8;
    for (std::uint64_t wave = 0; wave < kWaves; ++wave) {
        const auto wave_floor = (wave + 1) * kCapacity;
        store.advance_play_floor_to(wave_floor);
        floor.store(wave_floor, std::memory_order_release);
        std::thread producer([&, wave_floor] {
            for (std::uint64_t sequence = wave_floor;
                 sequence < wave_floor + kCapacity; ++sequence) {
                std::uint64_t extended = 0;
                if (store.push_u64(sequence, sequence * kFramesPerSlot, payload,
                        aqua::net::kRtpPayloadTypePcm, sequence, extended)
                    != PacketStorePushResult::Accepted) {
                    rejected.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
        producer.join();
    }
    done.store(true, std::memory_order_release);
    reader.join();

    EXPECT_EQ(rejected.load(), 0u);
    EXPECT_EQ(stale_sequences.load(), 0u);
    EXPECT_EQ(stale_media.load(), 0u);
    ASSERT_TRUE(store.first_available().has_value());
    EXPECT_EQ(*store.first_available(), kWaves * kCapacity);
    ASSERT_TRUE(store.first_available_media().has_value());
    EXPECT_EQ(*store.first_available_media(), kWaves * kCapacity * kFramesPerSlot);
}
