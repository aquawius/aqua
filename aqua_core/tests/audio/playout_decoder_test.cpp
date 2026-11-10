// P3.0：store 播放路径的解码钩子。
//
// store 原本只接受 payload_size == slot_bytes 的包，也就是**只能播 PCM**。
// 这套架构存在的理由恰恰是让 Opus 按播放序解码，所以钩子必须证明：
//   1. PCM 会话零差异（没有钩子时行为完全不变）；
//   2. Opus 包**乱序送入**，解出的 PCM 与按序参考逐字节一致；
//   3. 缺一个包 → missing_slots == 1、该槽静音、不崩；
//   4. 解码耗时分布报出来（只报数，不设硬门槛）。

#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/playback/playout_controller.h"

#include <gtest/gtest.h>

#include <algorithm>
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

// F=240（5 ms @ 48k）是 Opus 的合法帧长，且 f32 mono 槽 = 960 B，
// 才装得进 store 的单包存储（UDP_AUDIO_PAYLOAD_BYTES = 1400）。
// F=480 的 f32 槽是 1920 B，会被 store 拒收——这是另一个必须知道的约束。
constexpr std::uint32_t kF = 240;
constexpr std::uint32_t kFrameBytes = 4; // mono f32
constexpr std::uint32_t kCapacity = 16;
constexpr std::uint32_t kSlots = 4;

const AudioFormat kFormat { AudioEncoding::PCM_F32LE, 1, 48000 };

std::vector<std::byte> pcm_for(std::uint64_t slot)
{
    std::vector<std::byte> data(static_cast<std::size_t>(kF) * kFrameBytes);
    auto* samples = reinterpret_cast<float*>(data.data());
    for (std::uint32_t i = 0; i < kF; ++i) {
        const double n = static_cast<double>(slot * kF + i);
        samples[i] = 0.3f * static_cast<float>(std::sin(2.0 * 3.14159265358979 * 330.0 * n / 48000.0));
    }
    return data;
}

struct Encoded {
    std::vector<std::vector<std::byte>> payloads;
    std::vector<std::vector<std::byte>> reference; // 按序解码的参考 PCM
};

Encoded encode_slots()
{
    Encoded out;
    const auto encoder = make_media_encoder(MediaCodecKind::Opus, kFormat, kF);
    const auto decoder = make_media_decoder(MediaCodecKind::Opus, kFormat, kF);
    if (encoder == nullptr || decoder == nullptr) {
        return out;
    }
    for (std::uint64_t slot = 0; slot < kSlots; ++slot) {
        const auto pcm = pcm_for(slot);
        const AudioFrame frame { .sequence = slot, .frame_count = kF,
            .data = std::span<const std::byte>(pcm), .timestamp = slot * kF };
        const auto payload = encoder->encode(frame);
        out.payloads.emplace_back(payload.begin(), payload.end());
        const auto decoded = decoder->decode(out.payloads.back(), kF);
        out.reference.emplace_back(decoded.begin(), decoded.end());
    }
    return out;
}

} // namespace

// 1) PCM 会话：没有钩子时的行为不变（字节直通）
TEST(PlayoutDecoderTest, WithoutDecoderPcmStaysByteExact)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_slots = 0;
    auto created = PlayoutController::create(kCapacity, kF, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;

    std::vector<std::vector<std::byte>> slots;
    for (std::uint64_t slot = 0; slot < kSlots; ++slot) {
        slots.push_back(pcm_for(slot));
        (void)controller.push(static_cast<std::uint16_t>(slot), 0, 0,
            aqua::net::kRtpPayloadTypePcm, slots.back(), slot);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kFrameBytes);
    for (std::uint64_t slot = 0; slot < kSlots; ++slot) {
        const auto r = controller.pull(out, slot + 1);
        ASSERT_EQ(r.missing_slots, 0u);
        EXPECT_TRUE(std::equal(out.begin(), out.end(), slots[slot].begin()))
            << "PCM 路径必须逐字节直通";
    }
}

