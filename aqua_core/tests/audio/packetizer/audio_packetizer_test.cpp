#include "aqua/audio/packetizer/audio_packetizer.h"

#include "aqua/audio/audio_format.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <vector>

namespace {

using aqua::audio::AudioPacketizer;

struct Captured {
    std::uint64_t sequence;
    std::uint64_t timestamp;
    std::vector<std::byte> pcm;
};

void push_capture(AudioPacketizer& pkt, std::span<const std::byte> pcm, std::vector<Captured>& out)
{
    const auto handler = [&out](const aqua::audio::AudioFrame& frame) noexcept {
        out.push_back(Captured { frame.sequence, frame.timestamp,
            std::vector<std::byte>(frame.data.begin(), frame.data.end()) });
    };
    pkt.push(pcm, handler);
}

void push_capture_at(AudioPacketizer& pkt, std::span<const std::byte> pcm,
    std::uint64_t timestamp, std::vector<Captured>& out)
{
    const auto handler = [&out](const aqua::audio::AudioFrame& frame) noexcept {
        out.push_back(Captured { frame.sequence, frame.timestamp,
            std::vector<std::byte>(frame.data.begin(), frame.data.end()) });
    };
    pkt.push(pcm, timestamp, handler);
}

std::vector<std::byte> bytes_of(std::initializer_list<int> vals)
{
    std::vector<std::byte> v;
    v.reserve(vals.size());
    for (int x : vals) {
        v.push_back(static_cast<std::byte>(x));
    }
    return v;
}

TEST(AudioPacketizerTest, ExactChunkEmitsOneFrame)
{
    AudioPacketizer pkt(4, 1); // F=4 采样帧，1 字节/帧
    std::vector<Captured> out;
    const auto pcm = bytes_of({ 1, 2, 3, 4 });
    push_capture(pkt, pcm, out);

    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].sequence, 0u);
    EXPECT_EQ(out[0].pcm, pcm);
    EXPECT_EQ(pkt.frames_emitted(), 1u);
}

TEST(AudioPacketizerTest, PartialAccumulatesAcrossPushes)
{
    AudioPacketizer pkt(4, 1);
    std::vector<Captured> out;

    push_capture(pkt, bytes_of({ 1, 2, 3 }), out); // 3 帧，不足 4
    EXPECT_TRUE(out.empty());

    push_capture(pkt, bytes_of({ 4, 5, 6 }), out); // +3 = 6，凑出 1 帧，余 2 帧
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].pcm, bytes_of({ 1, 2, 3, 4 }));

    push_capture(pkt, bytes_of({ 7, 8 }), out); // +2 = 4，凑出第 2 帧
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[1].sequence, 1u);
    EXPECT_EQ(out[1].pcm, bytes_of({ 5, 6, 7, 8 }));
    EXPECT_EQ(pkt.frames_emitted(), 2u);
}

TEST(AudioPacketizerTest, MultipleFramesPerPush)
{
    AudioPacketizer pkt(4, 1);
    std::vector<Captured> out;
    push_capture(pkt, bytes_of({ 1, 2, 3, 4, 5, 6, 7, 8 }), out);

    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0].sequence, 0u);
    EXPECT_EQ(out[1].sequence, 1u);
    EXPECT_EQ(out[0].pcm, bytes_of({ 1, 2, 3, 4 }));
    EXPECT_EQ(out[1].pcm, bytes_of({ 5, 6, 7, 8 }));
}

TEST(AudioPacketizerTest, ResetClearsPendingAndSequence)
{
    AudioPacketizer pkt(4, 1);
    std::vector<Captured> out;
    push_capture(pkt, bytes_of({ 1, 2 }), out);
    pkt.reset();

    push_capture(pkt, bytes_of({ 9, 9, 9, 9 }), out);
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].sequence, 0u); // sequence 归零
    EXPECT_EQ(out[0].pcm, bytes_of({ 9, 9, 9, 9 })); // 之前的 {1,2} 被清掉
}

TEST(AudioPacketizerTest, MultiByteFrames)
{
    AudioPacketizer pkt(2, 2); // F=2 采样帧，2 字节/帧 → 每 AudioFrame 4 字节
    std::vector<Captured> out;
    push_capture(pkt, bytes_of({ 1, 2, 3, 4, 5, 6 }), out); // 6 字节 = 3 帧 → 1 帧 + 余 1 帧

    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].pcm, bytes_of({ 1, 2, 3, 4 }));

    push_capture(pkt, bytes_of({ 7, 8 }), out); // +1 帧 = 凑满第 2 帧
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[1].pcm, bytes_of({ 5, 6, 7, 8 }));
}

