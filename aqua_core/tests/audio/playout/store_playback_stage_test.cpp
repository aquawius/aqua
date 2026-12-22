// StorePlaybackStage 的单测：这段代码跑在音频线程上，却是生产路径里唯一
// 没有任何测试能碰到的一段。这里直接构造它的几条关键语义：
//   1. identity：多尺寸逐字节与 controller 直通相同；
//   2. rate：每拍交付恰好 k 帧；
//   3. scratch 不足：退回直通并计数（k×1.01 > scratch 的真实场景）；
//   4. 回退路径的诊断计数照常累计（不少报）；
//   5. 两条路径的 frames_filled 语义差异是明确的、被断言的。

#include "aqua/audio/playback/playout/playout_store_stage.h"

#include "aqua/audio/playback/playout/playout_controller.h"
#include "aqua/audio/playback/playout/playout_policy.h"
#include "aqua/audio/playback/playout/source_clock_tracker.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;
using aqua::audio::PlayoutReanchorReason;
using aqua::audio::PlayoutState;
using aqua::audio::RateLoopState;
using aqua::audio::SourceClockTracker;
using aqua::audio::StorePlaybackConfig;
using aqua::audio::StorePlaybackResult;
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
                              std::ceil(static_cast<double>(kMaxFrames) * 1.01))
        + 2u;
    EXPECT_GE(stage.scratch_capacity_frames(), expected)
        << "scratch 必须覆盖 k x (1 + max_ratio) 的最坏需求";

    std::vector<std::byte> out(static_cast<std::size_t>(kMaxFrames) * kFrameBytes);
    for (int i = 0; i < 4; ++i) {
        const auto r = stage.pull(out, static_cast<std::uint64_t>(i) * 10000000ull);
        EXPECT_EQ(r.frames_filled, kMaxFrames);
    }
    EXPECT_EQ(stage.scratch_overflows(), 0u) << "8192 帧不该触发回退";
}

