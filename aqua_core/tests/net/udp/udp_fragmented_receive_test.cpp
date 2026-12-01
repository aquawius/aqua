// 分片接收路径的端到端用例（真实 loopback socket）。
//
// 这里锁的是"观测单位 = 媒体帧"这条契约：
//   - 到达观测 tap 必须收到**帧序号**（0,1,3...），不是逐 datagram 的 seq；
//   - 时间戳连续性检查因此不再把同一帧的多个分片误判成时间线跳变；
//   - 诊断里的"缺失帧"必须是帧，一帧丢 N 个 datagram 只记 1。

#include "aqua/net/udp/network_frame.h"
#include "aqua/net/udp/udp_client.h"
#include "aqua/config/network_config.h"
#include "aqua/net/udp/udp_transport.h"

#include "support/io_thread.h"

#include <gtest/gtest.h>

#include <asio.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using aqua::net::NetworkFrame;
using aqua::net::UdpClient;
using aqua::net::UdpTransport;
using aqua::test::IoThread;

constexpr std::uint32_t kFrameCount = 96; // 2 ms @48k
constexpr std::uint32_t kSsrc = 0x12345678u;
constexpr std::uint32_t kSession = 0xA1B2C3D4u;
constexpr std::size_t kSecondFragmentBytes = 64;
constexpr std::size_t kTwoFragmentBytes
    = aqua::config::UDP_AUDIO_PAYLOAD_BYTES + kSecondFragmentBytes;

std::vector<std::byte> make_payload(std::size_t n, std::byte seed)
{
    std::vector<std::byte> out(n);
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = static_cast<std::byte>(std::to_integer<std::uint8_t>(seed) + (i & 0xFF));
    }
    return out;
}

// 一帧拆成两片发：首片发满预算，次片更短（发送端的真实规则）。
void send_two_fragment_frame(UdpTransport& sender, const asio::ip::udp::endpoint& to,
    std::uint16_t first_seq, std::uint32_t timestamp)
{
    const auto first = make_payload(aqua::config::UDP_AUDIO_PAYLOAD_BYTES, std::byte { 0x10 });
    const auto second = make_payload(kSecondFragmentBytes, std::byte { 0x20 });
    const auto w0 = NetworkFrame::audio(first_seq, timestamp, kSsrc, first,
        aqua::net::kRtpPayloadTypePcm, 0, 2)
                        .encode();
    const auto w1 = NetworkFrame::audio(static_cast<std::uint16_t>(first_seq + 1), timestamp,
        kSsrc, second, aqua::net::kRtpPayloadTypePcm, 1, 2)
                        .encode();
    ASSERT_FALSE(w0.empty());
    ASSERT_FALSE(w1.empty());
    sender.send_to(to, w0);
    sender.send_to(to, w1);
}

void send_whole_frame(UdpTransport& sender, const asio::ip::udp::endpoint& to,
    std::uint16_t seq, std::uint32_t timestamp)
{
    const auto payload = make_payload(128, std::byte { 0x30 });
    const auto wire = NetworkFrame::audio(seq, timestamp, kSsrc, payload).encode();
    ASSERT_FALSE(wire.empty());
    sender.send_to(to, wire);
}

void send_clock_marker(UdpTransport& sender, const asio::ip::udp::endpoint& to,
    std::uint16_t seq, std::uint32_t timestamp)
{
    const auto wire = NetworkFrame::clock_marker(seq, timestamp, kSsrc).encode();
    ASSERT_FALSE(wire.empty());
    sender.send_to(to, wire);
}

template <typename Predicate>
bool wait_until(Predicate predicate, std::chrono::milliseconds timeout = 3000ms)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return predicate();
}

