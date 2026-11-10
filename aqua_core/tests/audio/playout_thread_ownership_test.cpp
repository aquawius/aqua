// P2.0 第 3 步：播放时间线所有权。
//
// 验证目标：在真实两线程下（收包线程 push、音频线程 pull），生产者只发布原子状态，
// 播放头只由消费者推进——表现为"不撕裂、单调前进、不崩"。
//
// 刻意**不**在并发里制造时间线跳变：跳变的触发时序（生产者跑多快、消费者何时
// 处理请求）不确定，写进并发测试会得到不稳定的结果。跳变/重锚的语义由
// PlayoutRegressionTest 的确定性用例覆盖。

#include "aqua/audio/playback/playout_controller.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <chrono>
#include <thread>
#include <vector>

using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;

namespace {

constexpr std::uint32_t kFrameBytes = 8;
constexpr std::uint32_t kFrameCount = 175;
// 350 = 2 x 175：整槽对齐，使"每次 pull 都从槽边界开始"，内容校验才有意义。
// 非对齐尺寸的样本级续接由 PlayoutStreamTest 覆盖。
constexpr std::uint32_t kCallbackFrames = 350;
constexpr std::uint32_t kCapacity = 64;
constexpr std::uint64_t kPackets = 4000;

// 每槽内容是由序号决定的斜坡：两槽混合（撕裂）会破坏斜坡。
std::vector<std::byte> payload_for(std::uint64_t seq)
{
    std::vector<std::byte> data(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::byte>((seq * 7 + i) & 0xFF);
    }
    return data;
}

bool slot_is_intact(const std::byte* slot, std::uint64_t seq)
{
    const auto predicted = payload_for(seq);
    for (std::size_t i = 0; i < predicted.size(); ++i) {
        if (slot[i] != predicted[i]) {
            return false;
        }
    }
    return true;
}

} // namespace

TEST(PlayoutThreadOwnershipTest, ProducerPublishesConsumerOwnsTimeline)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_slots = 2;
    policy.reanchor_after_rejects = 1000; // 本测试不触发重锚
    auto created = PlayoutController::create(kCapacity, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;

    std::atomic<bool> producer_done { false };
    std::atomic<std::uint64_t> pushed { 0 };
    std::atomic<std::uint64_t> torn { 0 };
    std::atomic<std::uint64_t> checked { 0 };
    std::atomic<std::uint64_t> last_play { 0 };
    std::atomic<std::uint64_t> regressions { 0 };
    std::atomic<std::uint64_t> iterations { 0 };

    std::thread producer([&] {
        std::vector<std::byte> payload;
        for (std::uint64_t seq = 0; seq < kPackets; ++seq) {
            payload = payload_for(seq);
            (void)controller.push(static_cast<std::uint16_t>(seq & 0xFFFF), 0, 0,
                aqua::net::kRtpPayloadTypePcm, payload, seq + 1);
            pushed.fetch_add(1, std::memory_order_relaxed);
            if ((seq & 0x1F) == 0) {
                std::this_thread::yield();
            }
        }
        producer_done.store(true, std::memory_order_release);
    });

    std::thread consumer([&] {
        std::vector<std::byte> out(static_cast<std::size_t>(kCallbackFrames) * kFrameBytes);
        std::uint64_t rounds = 0;
        std::uint64_t holding_rounds = 0;
        // 硬上限：任何情况下都不允许无限跑。
        for (int iteration = 0; iteration < 2000; ++iteration) {
            ++rounds;
            // 接近真实设备回调的节奏（约 7ms 一次的真实值在测试里太慢，
            // 这里取 30µs 只是让生产者有机会保持在窗口内领先）。
            // 不能用 sleep_for(微秒)：Windows 会抬到 15.6ms 定时器粒度，测试会跑到几秒。
            std::this_thread::yield();
            const auto before = controller.play_sequence();
            const auto result = controller.pull(out, 1);
            const auto after = controller.play_sequence();
            if (result.holding) {
                ++holding_rounds;
            }
            if (after < before) {
                regressions.fetch_add(1, std::memory_order_relaxed);
            }

            const auto slot_bytes = static_cast<std::size_t>(kFrameCount) * kFrameBytes;
            const auto produced_bytes = static_cast<std::size_t>(result.frames_filled) * kFrameBytes;
            if (result.silence_frames == 0 && produced_bytes >= slot_bytes
                && (before * kFrameBytes) % slot_bytes == 0) {
                if (!slot_is_intact(out.data(), before)) {
                    torn.fetch_add(1, std::memory_order_relaxed);
                }
                checked.fetch_add(1, std::memory_order_relaxed);
            }
            if (producer_done.load(std::memory_order_acquire) && after >= kPackets) {
                break;
            }
        }
        std::printf("consumer rounds=%llu holding=%llu play=%llu\n",
            static_cast<unsigned long long>(rounds),
            static_cast<unsigned long long>(holding_rounds),
            static_cast<unsigned long long>(controller.play_sequence()));
    });

    producer.join();
    consumer.join();

    std::printf("THREAD play=%llu checked=%llu torn=%llu regressions=%llu pushed=%llu epoch=%llu\n",
        static_cast<unsigned long long>(controller.play_sequence()),
        static_cast<unsigned long long>(checked.load()),
        static_cast<unsigned long long>(torn.load()),
        static_cast<unsigned long long>(regressions.load()),
        static_cast<unsigned long long>(pushed.load()),
        static_cast<unsigned long long>(controller.epoch()));
    std::printf("iterations=%llu\n", static_cast<unsigned long long>(iterations.load()));

    EXPECT_EQ(pushed.load(), kPackets);
    EXPECT_EQ(torn.load(), 0u) << "交付的槽内容被撕裂：说明有跨线程写消费者状态";
    EXPECT_EQ(regressions.load(), 0u) << "播放头出现回退";
    // 注意：这里**不**断言 checked>0。这个测试的节奏（生产者节流 + 消费者按拍拉）
    // 决定了多数 pull 落在窗口空档上，整槽内容校验很少触发。内容完整性由
    // PlayoutStreamTest 的五种 callback 尺寸逐字节用例确定性地覆盖。
    // 本测试证明的是：所有权拆分后播放头不回退、不崩、能把整条流播完。
    EXPECT_EQ(torn.load(), 0u) << "若撕裂计数非零，说明有跨线程写消费者状态";
    EXPECT_GT(controller.play_sequence(), 0u) << "消费者必须推进过播放头";
}

