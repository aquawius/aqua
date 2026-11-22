// PCM 缺槽掩盖（fill）：无解码器时用"重复上一槽 + 衰减 + 衔接淡化"顶替缺口。
//
// 缺口配方照抄 playout_plc_limit_test.cpp（仓库里已验证过的驱动方式）：
//   initial_target_ms = 2 × 包长 → target_packets = 2
//   先 push 恰好 target + 1 = 3 个槽，再开始 pull → desired = highest - target = 0，
//   不开播跳，播放头在 0；之后每拍吃一个槽：0、1、2，第 4 拍就是缺口。
//
// 第 1 条是 fixture 体检：它不绿说明没走到缺口，后面所有断言都不可信。\n//\n// 四条（gap / decay / ramp / seam）在实现前曾是 DISABLED 占位，红输出见 2528e3c；\n// 实现已落地，前缀已去掉，它们现在真正跑。

#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/playback/playout/playout_controller.h"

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

constexpr std::uint32_t kF = 240; // 5 ms @48k
constexpr std::uint32_t kBytes = 4;
constexpr std::uint32_t kRate = 48000;
constexpr float kAmplitude = 0.3f; // 与 PLC 测试同幅
const AudioFormat kFormat { AudioEncoding::PCM_F32LE, 1, 48000 };

std::vector<std::byte> sine_slot(std::uint64_t slot)
{
    std::vector<std::byte> data(static_cast<std::size_t>(kF) * kBytes);
    auto* s = reinterpret_cast<float*>(data.data());
    for (std::uint32_t i = 0; i < kF; ++i) {
        const double n = static_cast<double>(slot * kF + i);
        s[i] = kAmplitude * static_cast<float>(
            std::sin(2.0 * 3.14159265358979323846 * 330.0 * n / 48000.0));
    }
    return data;
}

float rms(const std::vector<std::byte>& buf)
{
    const auto* s = reinterpret_cast<const float*>(buf.data());
    double sum = 0.0;
    for (std::uint32_t i = 0; i < kF; ++i) {
        sum += static_cast<double>(s[i]) * static_cast<double>(s[i]);
    }
    return static_cast<float>(std::sqrt(sum / static_cast<double>(kF)));
}

// 相邻帧绝对差的最大值（含 prev 槽尾 → cur 槽头这一处）。
float worst_delta(const std::vector<std::byte>& prev, const std::vector<std::byte>& cur)
{
    const auto* a = reinterpret_cast<const float*>(prev.data());
    const auto* b = reinterpret_cast<const float*>(cur.data());
    if (a != nullptr && b != nullptr) {
        float worst = std::fabs(b[0] - a[kF - 1]);
        for (std::uint32_t i = 1; i < kF; ++i) {
            worst = std::max(worst, std::fabs(b[i] - b[i - 1]));
        }
        return worst;
    }
    return 0.0f;
}

PlayoutPolicyConfig policy_with(double fill_ms, bool splice = true)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 2 * 5.0; // target_packets = 2
    policy.reanchor_after_rejects = 1000;
    policy.max_plc_ms = 50.0;
    policy.pcm_fill_ms = fill_ms;
    policy.splice = splice;
    return policy;
}

struct Rig {
    std::unique_ptr<PlayoutController> c;
    std::vector<std::byte> out;
    std::uint64_t now = 1'000'000'000ull;

    aqua::audio::PlayoutPullResult pull()
    {
        now += 1'000'000ull;
        return c->pull(out, now);
    }
};

bool make_pcm_rig(Rig& rig, double fill_ms, bool splice = true)
{
    auto created = PlayoutController::create(
        32, kF, kBytes, std::byte { 0 }, policy_with(fill_ms, splice));
    if (!created) {
        return false;
    }
    rig.c = std::move(*created);
    rig.c->set_sample_rate(kRate);
    rig.out.assign(static_cast<std::size_t>(kF) * kBytes, std::byte { 0 });
    for (std::uint64_t s = 0; s < 3; ++s) { // target + 1
        if (rig.c->push(static_cast<std::uint16_t>(s), 0, 0, aqua::net::kRtpPayloadTypePcm,
                sine_slot(s), s)
            != aqua::net::PacketStorePushResult::Accepted) {
            return false;
        }
    }
    for (int i = 0; i < 3; ++i) { // 吃掉 0、1、2
        (void)rig.pull();
    }
    return true;
}

} // namespace

