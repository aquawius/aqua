#include "aqua/audio/buffer/jitter_buffer.h"

#include "aqua/audio/audio_format.h"
#include "aqua/audio/audio_frame.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace {

using aqua::audio::AudioEncoding;
using aqua::audio::AudioFormat;
using aqua::audio::AudioFrame;
using aqua::audio::JitterBuffer;
using aqua::audio::JitterBufferConfig;
using aqua::audio::JitterBufferPullResult;

constexpr std::uint32_t kFrameBytes = 4; // PCM_F32LE 单声道

AudioFormat make_format()
{
    return AudioFormat { AudioEncoding::PCM_F32LE, 1, 48000 };
}

JitterBufferConfig make_config(std::uint32_t slots, std::uint32_t frame_count)
{
    JitterBufferConfig c;
    c.capacity_slots = slots;
    c.format = make_format();
    c.frame_count = frame_count;
    return c;
}

bool push_frame(JitterBuffer& jb, std::uint64_t seq, std::uint32_t fps)
{
    std::vector<std::byte> data(static_cast<std::size_t>(fps) * kFrameBytes,
        static_cast<std::byte>((seq + 1) & 0xFF));
    AudioFrame f { seq, fps, std::span<const std::byte>(data) };
    return jb.push(f);
}

// 拉 K 帧，返回输出字节流的"填充值"序列（每帧取首字节，静音为 0）。
std::vector<std::uint8_t> pull_fills(JitterBuffer& jb, std::uint32_t k, std::uint32_t count)
{
    std::vector<std::uint8_t> fills;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::vector<std::byte> out(static_cast<std::size_t>(k) * kFrameBytes);
        const auto r = jb.pull(out);
        for (std::uint32_t j = 0; j < r.frames_filled; ++j) {
            fills.push_back(std::to_integer<std::uint8_t>(out[static_cast<std::size_t>(j) * kFrameBytes]));
        }
    }
    return fills;
}

TEST(JitterBufferBoundaryTest, MinCapacityIsFour)
{
    // 容量 < 4 被拒绝：整数水位量化会让 warning/normal 区间塌缩为 0 slot。
    EXPECT_FALSE(JitterBuffer::create(make_config(1, 1)).has_value());
    EXPECT_FALSE(JitterBuffer::create(make_config(3, 1)).has_value());

    // 最小合法容量为 4。
    auto jb = JitterBuffer::create(make_config(4, 1));
    ASSERT_TRUE(jb.has_value());
    EXPECT_EQ((*jb)->capacity_slots(), 4u);

    ASSERT_TRUE(push_frame(**jb, 0, 1));
    EXPECT_EQ((*jb)->used_slots(), 1u);
}

TEST(JitterBufferBoundaryTest, WaterLevelExactValues)
{
    auto jb = JitterBuffer::create(make_config(10, 1));
    ASSERT_TRUE(jb.has_value());

    // 未启动：水位 = lead/10（用 oldest/highest 计算）。
    for (std::uint64_t s = 0; s <= 2; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 1));
    }
    EXPECT_DOUBLE_EQ((*jb)->water_level(), 0.3); // lead=3

    for (std::uint64_t s = 3; s <= 4; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 1));
    }
    EXPECT_DOUBLE_EQ((*jb)->water_level(), 0.5); // lead=5

    ASSERT_TRUE(push_frame(**jb, 5, 1));
    EXPECT_DOUBLE_EQ((*jb)->water_level(), 0.6); // lead=6

    for (std::uint64_t s = 6; s <= 8; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 1));
    }
    EXPECT_DOUBLE_EQ((*jb)->water_level(), 0.9); // lead=9

    ASSERT_TRUE(push_frame(**jb, 9, 1));
    EXPECT_DOUBLE_EQ((*jb)->water_level(), 1.0); // lead=10 满
}

TEST(JitterBufferBoundaryTest, SequenceWindowExactBoundaries)
{
    auto jb = JitterBuffer::create(make_config(10, 1));
    ASSERT_TRUE(jb.has_value());

    // 推 6 帧建 anchor（lead=6=target），pull 出 seq 0 → play_seq=1。
    for (std::uint64_t s = 0; s <= 5; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 1));
    }
    pull_fills(**jb, 1, 1);

    EXPECT_FALSE(push_frame(**jb, 0, 1)); // 迟到（s < play_seq=1）
    EXPECT_FALSE(push_frame(**jb, 1, 1)); // 重复（槽 1 仍 READY）
    EXPECT_TRUE(push_frame(**jb, 6, 1)); // 正常窗内
    EXPECT_TRUE(push_frame(**jb, 10, 1)); // s == play_seq + N - 1 = 10（边界内）
    // s == play_seq + N = 11：没有按距离拒绝——false 是因为槽 1 仍 READY（槽忙），
    // 空槽会被别名接受；远超前只在缺口 >= JB_REANCHOR_MIN_GAP_SLOTS(4) 时才记 reanchor 请求。
    EXPECT_FALSE(push_frame(**jb, 11, 1));
}

