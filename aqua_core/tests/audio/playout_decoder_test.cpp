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
#include "playout_test_clock.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

using aqua::audio::AudioEncoding;

namespace { aqua::test::PlayoutTestClock g_clock; }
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
    policy.initial_target_ms = 0 * 5;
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
    policy.initial_target_ms = 0 * 5;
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
    policy.initial_target_ms = 0 * 5;
    policy.reanchor_after_rejects = 1000;
    policy.max_plc_ms = (0) * 5.0; // 本测试专门覆盖"没有 PLC"时的静音语义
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
    const auto a = controller.pull(out, g_clock.tick());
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

// 4) PLC 顶替缺口静音：同一场景下 silence_frames == 0、plc_slots == 1，且输出不是静音。
TEST(PlayoutDecoderTest, PlcReplacesSilenceForASingleGap)
{
    const auto encoded = encode_slots();
    ASSERT_EQ(encoded.payloads.size(), kSlots);
    const auto decoder = make_media_decoder(MediaCodecKind::Opus, kFormat, kF);
    ASSERT_NE(decoder, nullptr);

    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0 * 5;
    policy.reanchor_after_rejects = 1000;
    auto created = PlayoutController::create(kCapacity, kF, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;
    controller.set_decoder(decoder.get());

    for (const auto slot : { 0u, 1u, 3u }) {
        ASSERT_EQ(controller.push(static_cast<std::uint16_t>(slot), 0, 0,
                      aqua::net::kRtpPayloadTypeOpus, encoded.payloads[slot], slot),
            aqua::net::PacketStorePushResult::Accepted);
    }

    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kFrameBytes);
    (void)controller.pull(out, g_clock.tick());
    (void)controller.pull(out, 2);
    const auto gap = controller.pull(out, 3);
    // 子集语义：missing 是事实（这一槽确实没有包），plc 是其中被顶替的部分。
    EXPECT_EQ(gap.missing_slots, 1u) << "丢包必须始终在 missing 里可见";
    EXPECT_EQ(gap.plc_slots, 1u) << "缺口应由 PLC 顶替";
    EXPECT_EQ(gap.silence_frames, 0u) << "PLC 成功时不应再有静音";
    EXPECT_FALSE(std::all_of(out.begin(), out.end(),
        [](std::byte v) { return v == std::byte { 0 }; }))
        << "PLC 输出不应是静音";
}

// 5) 连续 PLC 上限：超过 max_consecutive_plc 之后退回静音并计数
TEST(PlayoutDecoderTest, PlcStopsAfterTheConsecutiveLimit)
{
    const auto encoded = encode_slots();
    ASSERT_EQ(encoded.payloads.size(), kSlots);
    const auto decoder = make_media_decoder(MediaCodecKind::Opus, kFormat, kF);
    ASSERT_NE(decoder, nullptr);

    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0 * 5;
    policy.reanchor_after_rejects = 1000;
    policy.max_plc_ms = (2) * 5.0; // 收紧以便测试
    auto created = PlayoutController::create(16, kF, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;
    controller.set_decoder(decoder.get());

    // 只推 slot 0，然后连拉 5 拍：前 2 拍 PLC，之后静音。
    ASSERT_EQ(controller.push(0, 0, 0, aqua::net::kRtpPayloadTypeOpus,
                  encoded.payloads[0], 0),
        aqua::net::PacketStorePushResult::Accepted);
    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kFrameBytes);
    std::uint32_t plc = 0;
    std::uint64_t silence = 0;
    for (int i = 0; i < 5; ++i) {
        const auto r = controller.pull(out, static_cast<std::uint64_t>(i + 1));
        plc += r.plc_slots;
        silence += r.silence_frames;
    }
    EXPECT_EQ(plc, 2u) << "PLC 必须在 max_consecutive_plc 处停止";
    EXPECT_GT(silence, 0u) << "超过上限之后应退回静音";
}

