// 播放止血回归与边界：前向重锚、目标钳制、丢包事件与高水位。
//
// 锁死链：乱序 → gap_events → loss 快攻 T+1 → T 顶 cap−2 → 前向余量 2 槽 <
// 采集突发 → 首个 OOW → H 冻结 → A 漂移 → DropToTarget 锚 H−T → 100% OOW 自激。
// 修复拆掉触发器（删快攻 + T_max=cap−headroom），并以几何兜底（前向重锚）与
// bl_ewma 高水位观测收口。本文件先红后绿：旧 clamp/旧判据下 1/4/5/6/7/钩子必失败。
//
// 几何：F=96 帧（2ms 槽）、cap=55、PCM f32 单声道。u64 exact-media 路径。

#include "aqua/audio/playback/playout/playout_controller.h"

#include "aqua/audio/playback/playout/playout_policy.h"
#include "aqua/audio/playback/playout/packet_store.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

using aqua::audio::AudioEncoding;
using aqua::audio::DropReason;
using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;
using aqua::audio::PlayoutReanchorReason;
using aqua::audio::PlayoutState;

namespace {

constexpr std::uint32_t kF = 96;  // 2 ms 槽
constexpr std::uint32_t kFB = 4;  // f32 单声道
constexpr std::uint32_t kCap = 55;
constexpr std::uint64_t kSecond = 1'000'000'000ull;

std::vector<std::byte> stopgap_payload(std::uint64_t s)
{
    return std::vector<std::byte>(static_cast<std::size_t>(kF) * kFB,
        static_cast<std::byte>((s + 1) & 0xFF));
}

// restart_gap_ms 拉大：隔离渲染断流重锚，drop/hold 判据不被设备空档逻辑干扰。
std::unique_ptr<PlayoutController> make_stopgap_controller(double target_ms, double fill_ms = 0.0)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = target_ms;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = fill_ms;
    policy.late_reanchor_ms = 100.0;
    policy.restart_gap_ms = 10000;
    auto created = PlayoutController::create(kCap, kF, kFB, std::byte { 0 }, policy,
        AudioEncoding::PCM_F32LE);
    EXPECT_TRUE(created.has_value());
    return created.has_value() ? std::move(*created) : nullptr;
}

void push_stopgap_packet(PlayoutController& c, std::uint64_t s, std::uint64_t arr)
{
    const auto mf = s * kF;
    EXPECT_EQ(c.push(s, mf, static_cast<std::uint32_t>(mf), 0x1u,
                  aqua::net::kRtpPayloadTypePcm, stopgap_payload(s), arr),
        aqua::net::PacketStorePushResult::Accepted)
        << "seq=" << s;
}

std::vector<std::byte> one_slot()
{
    return std::vector<std::byte>(static_cast<std::size_t>(kF) * kFB);
}

// 连续 n 次、间隔 5 s 的慢评估。
void evaluate(PlayoutController& c, std::uint64_t& now, double tail_ms, int times)
{
    for (int i = 0; i < times; ++i) {
        now += 5 * kSecond;
        c.update_target({ tail_ms, 0.0, 0, -1.0 }, now);
    }
}

} // namespace

