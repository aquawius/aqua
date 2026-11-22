// stall 事件触发 target 评估的生产语义（u64 路径）。
//
// 几何：PCM F=96 @48k（2ms 槽），capacity 64 槽（128ms），初始 target 18ms =
// 9 槽。u64 漂移地板 = 400ppm×10s(4ms) + packet(2ms) + 名义 block(10ms) +
// margin(2ms) = 18ms，因此干净周期评估维持 9 槽；一次 45ms stall 的 desired =
// min(45,44)+10+2 = 56ms = 28 槽。涨帽 = 5ms/s×5s = 25ms = 1200 帧 = 12.5 槽：
// 9 槽(864 帧) 第一次评估 → 2064 帧 = 22 槽；1s 后再评估 → 2688 帧 = 28 槽。
//
// 断言口径：
//   * 事件触发复用**同一条**评估体，因此只能靠时间点/次数区分，不另建公式；
//   * 阈值 0 与 min_interval 0 都关闭事件触发；
//   * u16 冻结路径永不进入事件评估（计数恒 0，轨迹与关闭时逐拍一致）；
//   * 事件评估不推进 5s 网格相位（周期评估仍在原网格点发生）。
#include "aqua/audio/playback/playout/playout_controller.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <tuple>
#include <vector>

using aqua::audio::AudioEncoding;
using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;

namespace {

constexpr std::uint32_t kF = 96; // 2ms @48k
constexpr std::uint32_t kFrameBytes = 4;
constexpr std::uint32_t kCapacity = 64;
constexpr std::uint32_t kInitialSlots = 9; // 18ms = 漂移地板
constexpr double kPacketMs = 2.0;
constexpr std::uint64_t kSecond = 1'000'000'000ull;

std::unique_ptr<PlayoutController> make(double threshold_ms, double interval_ms)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = static_cast<double>(kInitialSlots) * kPacketMs;
    policy.target_floor_ms = 0.0; // 地板由漂移项合成（18ms）
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    policy.event_eval_stall_threshold_ms = threshold_ms;
    policy.event_eval_min_interval_ms = interval_ms;
    auto created = PlayoutController::create(kCapacity, kF, kFrameBytes, std::byte { 0 },
        policy, AudioEncoding::PCM_F32LE);
    EXPECT_TRUE(created.has_value());
    return created.has_value() ? std::move(*created) : nullptr;
}

// 一个 u64 exact-media 包：置位 has_u64_media()（事件门只服务 u64 路径）。
void enable_u64(PlayoutController& c)
{
    std::vector<std::byte> payload(static_cast<std::size_t>(kF) * kFrameBytes, std::byte { 1 });
    EXPECT_EQ(c.push(0ull, 0ull, 1000u, 0x1u, aqua::net::kRtpPayloadTypePcm, payload,
                  1'000'000ull),
        aqua::net::PacketStorePushResult::Accepted);
    EXPECT_TRUE(c.has_u64_media());
}

// u16 旧路径：不置位 has_u64_media()。
void enable_u16(PlayoutController& c)
{
    std::vector<std::byte> payload(static_cast<std::size_t>(kF) * kFrameBytes, std::byte { 1 });
    EXPECT_EQ(c.push(0, aqua::net::kRtpPayloadTypePcm, payload, 1'000'000ull),
        aqua::net::PacketStorePushResult::Accepted);
    EXPECT_FALSE(c.has_u64_media());
}

void eval(PlayoutController& c, std::uint64_t now_ns, double tail_ms, double stall_ms,
    std::uint64_t loss_events = 0)
{
    c.update_target({ tail_ms, stall_ms, loss_events, -1.0 }, now_ns);
}

constexpr std::uint64_t kSettleNs = 1 * kSecond; // 首个周期评估：建立 5s 网格相位
constexpr std::uint64_t kPeriodicNs = 6 * kSecond; // 1s + 5s
constexpr std::uint64_t kEventNs = 2 * kSecond;
constexpr std::uint64_t kEventAgainNs = 3 * kSecond;

// 9 槽 = 864 帧；事件评估的期望落点（只受 25ms/eval 涨帽约束）。
constexpr std::uint32_t kRiseCappedSlots = 22; // 864 + 1200 = 2064 帧 = 21.5 槽 → 22
constexpr std::uint32_t kDesired45Slots = 28; // 56ms

} // namespace

