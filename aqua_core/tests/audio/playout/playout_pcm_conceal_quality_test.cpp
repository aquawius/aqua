// PCM 掩盖质量验收（P0 基线 / P1 验收）。
//
// 这组用例不测"有没有掩盖"（那是 playout_pcm_fill_test.cpp 的职责），而是测
// **掩盖听起来像不像原来的音乐**。内容按主场景选：立体声、和弦/持续音、整数 kHz
// 分音（1ms 窗内正交 ⇒ 1ms RMS 恒定，可以把增益包络从载波里干净地分出来）。
//
// 夹具几何：initial_target_ms = 0（立即开播、不做 start jump），把所有真实槽一次
// push 进 store，然后以 1ms 为单位 pull 完整条时间线。缺口固定为媒体时间
// [120ms, 140ms)，在 2/5/10ms 三种包长下都正好是槽边界；因此三种 ptime 的
// "同一段媒体时间"可以直接逐样本比较。
//
// 五项指标（P1 后应转绿）：
//   1. 1ms RMS 包络在 1/ptime 及其谐波上的调制 ≤ -10dB（500Hz AM @2ms 是代表值）；
//   2. 首个掩盖槽的电平与源在 ±3dB 内（当前实现整槽 1→0 斜坡，明显偏低）；
//   3. 连续掩盖的包络按**时间**衰减，不按槽数累积（不出现 g^N 语料污染）；
//   4. 缺口结束 → 真实音频恢复处没有阶跃（恢复 crossfade，而不是"填 0 后满幅起播"）；
//   5. 同一媒体时间缺口在 2/5/10ms 下产生等价的掩盖输出（ptime 不变性）。
//
// P0 阶段这些断言是红的，作为当前缺陷的复现/基线；P1 时间域掩盖落地后转绿。

#include "aqua/audio/playback/playout/playout_controller.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <vector>

using aqua::audio::AudioEncoding;
using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;

namespace {

constexpr std::uint32_t kRate = 48000;
constexpr std::uint32_t kChannels = 2;
constexpr std::uint32_t kFrameBytes = kChannels * 4; // f32 stereo
constexpr std::uint32_t kPullFrames = 48;            // 1 ms
constexpr std::uint64_t kGapStartMs = 120;
constexpr std::uint64_t kGapMs = 20;
constexpr std::uint64_t kTotalMs = 160;
constexpr double kPi = 3.14159265358979323846;

// 立体声、持续、多分音。每个分音频率都是 1kHz 的整数倍，且相位恒定：任意对齐到
// 1ms 的窗内 sin² 积分为整数个半周期、互积为零 ⇒ 1ms RMS 与相位无关。这样
// RMS 包络的变化只可能来自掩盖增益本身，而不是载波的相位。
float source_sample(std::uint64_t n, std::uint32_t ch)
{
    const double t = static_cast<double>(n);
    if (ch == 0) {
        return static_cast<float>(0.18 * std::sin(2.0 * kPi * 1000.0 * t / kRate + kPi / 2.0)
            + 0.09 * std::sin(2.0 * kPi * 3000.0 * t / kRate + 1.2));
    }
    return static_cast<float>(0.15 * std::sin(2.0 * kPi * 2000.0 * t / kRate + 2.0)
        + 0.07 * std::sin(2.0 * kPi * 4000.0 * t / kRate + 0.7));
}

// 缺口结束后第一个真实样本刻意落在高幅位置（1kHz 分音在整数 ms 处为 +1 相位），
// 这样"填 0 → 满幅"的阶跃不会被相位碰巧掩盖。
static_assert(kGapStartMs + kGapMs == 140, "recovery phase fixture assumes 140ms");

std::vector<std::byte> slot_payload(std::uint64_t slot, std::uint32_t frames)
{
    std::vector<std::byte> data(static_cast<std::size_t>(frames) * kFrameBytes);
    auto* samples = reinterpret_cast<float*>(data.data());
    for (std::uint32_t i = 0; i < frames; ++i) {
        const auto n = slot * frames + i;
        for (std::uint32_t ch = 0; ch < kChannels; ++ch) {
            samples[static_cast<std::size_t>(i) * kChannels + ch] = source_sample(n, ch);
        }
    }
    return data;
}

struct Rig {
    std::unique_ptr<PlayoutController> controller;
    std::uint32_t frames = 0; // F, 每个槽的帧数
    std::vector<std::byte> out; // 一次 pull 的字节
    std::vector<float> captured; // 全时间线交织 PCM，按媒体帧下标
    std::uint64_t now_ns = 1'000'000'000ull;
    std::uint64_t total_frames = 0;
    // 夹具自检用：整条时间线的掩盖分账。
    std::uint32_t fill_slots = 0;
    std::uint32_t missing_slots = 0;
    std::uint32_t silence_frames = 0;
};

// 一次 push 全部真实槽（缺口槽不 push），然后 1ms 一拍 pull 整条时间线。
// 缺口 [gap_start_ms, gap_start_ms+gap_ms) 对 2/5/10ms 都是槽边界。
bool build_rig(Rig& rig, std::uint32_t frames, double fill_ms = 50.0,
    std::uint64_t gap_start_ms = kGapStartMs, std::uint64_t gap_ms = kGapMs,
    std::uint64_t total_ms = kTotalMs)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0; // 立即开播，不做 startup jump
    policy.reanchor_after_rejects = 1000;
    policy.max_plc_ms = 50.0;
    policy.pcm_fill_ms = fill_ms;
    policy.splice = true;

    auto created = PlayoutController::create(512, frames, kFrameBytes, std::byte { 0 },
        policy, AudioEncoding::PCM_F32LE);
    if (!created) {
        return false;
    }
    rig.controller = std::move(*created);
    rig.controller->set_sample_rate(kRate);
    rig.frames = frames;

    const std::uint64_t gap_start = gap_start_ms * kRate / 1000;
    const std::uint64_t gap_end = (gap_start_ms + gap_ms) * kRate / 1000;
    const std::uint64_t total_frames = total_ms * kRate / 1000;
    const std::uint64_t total_slots = total_frames / frames;
    rig.total_frames = total_frames;

    for (std::uint64_t slot = 0; slot < total_slots; ++slot) {
        const auto m0 = slot * frames;
        if (m0 >= gap_start && m0 < gap_end) {
            continue; // 网络缺口：不 push
        }
        const auto payload = slot_payload(slot, frames);
        if (rig.controller->push(static_cast<std::uint16_t>(slot), 0, 0,
                aqua::net::kRtpPayloadTypePcm, payload, slot + 1)
            != aqua::net::PacketStorePushResult::Accepted) {
            return false;
        }
    }

    rig.out.assign(static_cast<std::size_t>(kPullFrames) * kFrameBytes, std::byte { 0 });
    rig.captured.assign(static_cast<std::size_t>(total_frames) * kChannels, 0.0f);
    return true;
}

