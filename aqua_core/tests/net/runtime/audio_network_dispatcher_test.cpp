// AudioNetworkDispatcher 的直接单测：共享 PCM 环 + 每流切帧 + 按流扇出。
// 覆盖：
//   - 每条流按自己的帧长从同一条环切帧，自己的 SSRC/序号发送；
//   - 会话只收自己那条流的 datagram；
//   - PCM 与 Opus 两条流各有自己的编码器，互不串包；
//   - 流释放后不再产生该流的包。

#include "aqua/runtime/audio_network_dispatcher.h"

#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/queue/audio_block_ring.h"
#include "aqua/net/control/stream_table.h"
#include "aqua/net/udp/network_frame.h"
#include "aqua/net/udp/udp_server.h"
#include "aqua/session/session_manager.h"

#include <asio.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace {

using aqua::audio::AudioBlockRing;
using aqua::audio::AudioEncoding;
using aqua::audio::AudioFormat;
using aqua::net::ServerCapabilities;
using aqua::net::StreamKey;
using aqua::net::StreamTable;
using aqua::runtime::AudioNetworkDispatcher;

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

StreamKey pcm_key(std::uint32_t packet_us)
{
    StreamKey key;
    key.codec = aqua::audio::MediaCodecKind::Pcm;
    key.sample_rate = 48000;
    key.channels = 1;
    key.encoding = AudioEncoding::PCM_F32LE;
    key.packet_us = packet_us;
    key.opus_bitrate_kbps = 0;
    return key;
}

void write_frames(AudioBlockRing& ring, std::uint32_t frames, std::byte value)
{
    std::vector<std::byte> bytes(static_cast<std::size_t>(frames) * ring.bytes_per_frame(), value);
    ASSERT_EQ(ring.write(bytes), frames);
}

// 块环 + 按流切帧 + 按流扇出：共享层只写连续 PCM；每条流按自己的帧长取帧、
// 自己的 SSRC/序号发送；会话只收自己那条流的 datagram。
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

    AudioNetworkDispatcher dispatcher(udp);
    dispatcher.set_block_ring(&ring);
    dispatcher.set_stream_context(&table, format, /*frame_count=*/8);
    ASSERT_TRUE(dispatcher.start());

    // 先写 32 帧：新流从"写入位置"开始，不会回头播这段历史。
    write_frames(ring, 32, std::byte { 0x11 });
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(10));
    (void)sink_a.take();
    (void)sink_b.take();

    // 流 A：8 帧/包（167 µs 名义时长）。
    const auto join_a = table.join(pcm_key(167));
    ASSERT_EQ(join_a.reject, aqua::net::StreamReject::None);
    ASSERT_TRUE(sessions->set_session_stream(*session_a, join_a.entry.stream_id));
    dispatcher.publish_from_realtime(true);
    // 让线程先刷新拓扑（新流从"当前写入位置"开始）：否则它会与下面的
    // 写入竞争，起点可能落在新数据之后。给足调度余量：CI/满负载机器上
    // 30ms 可能不够一次 wake+重建。
    ioc.run_for(std::chrono::milliseconds(150));

    // 再写 64 帧：流 A 应切出 8 包，序号从 32/8=4 起。
    // pump 以 sink 实收为准：frames_broadcast 在入发送队列时就计数，
    // 最后几包可能还在 ioc 的发送泵里没上线。
    write_frames(ring, 64, std::byte { 0x22 });
    dispatcher.publish_from_realtime(true);
    ASSERT_TRUE(pump_until(ioc, [&] { return sink_a.count() >= 8; },
        std::chrono::milliseconds(5000)))
        << "流 A 没有按 8 帧切出 8 个包";

    const auto a_packets = sink_a.take();
    ASSERT_EQ(a_packets.size(), 8u);
    for (std::size_t i = 0; i < a_packets.size(); ++i) {
        EXPECT_EQ(a_packets[i].ssrc, join_a.entry.ssrc);
        EXPECT_EQ(a_packets[i].sequence, 4 + i) << "序号 = 媒体帧下标 / F";
        EXPECT_EQ(a_packets[i].timestamp, 32u + static_cast<std::uint32_t>(i) * 8);
        EXPECT_EQ(a_packets[i].payload_bytes, 32u);
        EXPECT_EQ(a_packets[i].first_byte, 0x22u);
    }
    EXPECT_TRUE(sink_b.take().empty())
        << "尚未绑定任何流的会话不该收到音频（它不属于任何一条流）";

    // 流 B：同一段 PCM，但按 32 帧/包切（667 µs 名义）。
    const auto join_b = table.join(pcm_key(667));
    ASSERT_EQ(join_b.reject, aqua::net::StreamReject::None);
    ASSERT_TRUE(sessions->set_session_stream(*session_b, join_b.entry.stream_id));
    {
        const auto snap = sessions->connected_snapshot();
        ASSERT_EQ(snap->size(), 2u);
        // 快照顺序不保证（published 容器迭代序，非创建序）；排序后比对，不依赖顺序。
        std::array<std::uint32_t, 2> got { (*snap)[0].stream_id, (*snap)[1].stream_id };
        std::array<std::uint32_t, 2> want { join_a.entry.stream_id, join_b.entry.stream_id };
        std::sort(got.begin(), got.end());
        std::sort(want.begin(), want.end());
        EXPECT_EQ(got, want);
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
    dispatcher.publish_from_realtime(true);
    EXPECT_TRUE(pump_until(ioc, [&] { return sink_a.count() >= 16 && sink_b.count() >= 4; },
        std::chrono::milliseconds(5000)))
        << "两条流没有各自按自己的帧长发送: a=" << sink_a.count()
        << " b=" << sink_b.count()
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
    // 环侧不应有掉队丢帧。phase_resets 不在这里断言：本用例的流周期是
    // 167µs/667µs，5 个周期的追赶预算（<1ms）比 Windows 调度抖动还短，
    // 满载机器上晚醒超上限是机制的正常证据，不是缺陷（生产流 ≥1ms）。
    EXPECT_EQ(dispatcher.ring_skipped_frames(), 0u);

    // 最后一个订阅者离开 = 流释放：之后的写入不再产生该流的包。
    ASSERT_TRUE(table.leave(join_a.entry.stream_id));
    dispatcher.publish_from_realtime(true);
    write_frames(ring, 32, std::byte { 0x55 });
    dispatcher.publish_from_realtime(true);
    // 流 B 收到新数据 = 拓扑已刷新且发送泵在跑；再冲一会儿确保无在途包。
    ASSERT_TRUE(pump_until(
        ioc, [&] { return sink_b.count() >= 1; },
        std::chrono::milliseconds(5000)));
    ioc.run_for(std::chrono::milliseconds(30));
    const auto after_leave_a = sink_a.take();
    EXPECT_TRUE(after_leave_a.empty()) << "流 A 已释放，仍收到了音频";

    dispatcher.stop();
    udp.stop();
}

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

    AudioNetworkDispatcher dispatcher(udp);
    dispatcher.set_block_ring(&ring);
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

    const auto pcm_join = table.join(pcm_key(167));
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

    dispatcher.stop();
    udp.stop();
}

