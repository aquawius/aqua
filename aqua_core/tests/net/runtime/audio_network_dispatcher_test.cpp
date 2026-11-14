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

// 块环 + 按流切帧 + 按流扇出：这是 architecture.md §4.3 的核心接线。
// 共享层只写连续 PCM；每条流按自己的帧长取帧、自己的 SSRC/序号发送；
// 会话只收自己那条流的 datagram。

#include "aqua/audio/queue/audio_block_ring.h"
#include "aqua/net/control/stream_table.h"

#include <mutex>

namespace {

using aqua::audio::AudioBlockRing;
using aqua::audio::AudioEncoding;
using aqua::audio::AudioFormat;
using aqua::net::ServerCapabilities;
using aqua::net::StreamKey;
using aqua::net::StreamTable;

struct ReceivedDatagram {
    std::uint32_t ssrc = 0;
    std::uint16_t sequence = 0;
    std::uint32_t timestamp = 0;
    std::uint8_t payload_type = 0;
    std::size_t payload_bytes = 0;
    std::uint8_t first_byte = 0;
    std::vector<std::byte> payload;
};

// 接收端：只收、解码、记下元数据。ioc 由调用方轮询。
class DatagramSink final {
public:
    explicit DatagramSink(asio::io_context& ioc)
        : socket_(ioc)
    {
        socket_.open(asio::ip::udp::v4());
        socket_.bind(asio::ip::udp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
        arm();
    }

    [[nodiscard]] asio::ip::udp::endpoint endpoint() const { return socket_.local_endpoint(); }

    [[nodiscard]] std::size_t count()
    {
        std::lock_guard lock(mutex_);
        return received_.size();
    }

    [[nodiscard]] std::vector<ReceivedDatagram> take()
    {
        std::lock_guard lock(mutex_);
        auto out = std::move(received_);
        received_.clear();
        return out;
    }

private:
    void arm()
    {
        socket_.async_receive_from(asio::buffer(buffer_), sender_,
            [this](const asio::error_code& ec, std::size_t len) {
                if (!ec) {
                    if (const auto frame = aqua::net::NetworkFrame::decode(
                            std::span<const std::byte>(buffer_.data(), len))) {
                        std::lock_guard lock(mutex_);
                        received_.push_back(ReceivedDatagram {
                            frame->ssrc(), frame->rtp_sequence(), frame->timestamp(),
                            frame->payload_type(), frame->payload().size(),
                            frame->payload().empty()
                                ? std::uint8_t { 0 }
                                : std::to_integer<std::uint8_t>(frame->payload()[0]),
                            std::vector<std::byte>(frame->payload().begin(), frame->payload().end()) });
                    }
                }
                if (!ec) {
                    arm();
                }
            });
    }

    asio::ip::udp::socket socket_;
    std::array<std::byte, 2048> buffer_ { };
    asio::ip::udp::endpoint sender_;
    std::mutex mutex_;
    std::vector<ReceivedDatagram> received_;
};

// 轮询 ioc，直到 predicate 成立或超时。
template <typename Predicate>
bool pump_until(asio::io_context& ioc, Predicate predicate, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        ioc.run_for(std::chrono::milliseconds(2));
        if (predicate()) {
            return true;
        }
    }
    ioc.run_for(std::chrono::milliseconds(5));
    return predicate();
}

StreamKey pcm_key(std::uint32_t packet_us, std::uint32_t frame_count)
{
    StreamKey key;
    key.codec = aqua::audio::MediaCodecKind::Pcm;
    key.sample_rate = 48000;
    key.channels = 1;
    key.encoding = AudioEncoding::PCM_F32LE;
    key.packet_us = packet_us;
    key.opus_bitrate_kbps = 0;
    (void)frame_count;
    return key;
}

void write_frames(AudioBlockRing& ring, std::uint32_t frames, std::byte value)
{
    std::vector<std::byte> bytes(static_cast<std::size_t>(frames) * ring.bytes_per_frame(), value);
    ASSERT_EQ(ring.write(bytes), frames);
}

TEST(AudioNetworkDispatcherRingTest, EachStreamSlicesAndSendsTheSharedRing)
{
    asio::io_context ioc;
    DatagramSink sink_a(ioc);
    DatagramSink sink_b(ioc);

    auto sessions = std::make_shared<aqua::session::SessionManager>();
    aqua::net::UdpServer udp(ioc, sessions);
    ASSERT_TRUE(udp.bind("127.0.0.1", 0).has_value());
    ASSERT_TRUE(udp.start().has_value());

    const auto session_a = sessions->create_session();
    const auto session_b = sessions->create_session();
    ASSERT_TRUE(session_a.has_value());
    ASSERT_TRUE(session_b.has_value());
    ASSERT_EQ(sessions->on_heartbeat(*session_a, sink_a.endpoint(), aqua::net::IpFamily::V4),
        aqua::session::SessionManager::HeartbeatOutcome::Established);
    ASSERT_EQ(sessions->on_heartbeat(*session_b, sink_b.endpoint(), aqua::net::IpFamily::V4),
        aqua::session::SessionManager::HeartbeatOutcome::Established);

    ServerCapabilities caps;
    caps.allow_pcm = true;
    caps.allow_opus = false;
    caps.per_stream_packet_duration = true;
    caps.min_frame_count = 1;
    caps.max_frame_bytes = 8192;
    StreamTable table(caps, /*ssrc_seed=*/0x1234);

    const AudioFormat format { AudioEncoding::PCM_F32LE, 1, 48000 };
    AudioBlockRing ring(format.frame_bytes(), /*capacity_frames=*/4096);
    ring.set_timestamp_base(1000);

    aqua::audio::AudioFrameQueue queue(4, 8, format.frame_bytes());
    AudioNetworkDispatcher dispatcher(queue, udp,
        aqua::audio::make_media_encoder(aqua::audio::MediaCodecKind::Pcm, format, 8));
    dispatcher.set_block_ring(&ring, /*frame_count=*/8);
    dispatcher.set_stream_context(&table, format, /*frame_count=*/8);
    ASSERT_TRUE(dispatcher.start());

    // 先写 32 帧：新流从"写入位置"开始，不会回头播这段历史。
    write_frames(ring, 32, std::byte { 0x11 });
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(10));
    (void)sink_a.take();
    (void)sink_b.take();