TEST(UdpFragmentedReceiveTest, ObservationAndGapAccountingUseMediaFrames)
{
    asio::io_context io;
    UdpTransport sender(io);
    ASSERT_TRUE(sender.bind("127.0.0.1", 0).has_value());
    const auto sender_ep = sender.local_endpoint();

    UdpClient client(io);
    ASSERT_TRUE(client.set_remote("127.0.0.1", sender_ep.port()).has_value());
    // 客户端 socket 绑在 0.0.0.0：目标是 loopback 时用显式回环地址回包。
    const auto client_ep = asio::ip::udp::endpoint(asio::ip::address_v4::loopback(),
        client.local_endpoint().port());

    client.configure_assembly(kFrameCount, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES, 20'000'000);

    std::mutex mutex;
    std::vector<std::uint64_t> delivered_sequences;
    std::vector<std::uint64_t> delivered_media_frames;
    std::vector<std::uint64_t> observed_sequences;
    std::vector<std::uint32_t> observed_timestamps;

    client.set_arrival_observer(
        [&](std::uint64_t sequence, std::uint32_t timestamp, std::uint32_t, std::int64_t) {
            std::lock_guard lock(mutex);
            observed_sequences.push_back(sequence);
            observed_timestamps.push_back(timestamp);
        });

    ASSERT_TRUE(client.start_receive(kTwoFragmentBytes, [&](std::uint64_t sequence, std::uint64_t media_frame, std::uint32_t, std::uint32_t, std::span<const std::byte>) {
            std::lock_guard lock(mutex);
            delivered_sequences.push_back(sequence);
            delivered_media_frames.push_back(media_frame); },
                          /*exact_payload=*/false)
            .has_value());

    IoThread io_thread(io);

    // 先让客户端学到服务端 endpoint：HeartbeatAck 携带匹配的 session_id。
    ASSERT_TRUE(client.start_heartbeat(kSession, 5s));
    const auto ack = NetworkFrame::heartbeat_ack(kSession).encode();
    sender.send_to(client_ep, ack);
    ASSERT_TRUE(wait_until([&] { return client.learned_peer_endpoint().has_value(); }))
        << "客户端没有学到 peer endpoint";

    // 帧 0 与帧 1：各两片。seq 逐 datagram 递增，但观测单位应是帧。
    send_two_fragment_frame(sender, client_ep, 100, 1000);
    send_two_fragment_frame(sender, client_ep, 102, 1000 + kFrameCount);
    ASSERT_TRUE(wait_until([&] {
        std::lock_guard lock(mutex);
        return delivered_sequences.size() >= 2;
    }));

    // 帧 2 整帧丢失；帧 3 单分片到达。缺口按帧记 1。
    send_whole_frame(sender, client_ep, 106, 1000 + 3 * kFrameCount);
    ASSERT_TRUE(wait_until([&] {
        std::lock_guard lock(mutex);
        return delivered_sequences.size() >= 3;
    }));

    {
        std::lock_guard lock(mutex);
        ASSERT_EQ(delivered_sequences.size(), 3u);
        EXPECT_EQ(delivered_sequences[0], 0u);
        EXPECT_EQ(delivered_sequences[1], 1u);
        EXPECT_EQ(delivered_sequences[2], 3u) << "丢整帧后下标仍按时间戳推进";
        // 观测与交付同序同值：每个媒体帧一次，而不是每个 datagram 一次。
        ASSERT_EQ(observed_sequences.size(), 3u);
        EXPECT_EQ(observed_sequences[0], 0u);
        EXPECT_EQ(observed_sequences[1], 1u);
        EXPECT_EQ(observed_sequences[2], 3u);
        EXPECT_EQ(observed_timestamps[1], 1000u + kFrameCount);
        // media_frame 与 frame_sequence 同口径（对齐流 media == index × F）。
        ASSERT_EQ(delivered_media_frames.size(), 3u);
        EXPECT_EQ(delivered_media_frames[0], 0u);
        EXPECT_EQ(delivered_media_frames[1], kFrameCount);
        EXPECT_EQ(delivered_media_frames[2], 3u * kFrameCount);
    }

    EXPECT_EQ(client.rx_audio_sequence_gap_events(), 1u);
    EXPECT_EQ(client.rx_audio_sequence_missing_frames(), 1u)
        << "一帧丢两片也必须只记 1 帧";
    EXPECT_EQ(client.audio_frames_accepted(), 3u);
}