// 阈值以下的 stall（干净 5G 上尾，实测最大 18.9ms）不得触发事件评估；周期
// 评估与关闭事件时逐拍一致。
TEST(PlayoutEventEvalTest, StallBelowThresholdNeverTriggersAndMatchesDisabled)
{
    auto c = make(30.0, 1000.0);
    auto ref = make(0.0, 0.0); // 事件关闭的参照
    ASSERT_NE(c, nullptr);
    ASSERT_NE(ref, nullptr);
    enable_u64(*c);
    enable_u64(*ref);

    eval(*c, kSettleNs, 0.0, 0.0);
    eval(*ref, kSettleNs, 0.0, 0.0);
    ASSERT_EQ(c->target_packets(), kInitialSlots) << "干净评估必须保持 18ms 地板";
    ASSERT_EQ(ref->target_packets(), kInitialSlots);

    // 25.9ms：低于 30ms 阈值，且在 5s 网格内。
    for (const auto now : { kEventNs, kEventNs + 500'000'000ull }) {
        eval(*c, now, 0.0, 25.9);
        eval(*ref, now, 0.0, 25.9);
        EXPECT_EQ(c->target_packets(), kInitialSlots) << "now=" << now;
        EXPECT_EQ(c->target_packets(), ref->target_packets()) << "now=" << now;
        EXPECT_EQ(c->event_eval_count(), 0u) << "阈值以下不得触发事件评估";
        EXPECT_EQ(c->target_changes(), ref->target_changes()) << "now=" << now;
    }
    // 恰好等于阈值：判定是严格大于（> threshold），等于仍不触发。
    eval(*c, kEventNs + 100'000'000ull, 0.0, 30.0);
    eval(*ref, kEventNs + 100'000'000ull, 0.0, 30.0);
    EXPECT_EQ(c->target_packets(), kInitialSlots) << "stall == threshold：严格大于才触发";
    EXPECT_EQ(c->event_eval_count(), 0u);

    // 周期网格到达时，同一个低于阈值的 stall 仍走正常周期评估（两臂一致）。
    eval(*c, kPeriodicNs, 0.0, 25.9);
    eval(*ref, kPeriodicNs, 0.0, 25.9);
    EXPECT_EQ(c->target_packets(), 19u) << "37.9ms → 19 槽，25ms 涨帽内";
    EXPECT_EQ(c->target_packets(), ref->target_packets());
    EXPECT_EQ(c->target_changes(), ref->target_changes());
    EXPECT_EQ(c->event_eval_count(), 0u);
    EXPECT_EQ(ref->event_eval_count(), 0u);
}

// stall > 30ms 在下一个 5s 网格之前就评估，且只按正常 25ms/eval 涨帽上涨。
TEST(PlayoutEventEvalTest, StallAboveThresholdEvaluatesBeforeThePeriodicGrid)
{
    auto c = make(30.0, 1000.0);
    auto ref = make(0.0, 0.0);
    ASSERT_NE(c, nullptr);
    ASSERT_NE(ref, nullptr);
    enable_u64(*c);
    enable_u64(*ref);
    eval(*c, kSettleNs, 0.0, 0.0);
    eval(*ref, kSettleNs, 0.0, 0.0);

    // 距下一次周期评估（6s）还有 4s：事件必须立即评估。
    eval(*c, kEventNs, 0.0, 45.0);
    EXPECT_EQ(c->event_eval_count(), 1u) << "45ms > 30ms 必须在 5s 网格前触发一次";
    EXPECT_EQ(c->target_frames(), 2064u) << "9 槽 + 25ms 涨帽 = 2064 帧（1200 帧）";
    EXPECT_EQ(c->target_packets(), kRiseCappedSlots) << "只允许正常 25ms/eval 涨帽";
    EXPECT_GT(c->target_generation(), 0u) << "事件评估走真实 target_chg 路径";

    // 关闭事件时同一时刻没有评估：target 不动。
    eval(*ref, kEventNs, 0.0, 45.0);
    EXPECT_EQ(ref->target_packets(), kInitialSlots);
    EXPECT_EQ(ref->event_eval_count(), 0u);
}

