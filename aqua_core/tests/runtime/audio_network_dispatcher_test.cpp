// AudioNetworkDispatcher 的直接单测：共享 PCM 环 + 每流切帧 + 按流扇出。
// 覆盖：
//   - 每条流按自己的帧长从同一条环切帧，自己的 SSRC/序号发送；
//   - 会话只收自己那条流的 datagram；
//   - PCM 与 Opus 两条流各有自己的编码器，互不串包；
//   - 流释放后不再产生该流的包；
//   - wire seq 纯游标单调：2/3 分片帧内与跨帧严格 +1，单分片跨媒体跳变
//     不回锚，拓扑重建保留游标;marker 不占内容 seq 空间。
//   - 拓扑重建 delta 复用幸存上下文：已编码未发的队列积压零丢失（ts 全序列连续）。

#include "aqua/runtime/audio_network_dispatcher.h"

#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/buffer/audio_block_ring.h"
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

namespace aqua::runtime {

class AudioNetworkDispatcherMarkerTest : public ::testing::Test {
public:
    void Exercise();
};

class AudioNetworkDispatcherTimingTest : public ::testing::Test {
public:
    void Exercise();
};

} // namespace aqua::runtime

namespace {

using aqua::audio::AudioBlockRing;
using aqua::audio::AudioEncoding;
using aqua::audio::AudioFormat;
using aqua::net::ServerCapabilities;
using aqua::net::StreamKey;
using aqua::net::StreamTable;
using aqua::runtime::AudioNetworkDispatcher;

class FixedTimingEncoder final : public aqua::audio::MediaEncoder {
public:
    explicit FixedTimingEncoder(aqua::audio::CodecTimingStats stats) : stats_(stats) { }

    [[nodiscard]] aqua::audio::MediaCodecKind codec() const noexcept override
    {
        return aqua::audio::MediaCodecKind::Pcm;
    }

    [[nodiscard]] std::span<const std::byte> encode(
        const aqua::audio::AudioFrame&) noexcept override
    {
        return { };
    }

    [[nodiscard]] aqua::audio::CodecTimingStats take_encode_timing() const noexcept override
    {
        return stats_;
    }

private:
    aqua::audio::CodecTimingStats stats_;
};

struct ReceivedDatagram {
    std::uint32_t ssrc = 0;
    std::uint16_t sequence = 0;
    std::uint32_t timestamp = 0;
    std::uint8_t payload_type = 0;
    std::size_t payload_bytes = 0;
    std::uint8_t first_byte = 0;
    std::vector<std::byte> payload;
    std::uint8_t fragment_index = 0;
    std::uint8_t fragment_count = 1;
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

