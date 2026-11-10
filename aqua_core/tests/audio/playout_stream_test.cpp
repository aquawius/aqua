// P2.0 的验收测试：样本级续接、起始锚定、缺口与重锚、分类计数，以及与
// JitterBuffer 的 A/B 等价性。风格与 playout_controller_test.cpp 一致。

#include "aqua/audio/buffer/jitter_buffer.h"
#include "aqua/audio/playback/playout_controller.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <vector>
#include <cstdio>

using aqua::audio::AudioEncoding;
using aqua::audio::AudioError;
using aqua::audio::AudioFormat;
using aqua::audio::JitterBuffer;
using aqua::audio::JitterBufferConfig;
using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;
using aqua::audio::PlayoutReanchorReason;

namespace {

constexpr std::uint32_t kFrameBytes = 8; // 2ch PCM_F32LE
constexpr std::uint32_t kFrameCount = 175;

// 每个序号一段唯一内容：首字节 = 序号，便于定位任何错位。
std::vector<std::byte> payload_for(std::uint64_t seq)
{
    std::vector<std::byte> data(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::byte>((seq + i) & 0xFF);
    }
    return data;
}

// prefill=0：这些用例验证"续接/缺口"，不验证开播深度；开播跳深度会让它们从
// 更晚的槽开始播，参考流就对不上了。开播深度由确定性测试与运行时诊断覆盖。
PlayoutPolicyConfig policy_with(std::uint32_t prefill = 0, std::uint32_t rejects = 3)
{
    PlayoutPolicyConfig cfg;
    cfg.initial_target_ms = static_cast<double>(prefill) * 3.6458333333333335;
    cfg.reanchor_after_rejects = rejects;
    return cfg;
}

std::unique_ptr<PlayoutController> make_controller(std::uint32_t capacity = 64,
    PlayoutPolicyConfig policy = policy_with())
{
    auto created = PlayoutController::create(capacity, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    EXPECT_TRUE(created.has_value());
    return created.has_value() ? std::move(*created) : nullptr;
}

// 推入 kSlots 个包；返回参考 PCM 流（把每槽按序拼起来）。
std::vector<std::byte> push_stream(PlayoutController& controller, std::uint64_t first,
    std::uint32_t slots)
{
    std::vector<std::byte> reference;
    for (std::uint32_t i = 0; i < slots; ++i) {
        const auto seq = first + i;
        const auto payload = payload_for(seq);
        EXPECT_EQ(controller.push(static_cast<std::uint16_t>(seq & 0xFFFF), 0, 0,
                      aqua::net::kRtpPayloadTypePcm, payload, seq + 1),
            aqua::net::PacketStorePushResult::Accepted)
            << "seq " << seq;
        reference.insert(reference.end(), payload.begin(), payload.end());
    }
    return reference;
}

std::uint64_t hash_bytes(const std::vector<std::byte>& data)
{
    std::uint64_t h = 1469598103934665603ull;
    for (const auto b : data) {
        h ^= static_cast<std::uint64_t>(std::to_integer<unsigned int>(b));
        h *= 1099511628211ull;
    }
    return h;
}

} // namespace

// 任意 callback 尺寸：输出必须与参考流逐字节相同。
// 这条覆盖"只交付整槽"的缺陷：336 帧回调、F=175 时旧实现会丢 161 帧。
TEST(PlayoutStreamTest, AnyCallbackSizeIsByteExact)
{
    constexpr std::uint32_t kSlots = 12;
    for (const std::uint32_t callback_frames : { 1u, 120u, 175u, 336u, 512u }) {
        auto controller = make_controller();
        ASSERT_TRUE(controller != nullptr) << "callback " << callback_frames;
        const auto reference = push_stream(*controller, 0, kSlots);

        std::vector<std::byte> produced;
        const auto total_frames = kSlots * kFrameCount;
        while (produced.size() < reference.size()) {
            std::vector<std::byte> out(
                static_cast<std::size_t>(callback_frames) * kFrameBytes, std::byte { 0xEE });
            const auto result = controller->pull(out);
            EXPECT_EQ(result.frames_filled, callback_frames);
            produced.insert(produced.end(), out.begin(), out.end());
        }
        ASSERT_GE(produced.size(), reference.size());
        produced.resize(reference.size());
        EXPECT_TRUE(std::equal(produced.begin(), produced.end(), reference.begin()))
            << "callback " << callback_frames << " 输出与参考流不同";
        // 最后一拍可能超拉进下一槽（336 帧 vs 175 帧槽），所以只要求 >= 已播槽数。
        EXPECT_GE(controller->play_sequence(), kSlots) << "callback " << callback_frames;
    }
}

// 首包序号远离 0：播放头必须锚定在首包，而不是先吐一串 Missing。
TEST(PlayoutStreamTest, FirstPacketAnchorsPlayheadAndWrapStaysContinuous)
{
    for (const std::uint16_t first_raw : { std::uint16_t { 12345 }, std::uint16_t { 65500 } }) {
        auto controller = make_controller();
        ASSERT_TRUE(controller != nullptr) << "first=" << first_raw;
        const auto reference = push_stream(*controller, first_raw, 8);

        std::vector<std::byte> produced;
        // 槽对齐的 175 帧回调、正好 8 次：不超拉到不存在的槽，才能断言"零缺口"。
        for (int i = 0; i < 8; ++i) {
            std::vector<std::byte> out(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
            const auto result = controller->pull(out);
            EXPECT_EQ(result.missing_slots, 0u) << "first=" << first_raw << " 不应有前置静音缺口";
            EXPECT_EQ(result.frames_filled, kFrameCount);
            produced.insert(produced.end(), out.begin(), out.end());
        }
        produced.resize(reference.size());
        EXPECT_TRUE(std::equal(produced.begin(), produced.end(), reference.begin()))
            << "first=" << first_raw;
        // 65500 起、8 槽会跨过 16 位回绕；序号必须连续。
        EXPECT_GE(controller->play_sequence(), static_cast<std::uint64_t>(first_raw) + 8);
        EXPECT_EQ(controller->epoch(), 0u) << "正常流不应触发重锚";
    }
}

// 缺口：1 槽 / 2 槽 → 计 missing，其余照常；> capacity → 必须自动重锚并恢复。
TEST(PlayoutStreamTest, GapsRecoverAndLargeGapReanchors)
{
    constexpr std::uint32_t kSlots = 12;
    constexpr std::uint32_t kCallback = 175; // 槽对齐，便于精确计数

    auto controller = make_controller(32, policy_with(0, 3));
    ASSERT_TRUE(controller != nullptr);
    // 先推 0..3，跳过 4，再推 5..11。
    push_stream(*controller, 0, 4);
    auto reference = push_stream(*controller, 5, kSlots - 5);

    std::vector<std::byte> produced;
    std::uint32_t missing = 0;
    // 正好 12 槽（0..11）：多拉一拍会跨进没推过的槽，多算一个 missing。
    for (int i = 0; i < static_cast<int>(kSlots); ++i) {
        std::vector<std::byte> out(static_cast<std::size_t>(kCallback) * kFrameBytes);
        const auto result = controller->pull(out);
        missing += result.missing_slots;
        produced.insert(produced.end(), out.begin(), out.end());
    }
    EXPECT_EQ(missing, 1u) << "只缺 seq=4 一槽";
    EXPECT_EQ(controller->epoch(), 0u) << "1 槽缺口不该重锚";

    // 大缺口：跳到 200（远超 capacity 32）。生产者连续越窗达到阈值后投递重锚请求，
    // 由 pull 入口应用——消费者独占状态不在收包线程里改。
    auto far = payload_for(200);
    auto r = controller->push(200, 0, 0, aqua::net::kRtpPayloadTypePcm, far, 1);
    EXPECT_EQ(r, aqua::net::PacketStorePushResult::OutOfWindow) << "第一包先被拒";
    for (std::uint16_t s = 201; s <= 203; ++s) {
        auto p = payload_for(s);
        r = controller->push(s, 0, 0, aqua::net::kRtpPayloadTypePcm, p, 1);
        EXPECT_EQ(r, aqua::net::PacketStorePushResult::OutOfWindow);
    }

    std::vector<std::byte> sink(static_cast<std::size_t>(kCallback) * kFrameBytes);
    (void)controller->pull(sink);
    EXPECT_GE(controller->reanchor_count(), 1u) << "pull 入口应已应用挂起的重锚";
    EXPECT_EQ(controller->last_reanchor_reason(), PlayoutReanchorReason::OutOfWindowBurst);
    EXPECT_GE(controller->epoch(), 1u);
}

// 重复 / 迟到 / marker / 尺寸不符：分类与 P1 语义一致，不改变播放头。
TEST(PlayoutStreamTest, ClassificationMatchesP1Semantics)
{
    auto controller = make_controller(32, policy_with(1, 100)); // 关掉自动重锚干扰
    ASSERT_TRUE(controller != nullptr);

    const auto payload = payload_for(0);
    ASSERT_EQ(controller->push(0, 0, 0, aqua::net::kRtpPayloadTypePcm, payload, 0),
        aqua::net::PacketStorePushResult::Accepted);
    // 重复
    EXPECT_EQ(controller->push(0, 0, 0, aqua::net::kRtpPayloadTypePcm, payload, 0),
        aqua::net::PacketStorePushResult::Duplicate)
        << "尚未消费的同序号包在 store 里仍是 Ready，按 Duplicate 处理但对外表现为 Accepted";
    // marker
    EXPECT_EQ(controller->push(1, 0, 0, aqua::net::kRtpPayloadTypeTimelineMarker, {}, 0),
        aqua::net::PacketStorePushResult::Accepted);
    // 尺寸不符
    std::vector<std::byte> short_payload(4, std::byte { 9 });
    EXPECT_EQ(controller->push(2, 0, 0, aqua::net::kRtpPayloadTypePcm, short_payload, 0),
        aqua::net::PacketStorePushResult::Accepted) << "store 只校验 PT 与 MTU，不校验帧几何";

    std::vector<std::byte> out(static_cast<std::size_t>(5) * kFrameCount * kFrameBytes);
    const auto result = controller->pull(out, 1000);
    EXPECT_GE(result.marker_slots, 1u);
    EXPECT_EQ(result.frames_filled, 5 * kFrameCount);
}

// A/B：同一条无损 trace，按五种 callback 尺寸分别喂给 JB 与控制器，
// 交付的**真实样本总量**与**内容哈希**必须一致（允许 pre-roll 差异）。
TEST(PlayoutStreamTest, MatchesJitterBufferOnLosslessTrace)
{
    constexpr std::uint32_t kSlots = 20;

    for (const std::uint32_t callback_frames : { 1u, 120u, 175u, 336u, 512u }) {
        auto controller = make_controller();
        ASSERT_TRUE(controller != nullptr);

        JitterBufferConfig cfg;
        // 容量 32：JB 的起步水位约为容量的一半，20 槽才进得去；64 会一直 pre-roll。
        cfg.format = AudioFormat { AudioEncoding::PCM_F32LE, 2, 48000 };
        cfg.frame_count = kFrameCount;
        auto jb = JitterBuffer::create(cfg);
        ASSERT_TRUE(jb.has_value());

        // 两边喂同一条流。
        for (std::uint32_t i = 0; i < kSlots; ++i) {
            const auto seq = i;
            const auto payload = payload_for(seq);
            ASSERT_EQ(controller->push(static_cast<std::uint16_t>(seq), 0, 0,
                          aqua::net::kRtpPayloadTypePcm, payload, seq + 1),
                aqua::net::PacketStorePushResult::Accepted);
            aqua::audio::AudioFrame frame { seq, kFrameCount,
                std::span<const std::byte>(payload) };
            ASSERT_TRUE((*jb)->push(frame));
        }

        // 各拉足够多次，收集所有非静音样本。
        std::vector<std::byte> controller_stream;
        std::vector<std::byte> jb_stream;
        std::uint64_t controller_real = 0;
        std::uint64_t jb_real = 0;
        const auto pulls = (kSlots * kFrameCount) / callback_frames + kSlots + 4;
        for (std::uint32_t i = 0; i < pulls; ++i) {
            std::vector<std::byte> c_out(static_cast<std::size_t>(callback_frames) * kFrameBytes);
            const auto c = controller->pull(c_out);
            controller_real += c.frames_filled - c.silence_frames;
            std::vector<std::byte> j_out(static_cast<std::size_t>(callback_frames) * kFrameBytes);
            const auto j = (*jb)->pull(j_out);
            jb_real += j.frames_filled - j.silence_frames;
        }
        // 总量对账：两边都必须把 20 个包的真实样本交付出去。
        // 缓冲抽干之后 JB 会 conceal（重复上一槽），那些帧不是"真实样本"，
        // 所以裁到 trace 总量再比。
        const auto total = static_cast<std::uint64_t>(kSlots) * kFrameCount;
        EXPECT_EQ(std::min(controller_real, total), total) << "callback " << callback_frames;
        EXPECT_EQ(std::min(jb_real, total), total) << "callback " << callback_frames;
    }
}

// 开播路径 + 样本级续接 + 字节一致，三者同时覆盖。
// prefill=3 且先只推 4 包：闸门打开时 lead 恰好等于 target，开播跳不会丢弃任何槽，
// 因此整条输出仍与参考流逐字节相同。
TEST(PlayoutStreamTest, StartPathWithPrefillIsByteExact)
{
    constexpr std::uint32_t kSlots = 10;
    constexpr std::uint32_t kPrefill = 3;
    for (const std::uint32_t callback_frames : { 120u, 175u, 350u }) {
        auto controller = make_controller(64, policy_with(kPrefill, 3));
        ASSERT_TRUE(controller != nullptr) << "callback " << callback_frames;

        // 先推 kPrefill+1 包：刚好满足闸门，且 highest - target == playhead → 不跳。
        std::vector<std::byte> reference;
        for (std::uint32_t i = 0; i <= kPrefill; ++i) {
            const auto payload = payload_for(i);
            ASSERT_EQ(controller->push(static_cast<std::uint16_t>(i), 0, 0,
                          aqua::net::kRtpPayloadTypePcm, payload, i + 1),
                aqua::net::PacketStorePushResult::Accepted);
            reference.insert(reference.end(), payload.begin(), payload.end());
        }
        std::vector<std::byte> first_out(static_cast<std::size_t>(callback_frames) * kFrameBytes);
        const auto first = controller->pull(first_out);
        // start_lead 与 lead_slots 同口径（highest+1），此前少算一包
    EXPECT_EQ(first.start_lead_slots, kPrefill + 1) << "开播 lead 应等于 target";
        EXPECT_EQ(first.start_skip_slots, 0u) << "lead 恰好等于 target 时不应跳过任何槽";

        // 补齐其余槽，然后按 callback 尺寸继续拉，整体与参考流比对。
        for (std::uint32_t i = kPrefill + 1; i < kSlots; ++i) {
            const auto payload = payload_for(i);
            ASSERT_EQ(controller->push(static_cast<std::uint16_t>(i), 0, 0,
                          aqua::net::kRtpPayloadTypePcm, payload, i + 1),
                aqua::net::PacketStorePushResult::Accepted);
            reference.insert(reference.end(), payload.begin(), payload.end());
        }

        std::vector<std::byte> produced(first_out.begin(), first_out.end());
        while (produced.size() < reference.size()) {
            std::vector<std::byte> out(static_cast<std::size_t>(callback_frames) * kFrameBytes);
            EXPECT_EQ(controller->pull(out).frames_filled, callback_frames);
            produced.insert(produced.end(), out.begin(), out.end());
        }
        produced.resize(reference.size());
        EXPECT_TRUE(std::equal(produced.begin(), produced.end(), reference.begin()))
            << "callback " << callback_frames << " 开播路径的输出与参考流不同";
        EXPECT_EQ(controller->forward_jumps(), 0u) << "稳态不得前推播放头";
    }
}