// 按 1ms 节拍跑完整条时间线（或跑到 stop_frame）；输出按媒体位置写入 captured。
// 返回 false 表示出现了夹具不该有的 holding/重锚/跳变。
bool run_rig(Rig& rig, std::uint64_t stop_frame = 0)
{
    const std::uint64_t total_frames = stop_frame != 0 ? stop_frame : rig.total_frames;
    std::uint64_t produced = 0;
    while (produced < total_frames) {
        const auto before = rig.controller->playhead_media();
        const auto r = rig.controller->pull(rig.out, rig.now_ns);
        rig.now_ns += 1'000'000ull;
        if (r.holding || r.reanchor || r.frames_filled != kPullFrames
            || rig.controller->playhead_media() != before + kPullFrames) {
            std::printf("RIG_PULL_BAD produced=%llu before=%llu filled=%u holding=%d "
                        "reanchor=%d state=%s\n",
                static_cast<unsigned long long>(produced),
                static_cast<unsigned long long>(before), r.frames_filled,
                r.holding ? 1 : 0, r.reanchor ? 1 : 0,
                aqua::audio::playout_state_name(r.state));
            return false;
        }
        std::memcpy(rig.captured.data() + static_cast<std::size_t>(produced) * kChannels,
            rig.out.data(), static_cast<std::size_t>(kPullFrames) * kFrameBytes);
        rig.fill_slots += r.fill_slots;
        rig.missing_slots += r.missing_slots;
        rig.silence_frames += r.silence_frames;
        produced += kPullFrames;
    }
    return true;
}

double mean_square_span(const Rig& rig, std::uint64_t start_frame, std::uint32_t frames,
    std::uint32_t ch)
{
    double sum = 0.0;
    for (std::uint32_t i = 0; i < frames; ++i) {
        const auto v = static_cast<double>(
            rig.captured[(start_frame + i) * kChannels + ch]);
        sum += v * v;
    }
    return frames == 0 ? 0.0 : sum / static_cast<double>(frames);
}

double rms_span(const Rig& rig, std::uint64_t start_frame, std::uint32_t frames,
    std::uint32_t ch)
{
    return std::sqrt(mean_square_span(rig, start_frame, frames, ch));
}

// 两声道合并的 1ms RMS 包络（从 start_ms 起共 count_ms 个 1ms 窗）。
std::vector<double> envelope_1ms(const Rig& rig, std::uint64_t start_ms, std::uint64_t count_ms)
{
    std::vector<double> env;
    env.reserve(static_cast<std::size_t>(count_ms));
    const std::uint64_t start = start_ms * kRate / 1000;
    for (std::uint64_t k = 0; k < count_ms; ++k) {
        double sum = 0.0;
        for (std::uint32_t i = 0; i < kPullFrames; ++i) {
            for (std::uint32_t ch = 0; ch < kChannels; ++ch) {
                const auto v = static_cast<double>(
                    rig.captured[(start + k * kPullFrames + i) * kChannels + ch]);
                sum += v * v;
            }
        }
        env.push_back(std::sqrt(sum / static_cast<double>(kPullFrames * kChannels)));
    }
    return env;
}

// 1ms 包络在 bin 处的"调制指数"：2|X_k| / X_0（纯余弦调制 A·cos 时 = A / 均值）。
double modulation_index(const std::vector<double>& env, int bin)
{
    const auto n = static_cast<int>(env.size());
    if (n == 0 || bin <= 0 || bin >= n) {
        return 0.0;
    }
    std::complex<double> x { 0.0, 0.0 };
    double dc = 0.0;
    for (int i = 0; i < n; ++i) {
        const auto angle = -2.0 * kPi * static_cast<double>(bin) * static_cast<double>(i)
            / static_cast<double>(n);
        x += env[static_cast<std::size_t>(i)]
            * std::complex<double>(std::cos(angle), std::sin(angle));
        dc += env[static_cast<std::size_t>(i)];
    }
    return dc > 0.0 ? 2.0 * std::abs(x) / dc : 0.0;
}

// 1/ptime 及其谐波里、不落到 DC/Nyquist 别名的那些 bin。
std::vector<int> slot_rate_bins(double ptime_ms, int env_len)
{
    std::vector<int> bins;
    for (int h = 1; h <= 6; ++h) {
        const double freq_hz = 1000.0 * static_cast<double>(h) / ptime_ms;
        if (freq_hz > 500.0) { // 1ms 包络的采样率是 1kHz；500Hz 正在 Nyquist，必须保留
            break;
        }
        const int bin = static_cast<int>(std::llround(freq_hz * env_len / 1000.0));
        if (bin <= 0 || bin >= env_len) {
            continue;
        }
        if (std::find(bins.begin(), bins.end(), bin) == bins.end()) {
            bins.push_back(bin);
        }
    }
    return bins;
}

double max_slot_rate_modulation(const Rig& rig, double ptime_ms)
{
    const auto env = envelope_1ms(rig, kGapStartMs, kGapMs);
    double worst = 0.0;
    for (const int bin : slot_rate_bins(ptime_ms, static_cast<int>(env.size()))) {
        worst = std::max(worst, modulation_index(env, bin));
    }
    return worst;
}

double max_abs_diff(const std::vector<float>& a, const std::vector<float>& b,
    std::uint64_t start_frame, std::uint32_t frames)
{
    double worst = 0.0;
    for (std::uint32_t i = 0; i < frames; ++i) {
        for (std::uint32_t ch = 0; ch < kChannels; ++ch) {
            const auto idx = (start_frame + i) * kChannels + ch;
            worst = std::max(worst,
                std::fabs(static_cast<double>(a[idx]) - static_cast<double>(b[idx])));
        }
    }
    return worst;
}

double rms_diff(const std::vector<float>& a, const std::vector<float>& b,
    std::uint64_t start_frame, std::uint32_t frames)
{
    double sum = 0.0;
    for (std::uint32_t i = 0; i < frames; ++i) {
        for (std::uint32_t ch = 0; ch < kChannels; ++ch) {
            const auto idx = (start_frame + i) * kChannels + ch;
            const auto d = static_cast<double>(a[idx]) - static_cast<double>(b[idx]);
            sum += d * d;
        }
    }
    return std::sqrt(sum / static_cast<double>(frames * kChannels));
}

} // namespace

// 确定性噪声探针（多个用例共用）：以媒体帧为种子，候选段之间互不相关。
namespace {
constexpr std::uint32_t kProbeBytes = 4; // mono f32
constexpr std::uint64_t kProbeGapStartMs = 120;
constexpr std::uint64_t kProbeGapEndMs = 140;
constexpr std::uint32_t kProbeOldHistoryFrames = 2048; // 旧固定容量

float probe_sample(std::uint64_t n)
{
    std::uint64_t x = n + 0x9E3779B97F4A7C15ull;
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBull;
    x ^= x >> 31;
    const double unit = static_cast<double>(x >> 40) / 16777216.0; // [0,1)
    return static_cast<float>((unit - 0.5) * 0.6);
}

double probe_correlation(const float* out, std::uint64_t source_start, std::uint32_t n)
{
    double mean_out = 0.0;
    double mean_src = 0.0;
    for (std::uint32_t i = 0; i < n; ++i) {
        mean_out += static_cast<double>(out[i]);
        mean_src += static_cast<double>(probe_sample(source_start + i));
    }
    mean_out /= static_cast<double>(n);
    mean_src /= static_cast<double>(n);
    double cov = 0.0;
    double var_out = 0.0;
    double var_src = 0.0;
    for (std::uint32_t i = 0; i < n; ++i) {
        const double a = static_cast<double>(out[i]) - mean_out;
        const double b = static_cast<double>(probe_sample(source_start + i)) - mean_src;
        cov += a * b;
        var_out += a * a;
        var_src += b * b;
    }
    return (var_out > 0.0 && var_src > 0.0) ? cov / std::sqrt(var_out * var_src) : 0.0;
}
} // namespace