// 2) Opus 乱序送入：解码结果与按序参考逐字节一致
TEST(PlayoutDecoderTest, OpusOutOfOrderDecodesIdentically)
{
    const auto encoded = encode_slots();
    ASSERT_EQ(encoded.payloads.size(), kSlots) << "Opus 编码不可用";
    const auto decoder = make_media_decoder(MediaCodecKind::Opus, kFormat, kF);
    ASSERT_NE(decoder, nullptr);

    PlayoutPolicyConfig policy;
    policy.initial_target_slots = 0;
    auto created = PlayoutController::create(kCapacity, kF, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;
    controller.set_decoder(decoder.get());

    // 乱序：2, 0, 3, 1 —— 全部在窗口内，store 按序保存。
    const std::uint16_t order[kSlots] = { 0, 2, 3, 1 }; // 0 先到（锚定），其余乱序
    for (std::uint32_t i = 0; i < kSlots; ++i) {
        const auto slot = order[i];
        (void)controller.push(slot, 0, 0, aqua::net::kRtpPayloadTypeOpus,
            encoded.payloads[slot], slot);
    }

    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kFrameBytes);
    for (std::uint64_t slot = 0; slot < kSlots; ++slot) {
        const auto r = controller.pull(out, slot + 1);
        ASSERT_EQ(r.missing_slots, 0u) << "slot " << slot;
        EXPECT_TRUE(std::equal(out.begin(), out.end(), encoded.reference[slot].begin()))
            << "slot " << slot << " 的解码 PCM 与按序参考不一致";
    }

    const auto timing = decoder->take_decode_timing();
    std::printf("DECODE count=%llu p50=%.1fus p99=%.1fus max=%.1fus (budget=10000us)\n",
        static_cast<unsigned long long>(timing.count), timing.p50_us, timing.p99_us,
        timing.max_us);
}

// 3) 缺一个包：missing_slots == 1，该槽静音，不崩
TEST(PlayoutDecoderTest, OpusGapYieldsOneMissingSlotOfSilence)
{
    const auto encoded = encode_slots();
    ASSERT_EQ(encoded.payloads.size(), kSlots);
    const auto decoder = make_media_decoder(MediaCodecKind::Opus, kFormat, kF);
    ASSERT_NE(decoder, nullptr);

    PlayoutPolicyConfig policy;
    policy.initial_target_slots = 0;
    policy.reanchor_after_rejects = 1000;
    auto created = PlayoutController::create(kCapacity, kF, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;
    controller.set_decoder(decoder.get());

    // 跳过 slot 2。
    for (const auto slot : { 0u, 1u, 3u }) {
        (void)controller.push(static_cast<std::uint16_t>(slot), 0, 0,
            aqua::net::kRtpPayloadTypeOpus, encoded.payloads[slot], slot);
    }

    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kFrameBytes);
    const auto a = controller.pull(out, 1);
    EXPECT_EQ(a.missing_slots, 0u);
    const auto b = controller.pull(out, 2);
    EXPECT_EQ(b.missing_slots, 0u);
    const auto gap = controller.pull(out, 3);
    EXPECT_EQ(gap.missing_slots, 1u) << "slot 2 缺失必须报一次";
    EXPECT_EQ(gap.silence_frames, kF) << "缺失槽输出整槽静音";
    EXPECT_TRUE(std::all_of(out.begin(), out.end(),
        [](std::byte v) { return v == std::byte { 0 }; }))
        << "缺失槽必须是静音（本轮不做 PLC）";
    const auto d = controller.pull(out, 4);
    ASSERT_EQ(d.missing_slots, 0u);
    // Opus 是有状态解码：跨缺口后状态与"无缺口参考"不同，故不逐字节比对。
    EXPECT_EQ(d.frames_filled, kF);
    EXPECT_EQ(d.silence_frames, 0u) << "缺口之后应恢复真实 PCM";
}