// 硬回归 1：H 冻结、A−H>cap−T 时，drop 落点必须是 A_frames−T_frames（绕过
// H clamp），re-prefill 后新包入窗、media 前进、epoch 有界。旧 clamp 把落点压回 H−T
// （甚至回拨播放头）→ 后续包永远 OOW → 本测试在旧代码下必失败。
TEST(PlayoutStopgapTest, ForwardReanchorUsesArrivalHeadAndBypassesHClamp)
{
    auto c = make_stopgap_controller(106.0); // T = cap−2 = 53 槽（锁死几何）
    ASSERT_NE(c, nullptr);
    for (std::uint64_t s = 0; s <= 54; ++s) {
        push_stopgap_packet(*c, s, s + 1); // H = 55×96 = 5280
    }
    auto out = one_slot();
    (void)c->pull(out, 0); // 开播跳 P=H−T=192，消费 96 → P=288
    for (int i = 0; i < 52; ++i) {
        (void)c->pull(out, 0); // 抽干到 P=H=5280（frontier_empty）
    }
    ASSERT_EQ(c->playhead_media(), 5280u);
    const auto epoch0 = c->epoch();
    // 远前方包越窗：A=200 槽，A_frames=19200 > H+(cap−T)×F = 5280+192 = 5472。
    EXPECT_EQ(c->push(200ull, 19200ull, 19200u, 0x1u, aqua::net::kRtpPayloadTypePcm,
                  stopgap_payload(200), 200),
        aqua::net::PacketStorePushResult::OutOfWindow);
    EXPECT_EQ(c->frontier(), 200u);
    std::vector<std::byte> empty;
    const auto r = c->pull(empty, 0);
    EXPECT_EQ(r.state, PlayoutState::DropToTarget);
    EXPECT_EQ(c->drop_events(), 1u);
    EXPECT_EQ(c->reanchor_count(), 0u) << "drop 与网络缺口重锚分开计数";
    // 前向重锚落点 = A_frames − T_frames = 19200 − 5088 = 14112（k=147），不是 H−T=192。
    EXPECT_EQ(c->playhead_media(), 14112u) << "前向重锚必须锚到达头 A−T，绕过 H clamp";
    EXPECT_EQ(c->play_sequence(), 147u);
    EXPECT_EQ(c->last_drop_reason(), DropReason::ForwardReanchor);
    EXPECT_EQ(c->forward_reanchors(), 1u);
    EXPECT_EQ(c->epoch(), epoch0 + 1) << "真跳变 epoch++（一次，不是自激周期）";
    // 不变式：floor+cap = 147+55 = 202 > A=200 → A 入窗；后续包随消费滑窗入窗。
    EXPECT_EQ(c->push(200ull, 19200ull, 19200u, 0x1u, aqua::net::kRtpPayloadTypePcm,
                  stopgap_payload(200), 201),
        aqua::net::PacketStorePushResult::Accepted)
        << "锁死解除：原 OOW 包必须入窗";
    // re-prefill：H_new=19296，BL=H_new−P=5184=54 槽 ≥ T=53 → 本拍即开播
    // P=H_new−T=14208（!started_ 路径，不 fast_start）。落点在洞内（148..199 从未
    // 到达，真丢音频）：先按拍消费洞（静音），P 到达 A=200 后出真实音频。
    const auto r2 = c->pull(out, 0);
    EXPECT_FALSE(r2.fast_start) << "forward 后 re-prefill 开播，不 fast_start";
    bool audible = false;
    for (int i = 0; i < 60 && !audible; ++i) {
        audible = c->pull(out, 0).silence_frames == 0;
    }
    EXPECT_TRUE(audible) << "re-prefill 后必须有界拍内出声（P 追上 A）";
    EXPECT_GT(c->playhead_media(), 14112u) << "media 前进（有到达即前进）";
    // 到达/消费同步推进（真实流形态）：窗随 floor 滑动，201..260 全部入窗。
    for (std::uint64_t s = 201; s <= 260; ++s) {
        push_stopgap_packet(*c, s, s + 1);
        (void)c->pull(out, 0);
    }
    const auto epoch1 = c->epoch();
    for (int i = 0; i < 10; ++i) {
        push_stopgap_packet(*c, 261 + static_cast<std::uint64_t>(i), 300 + static_cast<std::uint64_t>(i));
        (void)c->pull(out, 0);
    }
    EXPECT_EQ(c->epoch(), epoch1) << "epoch 有界：无周期性自增（不自激）";
    EXPECT_EQ(c->drop_events(), 1u) << "恢复后不再 drop";
}