TEST(JitterBufferBoundaryTest, PullQuantumBoundaries)
{
    auto jb = JitterBuffer::create(make_config(30, 4)); // F=4, target=18，给足 headroom
    ASSERT_TRUE(jb.has_value());

    for (std::uint64_t s = 0; s <= 17; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 4));
    }
    // anchor + 完整消费 seq 0（K=4）。
    pull_fills(**jb, 4, 1);

    // K=1：seq 1 的第 1 帧。
    EXPECT_EQ(pull_fills(**jb, 1, 1), (std::vector<std::uint8_t> { 2 }));
    // K=3：seq 1 剩余 3 帧（补完 slot 1）。
    EXPECT_EQ(pull_fills(**jb, 3, 1), (std::vector<std::uint8_t> { 2, 2, 2 }));
    // K=4：整 slot seq 2。
    EXPECT_EQ(pull_fills(**jb, 4, 1), (std::vector<std::uint8_t> { 3, 3, 3, 3 }));
    // K=5：seq 3 整 slot + seq 4 第 1 帧。
    EXPECT_EQ(pull_fills(**jb, 5, 1), (std::vector<std::uint8_t> { 4, 4, 4, 4, 5 }));
}

TEST(JitterBufferBoundaryTest, RingWrapReusesSlots)
{
    auto jb = JitterBuffer::create(make_config(4, 1)); // N=4, target=2
    ASSERT_TRUE(jb.has_value());

    ASSERT_TRUE(push_frame(**jb, 0, 1));
    ASSERT_TRUE(push_frame(**jb, 1, 1));
    // anchor + 播放 seq 0。
    EXPECT_EQ(pull_fills(**jb, 1, 1), std::vector<std::uint8_t> { 1 });

    // 每推一帧、拉一帧，保持 lead≈2；seq 4 复用 slot 0、seq 5 复用 slot 1……
    for (std::uint64_t s = 2; s <= 10; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 1));
        // 本次 pull 播出的是 seq (s-1)，其 fill = s。
        EXPECT_EQ(pull_fills(**jb, 1, 1), std::vector<std::uint8_t> { static_cast<std::uint8_t>(s) })
            << "seq=" << s;
    }
}

TEST(JitterBufferBoundaryTest, MissingFrameSilenceAtGap)
{
    auto jb = JitterBuffer::create(make_config(30, 1)); // N=30, target=18
    ASSERT_TRUE(jb.has_value());

    // 推 0..20（缺 3），lead=21，水位保持在 normal 区经过缺失槽。
    for (std::uint64_t s = 0; s <= 20; ++s) {
        if (s == 3) {
            continue;
        }
        ASSERT_TRUE(push_frame(**jb, s, 1));
    }

    // 前 4 帧：0,1,2,静音(缺 3)。
    const auto fills = pull_fills(**jb, 1, 4);
    ASSERT_EQ(fills.size(), 4u);
    EXPECT_EQ(fills[0], 1u);
    EXPECT_EQ(fills[1], 2u);
    EXPECT_EQ(fills[2], 3u);
    EXPECT_EQ(fills[3], 0u); // 缺帧静音
}

TEST(JitterBufferBoundaryTest, ResetClearsState)
{
    auto jb = JitterBuffer::create(make_config(10, 1));
    ASSERT_TRUE(jb.has_value());

    for (std::uint64_t s = 0; s <= 5; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 1));
    }
    EXPECT_EQ((*jb)->used_slots(), 6u);

    (*jb)->reset();
    EXPECT_EQ((*jb)->used_slots(), 0u);
    EXPECT_DOUBLE_EQ((*jb)->water_level(), 0.0);

    // 复位后重新推，从新序列开始正常。
    ASSERT_TRUE(push_frame(**jb, 100, 1));
    EXPECT_EQ((*jb)->used_slots(), 1u);
}

TEST(JitterBufferBoundaryTest, CapacityBytesExact)
{
    auto jb = JitterBuffer::create(make_config(10, 4));
    ASSERT_TRUE(jb.has_value());
    EXPECT_EQ((*jb)->capacity_slots(), 10u);
    EXPECT_EQ((*jb)->capacity_bytes(), 10u * 4u * kFrameBytes);
}

TEST(JitterBufferBoundaryTest, DefaultWarningStepUsesGentleCappedCurve)
{
    aqua::audio::WarningStepParams p;
    p.min_step = 1;
    p.max_step = 3;
    p.growth = 2.0;

    EXPECT_EQ(aqua::audio::default_warning_step(p, 1), 1u);
    EXPECT_EQ(aqua::audio::default_warning_step(p, 4), 1u);
    EXPECT_EQ(aqua::audio::default_warning_step(p, 5), 2u);
    EXPECT_EQ(aqua::audio::default_warning_step(p, 8), 2u);
    EXPECT_EQ(aqua::audio::default_warning_step(p, 9), 3u);
    EXPECT_EQ(aqua::audio::default_warning_step(p, 100), 3u);
}