// 1) fixture 体检：这一拍必须落在缺口上。它不绿，后面全不可信。
TEST(PlayoutPcmFillTest, FixtureLandsOnTheGap)
{
    Rig rig;
    ASSERT_TRUE(make_pcm_rig(rig, 50.0));
    const auto hole = rig.pull();
    std::printf("FILL fixture missing=%u fill=%u silence=%u seq=%llu\n", hole.missing_slots,
        hole.fill_slots, hole.silence_frames,
        static_cast<unsigned long long>(rig.c->play_sequence()));
    EXPECT_EQ(hole.missing_slots, 1u) << "fixture 没走到缺口：先别写实现";
}

// 2) fill 生效：同一拍给出非静音顶替，fill=1 / plc=0 / silence=0。
TEST(PlayoutPcmFillTest, GapIsFilledInsteadOfSilent)
{
    Rig rig;
    ASSERT_TRUE(make_pcm_rig(rig, 50.0));
    const auto hole = rig.pull();
    std::printf("FILL gap missing=%u fill=%u plc=%u silence=%u rms=%.4f\n", hole.missing_slots,
        hole.fill_slots, hole.plc_slots, hole.silence_frames, rms(rig.out));
    EXPECT_EQ(hole.fill_slots, 1u);
    EXPECT_EQ(hole.plc_slots, 0u);
    EXPECT_EQ(hole.silence_frames, 0u);
    EXPECT_GT(rms(rig.out), 0.01f) << "缺口应被上一槽顶替，而不是静音";
}

// 3) 连续三槽缺口：RMS 严格下降（1.0 / 0.5 / 0.25）。
TEST(PlayoutPcmFillTest, ConsecutiveGapsDecay)
{
    Rig rig;
    ASSERT_TRUE(make_pcm_rig(rig, 50.0));
    float r[3] = { 0.0f, 0.0f, 0.0f };
    for (int i = 0; i < 3; ++i) {
        const auto hole = rig.pull();
        r[i] = rms(rig.out);
        std::printf("FILL decay[%d] rms=%.4f fill=%u\n", i, r[i], hole.fill_slots);
    }
    EXPECT_GT(r[0], r[1]);
    EXPECT_GT(r[1], r[2]);
}

// 4) 恢复淡入：缺口后的第一个真实槽，前 fade 帧幅度单调上升。
TEST(PlayoutPcmFillTest, RecoveryRampsIn)
{
    Rig rig;
    ASSERT_TRUE(make_pcm_rig(rig, 50.0));
    (void)rig.pull(); // 缺口
    // 缺口（seq 3）之后的下一个期望序号是 4；推 3 属于已经过去的时间点，永远不会被播到。
    (void)rig.c->push(4, 0, 0, aqua::net::kRtpPayloadTypePcm, sine_slot(4), 4);
    (void)rig.pull(); // 恢复的真实槽
    const auto* s = reinterpret_cast<const float*>(rig.out.data());
    const auto first = std::fabs(s[0]);
    const auto mid = std::fabs(s[32]);
    const auto full = std::fabs(s[96]);
    std::printf("FILL ramp first=%.4f mid=%.4f full=%.4f\n", first, mid, full);
    EXPECT_LT(first, mid);
    EXPECT_LT(mid, full);
    EXPECT_GT(full, 0.1f);
}

// 5) 无缝：最后一个真实槽 → 缺口槽，相邻帧差不超满幅 1/8。
TEST(PlayoutPcmFillTest, NoStepAtTheSeam)
{
    Rig rig;
    ASSERT_TRUE(make_pcm_rig(rig, 50.0));
    // 再造一个真实槽的数据用于对照：上一拍输出在 rig.out 里
    std::vector<std::byte> prev = rig.out;
    (void)rig.pull();
    const auto worst = worst_delta(prev, rig.out);
    const float limit = kAmplitude * 2.0f * 0.125f; // 满幅 = 2×幅度，判据 1/8
    std::printf("FILL seam worst=%.4f limit=%.4f\n", worst, limit);
    EXPECT_LE(worst, limit) << "槽缝阶跃超过满幅 1/8 ⇒ 会听到咔哒";
}

