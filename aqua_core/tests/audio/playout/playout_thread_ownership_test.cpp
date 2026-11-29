// 播放时间线所有权、拒绝计数、重锚去抖。
//
// 本文件有两个测试，目的不同、断言强度不同：
//   1. DeterministicReanchor...  单线程、无调度依赖，对**每一个**计数做精确断言，
//      并重复 100 次要求完全一致。这是"一次跳变 = 一次重锚"的证据。
//   2. ProducerPublishes...      两线程压力测试，只断言"不崩、播放头不回退、
//      整条流能播完"。**不**在里面断言 real_after 这类与调度相关的量——上一版
//      就是这么变 flaky 的（消费者自由跑，重锚后一路空跑过了刚推入的包）。

#include "aqua/audio/playback/playout/playout_controller.h"

#include <gtest/gtest.h>
#include "playout_test_clock.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <vector>

using aqua::audio::PlayoutController;

namespace { aqua::test::PlayoutTestClock g_clock; }
using aqua::audio::PlayoutPolicyConfig;

using aqua::audio::PlayoutReanchorReason;


namespace {

constexpr std::uint32_t kFrameBytes = 8;
constexpr std::uint32_t kFrameCount = 175;
constexpr std::uint32_t kCallbackFrames = 350; // 2 槽，整槽对齐便于内容校验
constexpr std::uint32_t kCapacity = 32;
constexpr std::uint64_t kPackets = 4000;

// 每槽内容由一个序号决定的斜坡：两槽混合（撕裂）会破坏斜坡。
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

// --------------------- 拒绝计数（单线程，精确） ---------------------
TEST(PlayoutRejectCountersTest, RejectionsAreCountedPerPull)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0 * 3.6458333333333335;
    policy.reanchor_after_rejects = 1000; // 本测试不让它重锚
    auto created = PlayoutController::create(8, kFrameCount, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;

    auto payload = payload_for(0);
    ASSERT_EQ(controller.push(0, 0, 0, aqua::net::kRtpPayloadTypePcm, payload, 0),
        aqua::net::PacketStorePushResult::Accepted);
    std::vector<std::byte> out(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    (void)controller.pull(out, g_clock.tick()); // 建立 floor

    for (std::uint16_t s = 100; s < 105; ++s) {
        auto p = payload_for(s);
        EXPECT_EQ(controller.push(s, 0, 0, aqua::net::kRtpPayloadTypePcm, p, 0),
            aqua::net::PacketStorePushResult::OutOfWindow);
    }
    std::vector<std::byte> out2(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    const auto first = controller.pull(out2, g_clock.tick());
    EXPECT_EQ(first.out_of_window, 5u) << "5 个越窗必须在这一拍读到";
    const auto second = controller.pull(out2, g_clock.tick());
    EXPECT_EQ(second.out_of_window, 0u) << "读后必须清零";

    for (std::uint16_t s = 0; s < 3; ++s) {
        auto p = payload_for(s);
        EXPECT_EQ(controller.push(s, 0, 0, aqua::net::kRtpPayloadTypePcm, p, 0),
            aqua::net::PacketStorePushResult::Late);
    }
    const auto third = controller.pull(out2, g_clock.tick());
    EXPECT_EQ(third.late, 3u) << "迟到也要计数";
    EXPECT_EQ(third.epoch, controller.epoch());
}

// --------------------- 重锚：单线程、确定性 ---------------------
//
// 场景（全部同步执行，没有任何线程/调度参与）：
//   a) 推 0..7，拉 4 拍建立时间线；
//   b) 跳到 5000：这一包越窗 → 投递重锚请求；拉一拍 → **恰好一次**重锚；
//   c) 推 5001..5030 并拉几拍 → 必须恢复真实样本；
//   d) 冷却窗口内再跳一次 → 只压制计数，epoch/count 不变；
//   e) 冷却过后再跳一次 → 第二次重锚，epoch=2/count=2。
// 整个场景跑 100 次，结果必须逐字段一致。
TEST(PlayoutReanchorDeterminismTest, SingleJumpReanchorsExactlyOnceAndCooldownSuppresses)
{
    struct Outcome {
        std::uint64_t epoch_after_first_jump = 0;
        std::uint64_t count_after_first_jump = 0;
        std::uint64_t epoch_after_cool;
        std::uint64_t count_after_cool = 0;
        std::uint64_t suppressed = 0;
        std::uint64_t real_slots_after_reanchor = 0;
        std::uint64_t final_epoch = 0;
        std::uint64_t final_count = 0;
        bool operator==(const Outcome&) const = default;
    };

    std::vector<Outcome> outcomes;
    for (int run = 0; run < 100; ++run) {
        PlayoutPolicyConfig policy;
        policy.initial_target_ms = 0 * 3.6458333333333335;
        policy.reanchor_after_rejects = 1;   // 一跳就请求，便于精确定位
        policy.reanchor_cooldown_ms = 56.0; // 8 个 336 帧 callback ≈ 56 ms  // 与被测默认值一致
        auto created = PlayoutController::create(kCapacity, kFrameCount, kFrameBytes,
            std::byte { 0 }, policy);
        ASSERT_TRUE(created.has_value());
        PlayoutController& controller = **created;
        std::vector<std::byte> out(static_cast<std::size_t>(kCallbackFrames) * kFrameBytes);

        // a) 建立时间线并播几拍。
        for (std::uint64_t seq = 0; seq < 8; ++seq) {
            auto p = payload_for(seq);
            ASSERT_EQ(controller.push(static_cast<std::uint16_t>(seq), 0, 0,
                          aqua::net::kRtpPayloadTypePcm, p, seq + 1),
                aqua::net::PacketStorePushResult::Accepted);
        }
        for (int i = 0; i < 4; ++i) {
            (void)controller.pull(out, g_clock.tick());
        }

        // b) 跳变并拉起一次重锚。
        constexpr std::uint64_t kJump1 = 5000;
        {
            auto p = payload_for(kJump1);
            ASSERT_EQ(controller.push(static_cast<std::uint16_t>(kJump1 & 0xFFFF), 0, 0,
                          aqua::net::kRtpPayloadTypePcm, p, 1),
                aqua::net::PacketStorePushResult::OutOfWindow);
        }
        (void)controller.pull(out, g_clock.tick());
        Outcome outcome;
        outcome.epoch_after_first_jump = controller.epoch();
        outcome.count_after_first_jump = controller.reanchor_count();

        // c) 新时间线上的包 + 恢复真实样本。
        // 起点必须取当前播放头：重锚那一拍是 350 帧 = 2 槽，floor 已经推进了两格，
        // 从 kJump1+1 开始推会有包落到 floor 之后变成 Late。
        const std::uint64_t base = controller.play_sequence();
        for (std::uint64_t seq = base; seq < base + 30; ++seq) {
            auto p = payload_for(seq);
            ASSERT_EQ(controller.push(static_cast<std::uint16_t>(seq & 0xFFFF), 0, 0,
                          aqua::net::kRtpPayloadTypePcm, p, seq + 1),
                aqua::net::PacketStorePushResult::Accepted);
        }
        for (int i = 0; i < 3; ++i) {
            const auto r = controller.pull(out, g_clock.tick());
            if (r.frames_filled == kCallbackFrames && r.silence_frames == 0) {
                ++outcome.real_slots_after_reanchor;
            }
        }

        // d) 冷却窗口内再跳：只压制，不重锚。
        {
            auto p = payload_for(9000);
            ASSERT_EQ(controller.push(static_cast<std::uint16_t>(9000 & 0xFFFF), 0, 0,
                          aqua::net::kRtpPayloadTypePcm, p, 1),
                aqua::net::PacketStorePushResult::OutOfWindow);
        }
        (void)controller.pull(out, g_clock.tick());
        outcome.epoch_after_cool = controller.epoch();
        outcome.count_after_cool = controller.reanchor_count();
        outcome.suppressed = controller.reanchor_suppressed();

        // e) 冷却过后再跳：允许第二次重锚。
        for (int i = 0; i < 10; ++i) {
            (void)controller.pull(out, g_clock.tick());
        }
        {
            auto p = payload_for(12000);
            ASSERT_EQ(controller.push(static_cast<std::uint16_t>(12000 & 0xFFFF), 0, 0,
                          aqua::net::kRtpPayloadTypePcm, p, 1),
                aqua::net::PacketStorePushResult::OutOfWindow);
        }
        (void)controller.pull(out, g_clock.tick());
        outcome.final_epoch = controller.epoch();
        outcome.final_count = controller.reanchor_count();
        outcomes.push_back(outcome);
    }

    // 逐条断言（第一次运行的绝对值）。
    const auto& first = outcomes.front();
    EXPECT_EQ(first.epoch_after_first_jump, 1u) << "一次跳变 = 恰好一次重锚";
    EXPECT_EQ(first.count_after_first_jump, 1u);
    EXPECT_GT(first.real_slots_after_reanchor, 0u) << "重锚后必须恢复真实样本";
    EXPECT_EQ(first.epoch_after_cool, 1u) << "冷却期内不得再次重锚";
    EXPECT_EQ(first.count_after_cool, 1u);
    EXPECT_GE(first.suppressed, 1u) << "被压制的请求必须计数";
    EXPECT_EQ(first.final_epoch, 2u) << "冷却过后第二次跳变应允许重锚";
    EXPECT_EQ(first.final_count, 2u);

    // 100 次必须完全一致（去掉对调度敏感的量之后，这个场景是纯函数）。
    for (std::size_t i = 1; i < outcomes.size(); ++i) {
        ASSERT_EQ(outcomes[i], first) << "第 " << i << " 次运行结果不同：确定性被破坏";
    }
    std::printf("DETERMINISTIC runs=%zu epoch1=%llu count1=%llu real=%llu suppressed=%llu final_epoch=%llu final_count=%llu\n",
        outcomes.size(),
        static_cast<unsigned long long>(first.epoch_after_first_jump),
        static_cast<unsigned long long>(first.count_after_first_jump),
        static_cast<unsigned long long>(first.real_slots_after_reanchor),
        static_cast<unsigned long long>(first.suppressed),
        static_cast<unsigned long long>(first.final_epoch),
        static_cast<unsigned long long>(first.final_count));
}

// --------------------- 两线程压力：只断言不崩与单调 ---------------------
TEST(PlayoutThreadOwnershipTest, ProducerPublishesConsumerOwnsTimeline)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 2 * 3.6458333333333335;
    policy.reanchor_after_rejects = 1000; // 不在压力测试里断言重锚行为
    // 消费者在压力下自由跑得比生产者快，"Late" 是测试构造出来的，不是被测语义；
    // 后退重锚（LateBurst）在 playout_controller_test 里有专门用例。
    policy.late_reanchor_ms = 0.0;
    // 本用例逐字节校验"播出去的就是推过来的"，属所有权/撕裂检查，不是掩盖检查。
    // 填补会把缺槽变成"上一槽的重复"，那是有意的另一种输出 —— 显式关掉。
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(64, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;

    std::atomic<bool> producer_done { false };
    std::atomic<std::uint64_t> pushed { 0 };
    std::atomic<std::uint64_t> torn { 0 };
    std::atomic<std::uint64_t> checked { 0 };
    std::atomic<std::uint64_t> regressions { 0 };

    std::thread producer([&] {
        std::vector<std::byte> payload;
        for (std::uint64_t seq = 0; seq < kPackets; ++seq) {
            payload = payload_for(seq);
            (void)controller.push(static_cast<std::uint16_t>(seq & 0xFFFF), 0, 0,
                aqua::net::kRtpPayloadTypePcm, payload, seq + 1);
            pushed.fetch_add(1, std::memory_order_relaxed);
            // 节流：不让生产者跑到窗口之外太多，否则测试退化成"空窗口可推进"。
            for (int spin = 0; spin < 64 && seq + 4 > controller.play_sequence() + 64; ++spin) {
                std::this_thread::yield();
            }
        }
        producer_done.store(true, std::memory_order_release);
    });

    std::thread consumer([&] {
        std::vector<std::byte> out(static_cast<std::size_t>(kCallbackFrames) * kFrameBytes);
        std::uint64_t previous = 0;
        while (pushed.load(std::memory_order_acquire) < 4
            && !producer_done.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        for (int iteration = 0; iteration < 4000; ++iteration) {
            const auto result = controller.pull(out, g_clock.tick());
            const auto now = controller.play_sequence();
            if (now < previous) {
                regressions.fetch_add(1, std::memory_order_relaxed);
            }
            previous = now;

            const auto slot_bytes = static_cast<std::size_t>(kFrameCount) * kFrameBytes;
            if (result.silence_frames == 0
                && static_cast<std::size_t>(result.frames_filled) * kFrameBytes >= slot_bytes) {
                const auto first_seq = now; // 本拍结束后的播放头；整槽对齐时首槽 = now-2
                if (first_seq >= 2) {
                    if (!slot_is_intact(out.data(), first_seq - 2)) {
                        torn.fetch_add(1, std::memory_order_relaxed);
                    }
                    checked.fetch_add(1, std::memory_order_relaxed);
                }
            }
            if (producer_done.load(std::memory_order_acquire) && now >= kPackets) {
                break;
            }
            std::this_thread::yield();
        }
    });

    producer.join();
    consumer.join();

    std::printf("STRESS pushed=%llu play=%llu checked=%llu torn=%llu regressions=%llu\n",
        static_cast<unsigned long long>(pushed.load()),
        static_cast<unsigned long long>(controller.play_sequence()),
        static_cast<unsigned long long>(checked.load()),
        static_cast<unsigned long long>(torn.load()),
        static_cast<unsigned long long>(regressions.load()));

    EXPECT_EQ(pushed.load(), kPackets);
    EXPECT_GT(checked.load(), 0u) << "至少必须完整校验一个槽，不能空跑";
    EXPECT_EQ(regressions.load(), 0u) << "播放头出现回退";
    EXPECT_EQ(torn.load(), 0u) << "交付的槽内容被撕裂：说明有跨线程写消费者状态";
    EXPECT_GT(controller.play_sequence(), 0u);
}