TEST(JitterBufferBoundaryTest, CustomStepFnHugeValueIsClamped)
{
    auto cfg = make_config(10, 4);
    cfg.step_fn = [](const aqua::audio::WarningStepParams&, std::uint32_t) noexcept -> std::uint32_t {
        return std::numeric_limits<std::uint32_t>::max();
    };
    auto jb = JitterBuffer::create(cfg);
    ASSERT_TRUE(jb.has_value());

    // 推 9 帧 → lead=9 → warning high（>NH=8 且 <=WH=9）。target = round(0.60×10) = 6。
    for (std::uint64_t s = 0; s < 9; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 4));
    }
    std::vector<std::byte> out(4 * kFrameBytes);
    const auto r = (*jb)->pull(out);
    // 两层封顶都生效（都由小到大收紧，谁先绑定听谁的）：
    //   1. clamp_step：UINT32_MAX → capacity(10)，防溢出/越界（原有语义，保留）；
    //   2. cap_step_by_target：≤ target/2 = 3。跳过 10 槽意味着"跳掉的水比整条
    //      Standing 水位还多"——那正是低 target 区间max_step 相对 target 失控的
    //      病态情形，所以第二层必须把结果压到 3。
    EXPECT_EQ(r.skipped_slots, 3u);
    EXPECT_LE(r.skipped_slots, (*jb)->target_slots() / 2u);
}

// 低 target 区间的correction 封顶：cap=30、target=3（自适应地板）时，
// 以capacity 为分母算出的 max_step = 3 恰好等于 target，一次 DROP 能抽干整条水位。
// 现在单次 correction 最多吃掉 target/2，且高 target 区间行为不变。
TEST(JitterBufferBoundaryTest, SingleCorrectionIsCappedRelativeToTarget)
{
    // 固定模式（不用自适应）把 target 钉在 round(0.60 × 30) = 18，手法确定。
    auto cfg = make_config(30, 4);
    cfg.step_fn = [](const aqua::audio::WarningStepParams&, std::uint32_t) noexcept -> std::uint32_t {
        return 100; // 远超 capacity 的恶意/异常步长
    };
    auto jb = JitterBuffer::create(cfg);
    ASSERT_TRUE(jb.has_value());
    ASSERT_EQ((*jb)->target_slots(), 18u);

    // 灌到 warning 高区：capacity=30 ⇒ NH=round(0.80×30)=24、WH=round(0.90×30)=27，
    // lead=26 落在 (NH, WH] ⇒ 走 step_fn 驱动的 warning DROP 分支（不是 deadline-high：
    // 后者是"一步跳到 target 的一次性 hard correction"，按设计**不**受相对封顶约束，
    // 因为它的步长就是 lead−target 本身，天然精确落在 target 上，没有 pathologies）。
    for (std::uint64_t s = 0; s < 26; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 4));
    }
    std::vector<std::byte> out(4 * kFrameBytes);
    const auto r = (*jb)->pull(out);
    // target=18 ⇒ 相对封顶 = 9；capacity 封顶 30，取更小的 9。
    EXPECT_EQ(r.skipped_slots, 9u);
}

TEST(JitterBufferBoundaryTest, RejectsInvalidStepRange)
{
    auto cfg = make_config(30, 4);
    cfg.step.min_step = 4;
    cfg.step.max_step = 2;
    EXPECT_FALSE(aqua::audio::JitterBuffer::create(cfg).has_value());
}

TEST(JitterBufferBoundaryTest, FullWindowSequentialNextFrameDoesNotRequestReanchor)
{
    auto cfg = make_config(4, 1);
    cfg.normal_high = 0.90; // lead=4（满窗）不触发高水位 DROP
    cfg.warning_high = 0.99;
    auto jb = JitterBuffer::create(cfg);
    ASSERT_TRUE(jb.has_value());

    for (std::uint64_t seq = 0; seq < 4; ++seq) {
        ASSERT_TRUE(push_frame(**jb, seq, 1));
    }
    std::vector<std::byte> out(kFrameBytes);
    (*jb)->pull(out); // play=1, highest=3
    ASSERT_TRUE(push_frame(**jb, 4, 1)); // full window: play=1, highest=4
    ASSERT_EQ((*jb)->used_slots(), 4u);

    // seq=5 is exactly the next sequential frame. Its slot is busy, but this
    // normal full-window condition must not manufacture a reanchor request.
    EXPECT_FALSE(push_frame(**jb, 5, 1));
    EXPECT_EQ((*jb)->reanchor_requests(), 0u);
    EXPECT_EQ((*jb)->reanchor_count(), 0u);
}