// 5b) 关掉 splice：缺口槽整段照抄上一槽，首样本与上一槽首样本逐位相同
// （没有向"上一槽末样本"的淡入）。这是 --playback-no-splice 的可观测契约。
TEST(PlayoutPcmFillTest, SpliceDisabledKeepsTheHardSlotSeam)
{
    Rig rig;
    ASSERT_TRUE(make_pcm_rig(rig, 50.0, /*splice=*/false));
    std::vector<std::byte> prev = rig.out;
    (void)rig.pull();
    const auto* a = reinterpret_cast<const float*>(prev.data());
    const auto* b = reinterpret_cast<const float*>(rig.out.data());
    EXPECT_FLOAT_EQ(b[0], a[0]) << "关掉 splice 后缺口槽必须原样重复上一槽的首样本";
}

// 6) 护栏：关闭 fill → 整槽静音（写完就该绿）。
TEST(PlayoutPcmFillTest, DisabledFallsBackToSilence)
{
    Rig rig;
    ASSERT_TRUE(make_pcm_rig(rig, 0.0));
    const auto hole = rig.pull();
    std::printf("FILL off missing=%u fill=%u silence=%u\n", hole.missing_slots, hole.fill_slots,
        hole.silence_frames);
    EXPECT_EQ(hole.fill_slots, 0u);
    EXPECT_EQ(hole.silence_frames, kF);
}

// 7) Opus 不受影响：有解码器时走 PLC，fill = 0。
TEST(PlayoutPcmFillTest, OpusStillUsesDecoderPlc)
{
    const auto encoder = make_media_encoder(MediaCodecKind::Opus, kFormat, kF);
    ASSERT_NE(encoder, nullptr);
    std::vector<std::vector<std::byte>> payloads;
    for (std::uint64_t s = 0; s < 4; ++s) {
        const auto pcm = sine_slot(s);
        const AudioFrame frame { .sequence = s, .frame_count = kF,
            .data = std::span<const std::byte>(pcm), .timestamp = s * kF };
        const auto payload = encoder->encode(frame);
        payloads.emplace_back(payload.begin(), payload.end());
    }
    const auto decoder = make_media_decoder(MediaCodecKind::Opus, kFormat, kF);
    ASSERT_NE(decoder, nullptr);

    auto created = PlayoutController::create(32, kF, kBytes, std::byte { 0 }, policy_with(50.0));
    ASSERT_TRUE(created.has_value());
    PlayoutController& c = **created;
    c.set_decoder(decoder.get());
    c.set_sample_rate(kRate);
    for (std::uint64_t s = 0; s < 3; ++s) {
        ASSERT_EQ(c.push(static_cast<std::uint16_t>(s), 0, 0, aqua::net::kRtpPayloadTypeOpus,
                      payloads[s], s),
            aqua::net::PacketStorePushResult::Accepted);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kBytes);
    std::uint64_t now = 1'000'000'000ull;
    for (int i = 0; i < 3; ++i) {
        now += 1'000'000ull;
        (void)c.pull(out, now);
    }
    now += 1'000'000ull;
    const auto hole = c.pull(out, now);
    std::printf("FILL opus fill=%u plc=%u missing=%u\n", hole.fill_slots, hole.plc_slots,
        hole.missing_slots);
    EXPECT_EQ(hole.fill_slots, 0u) << "有解码器时不得走 PCM 填补";
    EXPECT_GT(hole.plc_slots, 0u);
}
// 8) 16-bit 槽：填补必须真正成形（衰减 + 淡化）。
//    旧实现"非 f32 就跳过 DSP"：整槽照重复、满幅、两处硬切——而且按 float 遍历
//    2 字节槽会写坏堆（崩溃）。这条在旧实现上是崩溃，不是断言失败，这正是它的价值。
//    判据按 s16 满幅 32768 归一化后再比。
namespace {
constexpr std::uint32_t kBytes16 = 2;

std::vector<std::byte> sine_slot_s16(std::uint64_t slot)
{
    std::vector<std::byte> data(static_cast<std::size_t>(kF) * kBytes16);
    auto* s = reinterpret_cast<std::int16_t*>(data.data());
    for (std::uint32_t i = 0; i < kF; ++i) {
        const double n = static_cast<double>(slot * kF + i);
        const double v = 0.3 * std::sin(2.0 * 3.14159265358979323846 * 330.0 * n / 48000.0);
        s[i] = static_cast<std::int16_t>(std::lround(v * 32767.0));
    }
    return data;
}

float rms_s16(const std::vector<std::byte>& buf)
{
    const auto* s = reinterpret_cast<const std::int16_t*>(buf.data());
    double sum = 0.0;
    for (std::uint32_t i = 0; i < kF; ++i) {
        const double v = static_cast<double>(s[i]) / 32768.0;
        sum += v * v;
    }
    return static_cast<float>(std::sqrt(sum / static_cast<double>(kF)));
}

float worst_delta_s16(const std::vector<std::byte>& prev, const std::vector<std::byte>& cur)
{
    const auto* a = reinterpret_cast<const std::int16_t*>(prev.data());
    const auto* b = reinterpret_cast<const std::int16_t*>(cur.data());
    auto delta = [](std::int16_t x, std::int16_t y) {
        return std::fabs(static_cast<float>(x) - static_cast<float>(y)) / 32768.0f;
    };
    float worst = delta(a[kF - 1], b[0]);
    for (std::uint32_t i = 1; i < kF; ++i) {
        worst = std::max(worst, delta(b[i - 1], b[i]));
    }
    return worst;
}
} // namespace