// 时钟 marker（PT=98 零负载）安全接收：通过 endpoint/SSRC 校验后计数，但绝不进入
// 内容交付/到达观测/序号基准——marker 不占内容 seq 空间，也不该被音频尺寸门误丢。
TEST(UdpFragmentedReceiveTest, ClockMarkerIsCountedButRoutedAwayFromContent)
{
    asio::io_context io;
    UdpTransport sender(io);
    ASSERT_TRUE(sender.bind("127.0.0.1", 0).has_value());
    const auto sender_ep = sender.local_endpoint();

    UdpClient client(io);
    ASSERT_TRUE(client.set_remote("127.0.0.1", sender_ep.port()).has_value());
    const auto client_ep = asio::ip::udp::endpoint(asio::ip::address_v4::loopback(),
        client.local_endpoint().port());
    client.configure_assembly(kFrameCount, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES, 20'000'000);

    std::mutex mutex;
    std::vector<std::uint64_t> delivered_sequences;
    std::vector<std::uint64_t> observed_sequences;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> marker_observations;
    client.set_arrival_observer(
        [&](std::uint64_t sequence, std::uint32_t, std::uint32_t, std::int64_t) {
            std::lock_guard lock(mutex);
            observed_sequences.push_back(sequence);
        });
    client.set_marker_observer(
        [&](std::uint32_t timestamp, std::uint32_t ssrc, std::int64_t) {
            std::lock_guard lock(mutex);
            marker_observations.emplace_back(timestamp, ssrc);
        });
    ASSERT_TRUE(client.start_receive(aqua::config::UDP_AUDIO_PAYLOAD_BYTES, [&](std::uint64_t sequence, std::uint64_t, std::uint32_t, std::uint32_t, std::span<const std::byte>) {
            std::lock_guard lock(mutex);
            delivered_sequences.push_back(sequence); },
                          /*exact_payload=*/false)
            .has_value());

    IoThread io_thread(io);
    ASSERT_TRUE(client.start_heartbeat(kSession, 5s));
    const auto ack = NetworkFrame::heartbeat_ack(kSession).encode();
    sender.send_to(client_ep, ack);
    ASSERT_TRUE(wait_until([&] { return client.learned_peer_endpoint().has_value(); }))
        << "客户端没有学到 peer endpoint";

    // 音频帧 0 → marker（seq/ts 与内容无关）→ 音频帧 1。
    send_whole_frame(sender, client_ep, 100, 1000);
    send_clock_marker(sender, client_ep, 200, 5000);
    send_whole_frame(sender, client_ep, 101, 1000 + kFrameCount);
    ASSERT_TRUE(wait_until([&] {
        std::lock_guard lock(mutex);
        return delivered_sequences.size() >= 2;
    }));
    ASSERT_TRUE(wait_until([&] { return client.markers_received() >= 1; }));

    {
        std::lock_guard lock(mutex);
        ASSERT_EQ(delivered_sequences.size(), 2u) << "marker 不该进内容交付";
        EXPECT_EQ(delivered_sequences[0], 0u);
        EXPECT_EQ(delivered_sequences[1], 1u);
        ASSERT_EQ(observed_sequences.size(), 2u) << "marker 不该进到达观测";
        EXPECT_EQ(observed_sequences[0], 0u);
        EXPECT_EQ(observed_sequences[1], 1u);
        // marker 观测 tap 收到恰好一次，携带源媒体时钟位置与 SSRC（不带内容 seq）。
        ASSERT_EQ(marker_observations.size(), 1u);
        EXPECT_EQ(marker_observations[0].first, 5000u);
        EXPECT_EQ(marker_observations[0].second, kSsrc);
    }
    EXPECT_EQ(client.markers_received(), 1u);
    EXPECT_EQ(client.audio_frames_accepted(), 2u);
    EXPECT_EQ(client.rx_audio_sequence_gap_events(), 0u)
        << "marker 不占内容 seq，不该制造缺口";
    EXPECT_EQ(client.audio_payload_mismatches(), 0u)
        << "marker 零负载不该被音频尺寸门误丢";
}

