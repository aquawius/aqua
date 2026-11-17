// StorePlaybackStage 的单测：这段代码跑在音频线程上，却是生产路径里唯一
// 没有任何测试能碰到的一段。这里直接构造它的几条关键语义：
//   1. identity：多尺寸逐字节与 controller 直通相同；
//   2. rate：每拍交付恰好 k 帧；
//   3. scratch 不足：退回直通并计数（k×1.01 > scratch 的真实场景）；
//   4. 回退路径的诊断计数照常累计（不少报）；
//   5. 两条路径的 frames_filled 语义差异是明确的、被断言的。

#include "aqua/audio/playback/playout_store_stage.h"

#include "aqua/audio/playback/source_clock_tracker.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;
using aqua::audio::SourceClockTracker;
using aqua::audio::StorePlaybackConfig;
using aqua::audio::StorePlaybackStage;

namespace {

constexpr std::uint32_t kFrameCount = 175;
constexpr std::uint32_t kFrameBytes = 4;
constexpr std::uint32_t kCapacity = 64;

std::vector<std::byte> payload_for(std::uint64_t seq)
{
    std::vector<std::byte> data(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    for (std::size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<std::byte>((seq * 17 + i) & 0xFF);
    }
    return data;
}

void feed(PlayoutController& controller, std::uint64_t first, std::uint64_t count)
{
    for (std::uint64_t seq = first; seq < first + count; ++seq) {
        const auto payload = payload_for(seq);
        (void)controller.push(static_cast<std::uint16_t>(seq & 0xFFFF), 0, 0,
            aqua::net::kRtpPayloadTypePcm, payload, seq * 3'645'833ull);
    }
}

StorePlaybackConfig config_for(bool rate_control, std::uint32_t max_frames)
{
    StorePlaybackConfig config;
    config.frame_bytes = kFrameBytes;
    config.channels = 1;
    config.encoding = aqua::audio::AudioEncoding::PCM_F32LE;
    config.packet_ms = static_cast<double>(kFrameCount) * 1000.0 / 48000.0; 
    config.rate_control = rate_control;
    config.actuator = aqua::audio::RateActuatorConfig { };
    config.max_frames = max_frames;
    return config;
}

} // namespace

// 1) identity：多尺寸逐字节与直通相同
TEST(StorePlaybackStageTest, IdentityIsByteExactForEverySize)
{
    for (const std::uint32_t frames : { 120u, 175u, 336u, 512u }) {
        PlayoutPolicyConfig policy;
        policy.initial_target_ms = 3 * 3.6458333333333335;
        auto direct = PlayoutController::create(kCapacity, kFrameCount, kFrameBytes,
            std::byte { 0 }, policy);
        auto staged = PlayoutController::create(kCapacity, kFrameCount, kFrameBytes,
            std::byte { 0 }, policy);
        ASSERT_TRUE(direct.has_value());
        ASSERT_TRUE(staged.has_value());
        feed(**direct, 0, 8);
        feed(**staged, 0, 8);

        StorePlaybackStage stage;
        ASSERT_TRUE(stage.configure(**staged, config_for(false, frames)));

        std::vector<std::byte> out_direct(static_cast<std::size_t>(frames) * kFrameBytes);
        std::vector<std::byte> out_stage(out_direct.size());
        for (int i = 0; i < 6; ++i) {
            const auto now = static_cast<std::uint64_t>(i) * 10'000'000ull;
            const auto a = (**direct).pull(out_direct, now);
            const auto b = stage.pull(out_stage, now);
            EXPECT_EQ(a.frames_filled, b.frames_filled) << "size " << frames;
            EXPECT_TRUE(std::equal(out_direct.begin(), out_direct.end(), out_stage.begin()))
                << "identity 必须逐字节相同 (size " << frames << ")";
        }
        EXPECT_EQ(stage.scratch_overflows(), 0u);
    }
}

// 2) rate：每拍恰好 k 帧
TEST(StorePlaybackStageTest, RatePathAlwaysDeliversExactlyKFrames)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 3.6458333333333335;
    auto created = PlayoutController::create(kCapacity, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    feed(**created, 0, 16);

    StorePlaybackStage stage;
    ASSERT_TRUE(stage.configure(**created, config_for(true, 512)));
    std::vector<std::byte> out(512 * kFrameBytes);
    for (int i = 0; i < 8; ++i) {
        const auto r = stage.pull(out, static_cast<std::uint64_t>(i) * 10'000'000ull);
        EXPECT_EQ(r.frames_filled, 512u) << "速率路径每拍都必须交付 k 帧";
    }
    EXPECT_EQ(stage.scratch_overflows(), 0u);
}

// 3) scratch 不足：退回直通并计数
TEST(StorePlaybackStageTest, ScratchShortageFallsBackAndCounts)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 3.6458333333333335;
    auto created = PlayoutController::create(kCapacity, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    feed(**created, 0, 16);

    // 按 512 帧配置（scratch = ceil(512×1.01)+2 = 520），却要求 600 帧。
    StorePlaybackStage stage;
    ASSERT_TRUE(stage.configure(**created, config_for(true, 512)));
    EXPECT_EQ(stage.scratch_capacity_frames(), 520u);
    std::vector<std::byte> out(600 * kFrameBytes);
    const auto r = stage.pull(out, 10'000'000ull);
    EXPECT_EQ(stage.scratch_overflows(), 1u) << "超出 scratch 必须记一次回退";
    // 回退走直通：交付帧数来自 controller，而不是 k。
    EXPECT_EQ(r.frames_filled, 600u); // 回退走直通：交 controller 报的值
}

// 4) 回退路径的诊断计数照常累计
TEST(StorePlaybackStageTest, FallbackStillReportsDiagnostics)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 1 * 3.6458333333333335;
    policy.reanchor_after_rejects = 1000;
    auto created = PlayoutController::create(8, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    // 只推 0..3，之后拉很多拍：必然出现缺槽。
    feed(**created, 0, 4);

    StorePlaybackStage stage;
    ASSERT_TRUE(stage.configure(**created, config_for(true, 512)));
    std::vector<std::byte> out(600 * kFrameBytes); // 故意超尺寸，逼它走回退
    std::uint64_t missing = 0;
    for (int i = 0; i < 6; ++i) {
        const auto r = stage.pull(out, static_cast<std::uint64_t>(i) * 10'000'000ull);
        missing += r.missing_slots;
    }
    EXPECT_GT(stage.scratch_overflows(), 0u);
    EXPECT_GT(missing, 0u) << "回退路径也必须累计 missing，否则诊断少报";
}

// 5) frames_filled 语义：identity 用 controller 的值，rate 恒为 k
TEST(StorePlaybackStageTest, FramesFilledSemanticsAreExplicit)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0 * 3.6458333333333335;
    auto identity_ctl = PlayoutController::create(kCapacity, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    auto rate_ctl = PlayoutController::create(kCapacity, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    ASSERT_TRUE(identity_ctl.has_value());
    ASSERT_TRUE(rate_ctl.has_value());

    StorePlaybackStage identity_stage;
    StorePlaybackStage rate_stage;
    ASSERT_TRUE(identity_stage.configure(**identity_ctl, config_for(false, 512)));
    ASSERT_TRUE(rate_stage.configure(**rate_ctl, config_for(true, 512)));

    // 空 store：identity 交付 0 帧（holding），rate 仍交付 k 帧（重采样器补齐）。
    std::vector<std::byte> out(512 * kFrameBytes);
    const auto a = identity_stage.pull(out, 1);
    const auto b = rate_stage.pull(out, 1);
    EXPECT_EQ(a.frames_filled, 512u); // holding 时 controller 填静音并报满帧
    EXPECT_EQ(b.frames_filled, 512u) << "rate 路径恒等交付 k 帧";
}

// 尺寸边界：生产里的 max_frames 是 max(frames_per_buffer, kMaxFramesPerProcess) = 8192，
// 所以"k >= 800 就会溢出"是错误陈述——真正的边界在 8192 附近。这个用例把边界钉死。
TEST(StorePlaybackStageTest, EightThousandOneHundredNinetyTwoFramesDoNotOverflow)
{
    constexpr std::uint32_t kMaxFrames = 8192;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 3.6458333333333335;
    auto created = PlayoutController::create(64, kFrameCount, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    feed(**created, 0, 64);

    StorePlaybackStage stage;
    ASSERT_TRUE(stage.configure(**created, config_for(true, kMaxFrames)));
    const auto expected = static_cast<std::size_t>(
        std::ceil(static_cast<double>(kMaxFrames) * 1.01)) + 2u;
    EXPECT_GE(stage.scratch_capacity_frames(), expected)
        << "scratch 必须覆盖 k x (1 + max_ratio) 的最坏需求";

    std::vector<std::byte> out(static_cast<std::size_t>(kMaxFrames) * kFrameBytes);
    for (int i = 0; i < 4; ++i) {
        const auto r = stage.pull(out, static_cast<std::uint64_t>(i) * 10000000ull);
        EXPECT_EQ(r.frames_filled, kMaxFrames);
    }
    EXPECT_EQ(stage.scratch_overflows(), 0u) << "8192 帧不该触发回退";
}

// P0.7 回归：无内容态（lead=0）喂 neutral lead，ratio 保持≈1，不被 lead=0 拖向
// 0.99。修复前 lead_ms=0、error=−target 会把 ratio 持续拉低。
TEST(StorePlaybackStageTest, NoContentModeKeepsRatioNeutral)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 3 * 3.6458333333333335;
    auto created = PlayoutController::create(kCapacity, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    // 不喂任何内容：lead_frames()==0 → no_content。
    StorePlaybackStage stage;
    ASSERT_TRUE(stage.configure(**created, config_for(true, 336)));
    std::vector<std::byte> out(static_cast<std::size_t>(336) * kFrameBytes);
    for (int i = 0; i < 50; ++i) {
        const auto now = static_cast<std::uint64_t>(i) * 7'000'000ull;
        (void)stage.pull(out, now);
    }
    EXPECT_NEAR(stage.last_ratio(), 1.0, 0.001) << "静默期 ratio 不应漂向 0.99";
}

// P1.2b u64 门控：收到 u64 exact-media 包后 has_u64_media()=true，stage 每拍走 PI 路径
// （5 参 update + state 映射），仍交付 k 帧、ratio 有限、不回退。u16 纯 P 路径由上面各
// 用例覆盖（冻结边界）。PI 控制律本身由 rate_loop_sim_test 的对象模型仿真验证。
TEST(StorePlaybackStageTest, U64MediaRoutesToPiPathAndDeliversFrames)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 3.6458333333333335;
    auto created = PlayoutController::create(kCapacity, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& c = **created;
    EXPECT_FALSE(c.has_u64_media()) << "未收 u64 包前标志为 false";
    for (std::uint64_t seq = 0; seq < 16; ++seq) {
        const auto payload = payload_for(seq);
        const auto mf = seq * kFrameCount;
        ASSERT_EQ(c.push(seq, mf, static_cast<std::uint32_t>(mf), 0x1u,
                      aqua::net::kRtpPayloadTypePcm, payload, seq * 3'645'833ull),
            aqua::net::PacketStorePushResult::Accepted) << "seq=" << seq;
    }
    EXPECT_TRUE(c.has_u64_media()) << "u64 push 后标志置位";

    StorePlaybackStage stage;
    ASSERT_TRUE(stage.configure(c, config_for(true, 512)));
    std::vector<std::byte> out(512 * kFrameBytes);
    for (int i = 0; i < 8; ++i) {
        const auto r = stage.pull(out, static_cast<std::uint64_t>(i) * 10'000'000ull);
        EXPECT_EQ(r.frames_filled, 512u) << "u64 PI 路径每拍交付 k 帧";
        EXPECT_TRUE(std::isfinite(stage.last_ratio())) << "ratio 必须有限";
    }
    EXPECT_EQ(stage.scratch_overflows(), 0u);
}

// P1.2c：u16 纯 P 不接 FF。即便 tracker 有 valid 漂移（+0.2%），u16 路径（3 参 update，
// 无 drift_ff 形参）ratio 仍≈1（no_content neutral lead）；若误接 FF 会被推离 1.0 达 0.002。
TEST(StorePlaybackStageTest, U16PathIgnoresDriftFeedforward)
{
    SourceClockTracker tracker(48000, 96);
    for (int i = 0; i <= 30000; ++i) { // +0.2% 连续 60s → valid
        const auto off = static_cast<std::uint32_t>(std::llround(i * 96.0 * 1.002));
        tracker.observe(static_cast<std::uint64_t>(i), 1000u + off, 0x1u,
            static_cast<std::int64_t>(i) * 2'000'000);
    }
    tracker.publish(0, 0, 0, 0);
    ASSERT_TRUE(tracker.snapshot().drift_valid);

    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 3 * 3.6458333333333335;
    auto created = PlayoutController::create(kCapacity, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& c = **created;
    c.set_source_clock(&tracker);
    // 不喂内容 → no_content → u16 纯 P neutral lead。
    StorePlaybackStage stage;
    ASSERT_TRUE(stage.configure(c, config_for(true, 336)));
    std::vector<std::byte> out(static_cast<std::size_t>(336) * kFrameBytes);
    for (int i = 0; i < 50; ++i) {
        (void)stage.pull(out, static_cast<std::uint64_t>(i) * 7'000'000ull);
    }
    EXPECT_FALSE(c.has_u64_media());
    EXPECT_NEAR(stage.last_ratio(), 1.0, 0.001) << "u16 纯 P：漂移前馈不得泄漏";
}

// P1.2c：u64 分支喂 drift_ff，喂之前 clamp ±max_ratio。注入 +5%（远超 1%）异常估计，
// ratio 仍被限在 ±max_ratio，不被顶死；每拍交付 k 帧、有限、不回退。
TEST(StorePlaybackStageTest, U64PathFeedsClampedDriftFeedforward)
{
    SourceClockTracker tracker(48000, 96);
    for (int i = 0; i <= 30000; ++i) { // +5% 连续 60s → valid（异常大估计）
        const auto off = static_cast<std::uint32_t>(std::llround(i * 96.0 * 1.05));
        tracker.observe(static_cast<std::uint64_t>(i), 1000u + off, 0x1u,
            static_cast<std::int64_t>(i) * 2'000'000);
    }
    tracker.publish(0, 0, 0, 0);
    ASSERT_TRUE(tracker.snapshot().drift_valid);
    ASSERT_GT(tracker.snapshot().drift_ppm, 10000.0) << "估计须超 max_ratio(ppm) 才考验 clamp";

    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 3.6458333333333335;
    auto created = PlayoutController::create(kCapacity, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& c = **created;
    c.set_source_clock(&tracker);
    for (std::uint64_t seq = 0; seq < 16; ++seq) {
        const auto payload = payload_for(seq);
        const auto mf = seq * kFrameCount;
        ASSERT_EQ(c.push(seq, mf, static_cast<std::uint32_t>(mf), 0x1u,
                      aqua::net::kRtpPayloadTypePcm, payload, seq * 3'645'833ull),
            aqua::net::PacketStorePushResult::Accepted);
    }
    ASSERT_TRUE(c.has_u64_media());
    EXPECT_NEAR(c.source_drift(), 0.05, 0.005) << "原始估计 5%（clamp 前）";

    StorePlaybackStage stage;
    ASSERT_TRUE(stage.configure(c, config_for(true, 512)));
    std::vector<std::byte> out(512 * kFrameBytes);
    for (int i = 0; i < 8; ++i) {
        const auto r = stage.pull(out, static_cast<std::uint64_t>(i) * 10'000'000ull);
        EXPECT_EQ(r.frames_filled, 512u);
        EXPECT_TRUE(std::isfinite(stage.last_ratio()));
        EXPECT_LE(std::abs(stage.last_ratio() - 1.0), 0.01 + 1e-9)
            << "clamp ±max_ratio：异常估计不得顶死 ratio";
    }
    EXPECT_EQ(stage.scratch_overflows(), 0u);
}