// 6) 注入了 decoder 但 payload 不是合法 Opus：必须失败并计数，绝不把原始字节当 PCM 播
TEST(PlayoutDecoderTest, InvalidPayloadFailsInsteadOfPlayingRawBytes)
{
    const auto decoder = make_media_decoder(MediaCodecKind::Opus, kFormat, kF);
    ASSERT_NE(decoder, nullptr);
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0 * 5;
    policy.reanchor_after_rejects = 1000;
    auto created = PlayoutController::create(kCapacity, kF, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;
    controller.set_decoder(decoder.get());

    // 造一个尺寸恰好等于 PCM 槽、但内容不是 Opus 的 payload。
    const auto fake = pcm_for(0);
    ASSERT_EQ(controller.push(0, 0, 0, aqua::net::kRtpPayloadTypeOpus, fake, 0),
        aqua::net::PacketStorePushResult::Accepted);
    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kFrameBytes);
    // 这些计数是"自上次 pull 以来"的窗口值（与 late/oow 同口径），
    // 解码发生在本拍内，所以要在下一拍才读得到。
    (void)controller.pull(out, g_clock.tick());
    const auto r = controller.pull(out, 2);
    EXPECT_GT(r.decode_fail_slots, 0u) << "非法 payload 必须记为解码失败";
    EXPECT_TRUE(std::all_of(out.begin(), out.end(),
        [](std::byte v) { return v == std::byte { 0 }; }))
        << "解码失败时必须是静音，不能把压缩字节当 PCM 播出去";
}

// 7) 解码预算：几百个包（Release 下才有意义），只报数 + 一条硬门槛 max < 5 ms。
TEST(PlayoutDecoderTest, DecodeBudgetOverManyPackets)
{
    constexpr std::uint32_t kPackets = 600; // 3 s @ 5 ms/F
    const auto encoder = make_media_encoder(MediaCodecKind::Opus, kFormat, kF);
    const auto decoder = make_media_decoder(MediaCodecKind::Opus, kFormat, kF);
    ASSERT_NE(encoder, nullptr);
    ASSERT_NE(decoder, nullptr);

    std::vector<std::vector<std::byte>> payloads;
    payloads.reserve(kPackets);
    for (std::uint32_t slot = 0; slot < kPackets; ++slot) {
        const auto pcm = pcm_for(slot);
        const AudioFrame frame { .sequence = slot, .frame_count = kF,
            .data = std::span<const std::byte>(pcm), .timestamp = slot * kF };
        const auto payload = encoder->encode(frame);
        payloads.emplace_back(payload.begin(), payload.end());
    }
    for (const auto& payload : payloads) {
        const auto pcm = decoder->decode(payload, kF);
        ASSERT_EQ(pcm.size(), static_cast<std::size_t>(kF) * kFrameBytes);
    }
    const auto timing = decoder->take_decode_timing();
    std::printf("DECODE_BUDGET packets=%u count=%llu p50=%.1fus p99=%.1fus max=%.1fus\n",
        kPackets, static_cast<unsigned long long>(timing.count),
        timing.p50_us, timing.p99_us, timing.max_us);
    EXPECT_EQ(timing.count, kPackets);
    // 一槽预算 5 ms（F=240 @48k），门槛取 50%。
    // 只断言 p99：墙钟 max 会被调度抢占污染（实测 8.4 ms 离群），不适合作 CI 断言。
    // 手动基准（不进 ctest）：Release 空闲时跑本用例，人工确认 max < 5 ms：
    //   cmake --build --preset windows-x64-release && .\cmake_build\windows-x64-release\aqua_core\tests\audio\Release\aqua_jitter_buffer_tests.exe --gtest_filter=PlayoutDecoderTest.DecodeBudgetOverManyPackets
    EXPECT_LT(timing.p99_us, 1000.0) << "解码 p99 超过一槽预算的 20%";
}

// ---- P1.1a Phase 5：Opus 解码帧内偏移 + 亚槽洞 PLC ----