// 场景 2：锁死几何表征——T=cap−2 时窗上界恰贴 H，5 包采集突发第 3+ 包 OOW、H 冻结、
// A（extended）继续前进。store 层不变式（改动前后都必须成立）。
TEST(PlayoutStopgapTest, StoreWindowAtTEqualsCapMinusTwoRejectsBurst)
{
    auto store = aqua::net::PacketStore::create(kCap);
    ASSERT_TRUE(store.has_value());
    auto& st = **store;
    std::uint64_t ext = 0;
    for (std::uint64_t s = 0; s <= 54; ++s) {
        ASSERT_EQ(st.push_u64(s, s * kF, stopgap_payload(s), aqua::net::kRtpPayloadTypePcm,
                      s + 1, ext),
            aqua::net::PacketStorePushResult::Accepted);
    }
    // 播放 floor 钉在 P=H−T 槽（T=53 → floor=2）：窗 [2, 57)，上界 57 槽 == H。
    st.reanchor_play_floor_to(2);
    EXPECT_TRUE(st.have_play_floor());
    EXPECT_EQ(st.play_floor(), 2u);
    // 5 包突发：前 2 包（余量 cap−T=2）入窗，第 3+ 包 OOW。
    EXPECT_EQ(st.push_u64(55, 55 * kF, stopgap_payload(55), aqua::net::kRtpPayloadTypePcm, 60, ext),
        aqua::net::PacketStorePushResult::Accepted);
    EXPECT_EQ(st.push_u64(56, 56 * kF, stopgap_payload(56), aqua::net::kRtpPayloadTypePcm, 61, ext),
        aqua::net::PacketStorePushResult::Accepted);
    for (std::uint64_t s = 57; s <= 59; ++s) {
        EXPECT_EQ(st.push_u64(s, s * kF, stopgap_payload(s), aqua::net::kRtpPayloadTypePcm,
                      62 + s, ext),
            aqua::net::PacketStorePushResult::OutOfWindow)
            << "seq=" << s;
        EXPECT_EQ(ext, s) << "A（extended）继续前进";
    }
    // H 冻结：OOW 不推进 exact media 前沿（停在最后一个被接受包）。
    EXPECT_EQ(st.media_frontier(), 56u * kF);
}

// 场景 3：前向重锚只在 frontier_empty 且 A 不可达时前跳。有内容（高水位 drop）→ 正常
// H−T；真断流 A≈H → 退化旧 H−T。两种情况都不得计 forward_reanchors。
TEST(PlayoutStopgapTest, ForwardReanchorOnlyWhenFrontierEmptyAndUnreachable)
{
    // (a) store 有健康内容（H>P）：高水位 drop 走正常 H−T，不前跳。
    {
        auto c = make_stopgap_controller(12.0); // T=6 槽
        ASSERT_NE(c, nullptr);
        for (std::uint64_t s = 0; s <= 11; ++s) {
            push_stopgap_packet(*c, s, s + 1);
        }
        auto out = one_slot();
        (void)c->pull(out, kSecond); // P=672，H=1152
        for (std::uint64_t s = 12; s <= 40; ++s) {
            push_stopgap_packet(*c, s, 100 + s); // H=3936，BL=3264（68ms）
        }
        c->note_bl_ewma_ms(68.0);
        (void)c->pull(out, kSecond + 100'000'000ull); // 高水位第 1 拍
        c->note_bl_ewma_ms(68.0);
        std::vector<std::byte> empty;
        (void)c->pull(empty, kSecond + 200'000'000ull); // 第 2 拍 → drop
        EXPECT_EQ(c->state(), PlayoutState::DropToTarget);
        EXPECT_EQ(c->playhead_media(), 3936u - 576u) << "有内容 → 正常 H−T，不前跳";
        EXPECT_EQ(c->forward_reanchors(), 0u);
        EXPECT_EQ(c->last_drop_reason(), DropReason::HighWater);
    }
    // (b) 真断流：A≈H（谓词假），目标区间无隐藏 Ready 槽 → hold 超时 drop 落 H−T。
    {
        auto c = make_stopgap_controller(12.0);
        ASSERT_NE(c, nullptr);
        for (std::uint64_t s = 0; s <= 11; ++s) {
            push_stopgap_packet(*c, s, s + 1);
        }
        auto out = one_slot();
        for (int i = 0; i < 6; ++i) {
            (void)c->pull(out, 0); // 抽干 P=H=1152
        }
        ASSERT_EQ(c->playhead_media(), 1152u);
        bool dropped = false;
        for (int i = 0; i < 60 && !dropped; ++i) {
            const auto r = c->pull(out, 0);
            dropped = r.state == PlayoutState::DropToTarget;
        }
        EXPECT_TRUE(dropped);
        EXPECT_EQ(c->playhead_media(), 1152u - 576u) << "A≈H → 退化旧 H−T";
        EXPECT_EQ(c->forward_reanchors(), 0u);
        EXPECT_EQ(c->last_drop_reason(), DropReason::HoldTimeout);
    }
}