// 重复触发按 min_interval 合并：一次触发一次评估，不能变成每包一次。
TEST(PlayoutEventEvalTest, MinIntervalCoalescesRepeatedTriggers)
{
    auto c = make(30.0, 1000.0);
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    eval(*c, kSettleNs, 0.0, 0.0);

    eval(*c, kEventNs, 0.0, 45.0);
    ASSERT_EQ(c->event_eval_count(), 1u);
    ASSERT_EQ(c->target_packets(), kRiseCappedSlots);

    // 200ms / 900ms 后的再次触发都在 1s 窗口内：不评估、不涨。
    eval(*c, kEventNs + 200'000'000ull, 0.0, 45.0);
    EXPECT_EQ(c->event_eval_count(), 1u) << "+200ms 必须被 min_interval 合并";
    EXPECT_EQ(c->target_packets(), kRiseCappedSlots);
    eval(*c, kEventNs + 900'000'000ull, 0.0, 45.0);
    EXPECT_EQ(c->event_eval_count(), 1u) << "+900ms 必须被 min_interval 合并";
    EXPECT_EQ(c->target_packets(), kRiseCappedSlots);

    // 恰好 1s：允许第二次评估，且仍按 25ms 涨帽（gap 624 帧 < 1200）。
    eval(*c, kEventAgainNs, 0.0, 45.0);
    EXPECT_EQ(c->event_eval_count(), 2u) << "1s 间隔到期后允许下一次事件评估";
    EXPECT_EQ(c->target_frames(), 2688u) << "第二次评估补齐剩余 13.5ms gap";
    EXPECT_EQ(c->target_packets(), kDesired45Slots);

    // 到 desired 后继续触发只做评估，不再改变 target。
    eval(*c, kEventAgainNs + 500'000'000ull, 0.0, 45.0);
    EXPECT_EQ(c->event_eval_count(), 2u) << "1.5s 处仍在限速窗口内";
    EXPECT_EQ(c->target_packets(), kDesired45Slots);
}

// 同一 now_ns 的重复 push 共享一次事件评估：相等时间戳不得到期，否则同一到达
// 时刻的每个包都能绕过 1s 限速、在同一拍连续吃多次 25ms 涨帽。
TEST(PlayoutEventEvalTest, SameTimestampEventTriggerEvaluatesOnce)
{
    auto c = make(30.0, 1000.0);
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    eval(*c, kSettleNs, 0.0, 0.0);

    eval(*c, kEventNs, 0.0, 45.0);
    ASSERT_EQ(c->event_eval_count(), 1u);
    ASSERT_EQ(c->target_packets(), kRiseCappedSlots) << "首个事件评估只允许 25ms 涨帽";
    const auto generation = c->target_generation();
    const auto changes = c->target_changes();

    // 同一到达时间戳再来两个高 stall 包：不得评估、不得再涨。
    eval(*c, kEventNs, 0.0, 45.0);
    eval(*c, kEventNs, 0.0, 45.0);
    EXPECT_EQ(c->event_eval_count(), 1u) << "相等时间戳不得重复事件评估";
    EXPECT_EQ(c->target_packets(), kRiseCappedSlots) << "同一拍只有一次 rise 机会";
    EXPECT_EQ(c->target_generation(), generation);
    EXPECT_EQ(c->target_changes(), changes);

    // 严格更新的时间戳仍按限速推进：1s 后允许下一次事件评估。
    eval(*c, kEventAgainNs, 0.0, 45.0);
    EXPECT_EQ(c->event_eval_count(), 2u) << "相等时间戳只被合并，不冻结限速";
    EXPECT_EQ(c->target_packets(), kDesired45Slots);
}

// 同一 now_ns 的周期门只评估一次：相等时间戳不重新评估，防止一次到达批里的
// 每个包都把 5s 网格/涨跌票推进多拍。
TEST(PlayoutEventEvalTest, SameTimestampPeriodicEvalDoesNotReevaluate)
{
    auto c = make(0.0, 0.0); // 只留 5s 周期门
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    eval(*c, kSettleNs, 0.0, 0.0);

    eval(*c, kPeriodicNs, 40.0, 0.0);
    ASSERT_EQ(c->target_packets(), kRiseCappedSlots) << "6s 周期评估按 25ms 涨帽抬 T";
    const auto generation = c->target_generation();
    const auto changes = c->target_changes();

    // 同一时刻换更大的 tail：若相等时间戳被判到期，会再吃一次评估/涨帽。
    eval(*c, kPeriodicNs, 100.0, 0.0);
    eval(*c, kPeriodicNs, 100.0, 0.0);
    EXPECT_EQ(c->target_packets(), kRiseCappedSlots) << "相等时间戳不得重复周期评估";
    EXPECT_EQ(c->target_generation(), generation);
    EXPECT_EQ(c->target_changes(), changes);

    // 下一个 5s 网格点（11s）仍正常评估：只拒绝相等，不冻结时钟。
    eval(*c, kPeriodicNs + 5 * kSecond, 40.0, 0.0);
    EXPECT_EQ(c->target_packets(), 26u) << "11s 周期评估照常发生";
}