// 夹具体检：缺口确实被掩盖顶替（不是静音），否则后面的质量指标都不可信。
TEST(PlayoutPcmConcealQualityTest, FixtureConcealsTheGap)
{
    Rig rig;
    ASSERT_TRUE(build_rig(rig, 96 /* 2ms */));
    ASSERT_TRUE(run_rig(rig));

    const std::uint64_t gap_start = kGapStartMs * kRate / 1000;
    const std::uint64_t gap_end = (kGapStartMs + kGapMs) * kRate / 1000;
    const auto gap_rms = rms_span(rig, gap_start, static_cast<std::uint32_t>(gap_end - gap_start), 0);
    std::printf("CONCEAL_QUALITY fixture gap_rms=%.5f fill_slots=%u missing=%u silence=%u "
                "conceal_loss=%llu\n",
        gap_rms, rig.fill_slots, rig.missing_slots, rig.silence_frames,
        static_cast<unsigned long long>(rig.controller->conceal_loss_slots()));
    EXPECT_GT(gap_rms, 0.01) << "缺口必须是可听内容，不是静音";
    EXPECT_EQ(rig.fill_slots, kGapMs / 2) << "20ms 缺口在 2ms 包下应有 10 个填补槽";
    EXPECT_EQ(rig.silence_frames, 0u) << "50ms 上限内不应有未掩盖静音";
}

// 1) 500Hz AM @2ms：1ms RMS 包络在 1/ptime 及其谐波上的调制至少比均值低 10dB。
TEST(PlayoutPcmConcealQualityTest, EnvelopeModulationAtSlotRateIsAtLeast10DbDown)
{
    for (const std::uint32_t frames : { 96u, 240u, 480u }) { // 2 / 5 / 10 ms
        Rig rig;
        ASSERT_TRUE(build_rig(rig, frames));
        ASSERT_TRUE(run_rig(rig));
        const double ptime_ms = 1000.0 * frames / kRate;
        const double worst = max_slot_rate_modulation(rig, ptime_ms);
        const auto env = envelope_1ms(rig, kGapStartMs, kGapMs);
        double dc = 0.0;
        for (const auto v : env) {
            dc += v;
        }
        std::printf("CONCEAL_QUALITY modulation ptime_ms=%.1f worst=%.4f (%.1f dB) "
                    "env0=%.5f envN=%.5f\n",
            ptime_ms, worst, worst > 0.0 ? 20.0 * std::log10(worst) : -999.0, env.front(),
            env.back());
        EXPECT_LE(worst, 0.316) << "500Hz AM @2ms / 1/ptime 谐波调制只有 "
                                << 20.0 * std::log10(std::max(worst, 1e-9))
                                << " dB（要求 <= -10 dB），ptime=" << ptime_ms << "ms";
    }
}

// 2) 首填电平：掩盖开始后前 10ms 的 RMS 与缺口前 10ms 真实音频在 ±3dB 内，
//    两个声道都要。20ms 整段也打印出来：当前实现整槽 1→0 斜坡叠加后约 -10.7dB，
//    正是"首填比源低约 10dB"那条基线；P1 的时间包络在 10ms 窗内只低约 1.5dB。
TEST(PlayoutPcmConcealQualityTest, FirstFillLevelMatchesSourceWithin3Db)
{
    Rig rig;
    ASSERT_TRUE(build_rig(rig, 96));
    ASSERT_TRUE(run_rig(rig));

    const std::uint64_t gap_start = kGapStartMs * kRate / 1000;
    const auto frames_10ms = static_cast<std::uint32_t>(10 * kRate / 1000);
    const auto frames_20ms = static_cast<std::uint32_t>(20 * kRate / 1000);
    for (std::uint32_t ch = 0; ch < kChannels; ++ch) {
        const auto src = rms_span(rig, gap_start - frames_10ms, frames_10ms, ch);
        const auto fill = rms_span(rig, gap_start, frames_10ms, ch);
        const auto src_20 = rms_span(rig, gap_start - frames_20ms, frames_20ms, ch);
        const auto fill_20 = rms_span(rig, gap_start, frames_20ms, ch);
        const double db = 20.0 * std::log10(std::max(fill, 1e-9) / std::max(src, 1e-9));
        const double db_20 = 20.0 * std::log10(std::max(fill_20, 1e-9) / std::max(src_20, 1e-9));
        std::printf("CONCEAL_QUALITY first_fill ch=%u src=%.5f fill=%.5f db=%.2f "
                    "first20_db=%.2f\n",
            ch, src, fill, db, db_20);
        EXPECT_GE(db, -3.0) << "首填（前 10ms）电平比源低 " << -db << " dB（要求 <= 3 dB）";
        EXPECT_LE(db, 3.0) << "首填（前 10ms）电平比源高 " << db << " dB（要求 <= 3 dB）";
    }
}

// 3) 连续掩盖按时间衰减（2^(-0.5*t/10ms)），不是逐槽重复衰减 g^N（语料污染）。
TEST(PlayoutPcmConcealQualityTest, ConsecutiveFillsFollowTimeEnvelopeNotSlotPower)
{
    Rig rig;
    ASSERT_TRUE(build_rig(rig, 96));
    ASSERT_TRUE(run_rig(rig));

    const std::uint64_t gap_start = kGapStartMs * kRate / 1000;
    const double src = rms_span(rig, gap_start - 96, 96, 0);
    for (std::uint32_t slot = 0; slot < kGapMs / 2; ++slot) {
        const double t_ms = (static_cast<double>(slot) + 0.5) * 2.0;
        const double expected = src * std::exp2(-0.5 * t_ms / 10.0);
        const auto fill = rms_span(rig, gap_start + slot * 96, 96, 0);
        const double db = 20.0 * std::log10(std::max(fill, 1e-9) / std::max(expected, 1e-9));
        std::printf("CONCEAL_QUALITY decay slot=%u t_ms=%.1f fill=%.5f expected=%.5f db=%.2f\n",
            slot, t_ms, fill, expected, db);
        EXPECT_GE(db, -4.0) << "第 " << slot << " 个掩盖槽比时间包络低 " << -db
                            << " dB（疑似 g^N 语料污染）";
        EXPECT_LE(db, 4.0) << "第 " << slot << " 个掩盖槽比时间包络高 " << db << " dB";
    }
}