TEST(JitterBufferBoundaryTest, PreStartFullWindowSequentialNextFrameDoesNotRequestReanchor)
{
    auto jb = JitterBuffer::create(make_config(4, 1));
    ASSERT_TRUE(jb.has_value());

    for (std::uint64_t seq = 0; seq < 4; ++seq) {
        ASSERT_TRUE(push_frame(**jb, seq, 1));
    }
    ASSERT_EQ((*jb)->used_slots(), 4u);

    EXPECT_FALSE(push_frame(**jb, 4, 1));
    EXPECT_EQ((*jb)->reanchor_requests(), 0u);
    EXPECT_EQ((*jb)->reanchor_count(), 0u);
}

TEST(JitterBufferBoundaryTest, ReanchorAppliesWhenHoldIsAtLiveEdge)
{
    auto cfg = make_config(4, 1);
    cfg.warning_low = 0.40;
    cfg.normal_low = 0.55;
    cfg.target = 0.75;
    cfg.normal_high = 0.85;
    cfg.warning_high = 0.95;
    auto jb = JitterBuffer::create(cfg);
    ASSERT_TRUE(jb.has_value());

    ASSERT_TRUE(push_frame(**jb, 0, 1));
    ASSERT_TRUE(push_frame(**jb, 1, 1));
    ASSERT_TRUE(push_frame(**jb, 2, 1));
    std::vector<std::byte> out(2 * kFrameBytes);
    (*jb)->pull(out); // play=2，highest=2，低水位 Hold 已武装

    EXPECT_FALSE(push_frame(**jb, 10, 1)); // 当前槽仍被占用而拒绝；但请求被保留
    EXPECT_EQ((*jb)->reanchor_count(), 0u);
    (*jb)->pull(std::span<std::byte>(out.data(), kFrameBytes));
    EXPECT_EQ((*jb)->reanchor_count(), 1u);
    EXPECT_EQ((*jb)->last_reanchor_sequence(), 10u);
}

TEST(JitterBufferBoundaryTest, ReanchorEscapesPartialBurstGap)
{
    auto jb = JitterBuffer::create(make_config(30, 1));
    ASSERT_TRUE(jb.has_value());

    for (std::uint64_t s = 0; s < 6; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 1));
    }
    std::vector<std::byte> out(kFrameBytes);
    (*jb)->pull(out); // play=1，highest=5
    ASSERT_TRUE(push_frame(**jb, 36, 1)); // 远超前触发帧；请求被延迟

    // 延迟的缺口已跨越整个接收窗口，恢复过程不得用 O(gap/capacity) 次 pull
    // 去跳过一段人为的空时间线；请求可见后应在第一次消费 pull 即被应用。
    const auto recovery = (*jb)->pull(out);
    EXPECT_EQ(recovery.silence_frames, 1u);
    EXPECT_EQ((*jb)->reanchor_count(), 1u);
    EXPECT_EQ((*jb)->last_reanchor_sequence(), 36u);
}

TEST(JitterBufferBoundaryTest, ReanchorRetainsTriggerFrame)
{
    auto jb = JitterBuffer::create(make_config(4, 1));
    ASSERT_TRUE(jb.has_value());

    // 建立播放时间线：填到 target 后 pull 一帧，推进 play_seq，
    // 同时在新时间线中保留触发槽。
    for (std::uint64_t s = 0; s < 3; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 1));
    }
    std::vector<std::byte> out(kFrameBytes);
    pull_fills(**jb, 1, 1); // 锚定在 seq 0 → play=1

    // seq=7 远超前于 play=1（距离 6 >= N=4），且落在空槽上。
    // 它既是 reanchor 触发帧，也是新时间线里真实的 READY 槽。
    ASSERT_TRUE(push_frame(**jb, 7, 1));
    EXPECT_EQ((*jb)->reanchor_count(), 0u);

    (*jb)->pull(out); // 应用 reanchor；target 尚未填满，因此本次 pull 是恢复阶段的 Hold/静音
    EXPECT_EQ((*jb)->reanchor_count(), 1u);
    EXPECT_EQ((*jb)->last_reanchor_sequence(), 7u);

    // 把新 target 窗口填到足以脱离 Hold，再从新锚点开始消费。
    ASSERT_TRUE(push_frame(**jb, 8, 1));
    ASSERT_TRUE(push_frame(**jb, 9, 1));

    const auto r = (*jb)->pull(out);
    ASSERT_EQ(r.frames_filled, 1u);
    EXPECT_EQ(r.silence_frames, 0u);
    EXPECT_EQ(std::to_integer<std::uint8_t>(out[0]), 8u);
}