// 时钟回退按 reset 语义处理：更早的时间戳仍可评估，且相位跟随下移。
TEST(PlayoutEventEvalTest, ClockBackwardsStillEvaluates)
{
    // 周期门：6s 正常评估后回到 5.5s，必须重新评估。
    auto periodic = make(0.0, 0.0);
    ASSERT_NE(periodic, nullptr);
    enable_u64(*periodic);
    eval(*periodic, kPeriodicNs, 0.0, 0.0);
    const auto periodic_changes = periodic->target_changes();
    eval(*periodic, kPeriodicNs - 500'000'000ull, 40.0, 0.0);
    EXPECT_EQ(periodic->target_packets(), kRiseCappedSlots)
        << "now < last_target_eval_ns_ 必须按 reset 语义到期";
    EXPECT_GT(periodic->target_changes(), periodic_changes);

    // 事件限速：2s 事件评估后回到 1.5s（仍在新 5s 网格内），事件门必须到期。
    auto event = make(30.0, 1000.0);
    ASSERT_NE(event, nullptr);
    enable_u64(*event);
    eval(*event, kSettleNs, 0.0, 0.0);
    eval(*event, kEventNs, 0.0, 45.0);
    ASSERT_EQ(event->event_eval_count(), 1u);
    ASSERT_EQ(event->target_packets(), kRiseCappedSlots);
    eval(*event, kEventNs - 500'000'000ull, 0.0, 45.0);
    EXPECT_EQ(event->event_eval_count(), 2u)
        << "now < last_event_eval_ns_ 必须按 reset 语义到期";
    EXPECT_EQ(event->target_packets(), kDesired45Slots)
        << "回退后的事件评估照常受 25ms 涨帽约束";
}

// 事件评估不得重排 5s 网格：周期评估仍在 1s + 5s = 6s 发生，而不是 2s + 5s。
TEST(PlayoutEventEvalTest, EventEvalDoesNotRephaseThePeriodicGrid)
{
    auto c = make(30.0, 1000.0);
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    eval(*c, kSettleNs, 0.0, 0.0);
    eval(*c, kEventNs, 0.0, 45.0); // 事件评估在 2s
    ASSERT_EQ(c->event_eval_count(), 1u);
    ASSERT_EQ(c->target_packets(), kRiseCappedSlots);

    // 6s = 上一次周期评估(1s) + 5s。若事件把网格重排到 7s，这里不会评估，
    // tail 40ms 的 desired 就不会兑现。
    eval(*c, kPeriodicNs, 40.0, 0.0);
    EXPECT_EQ(c->event_eval_count(), 1u) << "周期评估不是事件，不得计事件次数";
    EXPECT_EQ(c->target_packets(), 26u) << "40+10+2=52ms → 26 槽，证明 6s 周期评估已发生";
    EXPECT_GT(c->target_generation(), 1u) << "周期评估必须真实改变 target";
}

// 阈值 0 关闭事件触发；周期 5s 评估原样保留。min_interval 0 同样关闭。
TEST(PlayoutEventEvalTest, ZeroThresholdDisablesEventEval)
{
    auto c = make(0.0, 1000.0);
    auto interval_zero = make(30.0, 0.0);
    ASSERT_NE(c, nullptr);
    ASSERT_NE(interval_zero, nullptr);
    enable_u64(*c);
    enable_u64(*interval_zero);

    eval(*c, kSettleNs, 0.0, 0.0);
    eval(*interval_zero, kSettleNs, 0.0, 0.0);
    eval(*c, kEventNs, 0.0, 45.0);
    eval(*interval_zero, kEventNs, 0.0, 45.0);
    EXPECT_EQ(c->target_packets(), kInitialSlots) << "阈值 0：stall 不得触发事件评估";
    EXPECT_EQ(c->event_eval_count(), 0u);
    EXPECT_EQ(interval_zero->target_packets(), kInitialSlots) << "间隔 0 也关闭事件评估";
    EXPECT_EQ(interval_zero->event_eval_count(), 0u);

    // 周期评估仍正常工作（两臂都在 6s 评估）。
    eval(*c, kPeriodicNs, 0.0, 45.0);
    eval(*interval_zero, kPeriodicNs, 0.0, 45.0);
    EXPECT_EQ(c->target_packets(), kRiseCappedSlots) << "6s 周期评估照常按涨帽抬 T";
    EXPECT_EQ(c->event_eval_count(), 0u) << "周期评估不得被计成事件";
    EXPECT_EQ(interval_zero->target_packets(), kRiseCappedSlots);
    EXPECT_EQ(interval_zero->event_eval_count(), 0u);
}

