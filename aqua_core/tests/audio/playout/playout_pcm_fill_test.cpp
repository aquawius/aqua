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
    EXPECT_GT(r[0], r[1]) << "连续掩盖必须随槽严格衰减";
    EXPECT_GT(r[1], r[2]) << "连续掩盖必须随槽严格衰减";
    EXPECT_GT(r[0], r[2]);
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

// 4b) 亚槽洞恢复 seam（MED 回归）：槽级 Fill 之后紧跟一个亚槽洞 [P,m) 时，
//     apply_slot_continuity（用 Fill 槽尾）和 apply_hole_recovery_splice（用洞尾）
//     不能同时生效。恢复 crossfade 必须以**洞的实际末样本**为起点，且只做一次。
//     夹具：3 个真实槽 → 1 个 Missing Fill 槽 → 下一包 m=1000（P=960，洞 40 帧）。
//     洞尾 = 洞最后一个样本；真实包首帧按 tail→real[0] 的线性 ramp 接入。
TEST(PlayoutPcmFillTest, SubSlotHoleRecoverySplicesFromTheHoleTailOnly)
{
    constexpr std::uint32_t hole = 40;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0; // 不做起播跳，P 从 0 连续走到 720
    policy.reanchor_after_rejects = 1000;
    policy.max_plc_ms = 50.0;
    policy.pcm_fill_ms = 50.0;
    policy.splice = true;
    auto created = PlayoutController::create(
        32, kF, kBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto& c = **created;
    c.set_sample_rate(kRate);
    // 全 u64 push：u16 会话的 pull 不带 media_frame，构造不出亚槽洞。
    for (std::uint64_t s = 0; s < 3; ++s) {
        ASSERT_EQ(c.push(s, s * kF, static_cast<std::uint32_t>(s * kF), 0x1u,
                      aqua::net::kRtpPayloadTypePcm, sine_slot(s), s + 1),
            aqua::net::PacketStorePushResult::Accepted);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kBytes);
    std::uint64_t now = 1'000'000'000ull;
    for (int i = 0; i < 3; ++i) { // 3 个真实槽播完，P=720
        now += 1'000'000ull;
        const auto r = c.pull(out, now);
        ASSERT_EQ(r.frames_filled, kF);
    }
    ASSERT_EQ(c.playhead_media(), 720u);

    // 先 push seq4（m=1000），让内容前沿非空：否则 u64 会话抽干后会进 Starved
    // hold 而不是 Missing/Fill。
    ASSERT_EQ(c.push(4ull, 1000ull, 1000u, 0x1u, aqua::net::kRtpPayloadTypePcm,
                  sine_slot(4), 4),
        aqua::net::PacketStorePushResult::Accepted);

    now += 1'000'000ull;
    const auto fill_pull = c.pull(out, now); // 槽级 Missing → Fill [720,960)，P→960
    ASSERT_EQ(fill_pull.fill_slots, 1u);
    ASSERT_EQ(c.playhead_media(), 960u);
    const std::vector<std::byte> fill_slot = out;
    const auto* fill_s = reinterpret_cast<const float*>(fill_slot.data());
    const float fill_tail = fill_s[kF - 1];

    std::vector<std::byte> hole_out(static_cast<std::size_t>(hole) * kBytes);
    now += 1'000'000ull;
    const auto hole_pull = c.pull(hole_out, now);
    ASSERT_EQ(hole_pull.frames_filled, hole);
    ASSERT_EQ(c.playhead_media(), 1000u);
    const auto* hole_s = reinterpret_cast<const float*>(hole_out.data());
    const float hole_tail = hole_s[hole - 1];

    // P==m 的下一拍：结算真实槽并输出恢复段。
    now += 1'000'000ull;
    const auto real_pull = c.pull(out, now);
    ASSERT_EQ(real_pull.frames_filled, kF);
    const auto* out_s = reinterpret_cast<const float*>(out.data());
    const auto payload = sine_slot(4);
    const auto* real = reinterpret_cast<const float*>(payload.data());

    constexpr std::uint32_t fade = 64; // 1.33ms @48k
    ASSERT_GT(std::fabs(hole_tail - real[0]), 0.01f)
        << "夹具必须让洞尾与真实首帧有可测差，否则无法区分洞尾/Fill 尾";
    std::printf("FILL hole_splice hole_tail=%.5f fill_tail=%.5f real0=%.5f out0=%.5f\n",
        hole_tail, fill_tail, real[0], out_s[0]);
    for (std::uint32_t f = 0; f < fade; ++f) {
        const float t = static_cast<float>(f + 1) / static_cast<float>(fade);
        const float expected = hole_tail * (1.0f - t) + real[f] * t;
        // 唯一一次 crossfade：从洞的真实末样本到真实首帧；不等式中若叠加了
        // apply_slot_continuity 的 Fill 槽尾淡入，首帧会偏离该公式。
        EXPECT_NEAR(out_s[f], expected, 1e-6f)
            << "fade 帧 " << f << " 不是从洞末样本起的一次性恢复";
    }
    EXPECT_NEAR(out_s[fade], real[fade], 1e-6f);
    EXPECT_EQ(c.concealed_frames(), 0u) << "真实槽结算后洞 episode 必须归零";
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
//    软接缝逐样本可区分。P1 之后不可能再"原样重复上一槽"（时间包络 + 模板），
//    所以这里用更强的精确关系锁死两种情况：
//      hard[0] = 未淡化的模板首样本；
//      soft[0] = tail·(1−1/fade) + hard[0]·(1/fade)（按声道线性接入）；
//      fade 之后两者逐位相同（splice 只该影响开头 fade 帧）。
TEST(PlayoutPcmFillTest, SpliceDisabledLeavesTheHardConcealSeam)
{
    Rig hard;
    ASSERT_TRUE(make_pcm_rig(hard, 50.0, /*splice=*/false));
    const auto hard_prev = hard.out;
    (void)hard.pull();
    const auto* hard_prev_s = reinterpret_cast<const float*>(hard_prev.data());
    const auto* hard_s = reinterpret_cast<const float*>(hard.out.data());
    const float tail = hard_prev_s[kF - 1];
    const float hard_step = std::fabs(hard_s[0] - tail);

    Rig soft;
    ASSERT_TRUE(make_pcm_rig(soft, 50.0, /*splice=*/true));
    const auto soft_prev = soft.out;
    (void)soft.pull();
    const auto* soft_prev_s = reinterpret_cast<const float*>(soft_prev.data());
    const auto* soft_s = reinterpret_cast<const float*>(soft.out.data());
    const float soft_step = std::fabs(soft_s[0] - soft_prev_s[kF - 1]);

    constexpr std::uint32_t fade = 64; // 1.33ms @48k（pcm_fade_ms 默认值）
    const float t0 = 1.0f / static_cast<float>(fade);
    const float expected_soft0 = tail * (1.0f - t0) + hard_s[0] * t0;
    std::printf("FILL splice hard_step=%.5f soft_step=%.5f hard0=%.5f soft0=%.5f "
                "tail=%.5f expected_soft0=%.5f\n",
        hard_step, soft_step, hard_s[0], soft_s[0], tail, expected_soft0);

    ASSERT_GT(std::fabs(hard_s[0] - tail), 0.01f)
        << "夹具必须让硬接缝可测（模板首样本 ≠ 上一槽末样本）";
    EXPECT_GT(hard_step, soft_step) << "关闭 splice 后首样本必须是硬接缝，不是淡化值";
    // 精确（1e-6）线性接入：软路径的首样本只能由"实际末样本 tail"和未淡化的
    // hard[0] 决定；如果实现错误地用别人（例如掩盖槽尾）当 splice 起点会立刻失败。
    EXPECT_NEAR(soft_s[0], expected_soft0, 1e-6f)
        << "soft 首样本不是 tail→template 的线性 crossfade";
    EXPECT_NEAR(soft_prev_s[kF - 1], tail, 0.0f) << "两条夹具的前史必须逐位一致";
    // splice 只影响开头 fade 帧：其后 hard/soft 输出必须逐位相同。
    for (std::uint32_t f = fade; f < kF; ++f) {
        ASSERT_EQ(hard_s[f], soft_s[f]) << "splice 影响了 fade 之后的样本 " << f;
    }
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
    EXPECT_GT(r[0], r[1]) << "s16 必须随槽严格衰减";
    EXPECT_GT(r[1], r[2]) << "s16 必须随槽严格衰减";
    EXPECT_GT(r[0], r[2]);
}
// 8b) 立体声输出：两个声道内容不同（L≠R），但共用同一个标量增益。
//     锁三件事：① 输出 L≠R（没有 downmix，也没有左右交换）；② 每帧
//     outL/srcL == outR/srcR（同一个增益）；③ outL/outR 与 srcL/srcR 一致
//     （比例保持，不是把某一路上混到另一路）。splice 关闭以去掉首段 crossfade。
namespace {
constexpr std::uint32_t kStereoBytes = 8;

float stereo_left(std::uint64_t n)
{
    return 0.30f * static_cast<float>(
        std::sin(2.0 * 3.14159265358979323846 * 330.0 * static_cast<double>(n) / 48000.0));
}

float stereo_right(std::uint64_t n)
{
    return 0.18f * static_cast<float>(
        std::sin(2.0 * 3.14159265358979323846 * 470.0 * static_cast<double>(n) / 48000.0
            + 0.4));
}

std::vector<std::byte> stereo_slot(std::uint64_t slot)
{
    std::vector<std::byte> data(static_cast<std::size_t>(kF) * kStereoBytes);
    auto* s = reinterpret_cast<float*>(data.data());
    for (std::uint32_t i = 0; i < kF; ++i) {
        const auto n = slot * kF + i;
        s[static_cast<std::size_t>(i) * 2] = stereo_left(n);
        s[static_cast<std::size_t>(i) * 2 + 1] = stereo_right(n);
    }
    return data;
}
} // namespace

TEST(PlayoutPcmFillTest, StereoConcealKeepsPerChannelContentAndSharedGain)
{
    auto created = PlayoutController::create(
        32, kF, kStereoBytes, std::byte { 0 }, policy_with(50.0, /*splice=*/false),
        AudioEncoding::PCM_F32LE);
    ASSERT_TRUE(created.has_value());
    auto& c = **created;
    c.set_sample_rate(kRate);
    for (std::uint64_t s = 0; s < 3; ++s) {
        ASSERT_EQ(c.push(static_cast<std::uint16_t>(s), 0, 0,
                      aqua::net::kRtpPayloadTypePcm, stereo_slot(s), s),
            aqua::net::PacketStorePushResult::Accepted);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kStereoBytes);
    std::uint64_t now = 1'000'000'000ull;
    for (int i = 0; i < 3; ++i) {
        now += 1'000'000ull;
        (void)c.pull(out, now);
    }
    now += 1'000'000ull;
    const auto gap = c.pull(out, now);
    ASSERT_EQ(gap.fill_slots, 1u);
    ASSERT_EQ(gap.silence_frames, 0u);
    const auto* fill = reinterpret_cast<const float*>(out.data());
    constexpr std::uint64_t template_start = kF; // 3 槽历史 → 最近 10ms = 槽 1..2

    double worst_ratio_mismatch = 0.0;
    double worst_lr_ratio_mismatch = 0.0;
    double max_lr_diff = 0.0;
    std::uint32_t compared = 0;
    for (std::uint32_t i = 0; i < kF; ++i) {
        const auto l = static_cast<double>(fill[static_cast<std::size_t>(i) * 2]);
        const auto r = static_cast<double>(fill[static_cast<std::size_t>(i) * 2 + 1]);
        const auto src_l = static_cast<double>(stereo_left(template_start + i));
        const auto src_r = static_cast<double>(stereo_right(template_start + i));
        max_lr_diff = std::max(max_lr_diff, std::fabs(l - r));
        if (std::fabs(src_l) < 0.02 || std::fabs(src_r) < 0.02) {
            continue;
        }
        ++compared;
        const double ratio_l = l / src_l;
        const double ratio_r = r / src_r;
        worst_ratio_mismatch = std::max(
            worst_ratio_mismatch, std::fabs(ratio_l - ratio_r));
        const double out_ratio = l / r;
        const double src_ratio = src_l / src_r;
        worst_lr_ratio_mismatch = std::max(worst_lr_ratio_mismatch,
            std::fabs(out_ratio - src_ratio) / std::max(1.0, std::fabs(src_ratio)));
    }
    std::printf("FILL stereo fill=%u compared=%u max_lr_diff=%.5f "
                "ratio_mismatch=%.3e lr_ratio_mismatch=%.3e\n",
        gap.fill_slots, compared, max_lr_diff, worst_ratio_mismatch,
        worst_lr_ratio_mismatch);
    ASSERT_GT(compared, 100u) << "夹具必须留下足够的两声道非静音帧";
    EXPECT_GT(max_lr_diff, 0.01) << "L/R 输出不能相同（不得 downmix 或交换声道）";
    EXPECT_LT(worst_ratio_mismatch, 1e-4)
        << "两声道不是同一个标量增益（outL/srcL != outR/srcR）";
    EXPECT_LT(worst_lr_ratio_mismatch, 1e-4)
        << "outL/outR 与 srcL/srcR 不一致（比例被破坏，疑似 downmix/串音）";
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