    // 流 A：8 帧/包（167 µs 的名义时长 → 8 帧 = 166.67 µs）。
    const auto join_a = table.join(pcm_key(167, 8));
    ASSERT_EQ(join_a.reject, aqua::net::StreamReject::None);
    ASSERT_TRUE(sessions->set_session_stream(*session_a, join_a.entry.stream_id));
    dispatcher.publish_from_realtime(true);
    // 让 worker 先刷新拓扑（新流从"当前写入位置"开始）：否则它会与下面的
    // 写入竞争，起点可能落在新数据之后。给足调度余量：CI/满负载机器上
    // 30ms 可能不够一次 wake+重建。
    ioc.run_for(std::chrono::milliseconds(150));

    // 再写 64 帧：流 A 应切出 8 包，序号从 32/8=4 起。
    write_frames(ring, 64, std::byte { 0x22 });
    const auto before_a = dispatcher.frames_broadcast();
    dispatcher.publish_from_realtime(true);
    ASSERT_TRUE(pump_until(ioc, [&] { return dispatcher.frames_broadcast() >= before_a + 8; },
        std::chrono::milliseconds(5000)))
        << "流 A 没有按 8 帧切出 8 个包";

    const auto a_packets = sink_a.take();
    ASSERT_EQ(a_packets.size(), 8u);
    for (std::size_t i = 0; i < a_packets.size(); ++i) {
        EXPECT_EQ(a_packets[i].ssrc, join_a.entry.ssrc);
        EXPECT_EQ(a_packets[i].sequence, 4 + i) << "序号 = 绝对帧下标 / F";
        EXPECT_EQ(a_packets[i].timestamp, 1000u + 32u + static_cast<std::uint32_t>(i) * 8);
        EXPECT_EQ(a_packets[i].payload_bytes, 32u);
        EXPECT_EQ(a_packets[i].first_byte, 0x22u);
    }
    EXPECT_TRUE(sink_b.take().empty())
        << "尚未绑定任何流的会话不该收到音频（它不属于任何一条流）";