// u16 冻结路径：即使 stall 超过阈值也不得进入事件评估；轨迹与关闭事件逐拍一致。
TEST(PlayoutEventEvalTest, U16FrozenPathNeverGetsEventEval)
{
    auto c = make(30.0, 1000.0);
    auto ref = make(0.0, 0.0);
    ASSERT_NE(c, nullptr);
    ASSERT_NE(ref, nullptr);
    enable_u16(*c);
    enable_u16(*ref);

    const std::array<std::tuple<std::uint64_t, double, double>, 5> timeline { {
        { kSettleNs, 0.0, 0.0 },
        { kEventNs, 0.0, 45.0 }, // 若误触发：记一票 rise
        { kPeriodicNs, 0.0, 45.0 }, // 周期评估：第二票 → +1 槽
        { 11 * kSecond, 0.0, 45.0 }, // 再一票 → +1 槽
        { 16 * kSecond, 0.0, 0.0 }, // 干净回落票
    } };
    for (const auto& [now, tail, stall] : timeline) {
        eval(*c, now, tail, stall);
        eval(*ref, now, tail, stall);
        EXPECT_EQ(c->target_packets(), ref->target_packets()) << "now=" << now;
        EXPECT_EQ(c->target_changes(), ref->target_changes()) << "now=" << now;
        EXPECT_EQ(c->event_eval_count(), 0u) << "u16 不得进入事件评估 now=" << now;
        EXPECT_EQ(ref->event_eval_count(), 0u);
    }
    EXPECT_GT(c->target_changes(), 0u) << "u16 周期路径本身仍在工作";
}

// 周期评估不得消耗事件限速窗口：只有 event_due 才更新 last_event_eval_ns_。
TEST(PlayoutEventEvalTest, PeriodicEvalDoesNotConsumeEventInterval)
{
    auto c = make(30.0, 1000.0);
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    eval(*c, kSettleNs, 0.0, 0.0);
    // 6s 的评估是纯周期（stall 0）：不得写事件相位。
    eval(*c, kPeriodicNs, 0.0, 0.0);
    ASSERT_EQ(c->event_eval_count(), 0u);
    ASSERT_EQ(c->target_packets(), kInitialSlots);
    // 6.5s 的 stall：距上次周期评估仅 0.5s，但距离上次**事件**评估仍是 0（从未发生）。
    // 若周期评估误写了事件时间戳，这里会被压住。
    eval(*c, kPeriodicNs + 500'000'000ull, 0.0, 45.0);
    EXPECT_EQ(c->event_eval_count(), 1u) << "周期评估不得开启事件限速窗口";
    EXPECT_EQ(c->target_packets(), kRiseCappedSlots) << "事件评估照常按涨帽抬 T";
}

// reset 必须清零事件限速相位：新会话的首个超阈值 stall 不能被上一会话的
// last_event_eval_ns_ 推迟。
TEST(PlayoutEventEvalTest, ResetClearsEventEvalPhase)
{
    auto c = make(30.0, 1000.0);
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    eval(*c, kSettleNs, 0.0, 0.0);
    eval(*c, 10 * kSecond, 0.0, 45.0);
    ASSERT_EQ(c->event_eval_count(), 1u);

    c->reset(); // 控制线程在 push/pull 双方静止后调用；本用例无并发
    enable_u64(*c);
    // 距上一次事件评估仅 0.5s（< 1s）。若相位未清零，本轮只能靠周期门评估，
    // 事件计数会停在 1；清零后事件门同时到期，计数必须到 2。
    eval(*c, 10'500'000'000ull, 0.0, 45.0);
    EXPECT_EQ(c->event_eval_count(), 2u) << "reset 必须清零 last_event_eval_ns_";
    EXPECT_GT(c->target_packets(), kInitialSlots) << "评估体照常生效";
}