TEST(PlayoutPcmFillTest, S16SlotsAreShapedNotJustRepeated)
{
    auto created = PlayoutController::create(32, kF, kBytes16, std::byte { 0 }, policy_with(50.0));
    ASSERT_TRUE(created.has_value());
    PlayoutController& c = **created;
    c.set_sample_rate(kRate);
    for (std::uint64_t s = 0; s < 3; ++s) {
        ASSERT_EQ(c.push(static_cast<std::uint16_t>(s), 0, 0, aqua::net::kRtpPayloadTypePcm,
                      sine_slot_s16(s), s),
            aqua::net::PacketStorePushResult::Accepted);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kBytes16, std::byte { 0 });
    std::uint64_t now = 1'000'000'000ull;
    for (int i = 0; i < 3; ++i) {
        now += 1'000'000ull;
        (void)c.pull(out, now);
    }
    const auto prev = out; // 第 3 个真实槽
    float r[3] = { 0.0f, 0.0f, 0.0f };
    // 缝：prev 必须与**第一次** fill 比（与 f32 那条对称）；跨到第 3 次就量不到缝了。
    now += 1'000'000ull;
    const auto first_fill = c.pull(out, now);
    r[0] = rms_s16(out);
    const auto worst = worst_delta_s16(prev, out);
    std::printf("FILL s16 seam worst=%.4f limit=%.4f fill=%u\n", worst, 0.3f * 2.0f * 0.125f,
        first_fill.fill_slots);
    EXPECT_LE(worst, 0.3f * 2.0f * 0.125f) << "s16 槽缝也要淡化";
    EXPECT_EQ(first_fill.fill_slots, 1u);
    EXPECT_EQ(first_fill.silence_frames, 0u);
    // 再拉两次验衰减（原逻辑保留）。
    for (int i = 1; i < 3; ++i) {
        now += 1'000'000ull;
        const auto hole = c.pull(out, now);
        r[i] = rms_s16(out);
        std::printf("FILL s16 decay[%d] rms=%.4f fill=%u silence=%u\n", i, r[i], hole.fill_slots,
            hole.silence_frames);
        EXPECT_EQ(hole.fill_slots, 1u);
        EXPECT_EQ(hole.silence_frames, 0u);
    }
    std::printf("FILL s16 decay[0] rms=%.4f\n", r[0]);
    EXPECT_GT(r[0], r[1]) << "s16 必须衰减（旧实现不衰减）";
    EXPECT_GT(r[1], r[2]);
}