TEST(JitterBufferBoundaryTest, ReanchorRequestUsesFarthestPendingSequence)
{
    auto jb = JitterBuffer::create(make_config(30, 1));
    ASSERT_TRUE(jb.has_value());

    // 先建立播放时间线，再发出多个远超前请求。
    for (std::uint64_t s = 0; s < 18; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 1));
    }
    std::vector<std::byte> out(kFrameBytes);
    (*jb)->pull(out); // play=1，highest=17

    // 两个目标都落在空槽上；第二个请求更远，必须胜出。
    ASSERT_TRUE(push_frame(**jb, 48, 1));
    ASSERT_TRUE(push_frame(**jb, 60, 1));

    (*jb)->pull(out);
    EXPECT_EQ((*jb)->reanchor_count(), 1u);
    EXPECT_EQ((*jb)->last_reanchor_sequence(), 60u);
}

TEST(JitterBufferBoundaryTest, ReanchorRequestKeepsFarthestPendingSequence)
{
    auto jb = JitterBuffer::create(make_config(30, 1));
    ASSERT_TRUE(jb.has_value());

    // 先填满启动 target 建立播放时间线，再发出多个远超前请求。
    for (std::uint64_t s = 0; s < 18; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 1));
    }
    std::vector<std::byte> out(kFrameBytes);
    (*jb)->pull(out); // play=1，highest=17

    // 两个目标分别映射到已被消费/从未占用的槽；第二个请求更远，
    // 必须在单槽 mailbox 中胜出。
    ASSERT_TRUE(push_frame(**jb, 30, 1));
    ASSERT_TRUE(push_frame(**jb, 48, 1));

    (*jb)->pull(out);
    EXPECT_EQ((*jb)->reanchor_count(), 1u);
    EXPECT_EQ((*jb)->last_reanchor_sequence(), 48u);
}

TEST(JitterBufferBoundaryTest, ReanchorEscapesSecondGapWhileHold)
{
    auto cfg = make_config(30, 1);
    auto jb = JitterBuffer::create(cfg);
    ASSERT_TRUE(jb.has_value());

    for (std::uint64_t s = 0; s < 6; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 1));
    }
    std::vector<std::byte> out(kFrameBytes);
    (*jb)->pull(out); // play=1，highest=5

    // 第一个远超前帧进入正常占用路径，作为 live-edge 观测被保留；
    // 因为缺口已跨越接收窗口，延迟请求应立即被应用。
    ASSERT_TRUE(push_frame(**jb, 1000, 1));
    for (int i = 0; i < 2 && (*jb)->reanchor_count() == 0; ++i) {
        (*jb)->pull(out);
    }
    ASSERT_EQ((*jb)->reanchor_count(), 1u);
    EXPECT_EQ((*jb)->last_reanchor_sequence(), 1000u);

    // Hold 期间触发帧仍是当前槽；第二个远超前帧落在同一槽会被拒绝，
    // 但它的请求必须存留下来并脱离 Hold。
    ASSERT_TRUE(push_frame(**jb, 1001, 1));
    ASSERT_TRUE(push_frame(**jb, 1002, 1));
    EXPECT_FALSE(push_frame(**jb, 1030, 1));

    for (int i = 0; i < 20 && (*jb)->reanchor_count() < 2; ++i) {
        (*jb)->pull(out);
    }
    EXPECT_EQ((*jb)->reanchor_count(), 2u);
    EXPECT_EQ((*jb)->last_reanchor_sequence(), 1030u);
}

TEST(JitterBufferBoundaryTest, PreStartFarAheadReanchors)
{
    auto jb = JitterBuffer::create(make_config(30, 1));
    ASSERT_TRUE(jb.has_value());

    ASSERT_TRUE(push_frame(**jb, 0, 1));
    ASSERT_TRUE(push_frame(**jb, 100, 1));

    std::vector<std::byte> out(kFrameBytes);
    (*jb)->pull(out);
    EXPECT_EQ((*jb)->reanchor_count(), 1u);
    EXPECT_EQ((*jb)->last_reanchor_sequence(), 100u);
}

TEST(JitterBufferBoundaryTest, RejectsAbsurdReanchorJump)
{
    auto jb = JitterBuffer::create(make_config(30, 1));
    ASSERT_TRUE(jb.has_value());

    for (std::uint64_t seq = 0; seq < 18; ++seq) {
        ASSERT_TRUE(push_frame(**jb, seq, 1));
    }
    std::vector<std::byte> out(kFrameBytes);
    (*jb)->pull(out);

    EXPECT_FALSE(push_frame(**jb, 1'000'002, 1));
    EXPECT_EQ((*jb)->reanchor_sanity_rejections(), 1u);
    EXPECT_EQ((*jb)->reanchor_count(), 0u);
}