// 场景 4：前跳后 started_=false re-prefill（不 fast_start）：第一拍 holding/静音，
// 新包攒够 T 后以 P=H_new−T 开播、出声。
TEST(PlayoutStopgapTest, ForwardReanchorRePrefillsBeforePlaying)
{
    auto c = make_stopgap_controller(12.0); // T=6 槽=576 帧
    ASSERT_NE(c, nullptr);
    for (std::uint64_t s = 0; s <= 11; ++s) {
        push_stopgap_packet(*c, s, s + 1); // H=1152
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kFB * 12);
    (void)c->pull(out, 0); // 开播跳 P=576，消费 12 槽 → P=1728（抽干越前沿）
    ASSERT_GT(c->playhead_media(), 1152u);
    EXPECT_EQ(c->push(100ull, 9600ull, 9600u, 0x1u, aqua::net::kRtpPayloadTypePcm,
                  stopgap_payload(100), 100),
        aqua::net::PacketStorePushResult::OutOfWindow);
    std::vector<std::byte> empty;
    const auto r = c->pull(empty, 0); // 前向重锚：p_target=9600−576=9024
    EXPECT_EQ(r.state, PlayoutState::DropToTarget);
    EXPECT_FALSE(r.fast_start) << "前跳必须 re-prefill，不 fast_start";
    EXPECT_GT(r.drop_frames, 0u);
    EXPECT_EQ(c->playhead_media(), 9024u);
    EXPECT_EQ(c->last_drop_reason(), DropReason::ForwardReanchor);
    // 无新包：prefill 不足 → holding，P 不动。
    auto slot = one_slot();
    const auto r2 = c->pull(slot, 0);
    EXPECT_TRUE(r2.holding) << "前跳后第一拍必须 re-prefill（不立即开播）";
    EXPECT_EQ(r2.state, PlayoutState::Prebuffer);
    EXPECT_EQ(c->playhead_media(), 9024u);
    // 新包到达攒够 T → P=H_new−T 开播，出真实音频。
    for (std::uint64_t s = 100; s <= 105; ++s) {
        push_stopgap_packet(*c, s, 200 + s); // H_new=10176
    }
    const auto r3 = c->pull(slot, 0);
    EXPECT_FALSE(r3.holding);
    EXPECT_EQ(r3.silence_frames, 0u) << "re-prefill 后出声";
    EXPECT_EQ(c->playhead_media(), 10176u - 576u + kF) << "开播 P=H_new−T，消费一槽";
    EXPECT_EQ(c->start_lead_frames(), 576u) << "开播深度 == T（不 fast_start）";
}

TEST(PlayoutStopgapTest, ForwardReanchorRePrefillUsesCurrentAdaptiveTarget)
{
    auto c = make_stopgap_controller(12.0); // 初始 6 槽
    ASSERT_NE(c, nullptr);
    push_stopgap_packet(*c, 0, 1);
    std::uint64_t now = kSecond;
    evaluate(*c, now, 500.0, 1);
    const auto current_target = c->target_slots();
    ASSERT_GT(current_target, 6u);

    for (std::uint64_t s = 1; s < current_target; ++s) {
        push_stopgap_packet(*c, s, 2 + s);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kFB * current_target);
    (void)c->pull(out, 0);
    ASSERT_GE(c->playhead_media(), static_cast<std::uint64_t>(current_target) * kF);

    constexpr std::uint64_t kResumeSeq = 1000;
    constexpr std::uint64_t kResumeMedia = kResumeSeq * kF;
    EXPECT_EQ(c->push(kResumeSeq, kResumeMedia, static_cast<std::uint32_t>(kResumeMedia),
                  0x1u, aqua::net::kRtpPayloadTypePcm, stopgap_payload(kResumeSeq), 100),
        aqua::net::PacketStorePushResult::OutOfWindow);
    std::vector<std::byte> empty;
    const auto dropped = c->pull(empty, 0);
    ASSERT_EQ(dropped.state, PlayoutState::DropToTarget);
    ASSERT_EQ(c->last_drop_reason(), DropReason::ForwardReanchor);
    ASSERT_EQ(c->playhead_media(), kResumeMedia - static_cast<std::uint64_t>(current_target) * kF);

    for (std::uint64_t s = kResumeSeq; s < kResumeSeq + current_target; ++s) {
        push_stopgap_packet(*c, s, 200 + s);
    }
    auto slot = one_slot();
    const auto resumed = c->pull(slot, 0);
    EXPECT_FALSE(resumed.holding);
    EXPECT_EQ(resumed.silence_frames, 0u);
    EXPECT_EQ(c->start_lead_frames(), static_cast<std::uint64_t>(current_target) * kF);
    EXPECT_EQ(c->playhead_media(), kResumeMedia + kF);
}