    [[nodiscard]] std::size_t count_first_byte(std::uint8_t value)
    {
        std::lock_guard lock(mutex_);
        return static_cast<std::size_t>(std::count_if(received_.begin(), received_.end(),
            [value](const ReceivedDatagram& packet) { return packet.first_byte == value; }));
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
                            std::vector<std::byte>(frame->payload().begin(), frame->payload().end()),
                            frame->fragment_index(), frame->fragment_count() });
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

StreamKey pcm_key(std::uint32_t packet_us, std::uint32_t channels = 1,
    std::uint32_t sample_rate = 48000)
{
    StreamKey key;
    key.codec = aqua::audio::MediaCodecKind::Pcm;
    key.sample_rate = sample_rate;
    key.channels = channels;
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

} // namespace

namespace aqua::runtime {

// 确定性满队列回归，不启动 worker/UDP：
//   1. marker 入队失败不得清 pending/time，也不得消费下一帧内容；
//   2. 队列腾出空位后，marker 必须先入队；
//   3. 同一恢复点的音频随后入队，queue 内严格 marker → audio。
void AudioNetworkDispatcherMarkerTest::Exercise()
{
    using aqua::audio::EncodedFrame;
    using aqua::audio::MediaCodecKind;

    constexpr std::uint32_t kPacketFrames = 8;
    const AudioFormat format { AudioEncoding::PCM_F32LE, 1, 48000 };
    const auto frame_bytes = format.bytes_for_frames(kPacketFrames);
    ASSERT_GT(frame_bytes, 0u);

    asio::io_context ioc;
    auto sessions = std::make_shared<aqua::session::SessionManager>();
    aqua::net::UdpServer udp(ioc, sessions);
    AudioNetworkDispatcher dispatcher(udp);
    AudioBlockRing ring(format.frame_bytes(), /*capacity_frames=*/64);
    dispatcher.set_block_ring(&ring);

    AudioNetworkDispatcher::StreamContext ctx(/*id=*/1, /*ssrc=*/0x1234u,
        kPacketFrames, MediaCodecKind::Pcm, /*queue_capacity=*/2,
        static_cast<std::uint32_t>(frame_bytes));
    ctx.packetizer = std::make_unique<aqua::audio::StreamPacketizer>(
        kPacketFrames, format.frame_bytes());
    ctx.frame_buffer.assign(frame_bytes, std::byte { 0 });
    ctx.owned_encoder = aqua::audio::make_media_encoder(
        MediaCodecKind::Pcm, format, kPacketFrames);
    ASSERT_NE(ctx.owned_encoder, nullptr);
    ctx.encoder = ctx.owned_encoder.get();

    // 先放一段历史内容，再把切分游标放到源跳变后的恢复点。
    const std::vector<std::byte> old_audio(
        static_cast<std::size_t>(kPacketFrames) * format.frame_bytes(), std::byte { 0x11 });
    ASSERT_EQ(ring.write(old_audio), kPacketFrames);
    ctx.packetizer->reset(kPacketFrames);

    // 队列已满：后续 marker 与音频都没有空位。
    const std::vector<std::byte> queued_audio(frame_bytes, std::byte { 0x44 });
    ASSERT_TRUE(ctx.queue.push(0, 0, queued_audio));
    ASSERT_TRUE(ctx.queue.push(1, kPacketFrames, queued_audio));

    constexpr std::uint64_t kSkipFrames = 8;
    ring.skip(kSkipFrames);
    const std::vector<std::byte> resumed_audio(
        static_cast<std::size_t>(kPacketFrames) * format.frame_bytes(), std::byte { 0x22 });
    ASSERT_EQ(ring.write(resumed_audio), kPacketFrames);
    const auto marker_time_before = ctx.last_marker_time;

    // poll 首次尝试失败：pending 必须保留，marker 计数/节流时间都不得推进。
    dispatcher.poll_skip_markers(ctx);
    EXPECT_TRUE(ctx.marker_pending);
    EXPECT_EQ(ctx.pending_media, 3u * kPacketFrames); // 写入前沿（16 样本 + 8 跳变）
    EXPECT_EQ(ctx.last_marker_time, marker_time_before);
    EXPECT_EQ(dispatcher.markers_sent_, 0u);

    // 下一帧内容也不得被消费/编码；否则队列腾出空位后音频可能抢在 marker 前。
    EXPECT_FALSE(dispatcher.encode_one(ctx));
    EXPECT_TRUE(ctx.marker_pending);
    EXPECT_EQ(ctx.packetizer->cursor(), kPacketFrames);
    EXPECT_EQ(dispatcher.markers_sent_, 0u);

    // 腾出两个槽位：先成功入 marker，再处理恢复点音频，二者可同时在队列内保序。
    EXPECT_TRUE(ctx.queue.consume_one([](const EncodedFrame&) noexcept { }));
    EXPECT_TRUE(ctx.queue.consume_one([](const EncodedFrame&) noexcept { }));
    EXPECT_TRUE(dispatcher.encode_one(ctx));
    EXPECT_FALSE(ctx.marker_pending);
    EXPECT_EQ(ctx.packetizer->cursor(), kPacketFrames);
    EXPECT_EQ(dispatcher.markers_sent_, 1u);
    EXPECT_NE(ctx.last_marker_time, marker_time_before);

    EXPECT_TRUE(dispatcher.encode_one(ctx));
    EXPECT_EQ(ctx.packetizer->cursor(), 2u * kPacketFrames);

    EXPECT_TRUE(ctx.queue.consume_one([&](const EncodedFrame& frame) noexcept {
        EXPECT_TRUE(frame.clock_marker);
        EXPECT_TRUE(frame.payload.empty());
        EXPECT_EQ(frame.timestamp, 2u * kPacketFrames);
        EXPECT_EQ(frame.sequence, 2u);
    }));
    EXPECT_TRUE(ctx.queue.consume_one([&](const EncodedFrame& frame) noexcept {
        EXPECT_FALSE(frame.clock_marker);
        ASSERT_EQ(frame.payload.size(), frame_bytes);
        EXPECT_EQ(frame.payload[0], std::byte { 0x22 });
        EXPECT_EQ(frame.timestamp, 2u * kPacketFrames);
        EXPECT_EQ(frame.sequence, 2u);
    }));
    EXPECT_TRUE(ctx.queue.empty());

    // 静默期没有完整恢复帧：即使 marker_pending，encode_one 也不得绕过
    // poll_skip_markers 的墙钟节流提前 flush。
    ctx.last_marker_time = std::chrono::steady_clock::now();
    ctx.last_skip_total = ring.total_skipped_frames();
    ring.skip(kSkipFrames);
    dispatcher.poll_skip_markers(ctx);
    EXPECT_TRUE(ctx.marker_pending);
    EXPECT_FALSE(dispatcher.encode_one(ctx));
    EXPECT_TRUE(ctx.marker_pending);
    EXPECT_EQ(ctx.packetizer->cursor(), 2u * kPacketFrames);
    EXPECT_EQ(dispatcher.markers_sent_, 1u);
}

// 两条流编码帧数不同时，mean 必须按 count 加权；p99/max 仍保留跨流最大值语义。
void AudioNetworkDispatcherTimingTest::Exercise()
{
    asio::io_context ioc;
    auto sessions = std::make_shared<aqua::session::SessionManager>();
    aqua::net::UdpServer udp(ioc, sessions);
    AudioNetworkDispatcher dispatcher(udp);

    auto contexts = std::make_shared<AudioNetworkDispatcher::ContextList>();
    auto add_stream = [&](std::uint32_t id, aqua::audio::CodecTimingStats stats) {
        auto ctx = std::make_shared<AudioNetworkDispatcher::StreamContext>(
            id, id, /*packet_frames=*/8, aqua::audio::MediaCodecKind::Pcm,
            /*queue_capacity=*/1, /*max_payload=*/64);
        ctx->owned_encoder = std::make_unique<FixedTimingEncoder>(stats);
        ctx->encoder = ctx->owned_encoder.get();
        contexts->push_back(std::move(ctx));
    };

    add_stream(1, aqua::audio::CodecTimingStats {
        .mean_us = 100.0, .p50_us = 100.0, .p99_us = 120.0, .max_us = 150.0,
        .count = 1 });
    add_stream(2, aqua::audio::CodecTimingStats {
        .mean_us = 20.0, .p50_us = 20.0, .p99_us = 30.0, .max_us = 40.0,
        .count = 3 });
    dispatcher.contexts_ = std::move(contexts);

    const auto aggregate = dispatcher.take_encode_timing();
    EXPECT_DOUBLE_EQ(aggregate.mean_us, 40.0); // (100*1 + 20*3) / (1+3)
    EXPECT_DOUBLE_EQ(aggregate.p99_us, 120.0);
    EXPECT_DOUBLE_EQ(aggregate.max_us, 150.0);
}

} // namespace aqua::runtime

namespace {

using aqua::runtime::AudioNetworkDispatcherMarkerTest;
using aqua::runtime::AudioNetworkDispatcherTimingTest;

TEST_F(AudioNetworkDispatcherMarkerTest, PendingMarkerSurvivesFullQueueAndPrecedesAudio)
{
    Exercise();
}

TEST_F(AudioNetworkDispatcherTimingTest, MeanIsWeightedByEncodedFrameCount)
{
    Exercise();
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

    const AudioFormat format { AudioEncoding::PCM_F32LE, 1, 8000 };
    AudioBlockRing ring(format.frame_bytes(), /*capacity_frames=*/4096);

    AudioNetworkDispatcher dispatcher(udp);
    dispatcher.set_block_ring(&ring);
    dispatcher.set_stream_context(&table, format, /*packet_frames=*/8);
    ASSERT_TRUE(dispatcher.start());

    // 先写 32 帧：新流从"写入位置"开始，不会回头播这段历史。
    write_frames(ring, 32, std::byte { 0x11 });
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(10));
    (void)sink_a.take();
    (void)sink_b.take();

