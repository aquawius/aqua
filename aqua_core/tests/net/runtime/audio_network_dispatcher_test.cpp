// AudioNetworkDispatcher 的直接单测：验证 RT→network 的唤醒协议与 stop 的 drain 语义。
// 覆盖：
//   - publish_from_realtime() 能唤醒 worker 并完成 encode + broadcast；
//   - stop() 会把 stop 前已入队的帧全部 drain 掉再退出。

#include "aqua/runtime/audio_network_dispatcher.h"

#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/queue/audio_frame_queue.h"
#include "aqua/net/udp/network_frame.h"
#include "aqua/net/udp/udp_server.h"
#include "aqua/session/session_manager.h"

#include <asio.hpp>
#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <thread>
#include <vector>

namespace {

using aqua::runtime::AudioNetworkDispatcher;

// 测试几何固定为 F32LE 单声道 4 帧（16B），与下面每一处 AudioFrameQueue(.., 4, 4) 一致。
std::unique_ptr<aqua::audio::MediaEncoder> make_pcm_encoder()
{
    return aqua::audio::make_media_encoder(aqua::audio::MediaCodecKind::Pcm,
        aqua::audio::AudioFormat { aqua::audio::AudioEncoding::PCM_F32LE, 1, 48000 }, 4);
}

bool wait_until(std::function<bool()> predicate, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::yield();
    }
    return predicate();
}