// 4) 恢复接缝：最后一个掩盖样本（≈0）→ 第一个真实样本（刻意高幅）不得有阶跃。
TEST(PlayoutPcmConcealQualityTest, RecoverySeamHasNoStep)
{
    Rig rig;
    ASSERT_TRUE(build_rig(rig, 96));
    ASSERT_TRUE(run_rig(rig));

    const std::uint64_t gap_end = (kGapStartMs + kGapMs) * kRate / 1000;
    double step = 0.0;
    for (std::uint32_t ch = 0; ch < kChannels; ++ch) {
        step = std::max(step,
            std::fabs(static_cast<double>(rig.captured[gap_end * kChannels + ch])
                - static_cast<double>(rig.captured[(gap_end - 1) * kChannels + ch])));
    }

    // 同一信号的自然相邻差（1ms 窗内），作为"音乐本身有多陡"的参照。
    double natural = 0.0;
    const std::uint64_t from = gap_end - kRate / 1000;
    const std::uint64_t to = gap_end + kRate / 1000;
    for (std::uint64_t n = from + 1; n < to; ++n) {
        for (std::uint32_t ch = 0; ch < kChannels; ++ch) {
            natural = std::max(natural,
                std::fabs(static_cast<double>(source_sample(n, ch))
                    - static_cast<double>(source_sample(n - 1, ch))));
        }
    }
    const double limit = std::max(2.0 * natural, 0.10);
    std::printf("CONCEAL_QUALITY recovery_seam step=%.5f natural=%.5f limit=%.5f "
                "last_fill=%.5f first_real=%.5f\n",
        step, natural, limit,
        static_cast<double>(rig.captured[(gap_end - 1) * kChannels + 0]),
        static_cast<double>(rig.captured[gap_end * kChannels + 0]));
    EXPECT_LE(step, limit) << "恢复点阶跃 " << step << " > " << limit
                           << "（当前 fixture 没有被相位碰巧掩盖）";
}

// 6) 状态量纲：同一媒体时间缺口在 2/5/10ms 下掩盖帧数/毫秒一致，consecutive_plc()
//    只是派生槽数。P1 用 concealed_frames 取代了按槽计数。
TEST(PlayoutPcmConcealQualityTest, ConcealStateIsFrameBasedAndPtimeInvariant)
{
    const std::uint64_t gap_end = (kGapStartMs + kGapMs) * kRate / 1000;
    for (const std::uint32_t frames : { 96u, 240u, 480u }) {
        Rig rig;
        ASSERT_TRUE(build_rig(rig, frames));
        ASSERT_TRUE(run_rig(rig, gap_end));
        std::printf("CONCEAL_QUALITY state ptime_ms=%.1f concealed_frames=%llu "
                    "elapsed_ms=%.3f consecutive_plc=%u mode=%s\n",
            1000.0 * frames / kRate,
            static_cast<unsigned long long>(rig.controller->concealed_frames()),
            rig.controller->conceal_elapsed_ms(), rig.controller->consecutive_plc(),
            aqua::audio::conceal_mode_name(rig.controller->conceal_mode()));
        EXPECT_EQ(rig.controller->concealed_frames(), kGapMs * kRate / 1000)
            << "20ms 缺口必须恰好掩盖 960 帧，与 ptime 无关";
        EXPECT_NEAR(rig.controller->conceal_elapsed_ms(), 20.0, 0.001);
        EXPECT_EQ(rig.controller->conceal_mode(), aqua::audio::ConcealMode::Pcm);
        EXPECT_EQ(rig.controller->consecutive_plc(),
            static_cast<std::uint32_t>((kGapMs * kRate / 1000 + frames - 1) / frames));
    }
}

// 7) pcm_fill_ms 是真实帧上限，不是布尔：15ms @2ms 包 → 720 帧；第 8 个槽在
//    48 帧掩盖后精确转静音，槽尾静音也按 silence 记账。
TEST(PlayoutPcmConcealQualityTest, PcmCapIsExactFramesNotABoolean)
{
    Rig rig;
    ASSERT_TRUE(build_rig(rig, 96, /*fill_ms=*/15.0, kGapStartMs, /*gap_ms=*/40,
        /*total_ms=*/170));
    const std::uint64_t gap_end = (kGapStartMs + 40) * kRate / 1000;
    ASSERT_TRUE(run_rig(rig, gap_end));

    const std::uint64_t gap_start = kGapStartMs * kRate / 1000;
    const std::uint64_t cap = 15 * kRate / 1000; // 720
    std::printf("CONCEAL_QUALITY cap cap_frames=%u concealed=%llu fill_slots=%u "
                "silence=%u\n",
        rig.controller->pcm_conceal_cap_frames(),
        static_cast<unsigned long long>(rig.controller->concealed_frames()),
        rig.fill_slots, rig.silence_frames);
    EXPECT_EQ(rig.controller->pcm_conceal_cap_frames(), cap);
    EXPECT_EQ(rig.controller->concealed_frames(), cap) << "cap 必须按帧精确截止";
    EXPECT_EQ(rig.silence_frames, gap_end - gap_start - cap) << "cap 之后全是静音";

    bool post_cap_silent = true;
    for (std::uint64_t m = gap_start + cap; m < gap_end; ++m) {
        for (std::uint32_t ch = 0; ch < kChannels; ++ch) {
            if (rig.captured[m * kChannels + ch] != 0.0f) {
                post_cap_silent = false;
            }
        }
    }
    EXPECT_TRUE(post_cap_silent) << "cap 之后不得再输出掩盖样本";
    EXPECT_GT(rms_span(rig, gap_start, static_cast<std::uint32_t>(cap), 0), 0.01);
}