    // 流 A：8 帧/包（8 kHz 下 1 ms，满足产品包时长下限）。
    const auto join_a = table.join(pcm_key(1000, /*channels=*/1, /*sample_rate=*/8000));
    ASSERT_EQ(join_a.reject, aqua::net::StreamReject::None);
    ASSERT_TRUE(sessions->set_session_stream(*session_a, join_a.entry.stream_id));
    dispatcher.publish_from_realtime(true);
    const auto expected_generation_a = table.generation();
    ASSERT_TRUE(pump_until(ioc, [&] {
        return dispatcher.stream_context_generation() == expected_generation_a;
    }, std::chrono::milliseconds(5000)))
        << "流 A 上下文没有在写入基线批次前建立";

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

    // 流 B：同一段 PCM，但按 32 帧/包切（8 kHz 下 4 ms）。
    const auto join_b = table.join(pcm_key(4000, /*channels=*/1, /*sample_rate=*/8000));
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
    const auto expected_generation = table.generation();
    ASSERT_TRUE(pump_until(ioc, [&] {
        return dispatcher.stream_context_generation() == expected_generation;
    }, std::chrono::milliseconds(5000)))
        << "新流上下文没有在写入基线批次前建立";

    // 先确认新流拓扑已激活，再用独立字节批次同步；迟到旧批次不会污染计数断言。
    write_frames(ring, 128, std::byte { 0x33 });
    dispatcher.publish_from_realtime(true);
    ASSERT_TRUE(pump_until(ioc, [&] { return sink_b.count() >= 1; },
        std::chrono::milliseconds(5000)))
        << "新流没有进入发送拓扑";

    write_frames(ring, 128, std::byte { 0x66 });
    dispatcher.publish_from_realtime(true);
    ASSERT_TRUE(pump_until(ioc, [&] {
        return sink_a.count_first_byte(0x66) >= 16 && sink_b.count_first_byte(0x66) >= 4;
    }, std::chrono::milliseconds(5000)))
        << "两条流没有完成独立基线批次";
    const auto warmup_b = sink_b.take();
    std::vector<ReceivedDatagram> warmup_b_packets;
    for (const auto& packet : warmup_b) {
        if (packet.first_byte == 0x66) {
            warmup_b_packets.push_back(packet);
        }
    }
    ASSERT_EQ(warmup_b_packets.size(), 4u);
    const auto warmup_a = sink_a.take();
    EXPECT_EQ(static_cast<std::size_t>(std::count_if(warmup_a.begin(), warmup_a.end(),
                  [](const ReceivedDatagram& packet) { return packet.first_byte == 0x66; })),
        16u);

    write_frames(ring, 128, std::byte { 0x44 });
    dispatcher.publish_from_realtime(true);
    EXPECT_TRUE(pump_until(ioc, [&] {
        return sink_a.count_first_byte(0x44) >= 16 && sink_b.count_first_byte(0x44) >= 4;
    }, std::chrono::milliseconds(5000)))
        << "两条流没有各自按自己的帧长发送: a=" << sink_a.count()
        << " b=" << sink_b.count()
        << " enc_fail=" << dispatcher.encode_failures()
        << " no_clients=" << dispatcher.frames_without_clients();