// 源静默跳变（停采 tick）：只 skip 不 write，线上应出现零负载 PT=98 时钟 marker，
// 携带跳变后的媒体时钟前沿；正常内容期间不得有 marker。
TEST(AudioNetworkDispatcherRingTest, QuiescentSkipEmitsClockMarker)
{
    asio::io_context ioc;
    DatagramSink sink(ioc);

    auto sessions = std::make_shared<aqua::session::SessionManager>();
    aqua::net::UdpServer udp(ioc, sessions);
    ASSERT_TRUE(udp.bind("127.0.0.1", 0).has_value());
    ASSERT_TRUE(udp.start().has_value());

    const auto session = sessions->create_session();
    ASSERT_TRUE(session.has_value());
    ASSERT_EQ(sessions->on_heartbeat(*session, sink.endpoint(), aqua::net::IpFamily::V4),
        aqua::session::SessionManager::HeartbeatOutcome::Established);

    ServerCapabilities caps;
    caps.allow_pcm = true;
    caps.allow_opus = false;
    caps.per_stream_packet_duration = true;
    caps.min_frame_count = 1;
    caps.max_frame_bytes = 8192;
    StreamTable table(caps, /*ssrc_seed=*/0x3333);

    const AudioFormat format { AudioEncoding::PCM_F32LE, 1, 48000 };
    AudioBlockRing ring(format.frame_bytes(), /*capacity_frames=*/4096);

    AudioNetworkDispatcher dispatcher(udp);
    dispatcher.set_block_ring(&ring);
    dispatcher.set_stream_context(&table, format, /*frame_count=*/8);
    ASSERT_TRUE(dispatcher.start());

    write_frames(ring, 32, std::byte { 0x11 });
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(10));
    (void)sink.take();

    const auto join = table.join(pcm_key(167));
    ASSERT_EQ(join.reject, aqua::net::StreamReject::None);
    ASSERT_TRUE(sessions->set_session_stream(*session, join.entry.stream_id));
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(150));
    (void)sink.take();
    // 没有跳变就没有 marker（marker 不是周期心跳，只在源跳变时发）。
    EXPECT_EQ(dispatcher.markers_sent(), 0u);

    // 停采：只推进媒体时钟，不写 PCM。
    ring.skip(64);
    dispatcher.publish_from_realtime(true);
    ASSERT_TRUE(pump_until(ioc, [&] { return sink.count() >= 1; },
        std::chrono::milliseconds(5000)))
        << "停采跳变没有产生时钟 marker";

    const auto packets = sink.take();
    ASSERT_FALSE(packets.empty());
    EXPECT_EQ(packets[0].ssrc, join.entry.ssrc);
    EXPECT_EQ(packets[0].payload_type, aqua::net::kRtpPayloadTypeClockMarker);
    EXPECT_EQ(packets[0].payload_bytes, 0u);
    // 媒体时钟前沿 = 写入位置 32 + 跳变 64 = 96;seq = 96/8 = 12。
    EXPECT_EQ(packets[0].timestamp, 96u);
    EXPECT_EQ(packets[0].sequence, 12u);
    EXPECT_GE(dispatcher.markers_sent(), 1u);

    dispatcher.stop();
    udp.stop();
}