// 7b) 夹具边界（cheap metrics）：开播历史 <10ms 时模板只用**已有真实历史**，不补零；
//     超过 pcm_fill_ms cap 后的每一帧都必须静音（over-cap 计数 = 0）。
TEST(PlayoutPcmConcealQualityTest, StartOfStreamHistoryAndOverCapAccounting)
{
    constexpr std::uint32_t frames = 480; // 10ms
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0;
    policy.max_plc_ms = 1000.0; // 不让长洞跳转吞掉这个 60ms 夹具
    policy.splice = false;
    auto created = PlayoutController::create(64, frames, kProbeBytes, std::byte { 0 },
        policy, AudioEncoding::PCM_F32LE);
    ASSERT_TRUE(created.has_value());
    auto& c = **created;
    c.set_sample_rate(kRate);

    std::vector<std::byte> payload(static_cast<std::size_t>(frames) * kProbeBytes);
    auto* payload_samples = reinterpret_cast<float*>(payload.data());
    for (std::uint32_t i = 0; i < frames; ++i) {
        payload_samples[i] = probe_sample(i);
    }
    ASSERT_EQ(c.push(0ull, 0ull, 0u, 0x1u, aqua::net::kRtpPayloadTypePcm, payload, 1),
        aqua::net::PacketStorePushResult::Accepted);

    std::vector<std::byte> out(static_cast<std::size_t>(frames) * kProbeBytes);
    std::uint64_t now_ns = 1'000'000'000ull;
    ASSERT_EQ(c.pull(out, now_ns).frames_filled, frames);
    now_ns += 1'000'000ull;

    // 10ms 历史（正好一个模板）后进入缺口。seq8 的对齐包保证内容前沿不为空，
    // 否则抽干后会走 Starved hold 而不是 Missing/Fill。
    std::vector<std::byte> future_payload(static_cast<std::size_t>(frames) * kProbeBytes);
    auto* future_samples = reinterpret_cast<float*>(future_payload.data());
    for (std::uint32_t i = 0; i < frames; ++i) {
        future_samples[i] = probe_sample(8 * frames + i);
    }
    ASSERT_EQ(c.push(8ull, 8ull * frames, static_cast<std::uint32_t>(8 * frames), 0x1u,
                  aqua::net::kRtpPayloadTypePcm, future_payload, 9),
        aqua::net::PacketStorePushResult::Accepted);
    constexpr std::uint32_t kGapSlots = 6;
    std::vector<float> captured(static_cast<std::size_t>(kGapSlots) * frames, 0.0f);
    std::uint32_t silence = 0;
    for (std::uint32_t slot = 0; slot < kGapSlots; ++slot) {
        const auto r = c.pull(out, now_ns);
        now_ns += 1'000'000ull;
        ASSERT_EQ(r.frames_filled, frames);
        silence += r.silence_frames;
        std::memcpy(captured.data() + static_cast<std::size_t>(slot) * frames,
            out.data(), static_cast<std::size_t>(frames) * kProbeBytes);
    }

    const auto cap = c.pcm_conceal_cap_frames();
    const double corr_start = probe_correlation(captured.data(), 0, frames);
    double first_msq = 0.0;
    for (std::uint32_t i = 0; i < frames; ++i) {
        first_msq += static_cast<double>(captured[i]) * static_cast<double>(captured[i]);
    }
    first_msq /= static_cast<double>(frames);

    std::uint64_t over_cap_nonzero = 0;
    for (std::size_t i = static_cast<std::size_t>(cap);
         i < captured.size(); ++i) {
        if (captured[i] != 0.0f) {
            ++over_cap_nonzero;
        }
    }
    std::printf("CONCEAL_QUALITY start_overcap history=%u cap=%u concealed=%llu "
                "silence=%u corr_start=%.4f first_msq=%.5f over_cap_nonzero=%llu\n",
        c.pcm_conceal_history_frames(), cap,
        static_cast<unsigned long long>(c.concealed_frames()), silence, corr_start,
        first_msq, static_cast<unsigned long long>(over_cap_nonzero));

    EXPECT_EQ(cap, 50u * kRate / 1000);
    EXPECT_GT(corr_start, 0.99)
        << "开播 <10ms 历史时，模板必须用已有真实历史而不是补零/未来样本";
    EXPECT_GT(first_msq, 0.01) << "首填不得静音";
    EXPECT_EQ(c.concealed_frames(), cap) << "cap 必须是真实帧上限";
    EXPECT_EQ(silence, kGapSlots * frames - cap) << "cap 之后全部按静音记账";
    EXPECT_EQ(over_cap_nonzero, 0ull) << "cap 之后不得再输出任何掩盖样本";
}

// 8) 亚槽洞 [P,m) 与槽级 Missing 用同一个 PcmConcealer，且洞的重播模板只能来自
//    **洞前**真实历史：Valid 包的 push/note 必须推迟到 P==m。
//    夹具：先播 12ms 真实噪声，再让下一个包在 m=P+24 到达（2ms 洞）。洞前最近
//    10ms 起点 = 96（P−480）；若提前把未来包推进历史，模板起点会平移到 192。
//    用确定性噪声使两个候选互不相关，相关峰直接指出洞里实际读的是哪一段。
TEST(PlayoutPcmConcealQualityTest, SubSlotHoleUsesTheSamePcmConcealer)
{
    constexpr std::uint32_t frames = 96; // 2ms
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0;
    policy.splice = false; // 去掉洞首 crossfade，直接对模板样本做相关
    auto created = PlayoutController::create(64, frames, kProbeBytes, std::byte { 0 },
        policy, AudioEncoding::PCM_F32LE);
    ASSERT_TRUE(created.has_value());
    auto& c = **created;
    c.set_sample_rate(kRate);

    auto payload_from = [](std::uint64_t start) {
        std::vector<std::byte> data(static_cast<std::size_t>(frames) * kProbeBytes);
        auto* samples = reinterpret_cast<float*>(data.data());
        for (std::uint32_t i = 0; i < frames; ++i) {
            samples[i] = probe_sample(start + i);
        }
        return data;
    };
    // 12ms 真实历史（包 0..5，m=s×96），全部播完 → P=576。
    for (std::uint64_t s = 0; s < 6; ++s) {
        ASSERT_EQ(c.push(s, s * frames, static_cast<std::uint32_t>(s * frames), 0x1u,
                      aqua::net::kRtpPayloadTypePcm, payload_from(s * frames), s + 1),
            aqua::net::PacketStorePushResult::Accepted);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(frames) * kProbeBytes);
    std::uint64_t now_ns = 1'000'000'000ull;
    for (std::uint64_t s = 0; s < 6; ++s) {
        const auto r = c.pull(out, now_ns);
        now_ns += 1'000'000ull;
        ASSERT_EQ(r.frames_filled, frames);
    }
    ASSERT_EQ(c.playhead_media(), 6 * frames);

    // seq6 精确起点 600：P=576，洞 [576,600) = 24 帧。
    ASSERT_EQ(c.push(6ull, 600ull, 600u, 0x1u, aqua::net::kRtpPayloadTypePcm,
                  payload_from(600), 7),
        aqua::net::PacketStorePushResult::Accepted);
    std::vector<std::byte> hole_out(24 * kProbeBytes);
    const auto hole = c.pull(hole_out, now_ns);
    const auto* hole_samples = reinterpret_cast<const float*>(hole_out.data());
    const auto fill_slots = hole.fill_slots;
    const auto missing_slots = hole.missing_slots;
    const auto hole_concealed = c.concealed_frames();
    const auto hole_elapsed = c.conceal_elapsed_ms();
    const auto mode = c.conceal_mode();
    const double corr_pre = probe_correlation(hole_samples, 96, 24);
    const double corr_contaminated = probe_correlation(hole_samples, 192, 24);
    const double corr_future = probe_correlation(hole_samples, 600, 24);
    std::printf("CONCEAL_QUALITY subslot fill=%u missing=%u concealed=%llu elapsed=%.3f "
                "corr_pre=%.4f corr_contaminated=%.4f corr_future=%.4f\n",
        fill_slots, missing_slots,
        static_cast<unsigned long long>(hole_concealed), hole_elapsed, corr_pre,
        corr_contaminated, corr_future);

    // 洞的 episode 在 P==m 前尚未被真实包结束。
    EXPECT_EQ(hole_concealed, 24u) << "亚槽洞必须走同一个按帧计数的渲染器";
    EXPECT_NEAR(hole_elapsed, 0.5, 0.001);
    EXPECT_EQ(mode, aqua::audio::ConcealMode::Pcm);
    EXPECT_GE(fill_slots, 1u);
    EXPECT_GE(missing_slots, 1u);

    // 核心：模板起点必须是洞前 10ms（96），不是把未来包推进历史后的 192 或未来样本。
    EXPECT_GT(corr_pre, 0.99) << "亚槽洞必须用洞前最近 10ms 作为模板";
    EXPECT_LT(std::fabs(corr_contaminated), 0.3)
        << "未来包不得进入洞的重播模板（模板起点 192 = 提前 push 的污染位置）";
    EXPECT_LT(std::fabs(corr_future), 0.3) << "洞不得读取未来包样本";

    // P==m 后真实包结算：episode 归零、洞的样本不参与历史、真实样本逐位输出。
    std::vector<std::byte> real_out(static_cast<std::size_t>(frames) * kProbeBytes);
    const auto real = c.pull(real_out, now_ns);
    ASSERT_EQ(real.frames_filled, frames);
    EXPECT_EQ(c.concealed_frames(), 0u) << "真实音频到达必须结束洞的 episode";
    EXPECT_EQ(c.conceal_mode(), aqua::audio::ConcealMode::None);
    const auto* real_samples = reinterpret_cast<const float*>(real_out.data());
    for (std::uint32_t i = 0; i < frames; ++i) {
        EXPECT_EQ(real_samples[i], probe_sample(600 + i)) << "frame " << i;
    }
}