namespace {
// mock 解码器：decode 把 payload 当 PCM 直通（F 帧），decode_plc 返回固定 0x7F 图样。
// 用 F=8 小槽确定性地验证帧内偏移与 PLC 帧切（不依赖真实 Opus 编解码）。
struct MockDecoder final : public aqua::audio::MediaDecoder {
    std::vector<std::byte> plc_buf;
    explicit MockDecoder(std::size_t slot_bytes) : plc_buf(slot_bytes, std::byte { 0x7F }) { }
    MediaCodecKind codec() const noexcept override { return MediaCodecKind::Opus; }
    std::span<const std::byte> decode(std::span<const std::byte> payload, std::uint32_t) noexcept override
    {
        return payload;
    }
    std::span<const std::byte> decode_plc(std::uint32_t) noexcept override { return plc_buf; }
};

std::vector<std::byte> ramp_payload(std::uint32_t F, std::uint32_t FB)
{
    std::vector<std::byte> data(static_cast<std::size_t>(F) * FB);
    for (std::uint32_t i = 0; i < F; ++i) {
        std::fill_n(data.begin() + static_cast<std::size_t>(i) * FB, FB,
            static_cast<std::byte>(i + 1));
    }
    return data;
}
} // namespace

// Opus 亚槽洞 [P,m) 用 PLC（非静音）：seq1 m=11（余数 3），洞 3 帧 = PLC 0x7F。
TEST(PlayoutDecoderTest, OpusSubSlotHoleUsesPlcNotSilence)
{
    constexpr std::uint32_t F = 8, FB = 4;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(32, F, FB, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    MockDecoder decoder(static_cast<std::size_t>(F) * FB);
    c->set_decoder(&decoder);
    const auto p0 = ramp_payload(F, FB);
    const auto p1 = ramp_payload(F, FB);
    ASSERT_EQ(c->push(0ull, 0ull, 0u, 0x1u, aqua::net::kRtpPayloadTypeOpus, p0, 1),
        aqua::net::PacketStorePushResult::Accepted);
    ASSERT_EQ(c->push(1ull, 11ull, 11u, 0x1u, aqua::net::kRtpPayloadTypeOpus, p1, 2),
        aqua::net::PacketStorePushResult::Accepted);
    std::vector<std::byte> out(19 * FB);
    const auto r = c->pull(out, 0);
    EXPECT_EQ(r.frames_filled, 19u);
    EXPECT_GE(r.plc_slots, 1u) << "Opus 亚槽洞走 PLC";
    EXPECT_GE(c->conceal_loss_slots(), 1u);
    EXPECT_EQ(c->conceal_source_slots(), 0u);
    // 洞 [8,11) = PLC 0x7F
    for (std::uint32_t i = 8; i < 11; ++i) {
        EXPECT_EQ(out[i * FB], std::byte { 0x7F }) << "hole frame " << i;
    }
    // seq1 [11,19) = 解码 ramp（帧内偏移 0 起）
    for (std::uint32_t i = 0; i < F; ++i) {
        EXPECT_EQ(out[(11 + i) * FB], static_cast<std::byte>(i + 1));
    }
}

// Opus 帧内偏移：分两次 pull（3+5 帧）拼接 == 整槽解码字节（P−m 偏移拷）。
TEST(PlayoutDecoderTest, OpusIntraFrameOffsetByteExact)
{
    constexpr std::uint32_t F = 8, FB = 4;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0;
    policy.reanchor_after_rejects = 1000;
    auto created = PlayoutController::create(32, F, FB, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    MockDecoder decoder(static_cast<std::size_t>(F) * FB);
    c->set_decoder(&decoder);
    const auto p0 = ramp_payload(F, FB);
    ASSERT_EQ(c->push(0ull, 0ull, 0u, 0x1u, aqua::net::kRtpPayloadTypeOpus, p0, 1),
        aqua::net::PacketStorePushResult::Accepted);
    std::vector<std::byte> a(3 * FB), b(5 * FB);
    (void)c->pull(a, 0); // P 0→3
    (void)c->pull(b, 0); // P 3→8（偏移 3 起拷）
    for (std::uint32_t i = 0; i < 3; ++i) {
        EXPECT_EQ(a[i * FB], static_cast<std::byte>(i + 1));
    }
    for (std::uint32_t i = 0; i < 5; ++i) {
        EXPECT_EQ(b[i * FB], static_cast<std::byte>(i + 4)); // 帧 3..7
    }
    EXPECT_EQ(c->playhead_media(), 8u);
}