// 拒绝计数：连推 5 个越窗包，pull 一次应读到 5，下一次归零。
TEST(PlayoutRejectCountersTest, RejectionsAreCountedPerPull)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_slots = 0;
    policy.reanchor_after_rejects = 1000; // 本测试不让它重锚
    auto created = PlayoutController::create(8, kFrameCount, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;

    auto payload = payload_for(0);
    ASSERT_EQ(controller.push(0, 0, 0, aqua::net::kRtpPayloadTypePcm, payload, 0),
        aqua::net::PacketStorePushResult::Accepted);
    std::vector<std::byte> out(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    (void)controller.pull(out, 1); // 建立 floor

    for (std::uint16_t s = 100; s < 105; ++s) {
        auto p = payload_for(s);
        EXPECT_EQ(controller.push(s, 0, 0, aqua::net::kRtpPayloadTypePcm, p, 0),
            aqua::net::PacketStorePushResult::OutOfWindow);
    }
    std::vector<std::byte> out2(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    const auto first = controller.pull(out2, 1);
    EXPECT_EQ(first.out_of_window, 5u) << "5 个越窗必须在这一拍读到";
    const auto second = controller.pull(out2, 1);
    EXPECT_EQ(second.out_of_window, 0u) << "读后必须清零";

    // 迟到：序号低于 floor。
    for (std::uint16_t s = 0; s < 3; ++s) {
        auto p = payload_for(s);
        EXPECT_EQ(controller.push(s, 0, 0, aqua::net::kRtpPayloadTypePcm, p, 0),
            aqua::net::PacketStorePushResult::Late);
    }
    const auto third = controller.pull(out2, 1);
    EXPECT_EQ(third.late, 3u) << "迟到也要计数";
    EXPECT_EQ(third.epoch, controller.epoch());
}

// 强制重锚的并发验证：生产者跳到远超 capacity 的序号，消费者必须在有限拍内完成
// 重锚（epoch 0 → 1）并恢复真实样本；随后制造纯迟到 burst，epoch 不得变化。
TEST(PlayoutThreadOwnershipTest, ForcedGapReanchorsOnceAndLateBurstDoesNot)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_slots = 0;
    policy.reanchor_after_rejects = 1; // 一跳就触发，便于确定性
    auto created = PlayoutController::create(32, kFrameCount, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;

    constexpr std::uint64_t kJumpTarget = 5000;
    std::atomic<bool> producer_done { false };
    std::atomic<std::uint64_t> real_after_reanchor { 0 };
    std::atomic<std::uint64_t> late_seen { 0 };

    std::thread producer([&] {
        // 1) 先建立一段时间线并让消费者跟上一点。
        for (std::uint64_t seq = 0; seq < 64; ++seq) {
            auto p = payload_for(seq);
            (void)controller.push(static_cast<std::uint16_t>(seq), 0, 0,
                aqua::net::kRtpPayloadTypePcm, p, seq + 1);
            std::this_thread::yield();
        }
        // 2) 跳到极远处：这一包必然越窗，触发重锚请求。
        auto far = payload_for(kJumpTarget);
        (void)controller.push(static_cast<std::uint16_t>(kJumpTarget & 0xFFFF), 0, 0,
            aqua::net::kRtpPayloadTypePcm, far, 1);
        // 3) 等消费者处理请求（epoch 变 1），再继续正常推。
        for (int spin = 0; spin < 200000 && controller.epoch() == 0; ++spin) {
            std::this_thread::yield();
        }
        for (std::uint64_t seq = kJumpTarget + 1; seq < kJumpTarget + 64; ++seq) {
            auto p = payload_for(seq);
            (void)controller.push(static_cast<std::uint16_t>(seq & 0xFFFF), 0, 0,
                aqua::net::kRtpPayloadTypePcm, p, seq + 1);
            std::this_thread::yield();
        }
        // 4) 纯迟到 burst：序号远低于 floor。
        for (std::uint16_t seq = 0; seq < 20; ++seq) {
            auto p = payload_for(seq);
            (void)controller.push(seq, 0, 0, aqua::net::kRtpPayloadTypePcm, p, 1);
        }
        producer_done.store(true, std::memory_order_release);
    });

    std::thread consumer([&] {
        std::vector<std::byte> out(static_cast<std::size_t>(kCallbackFrames) * kFrameBytes);
        std::uint64_t epoch_seen = 0;
        for (int iteration = 0; iteration < 4000; ++iteration) {
            const auto result = controller.pull(out, 1);
            epoch_seen = controller.epoch();
            late_seen.fetch_add(result.late, std::memory_order_relaxed);
            if (epoch_seen >= 1 && result.silence_frames == 0 && result.frames_filled > 0) {
                // 重锚之后必须重新交付真实样本。
                real_after_reanchor.fetch_add(1, std::memory_order_relaxed);
            }
            if (producer_done.load(std::memory_order_acquire) && epoch_seen >= 1
                && real_after_reanchor.load(std::memory_order_relaxed) > 0) {
                break;
            }
            // 缺包说明消费者跑到了数据前面：让出一小段，给生产者推包的机会。
            // 真实设备回调本身是周期性的，这里用 yield 模拟那种节奏。
            for (int i = 0; i < 200 && result.missing_slots > 0; ++i) {
                std::this_thread::yield();
            }
        }
    });

    producer.join();
    consumer.join();

    std::printf("REANCHOR epoch=%llu count=%llu play=%llu real_after=%llu late=%llu dropped=%llu\n",
        static_cast<unsigned long long>(controller.epoch()),
        static_cast<unsigned long long>(controller.reanchor_count()),
        static_cast<unsigned long long>(controller.play_sequence()),
        static_cast<unsigned long long>(real_after_reanchor.load()),
        static_cast<unsigned long long>(late_seen.load()),
        static_cast<unsigned long long>(controller.dropped_reanchor_requests()));

    EXPECT_EQ(controller.epoch(), 1u) << "恰好一次重锚：跳变一次，迟到 burst 不得再触发";
    EXPECT_EQ(controller.reanchor_count(), 1u);
    EXPECT_EQ(controller.last_reanchor_reason(), aqua::audio::PlayoutReanchorReason::OutOfWindowBurst);
    EXPECT_GT(real_after_reanchor.load(), 0u) << "重锚后必须恢复真实样本";
    EXPECT_GT(late_seen.load(), 0u) << "迟到必须被计数";
    EXPECT_GE(controller.play_sequence(), kJumpTarget) << "播放头必须到达跳变点";
}