// 8b) HIGH 回归（48k/10ms 与 20ms）：亚槽洞 [P,m) 的填充必须只来自洞前最近
//     10ms 模板，不能是未来包。夹具复现实测几何：真实音频播到 4800，下一个包
//     精确起点 5040（5ms 洞）；模板恒为最近 10ms，起点 4320，未来包起点 5040。
//     若提前 push/note，模板起点会变成 5040，相关峰 1.0 指向未来。
//     洞后真实包结算 episode；再遇到的槽级 Missing 必须从 t=0/cap 新 episode
//     开始（只计新 Fill 的 F 帧，而不是 5ms 洞 + 它）。
TEST(PlayoutPcmConcealQualityTest, SubSlotHoleAt10And20msUsesPreHoleTemplateAndFreshEpisodes)
{
    constexpr std::uint64_t kRate48 = 48000;
    constexpr std::uint64_t kRealEnd = 4800; // 100ms
    constexpr std::uint64_t kFutureStart = 5040; // 105ms
    constexpr std::uint32_t kHoleFrames = 240; // 5ms

    for (const std::uint32_t frames : { 480u, 960u }) { // 10ms / 20ms
        const double ptime_ms = 1000.0 * frames / static_cast<double>(kRate48);
        PlayoutPolicyConfig policy;
        policy.initial_target_ms = 0.0;
        policy.reanchor_after_rejects = 1000;
        policy.pcm_fill_ms = 50.0;
        policy.splice = false; // 相关峰直接对模板样本
        auto created = PlayoutController::create(512, frames, kProbeBytes, std::byte { 0 },
            policy, AudioEncoding::PCM_F32LE);
        ASSERT_TRUE(created.has_value()) << "ptime=" << ptime_ms;
        auto& c = **created;
        c.set_sample_rate(static_cast<std::uint32_t>(kRate48));

        auto payload_from = [frames](std::uint64_t start) {
            std::vector<std::byte> data(static_cast<std::size_t>(frames) * kProbeBytes);
            auto* samples = reinterpret_cast<float*>(data.data());
            for (std::uint32_t i = 0; i < frames; ++i) {
                samples[i] = probe_sample(start + i);
            }
            return data;
        };

        // 真实槽 0..N−1 精确铺满 [0, 4800)。
        const std::uint64_t real_slots = kRealEnd / frames;
        for (std::uint64_t s = 0; s < real_slots; ++s) {
            ASSERT_EQ(c.push(s, s * frames, static_cast<std::uint32_t>(s * frames), 0x1u,
                          aqua::net::kRtpPayloadTypePcm, payload_from(s * frames), s + 1),
                aqua::net::PacketStorePushResult::Accepted);
        }
        std::vector<std::byte> out(static_cast<std::size_t>(frames) * kProbeBytes);
        std::uint64_t now_ns = 1'000'000'000ull;
        for (std::uint64_t s = 0; s < real_slots; ++s) {
            const auto r = c.pull(out, now_ns);
            now_ns += 1'000'000ull;
            ASSERT_EQ(r.frames_filled, frames) << "ptime=" << ptime_ms << " slot=" << s;
        }
        ASSERT_EQ(c.playhead_media(), kRealEnd);

        // 下一个包 m=5040（洞 240 帧），序列 N。
        ASSERT_EQ(c.push(real_slots, kFutureStart,
                      static_cast<std::uint32_t>(kFutureStart), 0x1u,
                      aqua::net::kRtpPayloadTypePcm, payload_from(kFutureStart),
                      real_slots + 1),
            aqua::net::PacketStorePushResult::Accepted);

        std::vector<std::byte> hole_out(static_cast<std::size_t>(kHoleFrames) * kProbeBytes);
        const auto hole = c.pull(hole_out, now_ns);
        now_ns += 1'000'000ull;
        const auto* hole_samples = reinterpret_cast<const float*>(hole_out.data());
        // 模板恒为最近 10ms（480 帧），与 ptime 无关：起点 = 4800−480。
        constexpr std::uint64_t kTemplateFrames = 10 * kRate48 / 1000;
        const auto template_start = kRealEnd - kTemplateFrames;
        const double corr_pre = probe_correlation(
            hole_samples, template_start, kHoleFrames);
        const double corr_future = probe_correlation(
            hole_samples, kFutureStart, kHoleFrames);
        const auto hole_concealed = c.concealed_frames();
        std::printf("CONCEAL_QUALITY subslot_high ptime_ms=%.1f template_start=%llu "
                    "future_start=%llu corr_pre=%.4f corr_future=%.4f concealed=%llu "
                    "fill=%u missing=%u\n",
            ptime_ms, static_cast<unsigned long long>(template_start),
            static_cast<unsigned long long>(kFutureStart), corr_pre, corr_future,
            static_cast<unsigned long long>(hole_concealed), hole.fill_slots,
            hole.missing_slots);
        EXPECT_EQ(hole_concealed, kHoleFrames) << "ptime=" << ptime_ms;
        EXPECT_GE(hole.fill_slots, 1u);
        EXPECT_GE(hole.missing_slots, 1u);
        EXPECT_GT(corr_pre, 0.99)
            << "ptime=" << ptime_ms << "ms 洞填充必须来自洞前最近 10ms";
        EXPECT_LT(std::fabs(corr_future), 0.2)
            << "ptime=" << ptime_ms << "ms 洞填充不得来自未来包（实测旧实现相关 1.0）";

        // 真实包在 P==m 结算：episode 归零，输出逐位等于真实 payload。
        std::vector<std::byte> real_out(static_cast<std::size_t>(frames) * kProbeBytes);
        const auto real = c.pull(real_out, now_ns);
        now_ns += 1'000'000ull;
        ASSERT_EQ(real.frames_filled, frames) << "ptime=" << ptime_ms;
        EXPECT_EQ(c.concealed_frames(), 0u)
            << "ptime=" << ptime_ms << "ms 洞 episode 必须在真实包处结束";
        EXPECT_EQ(c.conceal_mode(), aqua::audio::ConcealMode::None);
        const auto* real_samples = reinterpret_cast<const float*>(real_out.data());
        for (std::uint32_t i = 0; i < frames; ++i) {
            ASSERT_EQ(real_samples[i], probe_sample(kFutureStart + i))
                << "ptime=" << ptime_ms << " frame " << i;
        }

        // 紧随其后的槽级 Missing：为了不落到 Starved hold，先在 seq N+2 放一个
        // 对齐的真实包（seq N+1 故意缺失），让内容前沿不为空。只拉 240 帧
        // （= 洞长），停在 Fill 槽内、不加载后面的真实包，这样 episode 计数还能观测。
        // 新 episode 只能计这个 Fill（F 帧）；若洞的 5ms 延续过来会是 F+240。
        const std::uint64_t follow_seq = real_slots + 2;
        ASSERT_EQ(c.push(follow_seq, follow_seq * frames,
                      static_cast<std::uint32_t>(follow_seq * frames), 0x1u,
                      aqua::net::kRtpPayloadTypePcm, payload_from(follow_seq * frames),
                      follow_seq + 1),
            aqua::net::PacketStorePushResult::Accepted);
        std::vector<std::byte> gap_out(static_cast<std::size_t>(kHoleFrames) * kProbeBytes);
        const auto gap = c.pull(gap_out, now_ns);
        now_ns += 1'000'000ull;
        std::printf("CONCEAL_QUALITY subslot_high_follow ptime_ms=%.1f concealed=%llu "
                    "elapsed=%.3f fill=%u silence=%u missing=%u holding=%d state=%s\n",
            ptime_ms, static_cast<unsigned long long>(c.concealed_frames()),
            c.conceal_elapsed_ms(), gap.fill_slots, gap.silence_frames, gap.missing_slots,
            gap.holding ? 1 : 0, aqua::audio::playout_state_name(gap.state));
        EXPECT_EQ(c.concealed_frames(), static_cast<std::uint64_t>(frames))
            << "ptime=" << ptime_ms << "ms 后续槽级缺口必须从新 episode 计数";
        EXPECT_NEAR(c.conceal_elapsed_ms(), ptime_ms, 0.001)
            << "ptime=" << ptime_ms << "ms 洞的 5ms elapsed 不得延续到后续缺口";
        EXPECT_EQ(c.conceal_mode(), aqua::audio::ConcealMode::Pcm);
        EXPECT_GE(gap.fill_slots, 1u);
        EXPECT_EQ(gap.silence_frames, 0u);
    }
}