TEST(UdpFragmentedReceiveTest, ExpectedSsrcRejectsWrongFirstPacketAndKeepsMarkerGate)
{
    asio::io_context io;
    UdpTransport sender(io);
    ASSERT_TRUE(sender.bind("127.0.0.1", 0).has_value());
    UdpClient client(io);
    ASSERT_TRUE(client.set_remote("127.0.0.1", sender.local_endpoint().port()).has_value());
    const auto client_ep = asio::ip::udp::endpoint(asio::ip::address_v4::loopback(),
        client.local_endpoint().port());
    client.configure_assembly(kFrameCount, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES, 20'000'000);

    std::atomic<unsigned> delivered { 0 };
    std::atomic<unsigned> markers { 0 };
    client.set_marker_observer([&](std::uint32_t, std::uint32_t, std::int64_t) { ++markers; });
    ASSERT_TRUE(client.start_receive(128, [&](std::uint64_t, std::uint64_t, std::uint32_t, std::uint32_t, std::span<const std::byte>) { ++delivered; }, true, kSsrc, aqua::net::kRtpPayloadTypePcm).has_value());
    IoThread io_thread(io);
    ASSERT_TRUE(client.start_heartbeat(kSession, 5s));
    sender.send_to(client_ep, NetworkFrame::heartbeat_ack(kSession).encode());
    ASSERT_TRUE(wait_until([&] { return client.learned_peer_endpoint().has_value(); }));

    const auto wrong_ssrc = NetworkFrame::audio(100, 1000, kSsrc + 1,
        make_payload(128, std::byte { 1 }))
                                .encode();
    const auto right_ssrc = NetworkFrame::audio(101, 1000, kSsrc,
        make_payload(128, std::byte { 2 }))
                                .encode();
    const auto wrong_marker = NetworkFrame::clock_marker(102, 2000, kSsrc + 1).encode();
    const auto right_marker = NetworkFrame::clock_marker(103, 2000, kSsrc).encode();
    sender.send_to(client_ep, wrong_ssrc);
    sender.send_to(client_ep, wrong_marker);
    sender.send_to(client_ep, right_ssrc);
    sender.send_to(client_ep, right_marker);
    ASSERT_TRUE(wait_until([&] { return delivered.load() == 1 && markers.load() == 1; }));
    EXPECT_EQ(client.unexpected_sender_datagrams(), 2u);
    EXPECT_EQ(client.audio_frames_accepted(), 1u);
    EXPECT_EQ(client.markers_received(), 1u);
}

TEST(UdpFragmentedReceiveTest, WrongPayloadTypeDoesNotPinSsrcOrEnterAssembly)
{
    asio::io_context io;
    UdpTransport sender(io);
    ASSERT_TRUE(sender.bind("127.0.0.1", 0).has_value());
    UdpClient client(io);
    ASSERT_TRUE(client.set_remote("127.0.0.1", sender.local_endpoint().port()).has_value());
    const auto client_ep = asio::ip::udp::endpoint(asio::ip::address_v4::loopback(),
        client.local_endpoint().port());
    client.configure_assembly(kFrameCount, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES, 20'000'000);
    std::atomic<unsigned> delivered { 0 };
    ASSERT_TRUE(client.start_receive(128, [&](std::uint64_t, std::uint64_t, std::uint32_t, std::uint32_t, std::span<const std::byte>) { ++delivered; }, true, 0, aqua::net::kRtpPayloadTypePcm).has_value());
    IoThread io_thread(io);
    ASSERT_TRUE(client.start_heartbeat(kSession, 5s));
    sender.send_to(client_ep, NetworkFrame::heartbeat_ack(kSession).encode());
    ASSERT_TRUE(wait_until([&] { return client.learned_peer_endpoint().has_value(); }));

    const auto wrong_pt = NetworkFrame::audio(100, 1000, kSsrc,
        make_payload(128, std::byte { 1 }), aqua::net::kRtpPayloadTypeOpus)
                              .encode();
    const auto right_pt = NetworkFrame::audio(101, 1000, kSsrc,
        make_payload(128, std::byte { 2 }), aqua::net::kRtpPayloadTypePcm)
                              .encode();
    sender.send_to(client_ep, wrong_pt);
    sender.send_to(client_ep, right_pt);
    ASSERT_TRUE(wait_until([&] { return delivered.load() == 1; }));
    EXPECT_EQ(client.unexpected_sender_datagrams(), 1u);
}