    const auto b_received = sink_b.take();
    std::vector<ReceivedDatagram> b_packets;
    for (const auto& packet : b_received) {
        if (packet.first_byte == 0x44) {
            b_packets.push_back(packet);
        }
    }
    ASSERT_EQ(b_packets.size(), 4u);
    for (std::size_t i = 0; i < b_packets.size(); ++i) {
        EXPECT_EQ(b_packets[i].ssrc, join_b.entry.ssrc);
        EXPECT_EQ(b_packets[i].sequence,
            static_cast<std::uint16_t>(warmup_b_packets.back().sequence + 1 + i))
            << "同一段 PCM 的另一种切法，序号跨批次继续递增";
        EXPECT_EQ(b_packets[i].payload_bytes, 128u);
        EXPECT_EQ(b_packets[i].first_byte, 0x44u);
    }
    const auto a_received = sink_a.take();
    std::vector<ReceivedDatagram> a_more;
    for (const auto& packet : a_received) {
        if (packet.first_byte == 0x44) {
            a_more.push_back(packet);
        }
    }
    EXPECT_EQ(a_more.size(), 16u) << "同一条共享 PCM 同时供两条不同帧长的流";
    EXPECT_NE(join_a.entry.ssrc, join_b.entry.ssrc) << "两条流必须是不同流身份";
    // 环侧不应有掉队丢帧。phase_resets 不在这里断言：本用例的流周期是
    // 1ms/4ms，5 个周期的追赶预算比 Windows 调度抖动还短，
    // 满载机器上晚醒超上限是机制的正常证据，不是缺陷。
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
    dispatcher.set_stream_context(&table, format, /*packet_frames=*/8);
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

    const auto pcm_join = table.join(pcm_key(500));
    const auto opus_join = table.join(opus_key);
    ASSERT_EQ(pcm_join.reject, aqua::net::StreamReject::None);
    ASSERT_EQ(opus_join.reject, aqua::net::StreamReject::None);
    ASSERT_TRUE(sessions->set_session_stream(*pcm_session, pcm_join.entry.stream_id));
    ASSERT_TRUE(sessions->set_session_stream(*opus_session, opus_join.entry.stream_id));
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(150));

    // 240 帧：PCM 流 10 包（24 帧/包），Opus 流 2 包（120 帧/包）。
    write_frames(ring, 240, std::byte { 0x33 });
    dispatcher.publish_from_realtime(true);
    ASSERT_TRUE(pump_until(ioc, [&] {
        return pcm_sink.count() >= 10 && opus_sink.count() >= 2;
    }, std::chrono::milliseconds(5000)))
        << "两条流的帧没有全部发出: pcm=" << pcm_sink.count()
        << " opus=" << opus_sink.count();

    const auto pcm_packets = pcm_sink.take();
    ASSERT_EQ(pcm_packets.size(), 10u);
    for (const auto& packet : pcm_packets) {
        EXPECT_EQ(packet.ssrc, pcm_join.entry.ssrc);
        EXPECT_EQ(packet.payload_type, aqua::net::kRtpPayloadTypePcm);
        EXPECT_EQ(packet.payload_bytes, 24u * format.frame_bytes());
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
        EXPECT_NE(packet.payload_bytes, 24u * format.frame_bytes())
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

    const AudioFormat format { AudioEncoding::PCM_F32LE, 1, 8000 };
    AudioBlockRing ring(format.frame_bytes(), /*capacity_frames=*/4096);

    AudioNetworkDispatcher dispatcher(udp);
    dispatcher.set_block_ring(&ring);
    dispatcher.set_stream_context(&table, format, /*packet_frames=*/8);
    ASSERT_TRUE(dispatcher.start());

    write_frames(ring, 32, std::byte { 0x11 });
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(10));
    (void)sink.take();

    const auto join = table.join(pcm_key(1000, /*channels=*/1, /*sample_rate=*/8000));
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

    const AudioFormat format { AudioEncoding::PCM_F32LE, 1, 8000 };
    AudioBlockRing ring(format.frame_bytes(), /*capacity_frames=*/4096);

    AudioNetworkDispatcher dispatcher(udp);
    dispatcher.set_block_ring(&ring);
    dispatcher.set_stream_context(&table, format, /*packet_frames=*/8);
    ASSERT_TRUE(dispatcher.start());

    write_frames(ring, 32, std::byte { 0x11 });
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(10));
    (void)sink.take();

    const auto join = table.join(pcm_key(1000, /*channels=*/1, /*sample_rate=*/8000));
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