    // 流 B：同一段 PCM，但按 32 帧/包切（667 µs 名义 → 32 帧）。
    const auto join_b = table.join(pcm_key(667, 32));
    ASSERT_EQ(join_b.reject, aqua::net::StreamReject::None);
    ASSERT_TRUE(sessions->set_session_stream(*session_b, join_b.entry.stream_id));
    {
        const auto snap = sessions->connected_snapshot();
        ASSERT_EQ(snap->size(), 2u);
        EXPECT_EQ((*snap)[0].stream_id, join_a.entry.stream_id);
        EXPECT_EQ((*snap)[1].stream_id, join_b.entry.stream_id);
    }
    dispatcher.publish_from_realtime(true);

    // 新流从"它被建立时的写入位置"开始：先写一批让它建立并越过，再写下一批
    // 作为它真正要发的内容（这也是生产语义：加入前的音频不回放）。
    write_frames(ring, 128, std::byte { 0x33 });
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(30));
    (void)sink_a.take();
    (void)sink_b.take();

    write_frames(ring, 128, std::byte { 0x44 });
    const auto before_b = dispatcher.frames_broadcast();
    const auto encoded_before_b = dispatcher.frames_encoded();
    dispatcher.publish_from_realtime(true);
    EXPECT_TRUE(pump_until(ioc, [&] { return dispatcher.frames_broadcast() >= before_b + 16 + 4; },
        std::chrono::milliseconds(1000)))
        << "两条流没有各自按自己的帧长发送: broadcast=" << dispatcher.frames_broadcast()
        << " before=" << before_b << " encoded+" << (dispatcher.frames_encoded() - encoded_before_b)
        << " enc_fail=" << dispatcher.encode_failures()
        << " no_clients=" << dispatcher.frames_without_clients();

    const auto b_packets = sink_b.take();
    ASSERT_EQ(b_packets.size(), 4u);
    for (std::size_t i = 0; i < b_packets.size(); ++i) {
        EXPECT_EQ(b_packets[i].ssrc, join_b.entry.ssrc);
        EXPECT_EQ(b_packets[i].sequence, 7 + i) << "同一段 PCM 的另一种切法";
        EXPECT_EQ(b_packets[i].payload_bytes, 128u);
        EXPECT_EQ(b_packets[i].first_byte, 0x44u);
    }
    const auto a_more = sink_a.take();
    EXPECT_EQ(a_more.size(), 16u) << "同一条共享 PCM 同时供两条不同帧长的流";
    EXPECT_NE(join_a.entry.ssrc, join_b.entry.ssrc) << "两条流必须是不同流身份";

    // 最后一个订阅者离开 = 流释放：之后的写入不再产生该流的包。
    ASSERT_TRUE(table.leave(join_a.entry.stream_id));
    dispatcher.publish_from_realtime(true);
    write_frames(ring, 32, std::byte { 0x55 });
    const auto before_after_leave = dispatcher.frames_broadcast();
    dispatcher.publish_from_realtime(true);
    ASSERT_TRUE(pump_until(
        ioc, [&] { return dispatcher.frames_broadcast() >= before_after_leave + 1; },
        std::chrono::milliseconds(1000)));
    const auto after_leave_a = sink_a.take();
    EXPECT_TRUE(after_leave_a.empty()) << "流 A 已释放，仍收到了音频";

    dispatcher.stop();
    udp.stop();
}

} // namespace