// 5) ptime 不变性：同一媒体时间缺口在 2/5/10ms 下产生等价掩盖输出（含恢复 10ms）。
TEST(PlayoutPcmConcealQualityTest, ConcealOutputIsPtimeInvariantForTheSameMediaGap)
{
    Rig p2;
    Rig p5;
    Rig p10;
    ASSERT_TRUE(build_rig(p2, 96));
    ASSERT_TRUE(build_rig(p5, 240));
    ASSERT_TRUE(build_rig(p10, 480));
    ASSERT_TRUE(run_rig(p2));
    ASSERT_TRUE(run_rig(p5));
    ASSERT_TRUE(run_rig(p10));

    const std::uint64_t gap_start = kGapStartMs * kRate / 1000;
    const auto gap_frames = static_cast<std::uint32_t>(kGapMs * kRate / 1000);
    const auto recovery_frames = static_cast<std::uint32_t>(10 * kRate / 1000);

    struct Pair {
        const char* name;
        const Rig* a;
        const Rig* b;
    };
    for (const auto& pair : { Pair { "2v5", &p2, &p5 }, Pair { "2v10", &p2, &p10 },
             Pair { "5v10", &p5, &p10 } }) {
        const double gap_max = max_abs_diff(pair.a->captured, pair.b->captured, gap_start,
            gap_frames);
        const double gap_rms = rms_diff(pair.a->captured, pair.b->captured, gap_start,
            gap_frames);
        const double rec_max = max_abs_diff(pair.a->captured, pair.b->captured,
            gap_start + gap_frames, recovery_frames);
        std::printf("CONCEAL_QUALITY ptime_invariance %s gap_max=%.9f gap_rms=%.9f "
                    "recovery_max=%.9f\n",
            pair.name, gap_max, gap_rms, rec_max);
        // P1 的渲染状态全按帧推进、与 pull/slot 分块无关：同一媒体时间必须逐位相同。
        // 留 1e-6 只吸收打印/累加误差，不允许再回落到"指标近似"的 0.01 量级。
        EXPECT_LE(gap_max, 1e-6) << pair.name << " 掩盖输出在相同媒体时间上不一致";
        EXPECT_LE(gap_rms, 1e-6) << pair.name << " 掩盖输出 RMS 差过大";
        EXPECT_LE(rec_max, 1e-6) << pair.name << " 恢复段输出在相同媒体时间上不一致";
    }
}

// 9) 48k 逐位 golden。历史环容量从固定 2048 改成按采样率换算的 1920（40ms）时
//    48k 输出逐位不变；但"模板 = 最近 10ms"是**有意的语义变更**：缺口不再从
//    40ms 前开始播，而是从最近 10ms 起点循环，环回点从 40ms 变成 10ms，因此
//    这个 golden 必须随之更新（新值记录于本次修改，不是放宽断言）。
//    注意：夹具内容是 1ms 整数 kHz 分音，对 10/40ms 平移同相，所以这个 hash
//    主要锁环回接缝位置 + 时间包络；"读的是最近 10ms"由下面的噪声相关峰用例
//    从输出级证明，两者不互相替代。
TEST(PlayoutPcmConcealQualityTest, P1OutputAt48kIsBitIdenticalGolden)
{
    Rig rig;
    ASSERT_TRUE(build_rig(rig, 96)); // 2ms，120–140ms 缺口，固定夹具
    ASSERT_TRUE(run_rig(rig));

    std::uint64_t hash = 1469598103934665603ull;
    for (const float v : rig.captured) {
        std::uint32_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        for (int b = 0; b < 4; ++b) {
            hash ^= static_cast<std::uint64_t>((bits >> (8 * b)) & 0xFFu);
            hash *= 1099511628211ull;
        }
    }
    std::printf("CONCEAL_QUALITY p1_golden_48k=0x%016llx frames=%llu\n",
        static_cast<unsigned long long>(hash),
        static_cast<unsigned long long>(rig.captured.size()));
    EXPECT_EQ(hash, 0xebf71f1679eaae30ull)
        << "P1 48k 输出逐位 golden（模板 40ms→最近 10ms 后重录；改回旧模板会立刻变红）";
}

// 10) 历史窗口按采样率换算，不是固定 2048 帧：96k 必须 3840（40ms），192k 7680。
TEST(PlayoutPcmConcealQualityTest, HistoryWindowIs40msAtEverySampleRate)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0;
    policy.reanchor_after_rejects = 1000;
    policy.max_plc_ms = 50.0;
    policy.pcm_fill_ms = 50.0;

    for (const std::uint32_t rate : { 48000u, 96000u, 192000u }) {
        const auto frames = rate / 500; // 2ms
        auto created = PlayoutController::create(64, frames, 4, std::byte { 0 }, policy,
            AudioEncoding::PCM_F32LE);
        ASSERT_TRUE(created.has_value());
        auto& c = **created;
        c.set_sample_rate(rate);

        const auto expected_history
            = static_cast<std::uint32_t>((40ull * rate + 999) / 1000);
        const auto expected_cap = rate / 20; // 50ms
        std::printf("CONCEAL_QUALITY history rate=%u frames=%u cap=%u window=%u\n", rate,
            frames, c.pcm_conceal_cap_frames(), c.pcm_conceal_history_frames());
        EXPECT_EQ(c.pcm_conceal_history_frames(), expected_history)
            << rate << "Hz 历史窗口必须是 40ms，而不是固定 2048 帧";
        EXPECT_EQ(c.pcm_conceal_cap_frames(), expected_cap);
    }
}