// 2 分片帧（2ch f32 4ms = 1536B → 1400+136）。wire seq 逐 datagram 严格 +1，
// 跨分片、跨帧都不回锚：第 k 帧首片 seq = 锚点+2k，领先媒体帧序号（锚点+k）——
// 旧"单分片重锚到帧序号"的算术在多分片帧之后会让 seq 倒退，这里锁定纯游标口径。
TEST(AudioNetworkDispatcherRingTest, TwoFragmentFramesKeepWireSeqStrictlyMonotonic)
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
    StreamTable table(caps, /*ssrc_seed=*/0x5555);

    const AudioFormat format { AudioEncoding::PCM_F32LE, 2, 48000 };
    AudioBlockRing ring(format.frame_bytes(), /*capacity_frames=*/4096);

    AudioNetworkDispatcher dispatcher(udp);
    dispatcher.set_block_ring(&ring);
    dispatcher.set_stream_context(&table, format, /*packet_frames=*/8);
    ASSERT_TRUE(dispatcher.start());

    // 历史 384 帧（= 2 个 192 帧的包）：新流从写入位置起跑，首帧锚点 = 384/192 = 2。
    write_frames(ring, 384, std::byte { 0x11 });
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(10));
    (void)sink.take();

    const auto join = table.join(pcm_key(4000, /*channels=*/2)); // F=192，1536B → 2 分片
    ASSERT_EQ(join.reject, aqua::net::StreamReject::None);
    ASSERT_EQ(join.entry.packet_frames, 192u);
    ASSERT_TRUE(sessions->set_session_stream(*session, join.entry.stream_id));
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(150));
    (void)sink.take();

    // 5 帧内容 → 10 个 datagram。
    write_frames(ring, 960, std::byte { 0x22 });
    dispatcher.publish_from_realtime(true);
    ASSERT_TRUE(pump_until(ioc, [&] { return sink.count() >= 10; },
        std::chrono::milliseconds(5000)))
        << "2 分片流没有发出 10 个 datagram";

    const auto packets = sink.take();
    ASSERT_EQ(packets.size(), 10u);
    for (std::size_t i = 0; i < packets.size(); ++i) {
        EXPECT_EQ(packets[i].ssrc, join.entry.ssrc);
        EXPECT_EQ(packets[i].payload_type, aqua::net::kRtpPayloadTypePcm);
        EXPECT_EQ(packets[i].sequence, static_cast<std::uint16_t>(2 + i))
            << "wire seq 必须逐 datagram 严格 +1（i=" << i << "）";
        EXPECT_EQ(packets[i].fragment_count, 2u);
        EXPECT_EQ(packets[i].fragment_index, static_cast<std::uint8_t>(i % 2));
        EXPECT_EQ(packets[i].timestamp, 384u + static_cast<std::uint32_t>(i / 2) * 192)
            << "同帧分片共享 timestamp";
        EXPECT_EQ(packets[i].payload_bytes, i % 2 == 0 ? 1400u : 136u);
        EXPECT_EQ(packets[i].first_byte, 0x22u);
    }
    // 反重锚显式断言：第 k 帧（k>=1）首片 seq = 2+2k，不等于媒体帧序号 2+k。
    for (std::size_t k = 1; k < 5; ++k) {
        EXPECT_EQ(packets[2 * k].sequence, static_cast<std::uint16_t>(2 + 2 * k));
        EXPECT_NE(packets[2 * k].sequence, static_cast<std::uint16_t>(2 + k))
            << "帧边界不得把游标拉回帧序号";
    }
    EXPECT_EQ(dispatcher.encode_failures(), 0u);

    dispatcher.stop();
    udp.stop();
}

// 3 分片帧（8ch f32 2ms = 3072B → 1400+1400+272）。与 2 分片同口径：
// 15 个 datagram 的 seq 严格 +1，帧内共享 timestamp，分片下标循环 0/1/2。
TEST(AudioNetworkDispatcherRingTest, ThreeFragmentFramesKeepWireSeqStrictlyMonotonic)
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
    StreamTable table(caps, /*ssrc_seed=*/0x6666);

    const AudioFormat format { AudioEncoding::PCM_F32LE, 8, 48000 };
    AudioBlockRing ring(format.frame_bytes(), /*capacity_frames=*/4096);

    AudioNetworkDispatcher dispatcher(udp);
    dispatcher.set_block_ring(&ring);
    dispatcher.set_stream_context(&table, format, /*packet_frames=*/8);
    ASSERT_TRUE(dispatcher.start());

    // 历史 192 帧（= 2 个 96 帧的包）：首帧锚点 = 192/96 = 2。
    write_frames(ring, 192, std::byte { 0x11 });
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(10));
    (void)sink.take();

    const auto join = table.join(pcm_key(2000, /*channels=*/8)); // F=96，3072B → 3 分片
    ASSERT_EQ(join.reject, aqua::net::StreamReject::None);
    ASSERT_EQ(join.entry.packet_frames, 96u);
    ASSERT_TRUE(sessions->set_session_stream(*session, join.entry.stream_id));
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(150));
    (void)sink.take();

    // 5 帧内容 → 15 个 datagram。
    write_frames(ring, 480, std::byte { 0x22 });
    dispatcher.publish_from_realtime(true);
    ASSERT_TRUE(pump_until(ioc, [&] { return sink.count() >= 15; },
        std::chrono::milliseconds(5000)))
        << "3 分片流没有发出 15 个 datagram";

    const auto packets = sink.take();
    ASSERT_EQ(packets.size(), 15u);
    constexpr std::size_t piece_bytes[3] = { 1400, 1400, 272 };
    for (std::size_t i = 0; i < packets.size(); ++i) {
        EXPECT_EQ(packets[i].ssrc, join.entry.ssrc);
        EXPECT_EQ(packets[i].payload_type, aqua::net::kRtpPayloadTypePcm);
        EXPECT_EQ(packets[i].sequence, static_cast<std::uint16_t>(2 + i))
            << "wire seq 必须逐 datagram 严格 +1（i=" << i << "）";
        EXPECT_EQ(packets[i].fragment_count, 3u);
        EXPECT_EQ(packets[i].fragment_index, static_cast<std::uint8_t>(i % 3));
        EXPECT_EQ(packets[i].timestamp, 192u + static_cast<std::uint32_t>(i / 3) * 96)
            << "同帧分片共享 timestamp";
        EXPECT_EQ(packets[i].payload_bytes, piece_bytes[i % 3]);
        EXPECT_EQ(packets[i].first_byte, 0x22u);
    }
    // 反重锚：第 k 帧（k>=1）首片 seq = 2+3k，领先媒体帧序号 2+k。
    for (std::size_t k = 1; k < 5; ++k) {
        EXPECT_EQ(packets[3 * k].sequence, static_cast<std::uint16_t>(2 + 3 * k));
        EXPECT_NE(packets[3 * k].sequence, static_cast<std::uint16_t>(2 + k))
            << "帧边界不得把游标拉回帧序号";
    }
    EXPECT_EQ(dispatcher.encode_failures(), 0u);

    dispatcher.stop();
    udp.stop();
}