TEST(AudioNetworkDispatcherTest, NotifyFromRealtimeEncodesAndBroadcasts)
{
    asio::io_context ioc;

    // 接收端：独立 socket，绑定 127.0.0.1:0。
    asio::ip::udp::socket receiver(ioc);
    receiver.open(asio::ip::udp::v4());
    receiver.bind(asio::ip::udp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
    const auto receiver_ep = receiver.local_endpoint();

    auto received = std::make_shared<std::vector<std::byte>>(256);
    auto received_len = std::make_shared<std::size_t>(0);
    asio::ip::udp::endpoint sender_ep;
    receiver.async_receive_from(asio::buffer(*received), sender_ep,
        [received, received_len](const asio::error_code& ec, std::size_t len) {
            if (!ec) {
                *received_len = len;
            }
        });

    auto sessions = std::make_shared<aqua::session::SessionManager>();
    aqua::net::UdpServer udp(ioc, sessions);
    ASSERT_TRUE(udp.bind("127.0.0.1", 0).has_value());
    ASSERT_TRUE(udp.start().has_value());

    const auto id = sessions->create_session();
    ASSERT_TRUE(id.has_value());
    ASSERT_EQ(sessions->on_heartbeat(*id, receiver_ep, aqua::net::IpFamily::V4),
        aqua::session::SessionManager::HeartbeatOutcome::Established);

    aqua::audio::AudioFrameQueue queue(4, 4, 4);
    AudioNetworkDispatcher dispatcher(queue, udp, make_pcm_encoder());
    ASSERT_TRUE(dispatcher.start());

    std::array<std::byte, 16> bytes { };
    bytes.fill(std::byte { 0xAB }); // 4 帧 × 4 字节（F32LE 1ch）

    // 第一次 push 观察到 queue empty，因此应产生唤醒提示。
    const auto r = queue.push(aqua::audio::AudioFrame { 42, 4, bytes, 7777 });
    ASSERT_TRUE(r.accepted);
    // should_notify 是提示而非契约：worker 可能并发取走了这一帧 ⇒ 标志为 false
    // 也正确（详见 ConditionalWakeKeepsWorkerLive 里的说明）。真正要保的
    // "不漏唤醒"由下面的 frames_encoded 断言覆盖。
    dispatcher.publish_from_realtime(r.should_notify);

    // worker 线程独立于 ioc，encode 计数不需要 ioc.run() 推进。
    ASSERT_TRUE(wait_until([&] { return dispatcher.frames_encoded() == 1u; },
        std::chrono::milliseconds(200)));

    // 真正把 datagram 发出去 + 收到，需要 ioc 跑发送泵与接收。
    ioc.run_for(std::chrono::milliseconds(100));

    ASSERT_GT(*received_len, 0u);
    const std::span<const std::byte> packet(received->data(), *received_len);
    const auto nf = aqua::net::NetworkFrame::decode(packet);
    ASSERT_TRUE(nf.has_value());
    EXPECT_EQ(nf->type(), aqua::net::PacketType::Audio);
    EXPECT_EQ(nf->rtp_sequence(), 42u);
    // AudioFrame 的媒体时间戳原样上线（此处未设 offset）：源断流后可跳变，
    // 不能再由 seq × F 推导。
    EXPECT_EQ(nf->timestamp(), 7777u);
    ASSERT_EQ(nf->payload().size(), 16u);
    EXPECT_EQ(std::to_integer<std::uint8_t>(nf->payload()[0]), 0xABu);

    dispatcher.stop();
    receiver.close();
}

TEST(AudioNetworkDispatcherTest, StopDrainsRemainingFrames)
{
    asio::io_context ioc;
    auto sessions = std::make_shared<aqua::session::SessionManager>();
    aqua::net::UdpServer udp(ioc, sessions);
    ASSERT_TRUE(udp.bind("127.0.0.1", 0).has_value());
    ASSERT_TRUE(udp.start().has_value());

    aqua::audio::AudioFrameQueue queue(8, 4, 4);
    AudioNetworkDispatcher dispatcher(queue, udp, make_pcm_encoder());
    ASSERT_TRUE(dispatcher.start());

    std::array<std::byte, 16> bytes { };
    bytes.fill(std::byte { 0x5A });

    constexpr std::uint32_t kCount = 5;
    for (std::uint32_t i = 0; i < kCount; ++i) {
        ASSERT_TRUE(queue.push(aqua::audio::AudioFrame { i, 4, bytes }).accepted);
    }

    // stop() join worker，worker 退出循环前执行最终 drain，把剩余帧全部编码。
    dispatcher.stop();

    EXPECT_EQ(dispatcher.frames_encoded(), kCount);
    EXPECT_EQ(dispatcher.frames_without_clients(), kCount);
    EXPECT_EQ(dispatcher.frames_broadcast(), 0u);
    udp.stop();
}

TEST(AudioNetworkDispatcherTest, ConditionalWakeKeepsWorkerLive)
{
    asio::io_context ioc;
    auto sessions = std::make_shared<aqua::session::SessionManager>();
    aqua::net::UdpServer udp(ioc, sessions);
    ASSERT_TRUE(udp.bind("127.0.0.1", 0).has_value());
    ASSERT_TRUE(udp.start().has_value());

    aqua::audio::AudioFrameQueue queue(8, 4, 4);
    AudioNetworkDispatcher dispatcher(queue, udp, make_pcm_encoder());
    ASSERT_TRUE(dispatcher.start());

    std::array<std::byte, 16> bytes { };
    constexpr std::uint32_t kRounds = 20000;
    for (std::uint32_t i = 0; i < kRounds; ++i) {
        // 发布一次两帧突发。
        auto first = queue.push(aqua::audio::AudioFrame { static_cast<std::uint64_t>(i) * 2, 4, bytes });
        ASSERT_TRUE(first.accepted);

        auto second = queue.push(aqua::audio::AudioFrame { static_cast<std::uint64_t>(i) * 2 + 1, 4, bytes });
        ASSERT_TRUE(second.accepted);

        // ⚠️ 这里**不**断言 should_notify 的具体取值：它是"consumer 可能睡着了
        // 需要被唤醒"的**提示**，不是契约。dispatcher 的 worker 与 producer 并发
        // 消费时，它可能已经把刚发布的帧取走了——那时标志为 false 是**正确**的
        // （consumer 并不需要被唤醒，帧已经被它消费了）。断言"标志恒为 true/false"
        // 是把提示当成契约，在高负载下会偶发失败（实测 30 轮全套里偶现一次）。
        //
        // 标志的确定性语义由 audio_frame_queue_test 单独 pin（那里没有并发
        // consumer：空队列 push ⇒ true，非空 push ⇒ false）。
        // 本测试真正要保的契约是"**worker 不会漏唤醒**"——由下面的排空断言覆盖：
        // 一旦漏唤醒，队列永远排不空，wait_until 会超时。
        dispatcher.publish_from_realtime(first.should_notify);
        // **每次入队都要配一次 publish**：它负责把 wake_generation_ 推进，worker 靠
        // 这个代数判断"我睡着期间有没有新帧"。只发布一次两帧，会在 worker 恰好
        // 在两帧之间醒来时留下第二帧——而下一轮的 should_notify 已经是 false
        // （队列非空），于是永远不再唤醒。实测：queue=1、worker 活着、500ms 不排空。
        dispatcher.publish_from_realtime(second.should_notify);

        // 期限只用来判定"worker 漏唤醒"——真漏了队列永远排不空，500 ms 与 50 ms 判的是
        // 同一件事；50 ms 在 `ctest -j` 下会被调度抖动打成假红（实测偶发多次）。
        // 失败路径的成本只是首次超时多等 450 ms，之后立刻 ASSERT 退出。
        // 超时时把 worker 的存活证据一起打出来：它是"漏唤醒"（worker 活着但没被叫醒）
        // 还是"worker 已经不在跑"（encode 计数不再变化），两者的修法完全不同。
        if (!wait_until([&] { return queue.empty(); }, std::chrono::milliseconds(500))) {
            FAIL() << "dispatcher failed to drain round " << i << ": queue=" << queue.size_slots()
                   << " encoded=" << dispatcher.frames_encoded()
                   << " wakeups=" << dispatcher.worker_wakeups()
                   << " dropped=" << queue.dropped_frames()
                   << " encode_failures=" << dispatcher.encode_failures();
        }
    }

    dispatcher.stop();
    EXPECT_EQ(dispatcher.encode_failures(), 0u);
    EXPECT_EQ(queue.dropped_frames(), 0u);
    udp.stop();
}

TEST(AudioNetworkDispatcherTest, PacingSpreadsBurstSends)
{
    asio::io_context ioc;
    auto sessions = std::make_shared<aqua::session::SessionManager>();
    aqua::net::UdpServer udp(ioc, sessions);
    ASSERT_TRUE(udp.bind("127.0.0.1", 0).has_value());
    ASSERT_TRUE(udp.start().has_value());

    aqua::audio::AudioFrameQueue queue(8, 4, 4);
    AudioNetworkDispatcher dispatcher(queue, udp, make_pcm_encoder());
    dispatcher.set_pacing(std::chrono::milliseconds(50));
    ASSERT_TRUE(dispatcher.start());

    std::array<std::byte, 16> bytes { };
    // 一次 burst 推 3 帧（深度 3 < 追赶阈值 8，走正常 pacing 路径）。
    for (std::uint32_t i = 0; i < 3; ++i) {
        ASSERT_TRUE(queue.push(aqua::audio::AudioFrame { i, 4, bytes }).accepted);
    }
    dispatcher.publish_from_realtime(true);

    // 首帧立即发出（next_send 初始为过去）；其余按 50ms 间隔摊平。
    ASSERT_TRUE(wait_until([&] { return dispatcher.frames_encoded() >= 1u; },
        std::chrono::milliseconds(200)));
    EXPECT_LT(dispatcher.frames_encoded(), 3u)
        << "pacing 应摊平 burst，不该一次性发完";
    ASSERT_TRUE(wait_until([&] { return dispatcher.frames_encoded() == 3u; },
        std::chrono::milliseconds(500)));
    // frames_encoded_ 在 consume lambda 内递增、paced_sends_ 在 send_one 返回后
    // 递增——encoded==3 成立的瞬间 paced 可能还没来得及 +1（Release 下实测会
    // 撞上这个窗口），故 paced 也用 wait_until 等齐。
    ASSERT_TRUE(wait_until([&] { return dispatcher.paced_sends() == 3u; },
        std::chrono::milliseconds(200)));
    EXPECT_EQ(dispatcher.catchup_drains(), 0u);

    dispatcher.stop();
    udp.stop();
}

TEST(AudioNetworkDispatcherTest, PacingCatchUpDrainsBacklog)
{
    asio::io_context ioc;
    auto sessions = std::make_shared<aqua::session::SessionManager>();
    aqua::net::UdpServer udp(ioc, sessions);
    ASSERT_TRUE(udp.bind("127.0.0.1", 0).has_value());
    ASSERT_TRUE(udp.start().has_value());

    aqua::audio::AudioFrameQueue queue(12, 4, 4);
    AudioNetworkDispatcher dispatcher(queue, udp, make_pcm_encoder());
    dispatcher.set_pacing(std::chrono::milliseconds(50));
    ASSERT_TRUE(dispatcher.start());

std::array<std::byte, 16> bytes { };
    // 深度 9 >= 追赶阈值 8：进入追赶（按 interval/SPEEDUP 加速排空），
    // 而不是一次性清空——整批背靠背发出只是把突发搬到接收端。
    for (std::uint32_t i = 0; i < 9; ++i) {
ASSERT_TRUE(queue.push(aqua::audio::AudioFrame { i, 4, bytes }).accepted);
    }
    dispatcher.publish_from_realtime(true);

    // 追赶必须一路排到**低水位**（2 槽），而不是排到"刚好低于触发阈值"就停。
    //
    // 旧行为（depth>=8 触发 → 发 1 包 → depth=7 → 不再触发）会把队列**永久**停在 7：
    // 正常路径每 interval 发 1 包、采集侧也是每包周期到 1 包，发送速率 == 到达速率，
    // 于是残积永不排空，每个包被白白多压 ~(阈值-1) 个包周期
    // （F=175/3.65ms 时 ≈ 25.5ms 永久附加延迟）。原注释声称"不留住积压"并不成立。
    //
    // 深度 9 → 低水位 2 = 7 次追赶发送。
    ASSERT_TRUE(wait_until([&] { return dispatcher.frames_encoded() == 9u; },
        std::chrono::milliseconds(800)))
        << "积压达到追赶深度应加速排空，不等正常 pacing 间隔";
    EXPECT_EQ(dispatcher.catchup_drains(), 7u)
        << "追赶应持续到低水位 2 槽（9→2 共 7 拍），而不是停在阈值下方一格";
    EXPECT_GE(dispatcher.catchup_drains(), 2u)
        << "追赶是逐包加速（多次进入），不是一次性清空";

    dispatcher.stop();
    udp.stop();
}

} // namespace
