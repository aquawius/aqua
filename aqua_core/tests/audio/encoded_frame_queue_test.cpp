// EncodedFrameQueue：编码线程 -> 发送线程的 SPSC 交接队列。
// 覆盖：顺序保真、变长 payload、满队列丢最新、超尺寸拒收、并发 SPSC 不丢不重。

#include "aqua/audio/buffer/encoded_frame_queue.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>
#include <thread>
#include <vector>

namespace {

using aqua::audio::EncodedFrameQueue;

std::vector<std::byte> bytes_of(std::uint8_t value, std::size_t count)
{
    return std::vector<std::byte>(count, std::byte { value });
}

TEST(EncodedFrameQueueTest, PreservesOrderAndVariablePayloads)
{
    EncodedFrameQueue queue(4, 64);
    ASSERT_TRUE(queue.valid());

    const auto a = bytes_of(0xA1, 10);
    const auto b = bytes_of(0xB2, 37);
    ASSERT_TRUE(queue.push(7, 700, a));
    ASSERT_TRUE(queue.push(8, 800, b));

    int consumed = 0;
    ASSERT_TRUE(queue.consume_one([&](const aqua::audio::EncodedFrame& frame) noexcept {
        EXPECT_EQ(frame.sequence, 7u);
        EXPECT_EQ(frame.timestamp, 700u);
        ASSERT_EQ(frame.payload.size(), 10u);
        EXPECT_EQ(frame.payload[0], std::byte { 0xA1 });
        ++consumed;
    }));
    ASSERT_TRUE(queue.consume_one([&](const aqua::audio::EncodedFrame& frame) noexcept {
        EXPECT_EQ(frame.sequence, 8u);
        EXPECT_EQ(frame.timestamp, 800u);
        ASSERT_EQ(frame.payload.size(), 37u);
        EXPECT_EQ(frame.payload[36], std::byte { 0xB2 });
        ++consumed;
    }));
    EXPECT_EQ(consumed, 2);
    EXPECT_FALSE(queue.consume_one([](const aqua::audio::EncodedFrame&) noexcept { }));
}

TEST(EncodedFrameQueueTest, FullQueueDropsNewestFrame)
{
    EncodedFrameQueue queue(2, 16);
    const auto payload = bytes_of(0x11, 8);
    ASSERT_TRUE(queue.push(1, 10, payload));
    ASSERT_TRUE(queue.push(2, 20, payload));
    EXPECT_FALSE(queue.push(3, 30, payload)); // 满：丢最新
    EXPECT_EQ(queue.dropped_frames(), 1u);

    // 消费一槽后可再入队；被丢的帧不会复活。
    ASSERT_TRUE(queue.consume_one([](const aqua::audio::EncodedFrame& frame) noexcept {
        EXPECT_EQ(frame.sequence, 1u);
    }));
    ASSERT_TRUE(queue.push(4, 40, payload));
    ASSERT_TRUE(queue.consume_one([](const aqua::audio::EncodedFrame& frame) noexcept {
        EXPECT_EQ(frame.sequence, 2u);
    }));
    ASSERT_TRUE(queue.consume_one([](const aqua::audio::EncodedFrame& frame) noexcept {
        EXPECT_EQ(frame.sequence, 4u);
    }));
    EXPECT_EQ(queue.dropped_frames(), 1u);
}

TEST(EncodedFrameQueueTest, RejectsOversizedPayloadWithoutConsumingSlot)
{
    EncodedFrameQueue queue(2, 16);
    const auto too_big = bytes_of(0x22, 17);
    EXPECT_FALSE(queue.push(1, 10, too_big));
    EXPECT_EQ(queue.dropped_frames(), 0u); // 拒收不是溢出

    const auto ok = bytes_of(0x33, 16);
    ASSERT_TRUE(queue.push(2, 20, ok));
    ASSERT_TRUE(queue.consume_one([](const aqua::audio::EncodedFrame& frame) noexcept {
        EXPECT_EQ(frame.sequence, 2u);
        EXPECT_EQ(frame.payload.size(), 16u);
    }));
}

TEST(EncodedFrameQueueTest, InvalidGeometryRejectsEverything)
{
    EncodedFrameQueue zero_capacity(0, 16);
    EXPECT_FALSE(zero_capacity.valid());
    const auto payload = bytes_of(0x44, 4);
    EXPECT_FALSE(zero_capacity.push(1, 10, payload));
    EXPECT_FALSE(zero_capacity.consume_one([](const aqua::audio::EncodedFrame&) noexcept { }));

    EncodedFrameQueue zero_payload(4, 0);
    EXPECT_FALSE(zero_payload.valid());
    EXPECT_FALSE(zero_payload.push(1, 10, payload));
}

TEST(EncodedFrameQueueTest, ConcurrentSingleProducerSingleConsumerPreservesOrder)
{
    constexpr std::uint64_t kCount = 20000;
    EncodedFrameQueue queue(32, 64);

    std::atomic<bool> producer_done { false };
    std::uint64_t consumed_count = 0;
    std::uint64_t expected_sequence = 0;
    bool order_ok = true;

    // 消费者：序号必须严格连续递增（SPSC 不丢不重——容量足够大时生产者不溢出）。
    std::thread consumer([&] {
        while (!producer_done.load(std::memory_order_acquire) || consumed_count < kCount) {
            const bool got = queue.consume_one([&](const aqua::audio::EncodedFrame& frame) noexcept {
                if (frame.sequence != expected_sequence) {
                    order_ok = false;
                }
                ++expected_sequence;
                ++consumed_count;
            });
            if (!got) {
                std::this_thread::yield();
            }
        }
    });

    const auto payload = bytes_of(0x55, 40);
    for (std::uint64_t i = 0; i < kCount; ++i) {
        while (!queue.push(i, static_cast<std::uint32_t>(i * 40), payload)) {
            std::this_thread::yield(); // 满则等消费者腾槽
        }
    }
    producer_done.store(true, std::memory_order_release);
    consumer.join();

    EXPECT_TRUE(order_ok);
    EXPECT_EQ(consumed_count, kCount);
    // 注意：dropped_frames 计的是被拒的 push 次数。这里生产者满则重试，
    // 被拒次数不代表丢帧（帧最终都进了队列）；生产路径里编码线程不重试，
    // 被拒即丢帧，两种口径都成立。
}

} // namespace