// 单分片流跨媒体跳变不得重锚。源 skip 后 frame.sequence 前跳（媒体帧序号
// 20..27），但 wire seq 必须从游标继续 12..19——旧实现把单分片 seq 重锚到帧序号，
// 会在线上制造 seq 窟窿（本用例在旧实现下失败）。跳变只在 timestamp 表达（96→160），
// marker 按媒体帧量化（seq=20）但不占内容 seq 空间：恢复首帧 seq 仍是 11+1=12。
TEST(AudioNetworkDispatcherRingTest, SingleFragmentSeqDoesNotReanchorAcrossMediaSkip)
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
    StreamTable table(caps, /*ssrc_seed=*/0x7777);

    const AudioFormat format { AudioEncoding::PCM_F32LE, 1, 8000 };
    AudioBlockRing ring(format.frame_bytes(), /*capacity_frames=*/4096);

    AudioNetworkDispatcher dispatcher(udp);
    dispatcher.set_block_ring(&ring);
    dispatcher.set_stream_context(&table, format, /*packet_frames=*/8);
    ASSERT_TRUE(dispatcher.start());

    write_frames(ring, 32, std::byte { 0x11 });
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(10));
    (void)sink.take();

    const auto join = table.join(pcm_key(1000, /*channels=*/1, /*sample_rate=*/8000)); // F=8，32B → 单分片
    ASSERT_EQ(join.reject, aqua::net::StreamReject::None);
    ASSERT_TRUE(sessions->set_session_stream(*session, join.entry.stream_id));
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(150));
    (void)sink.take();

    // 第一批内容：8 包，seq 4..11（锚点 32/8=4），ts 32..88。
    write_frames(ring, 64, std::byte { 0x22 });
    dispatcher.publish_from_realtime(true);
    ASSERT_TRUE(pump_until(ioc, [&] { return sink.count() >= 8; },
        std::chrono::milliseconds(5000)));
    const auto first_batch = sink.take();
    ASSERT_EQ(first_batch.size(), 8u);
    for (std::size_t i = 0; i < first_batch.size(); ++i) {
        EXPECT_EQ(first_batch[i].sequence, static_cast<std::uint16_t>(4 + i));
        EXPECT_EQ(first_batch[i].timestamp, 32u + static_cast<std::uint32_t>(i) * 8);
        EXPECT_EQ(first_batch[i].fragment_count, 1u);
    }

    // 停采跳变 64 帧：只推进媒体时钟。marker 携带前沿 96+64=160，seq=160/8=20
    // （媒体量化口径，仅注解;不占内容 seq 空间）。
    ring.skip(64);
    dispatcher.publish_from_realtime(true);
    ASSERT_TRUE(pump_until(ioc, [&] { return sink.count() >= 1; },
        std::chrono::milliseconds(5000)))
        << "停采跳变没有产生时钟 marker";
    const auto markers = sink.take();
    ASSERT_FALSE(markers.empty());
    for (const auto& m : markers) {
        EXPECT_EQ(m.payload_type, aqua::net::kRtpPayloadTypeClockMarker);
        EXPECT_EQ(m.payload_bytes, 0u);
        EXPECT_EQ(m.timestamp, 160u);
        EXPECT_EQ(m.sequence, 20u);
    }

    // 恢复内容：媒体帧序号跳到 20..27，但 wire seq 必须从游标继续 12..19。
    write_frames(ring, 64, std::byte { 0x33 });
    dispatcher.publish_from_realtime(true);
    ASSERT_TRUE(pump_until(ioc, [&] { return sink.count() >= 8; },
        std::chrono::milliseconds(5000)))
        << "跳变恢复后没有发出 8 个内容包";
    const auto resumed = sink.take();
    ASSERT_EQ(resumed.size(), 8u);
    for (std::size_t i = 0; i < resumed.size(); ++i) {
        EXPECT_EQ(resumed[i].payload_type, aqua::net::kRtpPayloadTypePcm);
        EXPECT_EQ(resumed[i].sequence, static_cast<std::uint16_t>(12 + i))
            << "单分片 seq 不得重锚到媒体帧序号（20+i），必须游标续增";
        EXPECT_EQ(resumed[i].timestamp, 160u + static_cast<std::uint32_t>(i) * 8)
            << "媒体跳变只在 timestamp 表达";
        EXPECT_EQ(resumed[i].first_byte, 0x33u);
    }
    // marker 不占内容 seq 空间：恢复首帧 = 跳变前末帧 seq + 1。
    EXPECT_EQ(resumed[0].sequence, static_cast<std::uint16_t>(first_batch.back().sequence + 1));

    dispatcher.stop();
    udp.stop();
}