// 场景 5：u64 T_max = cap − headroom = 45 槽（90ms）。tail/stall 再高也钳在 45；
// floor 优先于 T_max（hi=max(lo,hi)）。旧 hi=cap−2=53 → 本测试旧代码下必失败。
TEST(PlayoutStopgapTest, TargetMaxClampsToCapacityMinusHeadroom)
{
    PlayoutPolicyConfig cfg;
    // 第 5 参语义 = max_target_ms：45 槽×2ms=90。
    EXPECT_DOUBLE_EQ(cfg.target_ms_for(10'000.0, 0.0, 10.0, 2.0, 90.0, 11.0), 90.0);
    EXPECT_DOUBLE_EQ(cfg.target_ms_for(0.0, 0.0, 10.0, 2.0, 90.0, 100.0), 100.0)
        << "effective_floor 优先于 T_max（hi=max(lo,hi)）";

    auto c = make_stopgap_controller(12.0);
    ASSERT_NE(c, nullptr);
    push_stopgap_packet(*c, 0, 1); // 首个 u64 包 → has_u64_media
    ASSERT_TRUE(c->has_u64_media());
    EXPECT_EQ(c->max_target_slots(), 45u);
    EXPECT_EQ(c->target_headroom_slots(), 10u);
    std::uint64_t now = kSecond;
    evaluate(*c, now, 500.0, 120); // 一定顶到上限
    EXPECT_EQ(c->target_slots(), 45u) << "T_max = cap − headroom = 45（不是旧 53）";
}

// 场景 6：删 loss 快攻——loss_events++ 不再抬 T（T 是 jitter buffer，不是丢包计数器）；
// tail 涨仍经慢评估抬 T。旧快攻下第一次 update_target 就 +1 → 必失败。
TEST(PlayoutStopgapTest, LossEventsDoNotRaiseTarget)
{
    auto c = make_stopgap_controller(12.0); // T=6 槽
    ASSERT_NE(c, nullptr);
    std::uint64_t now = kSecond;
    c->update_target({ 0.0, 0.0, 0, -1.0 }, now); // prime 慢评估时钟
    const auto tc = c->target_changes();
    const auto t0 = c->target_slots();
    c->update_target({ 0.0, 0.0, 3, -1.0 }, now + 1'000'000ull); // 3 次丢包
    EXPECT_EQ(c->target_slots(), t0) << "loss_events 不得抬 T（触发器已拆）";
    EXPECT_EQ(c->target_changes(), tc);
    c->update_target({ 0.0, 0.0, 3, -1.0 }, now + 2'000'000ull);
    EXPECT_EQ(c->target_slots(), t0);
    // tail 涨 → 慢评估照常抬 T（控制律本体不动）。
    c->update_target({ 40.0, 0.0, 3, -1.0 }, now + 5 * kSecond);
    c->update_target({ 40.0, 0.0, 3, -1.0 }, now + 10 * kSecond);
    EXPECT_EQ(c->target_slots(), t0 + 1) << "tail 涨仍经 2 票确认抬 T";
}

// 场景 7：高水位用 bl_ewma——T 阶跃/5 槽突发（raw BL 冲高但 ewma 平滑）不 drop；
// 持续积压（ewma 持续 > T+10ms）2 拍 drop。旧 raw BL 判据在突发段就误 drop → 必失败。
TEST(PlayoutStopgapTest, HighWaterUsesBlEwmaAndIgnoresBurst)
{
    auto c = make_stopgap_controller(12.0); // T=6 槽=12ms；high_water = T + max(10ms, p99) = 22ms
    ASSERT_NE(c, nullptr);
    for (std::uint64_t s = 0; s <= 11; ++s) {
        push_stopgap_packet(*c, s, s + 1);
    }
    auto out = one_slot();
    (void)c->pull(out, kSecond); // P=672，H=1152，BL=10ms
    c->note_bl_ewma_ms(10.0);
    // 突发：9 槽积压 → raw BL=28ms > 22ms，但 ewma（τ=75ms）仍在 ~10.5ms。
    for (std::uint64_t s = 12; s <= 20; ++s) {
        push_stopgap_packet(*c, s, 100 + s); // H=2016
    }
    for (int i = 0; i < 4; ++i) {
        c->note_bl_ewma_ms(10.5);
        (void)c->pull(out, kSecond + static_cast<std::uint64_t>(i + 1) * 2'000'000ull);
    }
    EXPECT_EQ(c->drop_events(), 0u) << "突发被 ewma 滤掉，不得误 drop";
    // 持续积压：BL=32ms，ewma 收敛到 >22ms → 2 拍 drop。
    for (std::uint64_t s = 21; s <= 26; ++s) {
        push_stopgap_packet(*c, s, 200 + s); // H=2592，BL=1536 帧=32ms
    }
    c->note_bl_ewma_ms(28.0);
    (void)c->pull(out, kSecond + 100'000'000ull); // 第 1 拍（不 drop）
    EXPECT_EQ(c->drop_events(), 0u);
    c->note_bl_ewma_ms(32.0);
    std::vector<std::byte> empty;
    (void)c->pull(empty, kSecond + 200'000'000ull); // 第 2 拍 → drop
    EXPECT_EQ(c->drop_events(), 1u) << "持续积压仍在 2 拍内检出";
    EXPECT_EQ(c->last_drop_reason(), DropReason::HighWater);
    EXPECT_EQ(c->playhead_media(), 2592u - 576u) << "P=H−T";
    EXPECT_EQ(c->forward_reanchors(), 0u);
}

// 场景 8：store play_floor 只读访问器与 reanchor/消费同步；controller 转发可读。
TEST(PlayoutStopgapTest, PlayFloorAccessorMatchesReanchor)
{
    auto c = make_stopgap_controller(12.0);
    ASSERT_NE(c, nullptr);
    EXPECT_FALSE(c->have_play_floor());
    EXPECT_EQ(c->play_floor(), 0u);
    for (std::uint64_t s = 0; s <= 11; ++s) {
        push_stopgap_packet(*c, s, s + 1);
    }
    auto out = one_slot();
    (void)c->pull(out, 0); // 开播跳 floor=6，消费 k6 → floor=7
    EXPECT_TRUE(c->have_play_floor());
    EXPECT_EQ(c->play_floor(), 7u);
    EXPECT_EQ(c->play_floor(), c->play_sequence()) << "floor 与播放头槽同步";
    // 外部前向重锚 → floor 跟随落点。
    c->request_reanchor(30, PlayoutReanchorReason::TimestampJump);
    (void)c->pull(out, kSecond);
    EXPECT_EQ(c->play_floor(), 30u);
    EXPECT_EQ(c->play_sequence(), 30u);
}

// u16 路径 hi 逐位冻结 cap−2=53 槽，不走 u64 的 45。
TEST(PlayoutStopgapTest, U16TargetHiUnchanged)
{
    auto c = make_stopgap_controller(12.0);
    ASSERT_NE(c, nullptr);
    ASSERT_FALSE(c->has_u64_media()); // 全程 u16（无 u64 push）
    EXPECT_EQ(c->max_target_slots(), 53u);
    EXPECT_EQ(c->target_headroom_slots(), 2u);
    std::uint64_t now = kSecond;
    evaluate(*c, now, 500.0, 120);
    EXPECT_EQ(c->target_slots(), 53u) << "u16 hi = cap−2 = 53（与改动前逐位一致）";
}

// 强制 T 测试钩子——n=53 → T=53（钳到旧几何 cap−2，绕过 5s 评估门）；
// n>cap−2 钳到 53；set 0 → 恢复正常控制律。钩子未实现时必失败。
TEST(PlayoutStopgapTest, ForcedTargetTestHookCapsToOldGeometry)
{
    auto c = make_stopgap_controller(12.0);
    ASSERT_NE(c, nullptr);
    std::uint64_t now = kSecond;
    c->update_target({ 0.0, 0.0, 0, -1.0 }, now); // prime 评估时钟
    c->set_test_forced_target_slots(53);
    c->update_target({ 0.0, 0.0, 0, -1.0 }, now + 1'000'000ull); // 5s 门内也生效
    EXPECT_EQ(c->target_slots(), 53u) << "forced=53 → T=53（锁死复现几何）";
    c->set_test_forced_target_slots(80);
    c->update_target({ 0.0, 0.0, 0, -1.0 }, now + 2'000'000ull);
    EXPECT_EQ(c->target_slots(), 53u) << "钳到 cap−2=53（不是 T_max 45）";
    c->set_test_forced_target_slots(0);
    evaluate(*c, now, 0.0, 120); // 恢复慢评估：干净链路向地板回落
    EXPECT_LT(c->target_slots(), 53u) << "set 0 → 恢复正常控制律";
}