TEST(JitterBufferBoundaryTest, SanityJumpLimitIsScaledByFrameCount)
{
    // JB_MAX_REANCHOR_JUMP_FRAMES 的单位是**采样帧**，而 push 的时序跨度是槽。
    // frame_count=180 时上限槽数 = 100'000 / 180 ≈ 555。若误把槽当帧直接比较，
    // 护栏会放宽 180 倍（允许约 375 秒的时间线跳变而不是约 2.1 秒）。
    // 上面的 RejectsAbsurdReanchorJump 用 frame_count=1，换算前后等价，
    // 覆盖不到这一点；本测试锁定换算关系。
    constexpr std::uint32_t kFrames = 180;
    auto jb = JitterBuffer::create(make_config(30, kFrames));
    ASSERT_TRUE(jb.has_value());

    for (std::uint64_t seq = 0; seq < 18; ++seq) {
        ASSERT_TRUE(push_frame(**jb, seq, kFrames));
    }
    std::vector<std::byte> out(kFrameBytes);
    (*jb)->pull(out);

    // 1'000'000 槽 × 180 帧 = 1.8e8 采样帧，远超 100'000 -> 判为荒谬并拒绝。
    EXPECT_FALSE(push_frame(**jb, 1'000'000, kFrames));
    EXPECT_EQ((*jb)->reanchor_sanity_rejections(), 1u);
    EXPECT_EQ((*jb)->reanchor_count(), 0u);
}

TEST(JitterBufferBoundaryTest, SequentialOverflowDoesNotRequestReanchor)
{
    // ring 满后顺序溢出（s 仅比 highest 略大 1~3）不应触发远超前 reanchor：
    // 这是正常满窗，交由 deadline-high DROP 兜底；只有缺口 >= MIN_GAP(4)
    // 才视为时间线断裂，避免设备切换/突发收包时误触发 reanchor 风暴。
    auto jb = JitterBuffer::create(make_config(4, 1)); // N=4
    ASSERT_TRUE(jb.has_value());

    for (std::uint64_t s = 0; s < 4; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 1));
    }
    pull_fills(**jb, 1, 1); // 锚定并消费后 play=2, highest=3

    ASSERT_TRUE(push_frame(**jb, 4, 1)); // 槽 0，highest=4
    ASSERT_TRUE(push_frame(**jb, 5, 1)); // 槽 1，highest=5（ring 满，play=2）

    // 缺口 1/2/3 < config::JB_REANCHOR_MIN_GAP_SLOTS(4)：顺序溢出，不 reanchor。
    EXPECT_FALSE(push_frame(**jb, 6, 1)); // s - highest = 1
    EXPECT_FALSE(push_frame(**jb, 7, 1)); // s - highest = 2
    EXPECT_FALSE(push_frame(**jb, 8, 1)); // s - highest = 3
    EXPECT_EQ((*jb)->reanchor_requests(), 0u);

    // 缺口 4 >= MIN_GAP：真正的断裂，触发 reanchor 请求。
    EXPECT_FALSE(push_frame(**jb, 9, 1)); // s - highest = 4
    EXPECT_EQ((*jb)->reanchor_requests(), 1u);
}

TEST(JitterBufferBoundaryTest, ReanchorClampsPlayheadToHighest)
{
    // 远超前触发帧通常无法落盘（槽冲突 busy 拒绝），sequence 会高于 highest。
    // apply_reanchor 必须把 play clamp 到 highest，而不是越过活边——否则
    // play > highest 造成静音洞并触发 hold_until_target 的自持循环。
    auto cfg = make_config(4, 1);
    cfg.warning_low = 0.40;
    cfg.normal_low = 0.55;
    cfg.target = 0.75;
    cfg.normal_high = 0.85;
    cfg.warning_high = 0.95;
    auto jb = JitterBuffer::create(cfg);
    ASSERT_TRUE(jb.has_value());

    ASSERT_TRUE(push_frame(**jb, 0, 1));
    ASSERT_TRUE(push_frame(**jb, 1, 1));
    ASSERT_TRUE(push_frame(**jb, 2, 1));
    pull_fills(**jb, 2, 1); // play=2, highest=2（play 停在活边）

    // 触发帧 10 落在槽 2（被 2 占用）→ busy 拒绝，但请求保留。
    EXPECT_FALSE(push_frame(**jb, 10, 1));

    std::vector<std::byte> out(kFrameBytes);
    (*jb)->pull(out); // 应用 reanchor

    EXPECT_EQ((*jb)->reanchor_count(), 1u);
    EXPECT_EQ((*jb)->last_reanchor_sequence(), 10u);
    // clamp 后 play == highest == 2 → lead=1（water=0.25）；
    // 若未 clamp，play=10 > highest → lead=0（water=0）。
    EXPECT_DOUBLE_EQ((*jb)->water_level(), 1.0 / 4.0);
}

