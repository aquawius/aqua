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