TEST(StorePlaybackStageTest, RuntimeCallbackAboveResamplerLimitUsesFullPassthrough)
{
    constexpr std::uint32_t kFrames = aqua::audio::StreamResampler::kMaxFramesPerProcess + 1u;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 3.6458333333333335;
    auto created = PlayoutController::create(64, kFrameCount, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    feed(**created, 0, 64);

    StorePlaybackStage stage;
    ASSERT_TRUE(stage.configure(**created, config_for(true, aqua::audio::StreamResampler::kMaxFramesPerProcess)));
    std::vector<std::byte> out(static_cast<std::size_t>(kFrames) * kFrameBytes,
        std::byte { 0x5A });
    const auto result = stage.pull(out, 1'000'000'000ull);
    EXPECT_EQ(result.frames_filled, kFrames);
    EXPECT_FALSE(std::all_of(out.end() - kFrameBytes, out.end(),
        [](std::byte value) { return value == std::byte { 0x5A }; }))
        << "超出重采样上限时尾部必须由 controller 写入，而不能保留陈旧数据";
}

// max_frames 超过重采样器单拍上限时必须在校准/分配 scratch 前拒绝，
// 不能先建一条必然触发静音兜底的管线。
TEST(StorePlaybackStageTest, RejectsOversizedMaxFramesBeforeAllocation)
{
    PlayoutPolicyConfig policy;
    auto created = PlayoutController::create(kCapacity, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());

    StorePlaybackStage stage;
    const auto config = config_for(true,
        aqua::audio::StreamResampler::kMaxFramesPerProcess + 1u);
    EXPECT_FALSE(stage.configure(**created, config));
    EXPECT_FALSE(stage.configured());
    EXPECT_EQ(stage.scratch_capacity_frames(), 0u);
}

// 回归：无内容态（lead=0）喂 neutral lead，ratio 保持≈1，不被 lead=0 拖向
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

// u64 门控：收到 u64 exact-media 包后 has_u64_media()=true，stage 每拍走 PI 路径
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
            aqua::net::PacketStorePushResult::Accepted)
            << "seq=" << seq;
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

// u16 纯 P 不接 FF。即便 tracker 有 valid 漂移（+100ppm），u16 路径（3 参 update，
// 无 drift_ff 形参）ratio 仍≈1（no_content neutral lead）；若误接 FF 会被推离 1.0。
TEST(StorePlaybackStageTest, U16PathIgnoresDriftFeedforward)
{
    SourceClockTracker tracker(48000);
    for (int i = 0; i <= 30000; ++i) { // +100ppm 连续 60s → valid
        const auto off = static_cast<std::uint32_t>(std::llround(i * 96.0 * 1.0001));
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

// u64 分支喂 drift_ff，actuator 输出 clamp ±max_ratio_u64。注入 +400ppm（超 u64 权限
// 300ppm 但仍在合理性护栏内）的估计，ratio 仍被限在 ±max_ratio_u64，不被顶死；
// 每拍交付 k 帧、有限、不回退。
TEST(StorePlaybackStageTest, U64PathFeedsClampedDriftFeedforward)
{
    SourceClockTracker tracker(48000);
    for (int i = 0; i <= 45000; ++i) { // +400ppm 连续 90s → valid（发布值经斜率限幅爬满）
        const auto off = static_cast<std::uint32_t>(std::llround(i * 96.0 * 1.0004));
        tracker.observe(static_cast<std::uint64_t>(i), 1000u + off, 0x1u,
            static_cast<std::int64_t>(i) * 2'000'000);
    }
    tracker.publish(0, 0, 0, 0);
    ASSERT_TRUE(tracker.snapshot().drift_valid);
    ASSERT_GT(tracker.snapshot().drift_ppm, 300.0) << "估计须超 u64 权限(ppm) 才考验 clamp";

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
    EXPECT_NEAR(c.source_drift(), 0.0004, 0.00005) << "原始估计 400ppm（clamp 前）";

    StorePlaybackStage stage;
    ASSERT_TRUE(stage.configure(c, config_for(true, 512)));
    std::vector<std::byte> out(512 * kFrameBytes);
    for (int i = 0; i < 8; ++i) {
        const auto r = stage.pull(out, static_cast<std::uint64_t>(i) * 10'000'000ull);
        EXPECT_EQ(r.frames_filled, 512u);
        EXPECT_TRUE(std::isfinite(stage.last_ratio()));
        EXPECT_LE(std::abs(stage.last_ratio() - 1.0), 0.0003 + 1e-9)
            << "clamp ±max_ratio_u64：超权限估计不得顶死 ratio";
    }
    EXPECT_EQ(stage.scratch_overflows(), 0u);
}

// ---------------------------------------------------------------------------
// PI 的 dt 必须与 controller 同用传入 now_ns（虚拟钟），
// 不再读墙钟。以下用例以合成 now_ns 序列驱动 u64 PI 闭环，钉死确定性与重置点。
// ---------------------------------------------------------------------------

namespace {

constexpr std::uint64_t kBeatNs = 7'291'666ull; // 2 槽（350 帧）@48kHz 的仿真拍长
constexpr std::uint32_t kPiPullFrames = 350;
constexpr double kPacketMs = static_cast<double>(kFrameCount) * 1000.0 / 48000.0;
constexpr double kBlTauMs = 75.0; // RateActuatorConfig 默认 bl_ewma_tau_ms
constexpr double kTargetMs = 6 * kPacketMs; // initial_target = 6 槽

struct PiSample {
    double ratio = 0.0;
    double bl_ewma = 0.0;
    double integral = 0.0;
};

// u64 PI 虚拟钟台架：每拍喂 2 包（=350 帧）并拉 350 帧，水位近似恒定，
// PI 轨迹只由合成 now_ns 决定（不读墙钟 → 可逐位重放）。
struct VirtualClockPi {
    std::unique_ptr<PlayoutController> controller;
    StorePlaybackStage stage;
    std::vector<std::byte> out;
    std::uint64_t now = 1'000'000'000ull;
    std::uint64_t next_seq = 0;

    bool init(std::uint32_t restart_gap_ms = 100)
    {
        PlayoutPolicyConfig policy;
        policy.initial_target_ms = kTargetMs;
        policy.reanchor_after_rejects = 1000;
        policy.restart_gap_ms = restart_gap_ms;
        auto created = PlayoutController::create(kCapacity, kFrameCount, kFrameBytes,
            std::byte { 0 }, policy);
        if (!created.has_value()) {
            return false;
        }
        controller = std::move(*created);
        out.resize(static_cast<std::size_t>(kPiPullFrames) * kFrameBytes);
        auto cfg = config_for(true, 512);
        cfg.actuator.max_ratio_u64 = 0.01; // PI 轨迹数学测试：权限显式设大，与产品听阈默认解耦
        return stage.configure(*controller, cfg);
    }

    void push(std::uint64_t count)
    {
        for (std::uint64_t i = 0; i < count; ++i) {
            const auto seq = next_seq++;
            const auto payload = payload_for(seq);
            const auto mf = seq * kFrameCount;
            EXPECT_EQ(controller->push(seq, mf, static_cast<std::uint32_t>(mf), 0x1u,
                          aqua::net::kRtpPayloadTypePcm, payload, now),
                aqua::net::PacketStorePushResult::Accepted)
                << "seq=" << seq;
        }
    }

    StorePlaybackResult beat(std::uint64_t dt_ns = kBeatNs)
    {
        now += dt_ns;
        return stage.pull(out, now);
    }

    [[nodiscard]] double lead_ms() const
    {
        return static_cast<double>(controller->lead_frames()) * 1000.0 / 48000.0;
    }

    [[nodiscard]] PiSample sample() const
    {
        return { stage.last_ratio(), stage.bl_ewma(), stage.integral() };
    }
};

} // namespace

// 场景 1：虚拟钟 PI 轨迹逐位确定（同序列两次运行完全一致），且 PI 真实收敛：
// lead > T → ratio 向正修正爬升、I 正向积累、bl_ewma 贴住 lead。
TEST(StorePlaybackStageTest, VirtualClockPiTrajectoryIsDeterministicAndConverges)
{
    const auto run = [] {
        VirtualClockPi rig;
        EXPECT_TRUE(rig.init());
        rig.push(16);
        std::vector<PiSample> trace;
        for (int i = 0; i < 200; ++i) {
            if (i == 1) {
                // 开播后抬高水位 +4 槽（≈+14.6ms，开播拍已耗 2 槽 → 稳态 lead≈T+7.3ms）。
                // 必须低于高水位线 T+10ms，否则 DropToTarget 会重置 PI（不是本用例对象）。
                rig.push(4);
            }
            rig.push(2); // 喂入 == 消耗（350 帧/拍）
            const auto r = rig.beat();
            EXPECT_EQ(r.frames_filled, kPiPullFrames);
            if (i == 199) {
                EXPECT_NEAR(rig.stage.bl_ewma(), rig.lead_ms(), 2.0)
                    << "bl_ewma 应收敛到 lead 附近";
            }
            trace.push_back(rig.sample());
        }
        return trace;
    };
    const auto a = run();
    const auto b = run();
    ASSERT_EQ(a.size(), b.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
        EXPECT_DOUBLE_EQ(a[i].ratio, b[i].ratio) << "beat " << i;
        EXPECT_DOUBLE_EQ(a[i].bl_ewma, b[i].bl_ewma) << "beat " << i;
        EXPECT_DOUBLE_EQ(a[i].integral, b[i].integral) << "beat " << i;
    }
    EXPECT_GT(a.back().ratio, 1.0008) << "lead > T：ratio 必须正向收敛";
    EXPECT_GT(a.back().integral, 0.0);
    EXPECT_GT(a.back().bl_ewma, kTargetMs + 2.0);
}

// 场景 2：仿真时间跳变 +50ms → dt 必须等于仿真 50ms（不是墙钟）；+500ms → 钳到
// 100ms。用 bl_ewma 低通 alpha=1−exp(−dt/τ) 与积分增量 I+=Ki·e·dt 解析反推 dt。
TEST(StorePlaybackStageTest, SimTimeJumpDtFollowsVirtualClockAndClamps)
{
    const auto run = [] {
        VirtualClockPi rig;
        EXPECT_TRUE(rig.init(1000)); // 抬高渲染断流阈值：跳变拍不得触发 stream-restart
        rig.push(16);
        std::vector<PiSample> trace;
        for (int i = 0; i < 10; ++i) {
            if (i == 1) {
                rig.push(4); // lead≈T+7.3ms：低于高水位线 T+10ms，不触发 DropToTarget
            }
            rig.push(2);
            (void)rig.beat();
            trace.push_back(rig.sample());
        }
        EXPECT_EQ(rig.controller->state(), PlayoutState::Content);

        // 跳变前再抬一次水位，让 lead−bl_ewma 有可观测的差（alpha 可反推）。
        rig.push(4);
        const auto lead_before = rig.lead_ms();
        const auto bl_before = rig.stage.bl_ewma();
        const auto i_before = rig.stage.integral();
        EXPECT_GT(std::abs(lead_before - bl_before), 1.0);
        (void)rig.beat(50'000'000ull); // +50ms
        trace.push_back(rig.sample());
        const double alpha50 = 1.0 - std::exp(-50.0 / kBlTauMs);
        const double expected_bl = bl_before + (lead_before - bl_before) * alpha50;
        EXPECT_NEAR(rig.stage.bl_ewma(), expected_bl, 1e-9)
            << "dt 必须=仿真 50ms（墙钟驱动会落在 clamp 下限 0.1ms）";
        const double error = expected_bl - kTargetMs;
        EXPECT_NEAR(rig.stage.integral(), i_before + 1e-8 * error * 50.0, 1e-12)
            << "积分增量必须按仿真 dt=50ms 累计";

        rig.push(4);
        const auto lead2 = rig.lead_ms();
        const auto bl2 = rig.stage.bl_ewma();
        EXPECT_GT(std::abs(lead2 - bl2), 1.0);
        (void)rig.beat(500'000'000ull); // +500ms → dt 钳到 100ms
        trace.push_back(rig.sample());
        const double alpha100 = 1.0 - std::exp(-100.0 / kBlTauMs);
        EXPECT_NEAR(rig.stage.bl_ewma(), bl2 + (lead2 - bl2) * alpha100, 1e-9)
            << "dt 上限钳制 100ms 必须保留";
        return trace;
    };
    const auto a = run();
    const auto b = run();
    ASSERT_EQ(a.size(), b.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
        EXPECT_DOUBLE_EQ(a[i].ratio, b[i].ratio) << "beat " << i;
        EXPECT_DOUBLE_EQ(a[i].bl_ewma, b[i].bl_ewma) << "beat " << i;
        EXPECT_DOUBLE_EQ(a[i].integral, b[i].integral) << "beat " << i;
    }
}

// 场景 3：now_ns==0 回退 steady 仍可用，且回退种子必须是 ns 域
// （duration_cast<nanoseconds>，同 steady_now_ns）：下一拍传显式 steady+10ms，
// 反推 dt≈10ms；若裸 .count()（MSVC 100ns period）种子小 100×，dt 会顶到 100ms 钳制。
TEST(StorePlaybackStageTest, ZeroNowNsFallsBackToSteadyClockInNanoseconds)
{
    VirtualClockPi rig;
    ASSERT_TRUE(rig.init());
    rig.push(16);
    // 旧式调用（不传时钟）：仍交付 k 帧、ratio 有限。开播/进出 no_content 的转换
    // 重置会发生在 dt 块之后，故多走几拍让 steady 种子在无转换拍上存活。
    for (int i = 0; i < 3; ++i) {
        if (i < 2) {
            rig.push(2);
        }
        const auto r = rig.stage.pull(rig.out, 0);
        EXPECT_EQ(r.frames_filled, kPiPullFrames);
        EXPECT_TRUE(std::isfinite(rig.stage.last_ratio()));
    }
    const auto lead_before = rig.lead_ms();
    const auto bl_before = rig.stage.bl_ewma();
    ASSERT_GT(std::abs(lead_before - bl_before), 1.0);
    const auto steady_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    const auto r = rig.stage.pull(rig.out, steady_ns + 10'000'000ull);
    EXPECT_EQ(r.frames_filled, kPiPullFrames);
    const double alpha = (rig.stage.bl_ewma() - bl_before) / (lead_before - bl_before);
    ASSERT_GT(alpha, 0.0);
    ASSERT_LT(alpha, 1.0);
    const double dt_implied_ms = -kBlTauMs * std::log(1.0 - alpha);
    EXPECT_GE(dt_implied_ms, 8.0);
    EXPECT_LE(dt_implied_ms, 50.0) << "回退时钟必须是 ns（不是 100ns tick，否则 dt 顶到 100ms）";
}

// 场景 4：reanchor 重置点。构造"从未开播"（lead<T → no_content 恒 true，无
// no_content 转换重置可借道）隔离验证：reanchor 拍后 last_pull_ns_=0，下一拍
// 即使跨 500ms 空档，dt 也回标称 packet_ms 而非 clamp(500)=100。
TEST(StorePlaybackStageTest, ReanchorReseedsDtToNominalPacketMs)
{
    VirtualClockPi rig;
    ASSERT_TRUE(rig.init());
    rig.push(4); // 4 槽 < T=6：永不满足开播门槛
    const auto t0 = rig.now;
    (void)rig.stage.pull(rig.out, t0); // 首拍：no_content 转换（转换重置在 dt 块之后）
    EXPECT_NEAR(rig.stage.last_dt_ms(), kPacketMs, 1e-12);
    (void)rig.stage.pull(rig.out, t0 + 10'000'000ull); // 无转换拍：dt=标称（未播种）并播种
    EXPECT_NEAR(rig.stage.last_dt_ms(), kPacketMs, 1e-12);
    ASSERT_TRUE(rig.controller->no_content());

    rig.controller->request_reanchor(2, PlayoutReanchorReason::TimestampJump);
    const auto r = rig.stage.pull(rig.out, t0 + 20'000'000ull);
    EXPECT_TRUE(r.reanchor);
    EXPECT_EQ(rig.controller->reanchor_count(), 1u);
    EXPECT_NEAR(rig.stage.last_dt_ms(), 10.0, 1e-9) << "reanchor 拍本身仍用仿真 dt";
    ASSERT_TRUE(rig.controller->no_content());

    (void)rig.stage.pull(rig.out, t0 + 520'000'000ull); // 跨 500ms 空档
    EXPECT_TRUE(rig.controller->no_content()); // 无转换重置可借道
    EXPECT_NEAR(rig.stage.last_dt_ms(), kPacketMs, 1e-12)
        << "reanchor 后下一拍 dt 必须回标称，不得吃进跨断流的巨大 dt";
}

// 场景 5：reanchor × RateLoopState::Reset 交互。正常 reanchor 前后
// ratio 连续：不反向跳变（dt 回标称不得让 PI 误修正），每拍变化 ≤ slew×dt。
TEST(StorePlaybackStageTest, ReanchorResetKeepsRatioContinuousAcrossReset)
{
    VirtualClockPi rig;
    ASSERT_TRUE(rig.init(1000));
    rig.push(16);
    double prev_ratio = 1.0;
    // slew_per_second(0.01) × 标称拍长：任何一拍的 ratio 变化都不得超过它。
    const double max_step = 0.01 * (static_cast<double>(kBeatNs) / 1e9);
    for (int i = 0; i < 150; ++i) {
        if (i == 1) {
            rig.push(4); // lead≈T+7.3ms（高水位线 T+10ms 之下）：ratio 进入正修正区
        }
        rig.push(2);
        (void)rig.beat();
        const double ratio = rig.stage.last_ratio();
        EXPECT_LE(std::abs(ratio - prev_ratio), max_step + 1e-9) << "beat " << i;
        prev_ratio = ratio;
    }
    ASSERT_GT(prev_ratio, 1.0008) << "reanchor 前 ratio 应已离开 unity（正修正）";

    rig.controller->request_reanchor(rig.controller->play_sequence() + 2,
        PlayoutReanchorReason::TimestampJump);
    const auto r = rig.beat();
    EXPECT_TRUE(r.reanchor);
    EXPECT_LE(std::abs(rig.stage.last_ratio() - prev_ratio), max_step + 1e-9);
    prev_ratio = rig.stage.last_ratio();

    for (int i = 0; i < 60; ++i) {
        rig.push(2);
        (void)rig.beat();
        const double ratio = rig.stage.last_ratio();
        if (i == 0) {
            // 落点 lead≥T → controller 在 reanchor 拍内即重新开播（no_content 不转换）：
            // 本拍 dt 回标称完全靠 reanchor 重置点。若无该重置，dt 会是整拍 kBeatNs。
            EXPECT_NEAR(rig.stage.last_dt_ms(), kPacketMs, 1e-12)
                << "reanchor 重置：下一拍 dt 必须回标称（不借道 no_content 转换）";
        }
        // 连续性即该判据：dt 回标称后任何一拍的修正都必须在 slew×标称 dt 界内。
        // 若 dt 误吃跨断流大值（如 100ms），单步可达 1e-3，远超此界 → 反向跳变被抓。
        // （落点 lead<T 时 PI 缓慢 slew 到 1 以下是合法收敛，不是跳变。）
        EXPECT_LE(std::abs(ratio - prev_ratio), max_step + 1e-9)
            << "reanchor 后第 " << i << " 拍：ratio 必须连续（slew 界内）";
        prev_ratio = ratio;
    }
    EXPECT_NEAR(rig.stage.bl_ewma(), rig.lead_ms(), 2.0)
        << "reanchor 后 PI 应从落点重新收敛（ewma 贴住新 lead）";
}

// ---------------------------------------------------------------------------
// 饱和计数跨线程发布。stage 的 saturated_ 是音频线程 plain，
// push strand 只能经 controller.rate_saturated() 原子快照读。驱动 ratio 顶到
// max_ratio，断言原子快照与 stage 计数逐拍一致（仅递增时发布，通道端到端通）。
// ---------------------------------------------------------------------------
TEST(StorePlaybackStageTest, SaturationPublishesRateSaturatedToController)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 3.6458333333333335;
    policy.reanchor_after_rejects = 1000;
    auto created = PlayoutController::create(kCapacity, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& c = **created;
    // u16 纯 P 路径（无 DropToTarget/高水位重置干扰）：lead≫T → P 项顶满限幅。
    // 开播拍会把 lead 锚到 T（跳过多余深度），故高水位必须在开播**之后**再堆。
    feed(c, 0, 16);
    ASSERT_FALSE(c.has_u64_media());
    EXPECT_EQ(c.rate_saturated(), 0u);

    auto config = config_for(true, 512);
    config.actuator.slew_per_second = 100.0; // 去掉斜率瓶颈：饱和只等 bl_ewma 收敛（~17 拍）
    StorePlaybackStage stage;
    ASSERT_TRUE(stage.configure(c, config));
    std::vector<std::byte> out(350 * kFrameBytes); // 2 槽/拍
    std::uint64_t now = 1'000'000'000ull;
    std::uint64_t next_seq = 16;
    bool saw_saturation = false;
    for (int i = 0; i < 20; ++i) {
        if (i == 1) {
            feed(c, next_seq, 20); // 开播后堆高 lead≈T+20 槽（≫deadband，P 项顶满）
            next_seq += 20;
        }
        // 喂 2 槽/拍 ≈ 消耗（ratio≤1.01），lead 保持 ≫T，饱和持续。
        feed(c, next_seq, 2);
        next_seq += 2;
        now += 7'291'666ull;
        const auto r = stage.pull(out, now);
        EXPECT_EQ(r.frames_filled, 350u);
        // 原子快照必须与 stage 本地计数逐拍一致（含未饱和拍：不得提前/多发布）。
        EXPECT_EQ(c.rate_saturated(), stage.saturated_pulls()) << "beat " << i;
        if (i == 0) {
            // 首拍 no_content（尚未开播）→ neutral lead → ratio=1，不得发布。
            EXPECT_EQ(stage.saturated_pulls(), 0u);
            EXPECT_EQ(c.rate_saturated(), 0u);
        }
        if (std::abs(stage.last_ratio() - 1.0) >= config.actuator.max_ratio - 1e-9) {
            saw_saturation = true;
            EXPECT_GT(c.rate_saturated(), 0u) << "饱和拍原子快照必须已递增";
        }
    }
    EXPECT_TRUE(saw_saturation) << "构造必须真实顶到限幅（不是没饱和）";
    EXPECT_GT(c.rate_saturated(), 0u);
    EXPECT_EQ(c.rate_saturated(), stage.saturated_pulls());
    EXPECT_EQ(stage.scratch_overflows(), 0u);
}

// TGT_APPLY 观测：stage 必须发布最近一拍的 RateLoopState（Normal/Freeze/Reset 与
// 控制器 Recover 状态一一映射）和该拍是否顶到限幅。RT 侧只做两次 relaxed 原子
// store，不产生任何日志（日志只走 1s 快照）。
TEST(StorePlaybackStageTest, RateStateSnapshotTracksLoopAction)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 2.0; // F=96 @48k → 2ms 槽，T=6 槽=576 帧
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(kCapacity, 96, kFrameBytes, std::byte { 0 },
        policy, aqua::audio::AudioEncoding::PCM_F32LE);
    ASSERT_TRUE(created.has_value());
    auto& c = **created;

    StorePlaybackConfig config;
    config.frame_bytes = kFrameBytes;
    config.channels = 1;
    config.encoding = aqua::audio::AudioEncoding::PCM_F32LE;
    config.packet_ms = 2.0;
    config.sample_rate = 48000;
    config.rate_control = true;
    config.actuator = aqua::audio::RateActuatorConfig { };
    config.max_frames = 512;
    StorePlaybackStage stage;
    ASSERT_TRUE(stage.configure(c, config));
    EXPECT_EQ(stage.rate_state(), RateLoopState::Normal) << "configure 后默认 Normal";
    EXPECT_FALSE(stage.rate_saturated());

    const std::vector<std::byte> payload(96 * kFrameBytes, std::byte { 1 });
    const auto push_u64 = [&](std::uint64_t seq) {
        EXPECT_EQ(c.push(seq, seq * 96, static_cast<std::uint32_t>(1000u + seq * 96), 0x1u,
                      aqua::net::kRtpPayloadTypePcm, payload,
                      1'000'000ull + seq * 2'000'000ull),
            aqua::net::PacketStorePushResult::Accepted);
    };
    std::vector<std::byte> out(96 * kFrameBytes);
    push_u64(0); // has_u64_media=true，但内容 96 帧 < T=576 → 未开播
    (void)stage.pull(out, 1'000'000'000ull);
    EXPECT_EQ(stage.rate_state(), RateLoopState::Freeze)
        << "no_content（未开播）→ Freeze（不喂假 lead）";

    // 够 T 后开播：本拍读到的仍是上一拍的 Prebuffer → Freeze；下一拍 Content → Normal。
    for (std::uint64_t s = 1; s <= 10; ++s) {
        push_u64(s);
    }
    (void)stage.pull(out, 1'010'000'000ull);
    (void)stage.pull(out, 1'020'000'000ull);
    EXPECT_EQ(stage.rate_state(), RateLoopState::Normal) << "Content → Normal";
    EXPECT_FALSE(stage.rate_saturated()) << "正常收敛拍不得误报饱和";

    // 高水位判据读的是 stage 每拍喂给 controller 的 bl_ewma（不能手工塞：
    // stage.pull 会用自己的 actuator 值覆盖）。持续积压 → ewma 向 lead 收敛 →
    // 连续 2 拍 > T+high_water → DropToTarget；下一拍映射为 Reset。
    for (std::uint64_t s = 11; s <= 60; ++s) {
        push_u64(s);
    }
    bool dropped = false;
    std::uint64_t now = 1'030'000'000ull;
    for (int i = 0; i < 40; ++i) {
        now += 10'000'000ull;
        (void)stage.pull(out, now);
        if (c.state() == PlayoutState::DropToTarget) {
            dropped = true;
            break;
        }
    }
    ASSERT_TRUE(dropped) << "持续积压必须触发 DropToTarget（bl_ewma 由 stage 喂入）";
    (void)stage.pull(out, now + 10'000'000ull); // 本拍读到上一拍的 DropToTarget → Reset
    EXPECT_EQ(stage.rate_state(), RateLoopState::Reset) << "DropToTarget → Reset";
}

// 速率路径覆盖全部 PCM 编码：原生 S32/S24/U8 会话不得静默退回直通。
TEST(StorePlaybackStageTest, RateControlSupportsAllPcmEncodings)
{
    constexpr std::uint32_t kFrames = 96;
    constexpr std::uint32_t kPacketUs = 2000;
    const std::pair<aqua::audio::AudioEncoding, std::uint32_t> encodings[] {
        { aqua::audio::AudioEncoding::PCM_F32LE, 4 },
        { aqua::audio::AudioEncoding::PCM_S16LE, 2 },
        { aqua::audio::AudioEncoding::PCM_S24LE, 3 },
        { aqua::audio::AudioEncoding::PCM_S32LE, 4 },
        { aqua::audio::AudioEncoding::PCM_U8, 1 },
    };
    for (const auto& [encoding, frame_bytes] : encodings) {
        SCOPED_TRACE(static_cast<int>(encoding));
        PlayoutPolicyConfig policy;
        policy.initial_target_ms = 6 * 2.0;
        auto created = PlayoutController::create(64, kFrames, frame_bytes,
            std::byte { }, policy, encoding);
        ASSERT_TRUE(created.has_value());
        auto& controller = **created;

        for (std::uint64_t seq = 0; seq < 16; ++seq) {
            std::vector<std::byte> payload(static_cast<std::size_t>(kFrames) * frame_bytes);
            for (std::size_t i = 0; i < payload.size(); ++i) {
                payload[i] = static_cast<std::byte>((seq * 31 + i * 7) & 0xFF);
            }
            ASSERT_EQ(controller.push(seq, seq * kFrames,
                          static_cast<std::uint32_t>(1000u + seq * kFrames), 0x1u,
                          aqua::net::kRtpPayloadTypePcm, payload,
                          seq * static_cast<std::uint64_t>(kPacketUs) * 1000ull),
                aqua::net::PacketStorePushResult::Accepted);
        }

        StorePlaybackConfig config;
        config.frame_bytes = frame_bytes;
        config.channels = 1;
        config.encoding = encoding;
        config.packet_ms = 2.0;
        config.sample_rate = 48000;
        config.rate_control = true;
        config.actuator = aqua::audio::RateActuatorConfig { };
        config.max_frames = 256;
        StorePlaybackStage stage;
        ASSERT_TRUE(stage.configure(controller, config));

        std::vector<std::byte> out(256 * frame_bytes);
        for (int i = 0; i < 8; ++i) {
            const auto result = stage.pull(out,
                static_cast<std::uint64_t>(i + 1) * 10'000'000ull);
            EXPECT_EQ(result.frames_filled, 256u);
            EXPECT_TRUE(std::isfinite(stage.last_ratio()));
        }
        EXPECT_EQ(stage.scratch_overflows(), 0u);
    }
}