// 同一段共享 PCM 同时供 PCM 与 Opus 两条流：每条流有自己的编码器、PT、序号，
// 互不串包。这是"PCM 低延迟 + Opus 省带宽并存"的核心接线，不只是协商表里的一个 key。
TEST(AudioNetworkDispatcherRingTest, TwoCodecsShareTheRingThroughTheirOwnEncoders)
{
    asio::io_context ioc;
    DatagramSink pcm_sink(ioc);
    DatagramSink opus_sink(ioc);

    auto sessions = std::make_shared<aqua::session::SessionManager>();
    aqua::net::UdpServer udp(ioc, sessions);
    ASSERT_TRUE(udp.bind("127.0.0.1", 0).has_value());
    ASSERT_TRUE(udp.start().has_value());

    const auto pcm_session = sessions->create_session();
    const auto opus_session = sessions->create_session();
    ASSERT_TRUE(pcm_session.has_value());
    ASSERT_TRUE(opus_session.has_value());
    ASSERT_EQ(sessions->on_heartbeat(*pcm_session, pcm_sink.endpoint(), aqua::net::IpFamily::V4),
        aqua::session::SessionManager::HeartbeatOutcome::Established);
    ASSERT_EQ(sessions->on_heartbeat(*opus_session, opus_sink.endpoint(), aqua::net::IpFamily::V4),
        aqua::session::SessionManager::HeartbeatOutcome::Established);

    ServerCapabilities caps;
    caps.allow_pcm = true;
    caps.allow_opus = true;
    caps.per_stream_packet_duration = true;
    caps.min_frame_count = 1;
    caps.max_frame_bytes = 8192;
    StreamTable table(caps, /*ssrc_seed=*/0x2222);

    const AudioFormat format { AudioEncoding::PCM_F32LE, 1, 48000 };
    AudioBlockRing ring(format.frame_bytes(), /*capacity_frames=*/4096);
    ring.set_timestamp_base(0);

    aqua::audio::AudioFrameQueue queue(4, 8, format.frame_bytes());
    AudioNetworkDispatcher dispatcher(queue, udp,
        aqua::audio::make_media_encoder(aqua::audio::MediaCodecKind::Pcm, format, 8));
    dispatcher.set_block_ring(&ring, /*frame_count=*/8);
    dispatcher.set_stream_context(&table, format, /*frame_count=*/8);
    ASSERT_TRUE(dispatcher.start());

    // 先写一段历史，让新流从"写入位置"起跑，不回头播。
    write_frames(ring, 32, std::byte { 0x00 });
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(10));
    (void)pcm_sink.take();
    (void)opus_sink.take();

    StreamKey opus_key;
    opus_key.codec = aqua::audio::MediaCodecKind::Opus;
    opus_key.sample_rate = 48000;
    opus_key.channels = 1;
    opus_key.encoding = AudioEncoding::PCM_F32LE;
    opus_key.packet_us = 2500; // 2.5ms 产品档位 = 120 帧
    opus_key.opus_bitrate_kbps = 64;

    const auto pcm_join = table.join(pcm_key(167, 8));
    const auto opus_join = table.join(opus_key);
    ASSERT_EQ(pcm_join.reject, aqua::net::StreamReject::None);
    ASSERT_EQ(opus_join.reject, aqua::net::StreamReject::None);
    ASSERT_TRUE(sessions->set_session_stream(*pcm_session, pcm_join.entry.stream_id));
    ASSERT_TRUE(sessions->set_session_stream(*opus_session, opus_join.entry.stream_id));
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(150));

    // 240 帧：PCM 流 30 包（8 帧/包），Opus 流 2 包（120 帧/包）。
    write_frames(ring, 240, std::byte { 0x33 });
    dispatcher.publish_from_realtime(true);
    ASSERT_TRUE(pump_until(ioc, [&] {
        return pcm_sink.count() >= 30 && opus_sink.count() >= 2;
    }, std::chrono::milliseconds(5000)))
        << "两条流的帧没有全部发出: pcm=" << pcm_sink.count()
        << " opus=" << opus_sink.count();

    const auto pcm_packets = pcm_sink.take();
    ASSERT_EQ(pcm_packets.size(), 30u);
    for (const auto& packet : pcm_packets) {
        EXPECT_EQ(packet.ssrc, pcm_join.entry.ssrc);
        EXPECT_EQ(packet.payload_type, aqua::net::kRtpPayloadTypePcm);
        EXPECT_EQ(packet.payload_bytes, 8u * format.frame_bytes());
        EXPECT_EQ(packet.first_byte, 0x33u);
    }

    const auto opus_packets = opus_sink.take();
    ASSERT_EQ(opus_packets.size(), 2u);
    auto decoder = aqua::audio::make_media_decoder(aqua::audio::MediaCodecKind::Opus, format, 120);
    ASSERT_NE(decoder, nullptr);
    for (const auto& packet : opus_packets) {
        EXPECT_EQ(packet.ssrc, opus_join.entry.ssrc);
        EXPECT_NE(packet.ssrc, pcm_join.entry.ssrc);
        EXPECT_EQ(packet.payload_type, aqua::net::kRtpPayloadTypeOpus);
        EXPECT_GT(packet.payload_bytes, 0u);
        EXPECT_NE(packet.payload_bytes, 8u * format.frame_bytes())
            << "Opus 流不应是 PCM 直通";
        const auto pcm = decoder->decode(packet.payload, 120);
        EXPECT_EQ(pcm.size(), 120u * format.frame_bytes()) << "Opus 包必须解回一整槽";
    }
}