TEST(JitterBufferBoundaryTest, CarryOverShortSwitchGapPlaysBufferedFramesSeamlessly)
{
    // 设备切换的「结转」语义：切换间隙 consumer 暂停（旧流已 stop、新流未就绪），
    // producer 继续 push。间隙足够短（lead 仍 <= normal_high）时，恢复后应无缝
    // 播出缓冲帧——不 reanchor、不 DROP、play_seq 连续。
    auto jb = JitterBuffer::create(make_config(30, 1)); // N=30, startup=15, target=18
    ASSERT_TRUE(jb.has_value());

    // 建立播放时间线：18 帧 >= startup，锚定后消费 seq 0 → play=1, lead=17。
    for (std::uint64_t s = 0; s <= 17; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 1));
    }
    EXPECT_EQ(pull_fills(**jb, 1, 1), std::vector<std::uint8_t> { 1 }); // seq 0

    // 切换间隙：consumer 暂停，producer 继续推 5 帧（seq 18..22）。
    for (std::uint64_t s = 18; s <= 22; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 1));
    }
    EXPECT_DOUBLE_EQ((*jb)->water_level(), 22.0 / 30.0); // lead=22 <= normal_high(24)

    // 恢复消费：连续播出 seq 1..5，无静音、无跳过、无 reanchor。
    EXPECT_EQ(pull_fills(**jb, 1, 5),
        (std::vector<std::uint8_t> { 2, 3, 4, 5, 6 }));
    EXPECT_EQ((*jb)->reanchor_requests(), 0u);
    EXPECT_EQ((*jb)->reanchor_count(), 0u);
    EXPECT_EQ((*jb)->drop_episodes(), 0u);
}

TEST(JitterBufferBoundaryTest, CarryOverLongSwitchGapSingleSafeReanchorNoStorm)
{
    // 长切换间隙：producer 持续 push 把 ring 填满后继续顺序溢出（gap 超过
    // MIN_GAP(4)）。此时已非「ring 满」而是「consumer 落后整整一窗」，应触发
    // reanchor——但必须只有一次、且 clamp 到活边 highest（绝不越过它造成静音洞
    // 与自持风暴）。这是设备切换风暴 bug 的回归护栏。
    auto jb = JitterBuffer::create(make_config(30, 1)); // N=30, target=18
    ASSERT_TRUE(jb.has_value());

    for (std::uint64_t s = 0; s <= 17; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 1));
    }
    EXPECT_EQ(pull_fills(**jb, 1, 1), std::vector<std::uint8_t> { 1 }); // play=1, lead=17

    // 间隙：填满 ring（18..30）后继续顺序溢出（31..47 逐包 busy 拒绝）。
    for (std::uint64_t s = 18; s <= 30; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 1));
    }
    for (std::uint64_t s = 31; s <= 47; ++s) {
        EXPECT_FALSE(push_frame(**jb, s, 1));
    }

    // 恢复消费：应用唯一一次 reanchor，clamp 到活边 highest=30（非触发帧 47）。
    std::vector<std::byte> out(kFrameBytes);
    (*jb)->pull(out);
    EXPECT_EQ((*jb)->reanchor_count(), 1u);
    EXPECT_EQ((*jb)->last_reanchor_sequence(), 47u); // 诊断仍记录原始触发帧
    EXPECT_DOUBLE_EQ((*jb)->water_level(), 1.0 / 30.0); // play=highest=30 → lead=1

    // hold 预卷期间持续拉取，reanchor 次数不增长（无自持风暴）。
    for (int i = 0; i < 10; ++i) {
        (*jb)->pull(out);
    }
    EXPECT_EQ((*jb)->reanchor_count(), 1u);

    // 补帧到 target 后脱离 hold，从新锚点连续恢复播放。
    for (std::uint64_t s = 31; s <= 47; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 1));
    }
    EXPECT_EQ(pull_fills(**jb, 1, 2),
        (std::vector<std::uint8_t> { 31, 32 })); // seq 30, 31 连续
}

TEST(JitterBufferBoundaryTest, RejectsUnalignedPullOutput)
{
    auto jb = JitterBuffer::create(make_config(4, 1));
    ASSERT_TRUE(jb.has_value());

    std::vector<std::byte> out(5, std::byte { 0x7f });
    const auto r = (*jb)->pull(out);
    EXPECT_EQ(r.frames_filled, 0u);
    EXPECT_EQ(out[4], std::byte { 0x7f });
}

TEST(JitterBufferBoundaryTest, PullAfterFullDrainDoesNotSilenceFreshSlotAtPlayhead)
{
    // 回归（underrun 恢复静默饿死）：完全排空后 play_seq 越过 highest，
    // pull 走 p > highest 静音守卫——该路径曾不刷新 current_slot_ready_，
    // 残留 false 会把随后恰好落在 play_seq 的新 READY 槽误判为静音并
    // advance 跳过；producer 与 pull 形成 1:1 步进时每帧都被跳过，
    // 播放头在静音中前行、真实数据全部丢失（有时恢复、不稳定）。
    auto jb = JitterBuffer::create(make_config(10, 4));
    ASSERT_TRUE(jb.has_value());

    // 填到 startup（50% × 10 = 5 槽）锚定，然后完全排空（含 FILL 重播）。
    for (std::uint64_t s = 0; s < 5; ++s) {
        ASSERT_TRUE(push_frame(**jb, s, 4));
    }
    (void)pull_fills(**jb, 4, 30);
    ASSERT_EQ((*jb)->used_slots(), 0u) << "buffer must be fully drained (play > highest)";

    // 新帧恰好在 play_seq 落盘：下一次 pull 必须输出真实数据而非静音。
    ASSERT_TRUE(push_frame(**jb, 5, 4));
    const auto fills = pull_fills(**jb, 4, 1);
    ASSERT_EQ(fills.size(), 4u);
    EXPECT_EQ(fills[0], static_cast<std::uint8_t>((5 + 1) & 0xFF))
        << "fresh frame landed at playhead after full drain must not be silenced";
}

} // namespace