TEST(UdpFragmentedReceiveTest, ExactPayloadRejectsWrongAssembledTotalLength)
{
    asio::io_context io;
    UdpTransport sender(io);
    ASSERT_TRUE(sender.bind("127.0.0.1", 0).has_value());
    UdpClient client(io);
    ASSERT_TRUE(client.set_remote("127.0.0.1", sender.local_endpoint().port()).has_value());
    const auto client_ep = asio::ip::udp::endpoint(asio::ip::address_v4::loopback(),
        client.local_endpoint().port());
    client.configure_assembly(kFrameCount, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES, 20'000'000);
    std::atomic<unsigned> delivered { 0 };
    std::atomic<unsigned> observed { 0 };
    client.set_arrival_observer([&](std::uint64_t, std::uint32_t, std::uint32_t, std::int64_t) { ++observed; });
    ASSERT_TRUE(client.start_receive(1500, [&](std::uint64_t, std::uint64_t, std::uint32_t, std::uint32_t, std::span<const std::byte>) { ++delivered; }, true, kSsrc, aqua::net::kRtpPayloadTypePcm).has_value());
    IoThread io_thread(io);
    ASSERT_TRUE(client.start_heartbeat(kSession, 5s));
    sender.send_to(client_ep, NetworkFrame::heartbeat_ack(kSession).encode());
    ASSERT_TRUE(wait_until([&] { return client.learned_peer_endpoint().has_value(); }));

    const auto first = NetworkFrame::audio(100, 1000, kSsrc,
        make_payload(aqua::config::UDP_AUDIO_PAYLOAD_BYTES, std::byte { 1 }),
        aqua::net::kRtpPayloadTypePcm, 0, 2)
                           .encode();
    const auto last = NetworkFrame::audio(101, 1000, kSsrc,
        make_payload(kSecondFragmentBytes, std::byte { 2 }), aqua::net::kRtpPayloadTypePcm, 1, 2)
                          .encode();
    sender.send_to(client_ep, first);
    sender.send_to(client_ep, last);
    ASSERT_TRUE(wait_until([&] { return client.audio_payload_mismatches() == 1; }));
    std::this_thread::sleep_for(30ms);
    EXPECT_EQ(delivered.load(), 0u);
    EXPECT_EQ(observed.load(), 0u);
    EXPECT_EQ(client.audio_frames_accepted(), 0u);
}

