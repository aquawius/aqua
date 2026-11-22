// max_plc_ms 的换算、上限行为与口径。
//
// 独立于 playout_decoder_test.cpp：那里已经很大，且上次在文件末尾追加时引入了
// 一个括号错误（C1057），单独一个文件更容易一条一条加。

#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/playback/playout/playout_controller.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

using aqua::audio::AudioEncoding;
using aqua::audio::AudioFormat;
using aqua::audio::AudioFrame;
using aqua::audio::make_media_decoder;
using aqua::audio::make_media_encoder;
using aqua::audio::MediaCodecKind;
using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;

namespace {

constexpr std::uint32_t kF = 240; // 5 ms @ 48k
constexpr std::uint32_t kFrameBytes = 4;
const AudioFormat kFormat { AudioEncoding::PCM_F32LE, 1, 48000 };

std::vector<std::byte> sine_pcm(std::uint64_t slot)
{
    std::vector<std::byte> data(static_cast<std::size_t>(kF) * kFrameBytes);
    auto* samples = reinterpret_cast<float*>(data.data());
    for (std::uint32_t i = 0; i < kF; ++i) {
        const double n = static_cast<double>(slot * kF + i);
        samples[i] = 0.3f * static_cast<float>(
            std::sin(2.0 * 3.14159265358979323846 * 330.0 * n / 48000.0));
    }
    return data;
}

// 编一个 Opus 包序列（本文件只需要 2 个包来建立解码器状态）。
std::vector<std::vector<std::byte>> encode_slots(std::uint32_t count)
{
    std::vector<std::vector<std::byte>> out;
    const auto encoder = make_media_encoder(MediaCodecKind::Opus, kFormat, kF);
    if (encoder == nullptr) {
        return out;
    }
    for (std::uint32_t slot = 0; slot < count; ++slot) {
        const auto pcm = sine_pcm(slot);
        const AudioFrame frame { .sequence = slot, .frame_count = kF,
            .data = std::span<const std::byte>(pcm), .timestamp = slot * kF };
        const auto payload = encoder->encode(frame);
        out.emplace_back(payload.begin(), payload.end());
    }
    return out;
}

} // namespace

// 1) 换算：50 ms 在 10 / 5 / 3.65 ms 包下分别是 5 / 10 / 13 包；<= 0 关闭。
TEST(PlayoutPlcLimitTest, ConvertsMillisecondsToPackets)
{
    PlayoutPolicyConfig config;
    config.max_plc_ms = 50.0;
    EXPECT_EQ(config.max_plc_packets(10.0), 5u);
    EXPECT_EQ(config.max_plc_packets(5.0), 10u);
    EXPECT_EQ(config.max_plc_packets(3.65), 13u);

    config.max_plc_ms = 0.0;
    EXPECT_EQ(config.max_plc_packets(10.0), 0u) << "0 = 关闭，不是允许 1 包";
    config.max_plc_ms = -1.0;
    EXPECT_EQ(config.max_plc_packets(10.0), 0u);
}

// 2) 上限行为：允许 N 包，第 N+1 包转静音，且 missing 不少计。
TEST(PlayoutPlcLimitTest, StopsConcealingAfterTheAllowedPackets)
{
    const auto payloads = encode_slots(4);
    ASSERT_EQ(payloads.size(), 4u) << "Opus 编码不可用";
    const auto decoder = make_media_decoder(MediaCodecKind::Opus, kFormat, kF);
    ASSERT_NE(decoder, nullptr);

    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 2 * 5;
    policy.reanchor_after_rejects = 1000;
    policy.max_plc_ms = 50.0; // 5 ms 包 → 10 包
    auto created = PlayoutController::create(32, kF, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;
    controller.set_decoder(decoder.get());
    controller.set_sample_rate(48000);

    for (std::uint64_t slot = 0; slot < 3; ++slot) {
        ASSERT_EQ(controller.push(static_cast<std::uint16_t>(slot), 0, 0,
                      aqua::net::kRtpPayloadTypeOpus, payloads[slot], slot),
            aqua::net::PacketStorePushResult::Accepted);
    }

    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kFrameBytes);
    std::uint32_t plc = 0;
    std::uint64_t missing = 0;
    std::uint64_t silence = 0;
    for (int i = 0; i < 14; ++i) {
        const auto r = controller.pull(out, 1'000'000ull + static_cast<std::uint64_t>(i) * 1'000'000ull);
        plc += r.plc_slots;
        missing += r.missing_slots;
        silence += r.silence_frames;
    }
    const auto allowed = policy.max_plc_packets(5.0);
    std::printf("PLC_LIMIT allowed=%u plc=%u missing=%llu silence=%llu\n", allowed, plc,
        static_cast<unsigned long long>(missing), static_cast<unsigned long long>(silence));
    EXPECT_EQ(allowed, 10u);
    EXPECT_EQ(plc, allowed) << "PLC 必须在允许的包数处停止";
    EXPECT_GT(silence, 0u) << "超过上限后应转静音";
    EXPECT_GE(missing, plc) << "missing 是事实口径，不得少于 plc";
}