TEST(JitterBufferBoundaryTest, LowTargetKeepsAnAbsoluteHighMargin)
{
    // 低 target 下比例带只有 1 槽余量（target=3 -> normal_high=4），而一个 10ms
    // capture block 天然把 lead 推高 ~3 槽：控制器会追着每个突发裁剪。实测
    // 25s 内 86 次 DROP 决策、95 槽音频被跳过。这里钉住"绝对余量"这条规则。
    // 双侧绝对余量现在是**显式开启**的（Runtime 在自适应会话里设）；单测要用它就得自己开。
    auto config = make_config(30, 175);
    config.band_margin_ms = aqua::config::JB_BAND_MARGIN_MS;
    auto jb = JitterBuffer::create(config);
    ASSERT_TRUE(jb.has_value());

    (*jb)->set_target_slots(3);
    const auto low = (*jb)->bands();
    EXPECT_GE(low.normal_high, 5u) << "target=3 时 normal_high 至少 5（留 2 槽余量）";
    // 低侧同样有余量，但必须严格低于 target（否则 FILL 不收敛）且不低于 2 槽。
    EXPECT_LT(low.normal_low, 3u);
    EXPECT_GE(low.normal_low, 1u);
    EXPECT_LT(low.warning_low, low.normal_low + 1u);
    EXPECT_GE(low.warning_high, 6u);
    EXPECT_GT(low.normal_high, 3u);
    EXPECT_GT(low.warning_high, low.normal_high);

    // 高 target 下比例带本来就更宽，绝对余量不得改变行为。
    (*jb)->set_target_slots(18);
    const auto high = (*jb)->bands();
    EXPECT_EQ(high.normal_high, 24u);
    EXPECT_EQ(high.warning_high, 27u);
}

// 端到端延迟的客户端侧分量：playout_age = now - arrival（"到达 → 开播"的等待）。
// 时间由调用方显式给出（JB 自己不取时间），所以这条用例完全确定。
// 不断言"第几次 pull 开始播"——那是 pre-roll 的策略；这里只断言不变量：
// 一旦某次 pull 真的开始播放，它报出的年龄必须等于 now 减去该槽的到达时刻。
TEST(JitterBufferBoundaryTest, PlayoutAgeIsMeasuredFromArrival)
{
    auto config = make_config(8, 480); // F=480 → 1 槽 = 10ms
    config.startup_level = 0.05; // 1 槽即锚定（0 会被配置校验拒绝）
    auto jb = JitterBuffer::create(config);
    ASSERT_TRUE(jb.has_value());

    const std::uint32_t fps = 480;
    std::vector<std::byte> data(static_cast<std::size_t>(fps) * kFrameBytes, std::byte { 1 });
    const std::span<const std::byte> payload(data);
    std::vector<std::byte> out(static_cast<std::size_t>(fps) * kFrameBytes);

    // 4 个包**同一时刻**（1000ms）到达：这样无论 pre-roll 锚定到哪一槽，
    // 它报出的年龄都必须等于 now - 1000ms。
    for (std::uint64_t seq = 0; seq < 4; ++seq) {
        ASSERT_TRUE((*jb)->push(AudioFrame { seq, fps, payload }, 1000000000ull));
    }

    // 每 1ms 拉一次，找到第一次真正播放（age != 0）的那一拍。
    std::uint64_t measured = 0;
    std::uint64_t measured_now = 0;
    for (std::uint64_t offset_ms = 1; offset_ms <= 40 && measured == 0; ++offset_ms) {
        const std::uint64_t now = 1000000000ull + offset_ms * 1000000ull;
        const auto age = (*jb)->pull(out, now).playout_age_ns;
        if (age != 0) {
            measured = age;
            measured_now = now;
        }
    }
    ASSERT_NE(measured, 0ull) << "40ms 内应当开始播放（pre-roll 最多等 startup_slots）";
    EXPECT_EQ(measured, measured_now - 1000000000ull);

    // 不传 now：不测量（既有调用方行为不变）。
    ASSERT_TRUE((*jb)->push(AudioFrame { 4, fps, payload }, 1100000000ull));
    EXPECT_EQ((*jb)->pull(out).playout_age_ns, 0ull);
}