// 切歌：先跳变再恢复内容。时钟 marker 必须先于恢复的音频上线（共用队列保序），
// 客户端先收到"时钟跳到这里"再收到音频，不必看着 seq 窟窿猜跳变还是丢包。
TEST(AudioNetworkDispatcherRingTest, SkipThenContentFlushesMarkerBeforeAudio)
{
    asio::io_context ioc;
    DatagramSink sink(ioc);

    auto sessions = std::make_shared<aqua::session::SessionManager>();
    aqua::net::UdpServer udp(ioc, sessions);
    ASSERT_TRUE(udp.bind("127.0.0.1", 0).has_value());
    ASSERT_TRUE(udp.start().has_value());

    const auto session = sessions->create_session();
    ASSERT_TRUE(session.has_value());
    ASSERT_EQ(sessions->on_heartbeat(*session, sink.endpoint(), aqua::net::IpFamily::V4),
        aqua::session::SessionManager::HeartbeatOutcome::Established);

    ServerCapabilities caps;
    caps.allow_pcm = true;
    caps.allow_opus = false;
    caps.per_stream_packet_duration = true;
    caps.min_frame_count = 1;
    caps.max_frame_bytes = 8192;
    StreamTable table(caps, /*ssrc_seed=*/0x4444);

    const AudioFormat format { AudioEncoding::PCM_F32LE, 1, 48000 };
    AudioBlockRing ring(format.frame_bytes(), /*capacity_frames=*/4096);

    AudioNetworkDispatcher dispatcher(udp);
    dispatcher.set_block_ring(&ring);
    dispatcher.set_stream_context(&table, format, /*frame_count=*/8);
    ASSERT_TRUE(dispatcher.start());

    write_frames(ring, 32, std::byte { 0x11 });
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(10));
    (void)sink.take();

    const auto join = table.join(pcm_key(167));
    ASSERT_EQ(join.reject, aqua::net::StreamReject::None);
    ASSERT_TRUE(sessions->set_session_stream(*session, join.entry.stream_id));
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(150));
    (void)sink.take();

    // 跳变 64 帧后立即恢复 64 帧内容。
    ring.skip(64);
    write_frames(ring, 64, std::byte { 0x22 });
    dispatcher.publish_from_realtime(true);
    ASSERT_TRUE(pump_until(ioc, [&] { return sink.count() >= 2; },
        std::chrono::milliseconds(5000)))
        << "跳变后没有同时收到 marker 与音频";

    const auto packets = sink.take();
    ASSERT_GE(packets.size(), 2u);
    // marker 在前，音频在后。
    EXPECT_EQ(packets[0].ssrc, join.entry.ssrc);
    EXPECT_EQ(packets[0].payload_type, aqua::net::kRtpPayloadTypeClockMarker);
    EXPECT_EQ(packets[0].payload_bytes, 0u);
    EXPECT_EQ(packets[1].payload_type, aqua::net::kRtpPayloadTypePcm);
    EXPECT_EQ(packets[1].first_byte, 0x22u);
    // 恢复首帧媒体位置 = 32 + 64 = 96;seq = 96/8 = 12。
    EXPECT_EQ(packets[1].timestamp, 96u);
    EXPECT_EQ(packets[1].sequence, 12u);
    EXPECT_GE(dispatcher.markers_sent(), 1u);

    dispatcher.stop();
    udp.stop();
}

} // namespace