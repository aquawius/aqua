#include "aqua/audio/playback/playout_controller.h"

#include "aqua/audio/buffer/jitter_buffer.h"
#include "aqua/audio/playback/playout_policy.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <vector>

using aqua::audio::AudioEncoding;
using aqua::audio::PlayoutReanchorReason;
using aqua::audio::AudioError;
using aqua::audio::AudioFormat;
using aqua::audio::JitterBuffer;
using aqua::audio::JitterBufferConfig;
using aqua::audio::PlayoutPolicyConfig;
using aqua::audio::PlayoutController;

namespace {

constexpr std::uint32_t kFrameBytes = 4; // PCM_F32LE 单声道
constexpr std::uint32_t kFrameCount = 8;

AudioFormat make_format()
{
    return AudioFormat { AudioEncoding::PCM_F32LE, 1, 48000 };
}

// 每帧用 (seq+1) 填充：既能把"真实数据"与静音区分开，也能定位是哪一包串了。
std::vector<std::byte> payload_for(std::uint64_t seq)
{
    std::vector<std::byte> data(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    std::fill(data.begin(), data.end(), static_cast<std::byte>((seq + 1) & 0xFF));
    return data;
}

std::unique_ptr<PlayoutController> make_controller(std::uint32_t capacity = 32)
{
    // 这些单元测试刻意关掉起步 prefill（prefill=0 = 收到第一包就开始），
    // 否则"推一包再 pull"的用例会一直停在 holding。
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0 * 0.16666666666666666;
    policy.reanchor_after_rejects = 1000;
    // 本文件的用例断言"缺槽 → 静音"，那是填补关闭时的行为；
    // 填补（pcm_fill_ms）默认开启，这里显式关掉，断言本身不变。
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(capacity, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    EXPECT_TRUE(created.has_value());
    return created.has_value() ? std::move(*created) : nullptr;
}

void push_audio(PlayoutController& c, std::uint64_t seq)
{
    const auto payload = payload_for(seq);
    EXPECT_EQ(c.push(static_cast<std::uint16_t>(seq & 0xFFFF),
                  aqua::net::kRtpPayloadTypePcm, payload, seq),
        aqua::net::PacketStorePushResult::Accepted);
}

void push_marker(PlayoutController& c, std::uint64_t seq)
{
    EXPECT_EQ(c.push(static_cast<std::uint16_t>(seq & 0xFFFF),
                  aqua::net::kRtpPayloadTypeTimelineMarker, {}, seq),
        aqua::net::PacketStorePushResult::Accepted);
}

} // namespace

// 时间戳跳变（采集换设备补空洞）走的是**外部请求**这条路：序列连续、包及时，
// 越窗规则一条都不命中。这里钉住"请求 → 播放头跳 → reason 可读"。
TEST(PlayoutControllerTest, ExternalTimestampJumpRequestReanchors)
{
    auto c = make_controller();
    ASSERT_NE(c, nullptr);
    push_audio(*c, 0);
    std::array<std::byte, kFrameCount * kFrameBytes> out { };
    (void)c->pull(out, 0); // 锚定并播出第一槽
    const auto before = c->reanchor_count();

    // 时间戳必须非 0：冷却判定以 `now_ns == 0` 为"没有时钟"，会整体跳过冷却。
    // 生产路径上的 steady_clock 纳秒永不为 0，这里显式给一个递增时钟。
    std::uint64_t now_ns = 1'000'000'000ull;
    c->request_reanchor(10, PlayoutReanchorReason::TimestampJump);
    (void)c->pull(out, now_ns);

    EXPECT_EQ(c->reanchor_count(), before + 1)
        << "外部请求必须真正推动播放头，而不是被静默丢弃";
    EXPECT_EQ(c->last_reanchor_reason(), PlayoutReanchorReason::TimestampJump);

    // 冷却：紧接着再请求一次不应连跳（连跳听起来是持续口吃）。
    c->request_reanchor(20, PlayoutReanchorReason::TimestampJump);
    now_ns += 10'000'000ull; // +10 ms，仍在 56 ms 冷却窗口内
    (void)c->pull(out, now_ns);
    EXPECT_LE(c->reanchor_count(), before + 1) << "冷却期内不得二次重锚";
}

TEST(PlayoutControllerTest, RejectsInvalidConfiguration)
{
    EXPECT_EQ(PlayoutController::create(0, kFrameCount, kFrameBytes, std::byte { 0 }).error(),
        AudioError::InvalidArgument);
    EXPECT_EQ(PlayoutController::create(8, 0, kFrameBytes, std::byte { 0 }).error(),
        AudioError::InvalidArgument);
    EXPECT_EQ(PlayoutController::create(8, kFrameCount, 0, std::byte { 0 }).error(),
        AudioError::InvalidArgument);
}

// 顺序到达：输出必须与输入逐字节相同，且没有任何缺包/marker 计数。
TEST(PlayoutControllerTest, InOrderStreamIsByteExact)
{
    auto controller = make_controller();
    ASSERT_TRUE(controller != nullptr);
    constexpr std::uint64_t kSlots = 10;
    for (std::uint64_t seq = 0; seq < kSlots; ++seq) {
        push_audio(*controller, seq);
    }

    std::vector<std::byte> out(static_cast<std::size_t>(kSlots) * kFrameCount * kFrameBytes);
    const auto result = controller->pull(out);
    EXPECT_EQ(result.frames_filled, kSlots * kFrameCount);
    EXPECT_EQ(result.silence_frames, 0u);
    EXPECT_EQ(result.missing_slots, 0u);
    EXPECT_EQ(result.marker_slots, 0u);

    for (std::uint64_t seq = 0; seq < kSlots; ++seq) {
        const auto expected = payload_for(seq);
        for (std::uint32_t i = 0; i < kFrameCount; ++i) {
            const auto offset = (seq * kFrameCount + i) * kFrameBytes;
            ASSERT_EQ(out[offset], expected[i * kFrameBytes])
                << "seq " << seq << " frame " << i;
        }
    }
}

// 缺包：填静音 + 计 missing，时间线照样前进（后面的包不会错位）。
TEST(PlayoutControllerTest, MissingSlotBecomesSilenceAndTimelineAdvances)
{
    auto controller = make_controller();
    ASSERT_TRUE(controller != nullptr);
    push_audio(*controller, 0);
    // 1 缺失
    push_audio(*controller, 2);

    // 只拉 3 槽：seq 0、缺失的 1、seq 2。
    std::vector<std::byte> out(static_cast<std::size_t>(3) * kFrameCount * kFrameBytes);
    const auto result = controller->pull(out);
    EXPECT_EQ(result.missing_slots, 1u);
    EXPECT_EQ(result.marker_slots, 0u);
    EXPECT_EQ(result.silence_frames, kFrameCount);

    // 第 0 槽是真实数据，第 1 槽全静音，第 2 槽是 seq=2。
    EXPECT_EQ(out[0], std::byte { 1 });
    EXPECT_EQ(out[static_cast<std::size_t>(kFrameCount) * kFrameBytes], std::byte { 0 });
    EXPECT_EQ(out[static_cast<std::size_t>(2) * kFrameCount * kFrameBytes], std::byte { 3 });
    EXPECT_EQ(controller->play_sequence(), 3u);
}

// marker：与缺包一样填静音，但归到 marker 计数——线上语义不同，不可混计。
TEST(PlayoutControllerTest, MarkerAdvancesTimelineButIsNotLoss)
{
    auto controller = make_controller();
    ASSERT_TRUE(controller != nullptr);
    push_audio(*controller, 0);
    push_marker(*controller, 1);

    std::vector<std::byte> out(static_cast<std::size_t>(2) * kFrameCount * kFrameBytes);
    const auto result = controller->pull(out);
    EXPECT_EQ(result.marker_slots, 1u);
    EXPECT_EQ(result.missing_slots, 0u);
    EXPECT_EQ(result.silence_frames, kFrameCount);
    EXPECT_EQ(controller->play_sequence(), 2u);
}

// 不足一帧的尾巴：填满但不计帧。
TEST(PlayoutControllerTest, PartialTrailingBytesAreFilledNotCounted)
{
    auto controller = make_controller();
    ASSERT_TRUE(controller != nullptr);
    push_audio(*controller, 0);

    const auto frame_bytes = static_cast<std::size_t>(kFrameCount * kFrameBytes);
    std::vector<std::byte> out(frame_bytes + 3, std::byte { 0x7F });
    const auto result = controller->pull(out);
    EXPECT_EQ(result.frames_filled, kFrameCount);
    EXPECT_EQ(result.silence_frames, 0u);
    // 尾巴被静音填充，不残留上一次的内容。
    EXPECT_EQ(out[frame_bytes], std::byte { 0 });
    EXPECT_EQ(out[frame_bytes + 2], std::byte { 0 });
}

// 尺寸不符的包：填静音，但既不算缺包也不算 marker（不伪装成丢包）。
TEST(PlayoutControllerTest, WrongSizedPayloadIsNotCountedAsLoss)
{
    auto controller = make_controller();
    ASSERT_TRUE(controller != nullptr);
    std::vector<std::byte> short_payload(4, std::byte { 0xAB });
    ASSERT_EQ(controller->push(0, aqua::net::kRtpPayloadTypePcm, short_payload, 0),
        aqua::net::PacketStorePushResult::Accepted);

    std::vector<std::byte> out(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    const auto result = controller->pull(out);
    EXPECT_EQ(result.frames_filled, kFrameCount);
    EXPECT_EQ(result.missing_slots, 0u);
    EXPECT_EQ(result.marker_slots, 0u);
    EXPECT_EQ(result.silence_frames, kFrameCount);
    EXPECT_EQ(out[0], std::byte { 0 });
}

// A/B：同一条无损且顺序到达的 trace，喂给 JitterBuffer 与 PlayoutController，
// 两者交付的"真实帧"总量必须一致（JB 有 pre-roll 静音，所以比总量而不是偏移）。
TEST(PlayoutControllerTest, DeliversSameRealFrameCountAsJitterBuffer)
{
    // 首个 pull 之前 store 按"已存跨度 < capacity"限窗，所以包数必须小于容量。
    constexpr std::uint64_t kPackets = 20;
    constexpr std::uint32_t kSlotsPerPull = kFrameCount; // 每次 pull 恰好一槽

    auto controller = make_controller();
    ASSERT_TRUE(controller != nullptr);

    JitterBufferConfig cfg;
    cfg.capacity_slots = 32;
    cfg.format = make_format();
    cfg.frame_count = kFrameCount;
    auto jb = JitterBuffer::create(cfg);
    ASSERT_TRUE(jb.has_value());

    for (std::uint64_t seq = 0; seq < kPackets; ++seq) {
        const auto payload = payload_for(seq);
        push_audio(*controller, seq);
        aqua::audio::AudioFrame frame { seq, kFrameCount, std::span<const std::byte>(payload) };
        ASSERT_TRUE((*jb)->push(frame));
    }

    // 两边各拉够次数（JB 需要 pre-roll，多拉一些）。
    std::uint64_t controller_real = 0;
    std::uint64_t jb_real = 0;
    for (std::uint32_t i = 0; i < kPackets; ++i) {
        std::vector<std::byte> out(static_cast<std::size_t>(kSlotsPerPull) * kFrameBytes);
        const auto r = controller->pull(out);
        controller_real += r.frames_filled - r.silence_frames;
    }
    for (std::uint32_t i = 0; i < kPackets; ++i) {
        std::vector<std::byte> out(static_cast<std::size_t>(kSlotsPerPull) * kFrameBytes);
        const auto r = (*jb)->pull(out);
        jb_real += r.frames_filled - r.silence_frames;
    }

    // 两者都应当把 40 个包的真实样本交付出去（JB 的 pre-roll 只影响何时，
    // 不影响总量：它会把收到的包全部播出）。
    EXPECT_EQ(controller_real, kPackets * kFrameCount);
    EXPECT_EQ(jb_real, kPackets * kFrameCount);
}