TEST(UdpFragmentedReceiveTest, VariablePayloadRejectsOversizedAssembledFrame)
{
    asio::io_context io;
    UdpTransport sender(io);
    ASSERT_TRUE(sender.bind("127.0.0.1", 0).has_value());
    UdpClient client(io);
    ASSERT_TRUE(client.set_remote("127.0.0.1", sender.local_endpoint().port()).has_value());
    const auto client_ep = asio::ip::udp::endpoint(asio::ip::address_v4::loopback(),
        client.local_endpoint().port());
    client.configure_assembly(kFrameCount, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES, 20'000'000);
    std::atomic<unsigned> delivered { 0 };
    std::atomic<unsigned> observed { 0 };
    client.set_arrival_observer([&](std::uint64_t, std::uint32_t, std::uint32_t, std::int64_t) { ++observed; });
    ASSERT_TRUE(client.start_receive(aqua::config::UDP_AUDIO_PAYLOAD_BYTES, [&](std::uint64_t, std::uint64_t, std::uint32_t, std::uint32_t, std::span<const std::byte>) { ++delivered; }, false, kSsrc, aqua::net::kRtpPayloadTypeOpus).has_value());
    IoThread io_thread(io);
    ASSERT_TRUE(client.start_heartbeat(kSession, 5s));
    sender.send_to(client_ep, NetworkFrame::heartbeat_ack(kSession).encode());
    ASSERT_TRUE(wait_until([&] { return client.learned_peer_endpoint().has_value(); }));

    const auto first = NetworkFrame::audio(100, 1000, kSsrc,
        make_payload(aqua::config::UDP_AUDIO_PAYLOAD_BYTES, std::byte { 1 }),
        aqua::net::kRtpPayloadTypeOpus, 0, 2)
                           .encode();
    const auto last = NetworkFrame::audio(101, 1000, kSsrc,
        make_payload(kSecondFragmentBytes, std::byte { 2 }), aqua::net::kRtpPayloadTypeOpus, 1, 2)
                          .encode();
    sender.send_to(client_ep, first);
    sender.send_to(client_ep, last);
    ASSERT_TRUE(wait_until([&] {
        return delivered.load() != 0 || client.audio_payload_mismatches() != 0;
    }));
    EXPECT_EQ(delivered.load(), 0u);
    EXPECT_EQ(observed.load(), 0u);
    EXPECT_EQ(client.audio_payload_mismatches(), 1u);
    EXPECT_EQ(client.audio_frames_accepted(), 0u);
}

TEST(UdpFragmentedReceiveTest, DelayedLastFragmentReportsFirstFragmentArrival)
{
    asio::io_context io;
    UdpTransport sender(io);
    ASSERT_TRUE(sender.bind("127.0.0.1", 0).has_value());
    UdpClient client(io);
    ASSERT_TRUE(client.set_remote("127.0.0.1", sender.local_endpoint().port()).has_value());
    const auto client_ep = asio::ip::udp::endpoint(asio::ip::address_v4::loopback(),
        client.local_endpoint().port());
    client.configure_assembly(kFrameCount, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES, 20'000'000);
    std::int64_t observed_ns = 0;
    std::atomic<bool> got_observation { false };
    client.set_arrival_observer([&](std::uint64_t, std::uint32_t, std::uint32_t, std::int64_t ns) {
        observed_ns = ns;
        got_observation.store(true, std::memory_order_release);
    });
    ASSERT_TRUE(client.start_receive(kTwoFragmentBytes, [](std::uint64_t, std::uint64_t, std::uint32_t, std::uint32_t, std::span<const std::byte>) { }, false, kSsrc, aqua::net::kRtpPayloadTypePcm).has_value());
    IoThread io_thread(io);
    ASSERT_TRUE(client.start_heartbeat(kSession, 5s));
    sender.send_to(client_ep, NetworkFrame::heartbeat_ack(kSession).encode());
    ASSERT_TRUE(wait_until([&] { return client.learned_peer_endpoint().has_value(); }));

    const auto first = NetworkFrame::audio(100, 1000, kSsrc,
        make_payload(aqua::config::UDP_AUDIO_PAYLOAD_BYTES, std::byte { 1 }),
        aqua::net::kRtpPayloadTypePcm, 0, 2)
                           .encode();
    const auto last = NetworkFrame::audio(101, 1000, kSsrc,
        make_payload(kSecondFragmentBytes, std::byte { 2 }), aqua::net::kRtpPayloadTypePcm, 1, 2)
                          .encode();
    const auto first_sent_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch())
                                   .count();
    sender.send_to(client_ep, first);
    std::this_thread::sleep_for(40ms);
    const auto last_sent_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
    sender.send_to(client_ep, last);
    ASSERT_TRUE(wait_until([&] { return got_observation.load(std::memory_order_acquire); }));
    EXPECT_GE(observed_ns, first_sent_ns);
    EXPECT_LT(observed_ns, last_sent_ns);
}

} // namespace