// 3) 关闭：缺口直接静音，不调 decode_plc，missing 照常计。
TEST(PlayoutPlcLimitTest, ZeroDisablesConcealment)
{
    const auto payloads = encode_slots(4);
    ASSERT_EQ(payloads.size(), 4u);
    const auto decoder = make_media_decoder(MediaCodecKind::Opus, kFormat, kF);
    ASSERT_NE(decoder, nullptr);

    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 3 * 5;
    policy.reanchor_after_rejects = 1000;
    policy.max_plc_ms = 0.0;
    auto created = PlayoutController::create(32, kF, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;
    controller.set_decoder(decoder.get());
    controller.set_sample_rate(48000);

    for (const std::uint64_t slot : { 0ull, 1ull, 3ull }) {
        ASSERT_EQ(controller.push(static_cast<std::uint16_t>(slot), 0, 0,
                      aqua::net::kRtpPayloadTypeOpus, payloads[static_cast<std::size_t>(slot)],
                      slot),
            aqua::net::PacketStorePushResult::Accepted);
    }

    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kFrameBytes);
    (void)controller.pull(out, 1'000'000ull);
    (void)controller.pull(out, 2'000'000ull);
    const auto gap = controller.pull(out, 3'000'000ull);
    std::printf("PLC_LIMIT off missing=%llu plc=%u silence=%llu\n",
        static_cast<unsigned long long>(gap.missing_slots), gap.plc_slots,
        static_cast<unsigned long long>(gap.silence_frames));
    EXPECT_EQ(gap.plc_slots, 0u) << "关闭后不得调用 decode_plc";
    EXPECT_EQ(gap.missing_slots, 1u) << "missing 是事实口径";
    EXPECT_GT(gap.silence_frames, 0u) << "缺口必须是静音";
}

// 4) 口径：missing = plc + plc_fail + 未掩盖静音的槽数。
TEST(PlayoutPlcLimitTest, MissingEqualsPlcPlusFailPlusUnmaskedSilence)
{
    const auto payloads = encode_slots(4);
    ASSERT_EQ(payloads.size(), 4u);
    const auto decoder = make_media_decoder(MediaCodecKind::Opus, kFormat, kF);
    ASSERT_NE(decoder, nullptr);

    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 2 * 5;
    policy.reanchor_after_rejects = 1000;
    policy.max_plc_ms = 15.0; // 5 ms 包 → 3 包：能同时看到 plc 与未掩盖静音
    auto created = PlayoutController::create(32, kF, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;
    controller.set_decoder(decoder.get());
    controller.set_sample_rate(48000);

    for (std::uint64_t slot = 0; slot < 3; ++slot) {
        ASSERT_EQ(controller.push(static_cast<std::uint16_t>(slot), 0, 0,
                      aqua::net::kRtpPayloadTypeOpus, payloads[slot], slot),
            aqua::net::PacketStorePushResult::Accepted);
    }

    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kFrameBytes);
    std::uint64_t missing = 0;
    std::uint64_t plc = 0;
    std::uint64_t plc_fail = 0;
    std::uint64_t unmasked_slots = 0;
    for (int i = 0; i < 12; ++i) {
        const auto r = controller.pull(out, 1'000'000ull + static_cast<std::uint64_t>(i) * 1'000'000ull);
        missing += r.missing_slots;
        plc += r.plc_slots;
        plc_fail += r.plc_fail_slots;
        // 未掩盖静音按整槽计（silence_frames / F）。
        unmasked_slots += r.silence_frames / kF;
    }
    std::printf("PLC_LIMIT accounting missing=%llu plc=%llu fail=%llu unmasked=%llu\n",
        static_cast<unsigned long long>(missing), static_cast<unsigned long long>(plc),
        static_cast<unsigned long long>(plc_fail),
        static_cast<unsigned long long>(unmasked_slots));
    EXPECT_GT(plc, 0u) << "构造失败：应有掩盖";
    EXPECT_GT(unmasked_slots, 0u) << "构造失败：应有未掩盖静音";
    EXPECT_EQ(missing, plc + plc_fail + unmasked_slots)
        << "missing 必须等于 plc + plc_fail + 未掩盖静音";
}
