// PCM 缺槽掩盖（P1 时间域渲染器）：无解码器时用"最近 40ms 真实历史重复 +
// 时间包络 + 短接缝 crossfade"顶替缺口。这里测行为契约（填/不填、分账、声道、
// splice 开关、全局开关）；音质指标见 playout_pcm_conceal_quality_test.cpp。
//
// 缺口配方照抄 playout_plc_limit_test.cpp（仓库里已验证过的驱动方式）：
//   initial_target_ms = 2 × 包长 → target_slots = 2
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
#include <tuple>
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
    policy.initial_target_ms = 2 * 5.0; // target_slots = 2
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

// 3) 连续三槽缺口：总包络随时间下降（不是逐槽 1→0 的 g^N）。
// 注意：330Hz 正弦在 5ms 窗内的 RMS 本身随相位起伏，所以不能要求**相邻槽**严格
// 单调；时间包络的精确形状由 playout_pcm_conceal_quality_test.cpp 用整数 kHz
// 分音（1ms RMS 恒定）锁定，这里只守住"整段在衰减"。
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
    EXPECT_LT(r[2], r[0]) << "连续掩盖必须随时间衰减";
    EXPECT_LT(r[2], r[1]) << "连续掩盖必须随时间衰减";
}

// 4) 恢复淡入：缺口后的第一个真实槽前 fade 帧必须是"掩盖末样本 → 真实样本"的
//    线性 crossfade，fade 之后逐样本等于真实 PCM。旧断言用 330Hz 载波的瞬时
//    |样本| 做单调性（first<mid<full）；模板窗口从 40ms 改成最近 10ms 后，接缝
//    相位平移 30ms（330Hz 的 0.9 个周期）就会让瞬时幅度非单调——那是夹具相位
//    依赖，不是 ramp 语义。这里直接锁 crossfade 公式（更强、与载波相位无关）。
TEST(PlayoutPcmFillTest, RecoveryRampsIn)
{
    Rig rig;
    ASSERT_TRUE(make_pcm_rig(rig, 50.0));
    (void)rig.pull(); // 缺口
    const std::vector<std::byte> fill_slot = rig.out; // 最后一个掩盖槽
    const auto* fill = reinterpret_cast<const float*>(fill_slot.data());
    const float start = fill[kF - 1]; // 掩盖末样本 = 恢复 crossfade 起点

    (void)rig.c->push(4, 0, 0, aqua::net::kRtpPayloadTypePcm, sine_slot(4), 4);
    (void)rig.pull(); // 恢复的真实槽
    const auto* out = reinterpret_cast<const float*>(rig.out.data());
    const auto payload = sine_slot(4);
    const auto* real = reinterpret_cast<const float*>(payload.data());

    constexpr std::uint32_t fade = 64; // 1.33ms @48k（pcm_fade_ms 默认值）
    ASSERT_LT(fade, kF);
    ASSERT_GT(std::fabs(start - real[0]), 0.01f)
        << "夹具必须让接缝处有可测的起点差，否则 crossfade 无从验证";
    for (std::uint32_t f = 0; f < fade; ++f) {
        const float t = static_cast<float>(f + 1) / static_cast<float>(fade);
        const float expected = start * (1.0f - t) + real[f] * t;
        EXPECT_NEAR(out[f], expected, 1e-6f) << "fade 帧 " << f << " 不是线性接入";
    }
    // fade 之后原样播放真实 PCM（含刻意的高幅帧）。
    EXPECT_NEAR(out[fade], real[fade], 1e-6f);
    EXPECT_NEAR(out[96], real[96], 1e-6f);
    EXPECT_GT(std::fabs(out[96]), 0.1f);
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

// 5b) 关掉 splice：掩盖起点不做 crossfade（硬拼到历史语料），与开 splice 的
// 软接缝可区分。旧实现的"原样重复上一槽首样本"语义已随 P1 时间域掩盖删除。
TEST(PlayoutPcmFillTest, SpliceDisabledLeavesTheHardConcealSeam)
{
    Rig hard;
    ASSERT_TRUE(make_pcm_rig(hard, 50.0, /*splice=*/false));
    const auto hard_prev = hard.out;
    (void)hard.pull();
    const auto* hard_prev_s = reinterpret_cast<const float*>(hard_prev.data());
    const auto* hard_s = reinterpret_cast<const float*>(hard.out.data());
    const auto hard_step = std::fabs(hard_s[0] - hard_prev_s[kF - 1]);

    Rig soft;
    ASSERT_TRUE(make_pcm_rig(soft, 50.0, /*splice=*/true));
    const auto soft_prev = soft.out;
    (void)soft.pull();
    const auto* soft_prev_s = reinterpret_cast<const float*>(soft_prev.data());
    const auto* soft_s = reinterpret_cast<const float*>(soft.out.data());
    const auto soft_step = std::fabs(soft_s[0] - soft_prev_s[kF - 1]);

    std::printf("FILL splice hard_step=%.5f soft_step=%.5f\n", hard_step, soft_step);
    EXPECT_GT(hard_step, soft_step * 4.0f)
        << "关闭 splice 后掩盖起点必须保留硬接缝，而不是偷偷 crossfade";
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
    // 再拉两次验衰减（时间包络；330Hz 的 5ms RMS 可能相位起伏，只看整段）。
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
    EXPECT_LT(r[2], r[0]) << "s16 必须随时间衰减";
    EXPECT_LT(r[2], r[1]);
}
// 9) 全局开关：--disable-concealment / jb_disable_concealment 同时关掉 PCM 渲染器
//    与 Opus decode_plc；两条路径不叠加，关闭时缺口是纯静音。
namespace {
struct CountingPlcDecoder final : aqua::audio::MediaDecoder {
    std::vector<std::byte> plc_buf;
    std::uint32_t plc_calls = 0;
    explicit CountingPlcDecoder(std::size_t slot_bytes) : plc_buf(slot_bytes, std::byte { 0x7F }) { }
    aqua::audio::MediaCodecKind codec() const noexcept override
    {
        return aqua::audio::MediaCodecKind::Opus;
    }
    std::span<const std::byte> decode(std::span<const std::byte> payload,
        std::uint32_t) noexcept override
    {
        return payload;
    }
    std::span<const std::byte> decode_plc(std::uint32_t) noexcept override
    {
        ++plc_calls;
        return { plc_buf.data(), plc_buf.size() };
    }
};
} // namespace

TEST(PlayoutPcmFillTest, GlobalSwitchGatesPcmRendererAndOpusPlc)
{
    // PCM：开关关闭时即使 pcm_fill_ms=50 也不得合成任何样本。
    {
        PlayoutPolicyConfig policy;
        policy.initial_target_ms = 2 * 5.0;
        policy.reanchor_after_rejects = 1000;
        policy.pcm_fill_ms = 50.0;
        policy.concealment = false;
        auto created = PlayoutController::create(32, kF, kBytes, std::byte { 0 }, policy);
        ASSERT_TRUE(created.has_value());
        auto& c = **created;
        c.set_sample_rate(kRate);
        for (std::uint64_t s = 0; s < 3; ++s) {
            ASSERT_EQ(c.push(static_cast<std::uint16_t>(s), 0, 0,
                          aqua::net::kRtpPayloadTypePcm, sine_slot(s), s),
                aqua::net::PacketStorePushResult::Accepted);
        }
        std::vector<std::byte> out(static_cast<std::size_t>(kF) * kBytes);
        std::uint64_t now = 1'000'000'000ull;
        for (int i = 0; i < 3; ++i) {
            now += 1'000'000ull;
            (void)c.pull(out, now);
        }
        now += 1'000'000ull;
        const auto gap = c.pull(out, now);
        std::printf("FILL global_off pcm fill=%u silence=%u\n", gap.fill_slots,
            gap.silence_frames);
        EXPECT_EQ(gap.fill_slots, 0u);
        EXPECT_EQ(gap.plc_slots, 0u);
        EXPECT_EQ(gap.silence_frames, kF);
        EXPECT_EQ(c.conceal_loss_slots(), 0u);
        EXPECT_TRUE(std::all_of(out.begin(), out.end(),
            [](std::byte v) { return v == std::byte { 0 }; }));
    }

    // Opus：开关关闭时不得调用 decode_plc；同一场景打开时必须用 libopus PLC。
    const auto run_opus = [](bool enabled) {
        PlayoutPolicyConfig policy;
        policy.initial_target_ms = 2 * 5.0;
        policy.reanchor_after_rejects = 1000;
        policy.pcm_fill_ms = 0.0;
        policy.concealment = enabled;
        auto created = PlayoutController::create(32, kF, kBytes, std::byte { 0 }, policy);
        EXPECT_TRUE(created.has_value());
        auto c = std::move(*created);
        c->set_sample_rate(kRate);
        CountingPlcDecoder decoder(static_cast<std::size_t>(kF) * kBytes);
        c->set_decoder(&decoder);
        for (std::uint64_t s = 0; s < 3; ++s) {
            const auto payload = sine_slot(s);
            EXPECT_EQ(c->push(static_cast<std::uint16_t>(s), 0, 0,
                          aqua::net::kRtpPayloadTypeOpus, payload, s),
                aqua::net::PacketStorePushResult::Accepted);
        }
        std::vector<std::byte> out(static_cast<std::size_t>(kF) * kBytes);
        std::uint64_t now = 1'000'000'000ull;
        for (int i = 0; i < 3; ++i) {
            now += 1'000'000ull;
            (void)c->pull(out, now);
        }
        now += 1'000'000ull;
        const auto gap = c->pull(out, now);
        return std::tuple { gap.plc_slots, gap.silence_frames, decoder.plc_calls,
            gap.fill_slots };
    };
    const auto off = run_opus(false);
    const auto on = run_opus(true);
    std::printf("FILL global_off opus plc=%u silence=%u decode_plc=%u fill=%u\n",
        std::get<0>(off), std::get<1>(off), std::get<2>(off), std::get<3>(off));
    std::printf("FILL global_on opus plc=%u silence=%u decode_plc=%u fill=%u\n",
        std::get<0>(on), std::get<1>(on), std::get<2>(on), std::get<3>(on));
    EXPECT_EQ(std::get<0>(off), 0u);
    EXPECT_EQ(std::get<2>(off), 0u) << "关闭后不得调用 decode_plc";
    EXPECT_EQ(std::get<1>(off), kF) << "关闭后缺口必须静音";
    EXPECT_EQ(std::get<3>(off), 0u) << "Opus 路径不得叠加 PCM fill";
    EXPECT_EQ(std::get<0>(on), 1u);
    EXPECT_GT(std::get<2>(on), 0u) << "打开后必须走 libopus PLC";
    EXPECT_EQ(std::get<3>(on), 0u) << "PLC 与 PCM fill 互斥";
}