// 11) 输出级证明（Fix 1 回归）：缺口的第一段掩盖必须来自**最近 10ms**真实 PCM，
//    不是 40ms 历史的最老一段，也不是旧的 2048 帧截断。用确定性噪声源 + splice
//    关闭，使各候选段互不相关；相关峰唯一指向真实读取位置。
//    历史窗口仍必须是 40ms（上下文/能量），模板窗口单独是 10ms：两个量分开断言，
//    不再用"历史窗口 = 40ms"顺带证明"读的是 40ms 前"。
TEST(PlayoutPcmConcealQualityTest, HistoryAt96kIs40msOfRealSamples)
{
    // 48k（主采样率）与 96k（旧 2048 截断最明显）都锁；10ms 模板 = ceil(10ms×rate)。
    for (const std::uint32_t rate : { 48000u, 96000u }) {
        const std::uint32_t packet_frames = rate / 500; // 2ms
        const std::uint64_t gap_start = kProbeGapStartMs * rate / 1000;
        const std::uint64_t gap_end = kProbeGapEndMs * rate / 1000;
        const auto history_40ms
            = static_cast<std::uint32_t>((40ull * rate + 999) / 1000);
        const auto template_10ms
            = static_cast<std::uint32_t>((10ull * rate + 999) / 1000);

        PlayoutPolicyConfig policy;
        policy.initial_target_ms = 0.0;
        policy.reanchor_after_rejects = 1000;
        policy.max_plc_ms = 50.0;
        policy.pcm_fill_ms = 50.0;
        policy.splice = false; // 缺口起点不做 crossfade，可直接对源样本

        auto created = PlayoutController::create(
            512, packet_frames, kProbeBytes, std::byte { 0 }, policy,
            AudioEncoding::PCM_F32LE);
        ASSERT_TRUE(created.has_value());
        auto& c = **created;
        c.set_sample_rate(rate);
        ASSERT_EQ(c.pcm_conceal_history_frames(), history_40ms)
            << rate << "Hz 历史窗口仍是 40ms（上下文/能量）";
        ASSERT_EQ(c.pcm_conceal_template_frames(), template_10ms)
            << rate << "Hz 重播模板必须是最近 10ms";

        for (std::uint64_t slot = 0; slot * packet_frames < gap_start; ++slot) {
            std::vector<std::byte> payload(
                static_cast<std::size_t>(packet_frames) * kProbeBytes);
            auto* samples = reinterpret_cast<float*>(payload.data());
            for (std::uint32_t i = 0; i < packet_frames; ++i) {
                samples[i] = probe_sample(slot * packet_frames + i);
            }
            ASSERT_EQ(c.push(static_cast<std::uint16_t>(slot), 0, 0,
                          aqua::net::kRtpPayloadTypePcm, payload, slot + 1),
                aqua::net::PacketStorePushResult::Accepted);
        }

        const std::uint32_t pull_frames = rate / 1000; // 1ms
        std::vector<std::byte> out(static_cast<std::size_t>(pull_frames) * kProbeBytes);
        std::vector<float> captured(gap_end, 0.0f);
        std::uint64_t now_ns = 1'000'000'000ull;
        for (std::uint64_t produced = 0; produced < gap_end; produced += pull_frames) {
            const auto r = c.pull(out, now_ns);
            now_ns += 1'000'000ull;
            ASSERT_EQ(r.frames_filled, pull_frames);
            ASSERT_FALSE(r.holding);
            std::memcpy(captured.data() + produced, out.data(),
                static_cast<std::size_t>(pull_frames) * kProbeBytes);
        }

        // 缺口后 5ms 的输出只可能对齐一个源位置：模板起点（最近 10ms 的最老样本）。
        // 40ms 历史最老段与 2048 帧截断段都是互不相关的候选，相关峰必须唯一。
        const std::uint32_t probe_frames = 5 * rate / 1000;
        const auto* gap_out = captured.data() + gap_start;
        const double corr_template = probe_correlation(
            gap_out, gap_start - template_10ms, probe_frames);
        const double corr_oldest = probe_correlation(
            gap_out, gap_start - history_40ms, probe_frames);
        const double corr_2048 = probe_correlation(
            gap_out, gap_start - kProbeOldHistoryFrames, probe_frames);
        std::printf("CONCEAL_QUALITY template rate=%u corr_template=%.4f "
                    "corr_40ms_oldest=%.4f corr_2048=%.4f history=%u template=%u\n",
            rate, corr_template, corr_oldest, corr_2048,
            c.pcm_conceal_history_frames(), c.pcm_conceal_template_frames());
        EXPECT_GT(corr_template, 0.99)
            << rate << "Hz 首填必须从最近 10ms（" << template_10ms << " 帧）读取";
        EXPECT_LT(std::fabs(corr_oldest), 0.3)
            << rate << "Hz 不得再读 40ms 历史的最老段（" << history_40ms << " 帧前）";
        EXPECT_LT(std::fabs(corr_2048), 0.3)
            << rate << "Hz 不得回落到旧 2048 帧截断窗口";
    }
}

// 12) cap 的毫秒→帧换算只有一条策略：std::llround（最近帧，不静默截断）。
//     44.1k/15ms = 661.5 → 662；96k/15ms = 1440。cap==0 语义保留：0/负/非有限/
//     不足半帧仍是 0（关闭）。
TEST(PlayoutPcmConcealQualityTest, PcmCapFramePolicyRoundsToNearestFrame)
{
    const auto cap_at = [](std::uint32_t rate, double fill_ms) {
        PlayoutPolicyConfig policy;
        policy.initial_target_ms = 0.0;
        policy.reanchor_after_rejects = 1000;
        policy.pcm_fill_ms = fill_ms;
        const auto frames = std::max(1u, rate / 500); // ~2ms
        auto created = PlayoutController::create(
            64, frames, 4, std::byte { 0 }, policy, AudioEncoding::PCM_F32LE);
        EXPECT_TRUE(created.has_value());
        auto& c = **created;
        c.set_sample_rate(rate);
        return c.pcm_conceal_cap_frames();
    };

    // 661.5 帧：截断会得到 661（比声明值短），四舍五入才是 662。
    EXPECT_EQ(cap_at(44100, 15.0), 662u) << "44.1k/15ms 必须 llround 到 662，不是截断 661";
    EXPECT_EQ(cap_at(96000, 15.0), 1440u) << "96k/15ms = 1440 帧";
    EXPECT_EQ(cap_at(44100, 50.0), 2205u) << "44.1k/50ms = 2205 帧";
    EXPECT_EQ(cap_at(48000, 15.0), 720u) << "48k/15ms = 720 帧（既有质量用例口径）";

    // cap==0 语义保留：关闭不是"一帧"。
    EXPECT_EQ(cap_at(48000, 0.0), 0u);
    EXPECT_EQ(cap_at(48000, -5.0), 0u);
    EXPECT_EQ(cap_at(48000, std::numeric_limits<double>::quiet_NaN()), 0u);
    EXPECT_EQ(cap_at(48000, 0.001), 0u) << "0.048 帧 llround 到 0 = 关闭";
}