TEST(AudioPacketizerTest, ExplicitTimestampAssignsAndAdvances)
{
    AudioPacketizer pkt(4, 1);
    std::vector<Captured> out;

    push_capture_at(pkt, bytes_of({ 1, 2, 3, 4 }), 1000, out);
    push_capture_at(pkt, bytes_of({ 5, 6, 7, 8 }), 9999, out); // pending 为空 → 新基准

    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0].timestamp, 1000u);
    EXPECT_EQ(out[1].timestamp, 9999u);
}

TEST(AudioPacketizerTest, PendingTailKeepsFirstTimestamp)
{
    AudioPacketizer pkt(4, 1);
    std::vector<Captured> out;

    push_capture_at(pkt, bytes_of({ 1, 2, 3 }), 1000, out); // pending 3 帧
    push_capture_at(pkt, bytes_of({ 4, 5, 6 }), 5000, out); // 续接：忽略新基准

    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].timestamp, 1000u);
}

TEST(AudioPacketizerTest, DiscardPendingRebuildsTimestamp)
{
    AudioPacketizer pkt(4, 1);
    std::vector<Captured> out;

    push_capture_at(pkt, bytes_of({ 1, 2 }), 1000, out);
    pkt.discard_pending();
    push_capture_at(pkt, bytes_of({ 1, 2, 3, 4 }), 2000, out);

    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].timestamp, 2000u);
}

TEST(AudioPacketizerTest, FrameCountForBudget)
{
    aqua::audio::AudioFormat fmt;
    fmt.encoding = aqua::audio::AudioEncoding::PCM_F32LE;
    fmt.channels = 2;
    fmt.sample_rate = 48000;
    // frame_bytes = 8；预算 1472 → 184 采样帧。
    EXPECT_EQ(aqua::audio::frame_count_for_budget(fmt, 1472), 184u);
    EXPECT_EQ(aqua::audio::frame_count_for_budget(fmt, 0), 0u);
    EXPECT_EQ(aqua::audio::frame_count_for_budget(fmt, 7), 0u); // 不足一帧

    aqua::audio::AudioFormat bad; // 非法
    EXPECT_EQ(aqua::audio::frame_count_for_budget(bad, 1472), 0u);
}

} // namespace

TEST(AudioPacketizerTest, EmitSilenceProducesMarkersWithExplicitTimestamps)
{
    aqua::audio::AudioPacketizer packetizer(4, 2); // F=4, frame_bytes=2
    struct Emitted {
        std::uint64_t seq;
        std::uint64_t ts;
        aqua::audio::AudioFrameKind kind;
        std::size_t bytes;
    };
    std::vector<Emitted> out;
    const auto emitted = packetizer.emit_silence(100, 3, [&out](const aqua::audio::AudioFrame& f) noexcept {
        out.push_back(Emitted { f.sequence, f.timestamp, f.kind, f.data.size() });
    });
    EXPECT_EQ(emitted, 12u);
    ASSERT_EQ(out.size(), 3u);
    for (std::size_t i = 0; i < out.size(); ++i) {
        EXPECT_EQ(out[i].seq, i);
        EXPECT_EQ(out[i].ts, 100 + 4 * i);
        EXPECT_EQ(out[i].kind, aqua::audio::AudioFrameKind::SilenceMarker);
        EXPECT_EQ(out[i].bytes, 8u); // F × frame_bytes
    }
    EXPECT_EQ(packetizer.pending_timestamp(), 112u);
    EXPECT_EQ(packetizer.frames_emitted(), 3u);
}

TEST(AudioPacketizerTest, EmitSilenceDiscardsAPendingTailOnTheOldTimeline)
{
    aqua::audio::AudioPacketizer packetizer(4, 2);
    const std::vector<std::byte> pcm(4, std::byte { 1 }); // 2 帧，pending 里剩 2 帧
    std::vector<std::uint64_t> ts;
    packetizer.push(pcm, 0, [&ts](const aqua::audio::AudioFrame& f) noexcept { ts.push_back(f.timestamp); });
    EXPECT_TRUE(ts.empty());

    std::vector<std::uint64_t> marks;
    packetizer.emit_silence(1000, 1, [&marks](const aqua::audio::AudioFrame& f) noexcept {
        marks.push_back(f.timestamp);
    });
    ASSERT_EQ(marks.size(), 1u);
    EXPECT_EQ(marks[0], 1000u); // 从显式时间戳重新起算，不继承 pending 的基准
}