// 拓扑重建（别的流加入）不得让幸存流的 wire seq 回锚。2 分片流发完 3 帧
// （seq 2..7，游标停在 8，媒体帧序号才到 5）后新流加入触发 rebuild——旧上下文
// 销毁时若不保留游标，首帧锚定会把 seq 拉回 5（倒退）。保留后必须续增 8..11。
TEST(AudioNetworkDispatcherRingTest, WireSeqCursorSurvivesTopologyRebuild)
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
    StreamTable table(caps, /*ssrc_seed=*/0x8888);

    const AudioFormat format { AudioEncoding::PCM_F32LE, 2, 48000 };
    AudioBlockRing ring(format.frame_bytes(), /*capacity_frames=*/4096);

    AudioNetworkDispatcher dispatcher(udp);
    dispatcher.set_block_ring(&ring);
    dispatcher.set_stream_context(&table, format, /*packet_frames=*/8);
    ASSERT_TRUE(dispatcher.start());

    write_frames(ring, 384, std::byte { 0x11 });
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(10));
    (void)sink_a.take();

    const auto join_a = table.join(pcm_key(4000, /*channels=*/2)); // F=192 → 2 分片
    ASSERT_EQ(join_a.reject, aqua::net::StreamReject::None);
    ASSERT_TRUE(sessions->set_session_stream(*session_a, join_a.entry.stream_id));
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(150));
    (void)sink_a.take();

    // 3 帧 → 6 datagram，seq 2..7;游标停在 8，而下一帧的媒体帧序号是 5。
    write_frames(ring, 576, std::byte { 0x22 });
    dispatcher.publish_from_realtime(true);
    ASSERT_TRUE(pump_until(ioc, [&] { return sink_a.count() >= 6; },
        std::chrono::milliseconds(5000)));
    const auto before = sink_a.take();
    ASSERT_EQ(before.size(), 6u);
    for (std::size_t i = 0; i < before.size(); ++i) {
        EXPECT_EQ(before[i].sequence, static_cast<std::uint16_t>(2 + i));
    }

    // 新流加入 → 流表 generation 变化 → 上下文重建。
    const auto join_b = table.join(pcm_key(2000, /*channels=*/2)); // F=96，768B → 单分片
    ASSERT_EQ(join_b.reject, aqua::net::StreamReject::None);
    ASSERT_TRUE(sessions->set_session_stream(*session_b, join_b.entry.stream_id));
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(150));
    (void)sink_a.take();
    (void)sink_b.take();

    // 再写 2 帧（流 A 视角）：seq 必须从 8 续增，不得回锚到媒体帧序号 5。
    write_frames(ring, 384, std::byte { 0x33 });
    dispatcher.publish_from_realtime(true);
    ASSERT_TRUE(pump_until(ioc, [&] { return sink_a.count() >= 4; },
        std::chrono::milliseconds(5000)))
        << "拓扑重建后流 A 没有继续发送";
    const auto after = sink_a.take();
    ASSERT_EQ(after.size(), 4u);
    for (std::size_t i = 0; i < after.size(); ++i) {
        EXPECT_EQ(after[i].ssrc, join_a.entry.ssrc);
        EXPECT_EQ(after[i].sequence, static_cast<std::uint16_t>(8 + i))
            << "拓扑重建不得让幸存流的 wire seq 回锚/倒退";
        EXPECT_EQ(after[i].fragment_count, 2u);
        EXPECT_EQ(after[i].timestamp, 960u + static_cast<std::uint32_t>(i / 2) * 192);
        EXPECT_EQ(after[i].first_byte, 0x33u);
    }
    (void)sink_b.take();

    dispatcher.stop();
    udp.stop();
}

// 残留：拓扑重建不得丢掉幸存流"已编码未发出"的队列积压。4ms 帧长让编码
// 跑在发送前面形成队列深度：burst 上线后立刻让另一条流加入触发 rebuild——全量
// 重建随旧 context 销毁旧队列，积压帧凭空消失（媒体 timestamp 缺口）;delta 复用
// 保留队列，内容零丢失。WireSeqCursorSurvivesTopologyRebuild 在 rebuild 前后
// take() 丢数据、只验 seq 续增，抓不到这种丢失;本用例以 ts 全序列连续为判据。
// Opus 编码器状态保留黑盒难断言，由"复用同一 ctx"构造保证。
TEST(AudioNetworkDispatcherRingTest, SurvivingStreamKeepsEncodedBacklogAcrossTopologyRebuild)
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
    StreamTable table(caps, /*ssrc_seed=*/0x9999);

    const AudioFormat format { AudioEncoding::PCM_F32LE, 2, 48000 };
    AudioBlockRing ring(format.frame_bytes(), /*capacity_frames=*/16384);

    AudioNetworkDispatcher dispatcher(udp);
    dispatcher.set_block_ring(&ring);
    dispatcher.set_stream_context(&table, format, /*packet_frames=*/8);
    ASSERT_TRUE(dispatcher.start());

    // 历史 384 帧：流 A 从写入位置 384 起跑，首帧锚点 = 384/192 = 2。
    write_frames(ring, 384, std::byte { 0x11 });
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(10));
    (void)sink_a.take();

    const auto join_a = table.join(pcm_key(4000, /*channels=*/2)); // F=192，pacing 4ms，2 分片
    ASSERT_EQ(join_a.reject, aqua::net::StreamReject::None);
    ASSERT_EQ(join_a.entry.packet_frames, 192u);
    ASSERT_TRUE(sessions->set_session_stream(*session_a, join_a.entry.stream_id));
    dispatcher.publish_from_realtime(true);
    ioc.run_for(std::chrono::milliseconds(150));
    (void)sink_a.take();

    // burst 24 帧（< 队列容量 32，绝不溢出丢帧）：编码线程一次唤醒切完全部，
    // 发送线程按 4ms/帧 pacing → 队列积压 ~20 帧，排空需 ~90ms。
    constexpr std::uint32_t burst1_frames = 24;
    constexpr std::uint32_t burst2_frames = 8;
    write_frames(ring, burst1_frames * 192, std::byte { 0x22 });
    dispatcher.publish_from_realtime(true);
    // 见到 2 帧上线 = 编码已跑在发送前面，队列必有未发帧;此刻立刻 join，
    // rebuild 在 ms 级落地，远早于积压排空——丢失窗口确定存在。
    ASSERT_TRUE(pump_until(ioc, [&] { return sink_a.count() >= 4; },
        std::chrono::milliseconds(5000)))
        << "burst 没有开始发送，无法构造已编码未发积压";

    const auto join_b = table.join(pcm_key(2000, /*channels=*/2)); // F=96 → 单分片
    ASSERT_EQ(join_b.reject, aqua::net::StreamReject::None);
    ASSERT_TRUE(sessions->set_session_stream(*session_b, join_b.entry.stream_id));
    dispatcher.publish_from_realtime(true);
    // 拓扑刷新余量（与既有用例同口径）;期间无写入，B 从写入位置 5000 起跑。
    ioc.run_for(std::chrono::milliseconds(150));

    // 第二批内容：A 续 8 帧;B 按自己的帧长切同一段 PCM。
    write_frames(ring, burst2_frames * 192, std::byte { 0x33 });
    dispatcher.publish_from_realtime(true);
    constexpr std::size_t expected_a = (burst1_frames + burst2_frames) * 2; // 2 分片/帧
    ASSERT_TRUE(pump_until(ioc, [&] {
        return sink_a.count() >= expected_a && sink_b.count() >= 1;
    }, std::chrono::milliseconds(5000)))
        << "幸存流 A 内容不完整: a=" << sink_a.count() << "/" << expected_a
        << " b=" << sink_b.count()
        << " dropped=" << dispatcher.dropped_frames();

    // 队列从未溢出：ts 缺口只可能来自 rebuild 丢积压，而非容量丢帧。
    EXPECT_EQ(dispatcher.dropped_frames(), 0u);
    EXPECT_EQ(dispatcher.ring_skipped_frames(), 0u);

    const auto packets = sink_a.take();
    ASSERT_EQ(packets.size(), expected_a);
    for (std::size_t i = 0; i < packets.size(); ++i) {
        EXPECT_EQ(packets[i].ssrc, join_a.entry.ssrc);
        EXPECT_EQ(packets[i].payload_type, aqua::net::kRtpPayloadTypePcm);
        EXPECT_EQ(packets[i].fragment_count, 2u);
        EXPECT_EQ(packets[i].fragment_index, static_cast<std::uint8_t>(i % 2));
        EXPECT_EQ(packets[i].sequence, static_cast<std::uint16_t>(2 + i));
        EXPECT_EQ(packets[i].timestamp, 384u + static_cast<std::uint32_t>(i / 2) * 192)
            << "媒体 timestamp 必须跨 rebuild 边界完整连续（帧 " << i / 2 << "）";
        EXPECT_EQ(packets[i].payload_bytes, i % 2 == 0 ? 1400u : 136u);
        EXPECT_EQ(packets[i].first_byte, i < burst1_frames * 2 ? 0x22u : 0x33u);
    }

    const auto b_packets = sink_b.take();
    ASSERT_FALSE(b_packets.empty());
    for (const auto& p : b_packets) {
        EXPECT_EQ(p.ssrc, join_b.entry.ssrc);
    }

    dispatcher.stop();
    udp.stop();
}

} // namespace