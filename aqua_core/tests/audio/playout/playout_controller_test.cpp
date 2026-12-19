#include "aqua/audio/playback/playout/playout_controller.h"

#include "aqua/audio/playback/playout/jitter_estimator.h"
#include "aqua/audio/playback/playout/playout_policy.h"
#include "aqua/audio/playback/playout/source_clock_tracker.h"
#include "aqua/runtime/timeline_jump.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

using aqua::audio::AudioEncoding;
using aqua::audio::AudioError;
using aqua::audio::AudioFormat;
using aqua::audio::PlayoutController;
using aqua::audio::PlayoutPolicyConfig;
using aqua::audio::PlayoutReanchorReason;
using aqua::audio::PlayoutState;
using aqua::audio::SourceClockTracker;

namespace {

constexpr std::uint32_t kFrameBytes = 4; // PCM_F32LE 单声道
constexpr std::uint32_t kFrameCount = 8;

AudioFormat make_format()
{
    return AudioFormat { AudioEncoding::PCM_F32LE, 1, 48000 };
}

// 每帧用 (seq+1) 填充：既能把"真实数据"与静音区分开，也能定位是哪一包串了。
std::vector<std::byte> payload_for(std::uint64_t seq)
{
    std::vector<std::byte> data(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    std::fill(data.begin(), data.end(), static_cast<std::byte>((seq + 1) & 0xFF));
    return data;
}

std::unique_ptr<PlayoutController> make_controller(std::uint32_t capacity = 32)
{
    // 这些单元测试刻意关掉起步 prefill（prefill=0 = 收到第一包就开始），
    // 否则"推一包再 pull"的用例会一直停在 holding。
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0 * 0.16666666666666666;
    policy.reanchor_after_rejects = 1000;
    // 本文件的用例断言"缺槽 → 静音"，那是填补关闭时的行为；
    // 填补（pcm_fill_ms）默认开启，这里显式关掉，断言本身不变。
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(capacity, kFrameCount, kFrameBytes,
        std::byte { 0 }, policy);
    EXPECT_TRUE(created.has_value());
    return created.has_value() ? std::move(*created) : nullptr;
}

void push_audio(PlayoutController& c, std::uint64_t seq)
{
    const auto payload = payload_for(seq);
    EXPECT_EQ(c.push(static_cast<std::uint16_t>(seq & 0xFFFF),
                  aqua::net::kRtpPayloadTypePcm, payload, seq),
        aqua::net::PacketStorePushResult::Accepted);
}

} // namespace

// 时间戳跳变（采集换设备补空洞）走的是**外部请求**这条路：序列连续、包及时，
// 越窗规则一条都不命中。这里钉住"请求 → 播放头跳 → reason 可读"。
TEST(PlayoutControllerTest, ExternalTimestampJumpRequestReanchors)
{
    auto c = make_controller();
    ASSERT_NE(c, nullptr);
    push_audio(*c, 0);
    std::array<std::byte, kFrameCount * kFrameBytes> out { };
    (void)c->pull(out, 0); // 锚定并播出第一槽
    const auto before = c->reanchor_count();

    // 时间戳必须非 0：冷却判定以 `now_ns == 0` 为"没有时钟"，会整体跳过冷却。
    // 生产路径上的 steady_clock 纳秒永不为 0，这里显式给一个递增时钟。
    std::uint64_t now_ns = 1'000'000'000ull;
    c->request_reanchor(10, PlayoutReanchorReason::TimestampJump);
    (void)c->pull(out, now_ns);

    EXPECT_EQ(c->reanchor_count(), before + 1)
        << "外部请求必须真正推动播放头，而不是被静默丢弃";
    EXPECT_EQ(c->last_reanchor_reason(), PlayoutReanchorReason::TimestampJump);

    // 冷却：紧接着再请求一次不应连跳（连跳听起来是持续口吃）。
    c->request_reanchor(20, PlayoutReanchorReason::TimestampJump);
    now_ns += 10'000'000ull; // +10 ms，仍在 56 ms 冷却窗口内
    (void)c->pull(out, now_ns);
    EXPECT_LE(c->reanchor_count(), before + 1) << "冷却期内不得二次重锚";
}

// 长停顿恢复（采集端冻结媒体时钟、从原处继续）在接收端的对应动作：
// 播放头已经在停顿期间推进过去了，新到的包全部是 Late。连续 Late 达到时间阈值
// 后必须**后退重锚**——否则流会永久静音（"迟到的包交给重锚"）。
TEST(PlayoutControllerTest, AStructuralLateBurstReanchorsBackward)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0; // 收到第一包就开播
    policy.pcm_fill_ms = 0.0;
    // 本文件的 F=8 帧 → 包时长 0.167 ms：1 ms 阈值 ≈ 6 包。
    policy.late_reanchor_ms = 1.0;
    auto created = PlayoutController::create(32, kFrameCount, kFrameBytes, std::byte { 0 },
        policy, AudioEncoding::PCM_F32LE);
    ASSERT_TRUE(created.has_value());
    auto& c = **created;

    push_audio(c, 0);
    std::vector<std::byte> out(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    (void)c.pull(out, 1'000'000'000ull); // 锚定并播第一槽

    // 模拟停顿：没有数据，播放头按设备节奏推进 20 槽。
    for (int i = 0; i < 20; ++i) {
        (void)c.pull(out, 1'000'000'000ull + static_cast<std::uint64_t>(i + 1) * 10'000'000ull);
    }
    ASSERT_GT(c.play_sequence(), 10u);

    // 发送端从原媒体时钟继续：seq 1..8 全部落在播放头后面。
    for (std::uint64_t seq = 1; seq <= 8; ++seq) {
        const auto r = c.push(static_cast<std::uint16_t>(seq),
            aqua::net::kRtpPayloadTypePcm, payload_for(seq), 0);
        ASSERT_EQ(r, aqua::net::PacketStorePushResult::Late) << "seq=" << seq;
    }

    const auto play_before = c.play_sequence();
    (void)c.pull(out, 1'000'000'000ull + 400'000'000ull); // 冷却窗口外
    EXPECT_EQ(c.reanchor_count(), 1u) << "连续 Late 必须触发后退重锚";
    EXPECT_EQ(c.last_reanchor_reason(), PlayoutReanchorReason::LateBurst);
    EXPECT_LT(c.play_sequence(), play_before) << "播放头必须回到发送端的时间线";
    // 目标 = 最新已见(8) - target(0) = 8；这一拍又消费了一槽，所以停在 9。
    EXPECT_LE(c.play_sequence(), 9u) << "目标 = 最新已见 - target";

    // 重锚之后同一条时间线上的新包必须被接受并被播出来。
    std::uint64_t next = c.play_sequence() + 2;
    push_audio(c, next);
    std::vector<std::byte> out2(static_cast<std::size_t>(kFrameCount) * kFrameBytes * 4);
    const auto result = c.pull(out2, 1'000'000'500'000'000ull);
    EXPECT_GT(result.frames_filled, 0u);
}

// 多声道：P1 时间域掩盖的样本级运算（历史/包络/接缝）必须按声道逐个处理，
// 且一路共享增益、不 downmix。旧实现用 frame_bytes 猜样本宽度：s16 立体声
// （4 B/帧）被当成 f32，整块改写；f32 立体声（8 B/帧）则完全不淡化。
TEST(PlayoutControllerTest, StereoFillUsesTimeEnvelopeOnEveryChannel)
{
    constexpr std::uint32_t kStereoFrameBytes = 8; // 2ch × f32
    constexpr std::uint32_t kSlots = 64;           // 512 帧 ≈ 10.7ms
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0;
    policy.pcm_fill_ms = 50.0;
    policy.pcm_fade_ms = 0.0; // 只看时间包络，不要接缝淡化干扰
    auto created = PlayoutController::create(32, kFrameCount, kStereoFrameBytes,
        std::byte { 0 }, policy, AudioEncoding::PCM_F32LE);
    ASSERT_TRUE(created.has_value());
    auto& c = **created;

    std::vector<std::byte> payload(static_cast<std::size_t>(kFrameCount) * kStereoFrameBytes);
    auto* samples = reinterpret_cast<float*>(payload.data());
    for (std::uint32_t i = 0; i < kFrameCount * 2; ++i) {
        samples[i] = 0.5f;
    }
    ASSERT_EQ(c.push(0, aqua::net::kRtpPayloadTypePcm, payload, 0),
        aqua::net::PacketStorePushResult::Accepted);

    std::vector<std::byte> out(
        static_cast<std::size_t>(kFrameCount) * kStereoFrameBytes * kSlots);
    const auto result = c.pull(out, 1'000'000'000ull); // 1 真实槽 + 63 掩盖槽
    EXPECT_EQ(result.fill_slots, kSlots - 1);

    const auto* filled = reinterpret_cast<const float*>(out.data());
    // 真实槽之后的第一帧是掩盖 t=0：历史满幅、gain0=1、无 splice ⇒ 0.5。
    const auto start = kFrameCount * 2; // 掩盖起点（帧 kFrameCount）
    EXPECT_NEAR(filled[start], 0.5f, 1e-3);
    EXPECT_NEAR(filled[start + 1], 0.5f, 1e-3);
    // 10ms 处按 2^(-0.5·t/10ms) 应约 0.354；两声道共享一个增益。
    const std::uint32_t ten_ms_frame = 480;
    EXPECT_NEAR(filled[ten_ms_frame * 2], filled[ten_ms_frame * 2 + 1], 1e-6)
        << "两声道共享一个增益";
    EXPECT_NEAR(filled[ten_ms_frame * 2], 0.5f * 0.7071f, 0.01f)
        << "应按时间包络衰减（不是逐槽 1→0）";
}

TEST(PlayoutControllerTest, RejectsInvalidConfiguration)
{
    EXPECT_EQ(PlayoutController::create(0, kFrameCount, kFrameBytes, std::byte { 0 }).error(),
        AudioError::InvalidArgument);
    EXPECT_EQ(PlayoutController::create(8, 0, kFrameBytes, std::byte { 0 }).error(),
        AudioError::InvalidArgument);
    EXPECT_EQ(PlayoutController::create(8, kFrameCount, 0, std::byte { 0 }).error(),
        AudioError::InvalidArgument);
    // 4 槽是结构性下限（几何地板 + 1 还要留抖动吸收空间）：3 槽必须拒绝。
    EXPECT_EQ(PlayoutController::create(3, kFrameCount, kFrameBytes, std::byte { 0 }).error(),
        AudioError::InvalidArgument);
    EXPECT_TRUE(PlayoutController::create(4, kFrameCount, kFrameBytes, std::byte { 0 }).has_value());
}

// 顺序到达：输出必须与输入逐字节相同，且没有任何缺包/marker 计数。
TEST(PlayoutControllerTest, InOrderStreamIsByteExact)
{
    auto controller = make_controller();
    ASSERT_TRUE(controller != nullptr);
    constexpr std::uint64_t kSlots = 10;
    for (std::uint64_t seq = 0; seq < kSlots; ++seq) {
        push_audio(*controller, seq);
    }

    std::vector<std::byte> out(static_cast<std::size_t>(kSlots) * kFrameCount * kFrameBytes);
    const auto result = controller->pull(out);
    EXPECT_EQ(result.frames_filled, kSlots * kFrameCount);
    EXPECT_EQ(result.silence_frames, 0u);
    EXPECT_EQ(result.missing_slots, 0u);
    EXPECT_EQ(result.marker_slots, 0u);

    for (std::uint64_t seq = 0; seq < kSlots; ++seq) {
        const auto expected = payload_for(seq);
        for (std::uint32_t i = 0; i < kFrameCount; ++i) {
            const auto offset = (seq * kFrameCount + i) * kFrameBytes;
            ASSERT_EQ(out[offset], expected[i * kFrameBytes])
                << "seq " << seq << " frame " << i;
        }
    }
}

// 缺包：填静音 + 计 missing，时间线照样前进（后面的包不会错位）。
TEST(PlayoutControllerTest, MissingSlotBecomesSilenceAndTimelineAdvances)
{
    auto controller = make_controller();
    ASSERT_TRUE(controller != nullptr);
    push_audio(*controller, 0);
    // 1 缺失
    push_audio(*controller, 2);

    // 只拉 3 槽：seq 0、缺失的 1、seq 2。
    std::vector<std::byte> out(static_cast<std::size_t>(3) * kFrameCount * kFrameBytes);
    const auto result = controller->pull(out);
    EXPECT_EQ(result.missing_slots, 1u);
    EXPECT_EQ(result.marker_slots, 0u);
    EXPECT_EQ(result.silence_frames, kFrameCount);

    // 第 0 槽是真实数据，第 1 槽全静音，第 2 槽是 seq=2。
    EXPECT_EQ(out[0], std::byte { 1 });
    EXPECT_EQ(out[static_cast<std::size_t>(kFrameCount) * kFrameBytes], std::byte { 0 });
    // 静音之后回到真实音频要淡入（接缝淡化）：
    // 槽首从 0 起坡，槽尾必须是本包的原值——用它确认"下一包没有错位"。
    const auto slot2 = static_cast<std::size_t>(2) * kFrameCount * kFrameBytes;
    const auto as_float = [&out](std::size_t index) {
        float v = 0.0f;
        std::memcpy(&v, out.data() + index, sizeof(v));
        return v;
    };
    const float raw = [] {
        float v = 0.0f;
        const std::uint32_t bits = 0x03030303u;
        std::memcpy(&v, &bits, sizeof(v));
        return v;
    }();
    EXPECT_LT(std::abs(as_float(slot2)), std::abs(raw))
        << "静音后的槽首必须淡入（从 0 起坡），不能原样跳出";
    EXPECT_EQ(as_float(slot2 + (kFrameCount - 1) * kFrameBytes), raw)
        << "槽尾必须仍是 seq=2 的原值（下一包没有错位）";
    EXPECT_EQ(controller->play_sequence(), 3u);
}

// 跳到目标深度后，落点所在槽仍由后续 Missing 计数；长洞补计不得把该槽重复计入。
TEST(PlayoutControllerTest, LongHoleJumpDoesNotDoubleCountLandingMissingSlot)
{
    constexpr std::uint32_t kF = 96; // 2 ms @ 48k
    constexpr std::uint32_t kBytesPerFrame = 4;
    constexpr std::uint64_t kNextSlot = 26;
    constexpr std::uint32_t kOutputSlots = 25;

    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0;
    policy.reanchor_after_rejects = 1000;
    policy.max_plc_ms = 10.0;
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(32, kF, kBytesPerFrame,
        std::byte { 0 }, policy, AudioEncoding::PCM_F32LE);
    ASSERT_TRUE(created.has_value());
    auto& controller = **created;

    auto payload = [](std::uint64_t slot) {
        return std::vector<std::byte>(static_cast<std::size_t>(kF) * kBytesPerFrame,
            static_cast<std::byte>(slot + 1));
    };
    ASSERT_EQ(controller.push(0ull, 0ull, 0u, 0x1u,
                  aqua::net::kRtpPayloadTypePcm, payload(0), 0),
        aqua::net::PacketStorePushResult::Accepted);

    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kBytesPerFrame);
    (void)controller.pull(out, 1'000'000'000ull); // slot 0，P=1 槽
    ASSERT_EQ(controller.playhead_media(), kF);

    // 开播后再把 T 钉到 1 槽，避免起步 prefill 改变锚点。
    controller.set_test_forced_target_slots(1);
    controller.update_target({ }, 1'000'000'000ull);
    ASSERT_EQ(controller.target_slots(), 1u);

    ASSERT_EQ(controller.push(kNextSlot, kNextSlot * kF,
                  static_cast<std::uint32_t>(kNextSlot * kF), 0x1u,
                  aqua::net::kRtpPayloadTypePcm, payload(kNextSlot), 0),
        aqua::net::PacketStorePushResult::Accepted);

    out.resize(static_cast<std::size_t>(kOutputSlots) * kF * kBytesPerFrame);
    const auto result = controller.pull(out, 1'002'000'000ull);
    EXPECT_EQ(result.silence_frames, kOutputSlots * kF);
    EXPECT_EQ(result.missing_slots, kOutputSlots);
    EXPECT_EQ(controller.playhead_media(), kNextSlot * kF);
}

// marker：与缺包一样填静音，但归到 marker 计数——线上语义不同，不可混计。
TEST(PlayoutControllerTest, PartialTrailingBytesAreFilledNotCounted)
{
    auto controller = make_controller();
    ASSERT_TRUE(controller != nullptr);
    push_audio(*controller, 0);

    const auto frame_bytes = static_cast<std::size_t>(kFrameCount * kFrameBytes);
    std::vector<std::byte> out(frame_bytes + 3, std::byte { 0x7F });
    const auto result = controller->pull(out);
    EXPECT_EQ(result.frames_filled, kFrameCount);
    EXPECT_EQ(result.silence_frames, 0u);
    // 尾巴被静音填充，不残留上一次的内容。
    EXPECT_EQ(out[frame_bytes], std::byte { 0 });
    EXPECT_EQ(out[frame_bytes + 2], std::byte { 0 });
}

// 尺寸不符的包：填静音，但既不算缺包也不算 marker（不伪装成丢包）。
TEST(PlayoutControllerTest, WrongSizedPayloadIsNotCountedAsLoss)
{
    auto controller = make_controller();
    ASSERT_TRUE(controller != nullptr);
    std::vector<std::byte> short_payload(4, std::byte { 0xAB });
    ASSERT_EQ(controller->push(0, aqua::net::kRtpPayloadTypePcm, short_payload, 0),
        aqua::net::PacketStorePushResult::Accepted);

    std::vector<std::byte> out(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    const auto result = controller->pull(out);
    EXPECT_EQ(result.frames_filled, kFrameCount);
    EXPECT_EQ(result.missing_slots, 0u);
    EXPECT_EQ(result.marker_slots, 0u);
    EXPECT_EQ(result.silence_frames, kFrameCount);
    EXPECT_EQ(out[0], std::byte { 0 });
}

// A/B：同一条无损且顺序到达的 trace，喂给 JitterBuffer 与 PlayoutController，
// 两者交付的"真实帧"总量必须一致（JB 有 pre-roll 静音，所以比总量而不是偏移）。

// 回归（五连亚槽跳变）：seq 连续但 ts 跳 479/480/481（!= F=96）是
// 亚槽源跳变的量化伪影，**不应**触发 TimestampJump 重锚。observe_timeline_jump
// 只观测计数、不再请求重锚 → epoch 不变。
TEST(PlayoutControllerTest, SubSlotSkipMustNotReanchor)
{
    constexpr std::uint32_t F = 96; // PCM 2ms
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(64, F, 8, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);

    const std::uint32_t deltas[] = { 479, 480, 481, 479, 481 };
    std::uint64_t ts_jumps = 0;
    bool have_prev = false;
    std::uint64_t prev_seq = 0;
    std::uint32_t prev_ts = 0;
    std::uint32_t ts = 0;
    std::uint64_t now_ns = 1'000'000'000ull;
    // 先推全部包（播放头滞后于到达前沿，与生产一致），再 pull 应用重锚。
    for (std::uint16_t seq = 0; seq <= 5; ++seq) {
        if (seq > 0) {
            ts += deltas[seq - 1];
        }
        std::vector<std::byte> payload(static_cast<std::size_t>(F) * 8,
            static_cast<std::byte>(seq + 1));
        (void)c->push(seq, ts, 0x1234u, aqua::net::kRtpPayloadTypePcm, payload, now_ns);
        (void)aqua::runtime::observe_timeline_jump(have_prev, prev_seq, prev_ts,
            seq, ts, F, ts_jumps);
        prev_seq = seq;
        prev_ts = ts;
        have_prev = true;
        now_ns += 2'000'000ull;
    }
    std::vector<std::byte> out(static_cast<std::size_t>(F) * 8);
    (void)c->pull(out, now_ns);
    EXPECT_GT(ts_jumps, 0u) << "时间戳跳变观测计数应保留";
    EXPECT_EQ(c->epoch(), 0u) << "亚槽跳变不应触发 TimestampJump 重锚（该动作已删）";
}

// 回归：源断档——marker 佐证区间内的 Missing 槽按源断档静音掩盖，
// 不计丢包掩盖，且源断档永不抬 target。
TEST(PlayoutControllerTest, SourceGapConcealsAsSilenceNotLoss)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0; // 开启填补：若是丢包会 Fill，源断档则必须静音
    auto created = PlayoutController::create(32, kFrameCount, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    std::vector<std::byte> out(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    std::uint64_t now = 1'000'000'000ull;
    ASSERT_EQ(c->push(0, 0, 0x1u, aqua::net::kRtpPayloadTypePcm, payload_for(0), now),
        aqua::net::PacketStorePushResult::Accepted);
    (void)c->pull(out, now); // 锚定 seq 0
    c->note_source_gap(5 * kFrameCount); // 源断档直到 seq 5
    for (int i = 0; i < 4; ++i) {
        now += 200'000ull;
        (void)c->pull(out, now); // slots 1..4：源断档静音
    }
    EXPECT_GE(c->conceal_source_slots(), 4u);
    EXPECT_EQ(c->conceal_loss_slots(), 0u);
    const auto tc = c->target_changes();
    c->update_target({ 0.0, 0.0, 0 }, now); // loss_events=0：源断档不抬 T
    EXPECT_EQ(c->target_changes(), tc);
}

// 回归（非零 base + 巨大 RTP offset）：恢复包到达（Accepted）会清源静默状态，
// 但播放头滞后于到达前沿，缺口槽还没播到。gap_until 必须用恢复包的**真实 store 序号**
// （相对 frame_index），保留到播放头越过它。marker_ts 是绝对坐标（含随机 offset），
// 不能参与 gap_until 计算。base=0 是盲区，这里用非零 base。
TEST(PlayoutControllerTest, SourceGapPersistsUntilPlayheadPasses)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0;
    auto created = PlayoutController::create(32, kFrameCount, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    std::vector<std::byte> out(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    std::uint64_t now = 1'000'000'000ull;
    constexpr std::uint16_t base = 1000; // 非零起点
    ASSERT_EQ(c->push(base, 0, 0x1u, aqua::net::kRtpPayloadTypePcm, payload_for(base), now),
        aqua::net::PacketStorePushResult::Accepted);
    (void)c->pull(out, now); // 锚定 seq 1000，播放头=1001
    c->note_source_gap(0x12345678u + 5 * kFrameCount); // 巨大绝对 ts（含随机 offset）
    // 恢复包 seq 1005 到达（Accepted 设 gap_until=真实序号 1005，清源静默状态）
    ASSERT_EQ(c->push(base + 5, 5 * kFrameCount, 0x1u, aqua::net::kRtpPayloadTypePcm,
                  payload_for(base + 5), now),
        aqua::net::PacketStorePushResult::Accepted);
    for (int i = 0; i < 4; ++i) {
        now += 200'000ull;
        (void)c->pull(out, now); // slots 1001..1004：仍应判源断档（gap_until 未越过）
    }
    EXPECT_GE(c->conceal_source_slots(), 4u) << "恢复包到达后、播放头越过前的缺口仍是源断档";
    EXPECT_EQ(c->conceal_loss_slots(), 0u);
}

// 回归（RTP offset 无关性）：marker_ts 含随机 offset（绝对坐标），store 序号是
// 相对 frame_index。note_source_gap 不得用 marker_ts/F 当 store 序号——否则 gap_until
// 随机偏前/偏后，per-gap 恢复窗被误判丢包（conceal_loss=436 指纹）。
TEST(PlayoutControllerTest, SourceGapIndependentOfRtpOffset)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0;
    auto created = PlayoutController::create(32, kFrameCount, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    std::vector<std::byte> out(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    std::uint64_t now = 1'000'000'000ull;
    ASSERT_EQ(c->push(0, 0, 0x1u, aqua::net::kRtpPayloadTypePcm, payload_for(0), now),
        aqua::net::PacketStorePushResult::Accepted);
    (void)c->pull(out, now);
    // 绝对 ts 带巨大随机 offset；若被当成 store 序号会造出错误的 gap_until。
    c->note_source_gap(0x12345678u + 5 * kFrameCount);
    ASSERT_EQ(c->push(5, 5 * kFrameCount, 0x1u, aqua::net::kRtpPayloadTypePcm, payload_for(5), now),
        aqua::net::PacketStorePushResult::Accepted);
    for (int i = 0; i < 4; ++i) {
        now += 200'000ull;
        (void)c->pull(out, now); // slots 1..4 必须判源断档，与 marker_ts 绝对值无关
    }
    EXPECT_GE(c->conceal_source_slots(), 4u);
    EXPECT_EQ(c->conceal_loss_slots(), 0u) << "RTP offset 不得污染 per-gap 源断档分类";
}

// 回归（客户端在源静默中启动）：marker 先于任何内容到达（last_seen==0）。
// 不得用 marker_ts/F 造出巨大 gap_until，把后续真实网络丢包误判成源断档。
TEST(PlayoutControllerTest, ClientStartsDuringSourceSilence)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0;
    auto created = PlayoutController::create(32, kFrameCount, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    std::vector<std::byte> out(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    std::uint64_t now = 1'000'000'000ull;
    c->note_source_gap(0xFFFFFFFFu); // marker 先到，last_seen==0
    ASSERT_EQ(c->push(0, 0, 0x1u, aqua::net::kRtpPayloadTypePcm, payload_for(0), now),
        aqua::net::PacketStorePushResult::Accepted);
    (void)c->pull(out, now); // 锚定 seq 0
    // seq 1 是真实网络丢包（无 marker）：推 seq 2，pull slot 1 应判丢包而非源断档
    ASSERT_EQ(c->push(2, 2 * kFrameCount, 0x1u, aqua::net::kRtpPayloadTypePcm, payload_for(2), now),
        aqua::net::PacketStorePushResult::Accepted);
    now += 200'000ull;
    (void)c->pull(out, now); // slot 1
    EXPECT_GE(c->conceal_loss_slots(), 1u) << "启动后的真实丢包不应被巨大 gap_until 误判源断档";
    EXPECT_EQ(c->conceal_source_slots(), 0u);
}

// 主红测试（切歌卡死）：22ms stall 把 playhead 推前几槽（薄 buffer），之后
// 新旧内容交替（Accepted/Late 混合）把 consecutive_late_ 不停清零 → late_burst 永不
// 触发 → 稳态 fill。修复（late-rate 卡死检测）后应 backward reanchor、fill 停止。
TEST(PlayoutControllerTest, SwitchStallStuckLateBurstDefeated)
{
    constexpr std::uint32_t F = 96; // 2ms
    constexpr std::uint32_t FB = 8;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 2.0; // T=6 槽 (12ms)，薄 buffer
    policy.reanchor_after_rejects = 3;
    policy.pcm_fill_ms = 50.0;
    policy.late_reanchor_ms = 100.0; // 连续 Late 阈值 = 50 包
    auto created = PlayoutController::create(55, F, FB, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    auto payload = [](std::uint64_t s) {
        return std::vector<std::byte>(static_cast<std::size_t>(F) * FB,
            static_cast<std::byte>(s + 1));
    };
    std::vector<std::byte> out(static_cast<std::size_t>(F) * FB);
    std::uint64_t now = 1'000'000'000ull;
    auto push = [&](std::uint16_t seq) {
        return c->push(seq, static_cast<std::uint32_t>(seq) * F, 0x1u,
            aqua::net::kRtpPayloadTypePcm, payload(seq), now);
    };
    // 1) 建立 lead：推 0..15，开播
    for (std::uint16_t s = 0; s <= 15; ++s) {
        push(s);
        now += 2'000'000ull;
    }
    (void)c->pull(out, now);
    // 2) 22ms stall：不推包，pull 11 槽 → playhead 越过内容前沿
    for (int i = 0; i < 11; ++i) {
        now += 2'000'000ull;
        (void)c->pull(out, now);
    }
    const auto reanc_before = c->reanchor_count();
    const auto loss_before = c->conceal_loss_slots();
    // 3) 新旧内容交替：5 个 Late（落后 playhead）+ 1 个 Accepted（紧贴 playhead 前方，
    //    模拟 jitter/切歌把内容送到 playhead 前），lead 保持≈0。Accepted 每次清零
    //    consecutive_late_，但 late 速率持续高 → 卡死。
    std::uint16_t content = 16;
    for (int cycle = 0; cycle < 60; ++cycle) {
        for (int i = 0; i < 5; ++i) {
            push(content++);
            now += 2'000'000ull;
            (void)c->pull(out, now);
        }
        const auto ph = static_cast<std::uint16_t>(c->play_sequence());
        push(static_cast<std::uint16_t>(ph + 1)); // Accepted，紧贴前沿，lead≈0
        now += 2'000'000ull;
        (void)c->pull(out, now);
    }
    // _setup 验证：卡死态确实形成（连续 Late 到不了阈值、fill 持续）。
    EXPECT_LT(c->consecutive_late(), 50u) << "连续 Late 被清零，到不了阈值";
    EXPECT_GT(c->conceal_loss_slots(), loss_before + 50u) << "playhead 卡在前端持续 fill";
    // 期望行为（当前代码红）：卡死态应被 late-rate 检测拉回（backward reanchor），
    // 而不是依赖连续 Late 计数（被 Accepted 清零）永远不重锚。修复后转绿。
    EXPECT_GT(c->reanchor_count(), reanc_before)
        << "late-rate + lead≈0 + 持续 fill 应触发 backward reanchor 解除卡死";
}

// 边界 1：buffer 充足（lead>=target）时即使 late 速率高也不触发卡死重锚。
TEST(PlayoutControllerTest, LateRateHighButBufferFull_NoReanchor)
{
    constexpr std::uint32_t F = 96, FB = 8;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 2.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0;
    policy.late_reanchor_ms = 100.0;
    auto created = PlayoutController::create(55, F, FB, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    auto payload = [](std::uint64_t s) {
        return std::vector<std::byte>(static_cast<std::size_t>(F) * FB, static_cast<std::byte>(s + 1));
    };
    std::vector<std::byte> out(static_cast<std::size_t>(F) * FB);
    std::uint64_t now = 1'000'000'000ull;
    auto push = [&](std::uint16_t seq) {
        return c->push(seq, static_cast<std::uint32_t>(seq) * F, 0x1u,
            aqua::net::kRtpPayloadTypePcm, payload(seq), now);
    };
    for (std::uint16_t s = 0; s <= 50; ++s) {
        push(s);
        now += 2'000'000ull;
    }
    (void)c->pull(out, now); // playhead ~44
    // 窗口内 burst 51..98（98−44=54 < capacity 55 → Accepted），把前沿真正推到 98。
    for (std::uint16_t s = 51; s <= 98; ++s) {
        push(s);
        now += 2'000'000ull;
    }
    (void)c->pull(out, now); // 更新 published lead（不是 stale 值）
    ASSERT_GT(c->lead_slots(), c->target_slots()) << "buffer 必须真正充足";
    const auto supp_before = c->reanchor_suppressed();
    // 68 个 Late（seq<floor）：deficit 累积但 lead>=target 不触发;旧 consecutive_late
    // 路径会挂起 LateBurst 请求。
    for (int i = 0; i < 68; ++i) {
        push(static_cast<std::uint16_t>(10 + (i % 34)));
        now += 2'000'000ull;
    }
    (void)c->pull(out, now); // apply：旧路径请求因 target=seen−T > playhead 被压制
    EXPECT_EQ(c->reanchor_count(), 0u) << "buffer 充足时高 late 速率不应重锚";
    EXPECT_GT(c->reanchor_suppressed(), supp_before)
        << "旧 late_burst 请求被压制（验证真实路径，不是没请求）";
    EXPECT_GT(c->lead_slots(), c->target_slots());
}

// 边界 2：源断档（Missing，非 Late）不触发 deficit 检测。
TEST(PlayoutControllerTest, SourceSilenceDoesNotTriggerDeficit)
{
    constexpr std::uint32_t F = 96, FB = 8;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 2.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0;
    policy.late_reanchor_ms = 100.0;
    auto created = PlayoutController::create(55, F, FB, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    auto payload = [](std::uint64_t s) {
        return std::vector<std::byte>(static_cast<std::size_t>(F) * FB, static_cast<std::byte>(s + 1));
    };
    std::vector<std::byte> out(static_cast<std::size_t>(F) * FB);
    std::uint64_t now = 1'000'000'000ull;
    for (std::uint16_t s = 0; s <= 10; ++s) {
        c->push(s, static_cast<std::uint32_t>(s) * F, 0x1u,
            aqua::net::kRtpPayloadTypePcm, payload(s), now);
        now += 2'000'000ull;
    }
    (void)c->pull(out, now);
    c->note_source_gap(40 * F); // 源静默
    for (int i = 0; i < 30; ++i) {
        now += 2'000'000ull;
        (void)c->pull(out, now);
    }
    EXPECT_EQ(c->reanchor_count(), 0u) << "源断档是 Missing 不是 Late，不触发 deficit";
    EXPECT_GT(c->conceal_source_slots(), 0u);
    EXPECT_EQ(c->consecutive_late(), 0u);
}

// 边界 3：正常 Accepted/Late 比例（deficit 衰减到 0）不触发。
TEST(PlayoutControllerTest, NormalAcceptedLateRatioNoTrigger)
{
    constexpr std::uint32_t F = 96, FB = 8;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 2.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0;
    policy.late_reanchor_ms = 100.0;
    auto created = PlayoutController::create(55, F, FB, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    auto payload = [](std::uint64_t s) {
        return std::vector<std::byte>(static_cast<std::size_t>(F) * FB, static_cast<std::byte>(s + 1));
    };
    std::vector<std::byte> out(static_cast<std::size_t>(F) * FB);
    std::uint64_t now = 1'000'000'000ull;
    auto push = [&](std::uint16_t seq) {
        return c->push(seq, static_cast<std::uint32_t>(seq) * F, 0x1u,
            aqua::net::kRtpPayloadTypePcm, payload(seq), now);
    };
    for (std::uint16_t s = 0; s <= 20; ++s) {
        push(s);
        now += 2'000'000ull;
    }
    (void)c->pull(out, now);
    // 正常播放：连续 Accepted（deficit 每个 -3），偶发 1 个 Late（+1）→ deficit 恒 0。
    std::uint16_t seq = 21;
    for (int cycle = 0; cycle < 40; ++cycle) {
        for (int i = 0; i < 5; ++i) {
            push(seq++);
            now += 2'000'000ull;
            (void)c->pull(out, now);
        }
        push(static_cast<std::uint16_t>(seq - 30)); // 偶发 Late（落后）
        now += 2'000'000ull;
        (void)c->pull(out, now);
    }
    EXPECT_EQ(c->reanchor_count(), 0u) << "正常 Accepted/Late 比例 deficit 衰减到 0，不触发";
}

// 边界 4：late_reanchor_ms=0 整体关闭（含 deficit 检测）。
TEST(PlayoutControllerTest, LateReanchorDisabledNoDeficitTrigger)
{
    constexpr std::uint32_t F = 96, FB = 8;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 2.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0;
    policy.late_reanchor_ms = 0.0; // 关闭
    auto created = PlayoutController::create(55, F, FB, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    auto payload = [](std::uint64_t s) {
        return std::vector<std::byte>(static_cast<std::size_t>(F) * FB, static_cast<std::byte>(s + 1));
    };
    std::vector<std::byte> out(static_cast<std::size_t>(F) * FB);
    std::uint64_t now = 1'000'000'000ull;
    auto push = [&](std::uint16_t seq) {
        return c->push(seq, static_cast<std::uint32_t>(seq) * F, 0x1u,
            aqua::net::kRtpPayloadTypePcm, payload(seq), now);
    };
    for (std::uint16_t s = 0; s <= 15; ++s) {
        push(s);
        now += 2'000'000ull;
    }
    (void)c->pull(out, now);
    for (int i = 0; i < 11; ++i) {
        now += 2'000'000ull;
        (void)c->pull(out, now);
    } // stall
    std::uint16_t content = 16;
    for (int cycle = 0; cycle < 60; ++cycle) {
        for (int i = 0; i < 5; ++i) {
            push(content++);
            now += 2'000'000ull;
            (void)c->pull(out, now);
        }
        const auto ph = static_cast<std::uint16_t>(c->play_sequence());
        push(static_cast<std::uint16_t>(ph + 1));
        now += 2'000'000ull;
        (void)c->pull(out, now);
    }
    EXPECT_EQ(c->reanchor_count(), 0u) << "late_reanchor_ms=0 时 deficit 检测也关闭";
}

// 边界 5：真实连续 Late burst 仍走原 late_burst，reanchor_count 只 +1（不重复）。
TEST(PlayoutControllerTest, RealConsecutiveLateBurstFiresOnce)
{
    constexpr std::uint32_t F = 96, FB = 8;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 2.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0;
    policy.late_reanchor_ms = 100.0;
    auto created = PlayoutController::create(55, F, FB, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    auto payload = [](std::uint64_t s) {
        return std::vector<std::byte>(static_cast<std::size_t>(F) * FB, static_cast<std::byte>(s + 1));
    };
    std::vector<std::byte> out(static_cast<std::size_t>(F) * FB);
    std::uint64_t now = 1'000'000'000ull;
    auto push = [&](std::uint16_t seq) {
        return c->push(seq, static_cast<std::uint32_t>(seq) * F, 0x1u,
            aqua::net::kRtpPayloadTypePcm, payload(seq), now);
    };
    for (std::uint16_t s = 0; s <= 15; ++s) {
        push(s);
        now += 2'000'000ull;
    }
    (void)c->pull(out, now);
    for (int i = 0; i < 11; ++i) {
        now += 2'000'000ull;
        (void)c->pull(out, now);
    } // playhead ~20
    // 60 个连续 Late（seq<floor，无 Accepted 穿插）→ 原 late_burst 与 deficit 同阈值，
    // 但只应重锚一次（request 互斥 + 重锚后 deficit 清零）。
    for (int i = 0; i < 60; ++i) {
        push(static_cast<std::uint16_t>(i % 20));
        now += 2'000'000ull;
    }
    (void)c->pull(out, now); // 应用重锚
    EXPECT_EQ(c->reanchor_count(), 1u) << "连续 Late burst 只重锚一次，新 detector 不重复";
}

// 回归：网络丢包——无 marker 的 Missing 槽走 PLC/fill（conceal_loss）。
// loss_events 快攻已删——T 是 jitter buffer，不是丢包计数器；乱序/丢失不再经
// 控制律抬 T（旧触发器）。掩盖断言保留，抬 T 断言反转为不变。
TEST(PlayoutControllerTest, NetworkLossConcealsWithoutRaisingTarget)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0;
    auto created = PlayoutController::create(32, kFrameCount, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    std::vector<std::byte> out(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    std::uint64_t now = 1'000'000'000ull;
    ASSERT_EQ(c->push(0, 0, 0x1u, aqua::net::kRtpPayloadTypePcm, payload_for(0), now),
        aqua::net::PacketStorePushResult::Accepted);
    (void)c->pull(out, now);
    // seq 1 空洞（无源断档注解）：推 seq 2，pull slot 1 → 丢包填补
    ASSERT_EQ(c->push(2, 2 * kFrameCount, 0x1u, aqua::net::kRtpPayloadTypePcm, payload_for(2), now),
        aqua::net::PacketStorePushResult::Accepted);
    now += 200'000ull;
    (void)c->pull(out, now);
    EXPECT_GE(c->conceal_loss_slots(), 1u);
    EXPECT_EQ(c->conceal_source_slots(), 0u);
    // 先 prime 慢评估时钟（loss_events=0），再在 5s 窗口内推进 now：慢评估被门控，
    // 隔离验证"丢包不抬 T"（快攻已删，loss_events 只用于 loss_clean 与诊断）。
    c->update_target({ 0.0, 0.0, 0 }, now);
    const auto tc = c->target_changes();
    const auto t0 = c->target_slots();
    c->update_target({ 0.0, 0.0, 1 }, now + 1'000'000ull); // 一次网络丢包 → T 不变
    EXPECT_EQ(c->target_changes(), tc);
    EXPECT_EQ(c->target_slots(), t0);
    c->update_target({ 0.0, 0.0, 1 }, now + 2'000'000ull); // 同一 loss_events 也不抬
    EXPECT_EQ(c->target_slots(), t0);
}

// 回归：几何阈值（~endpoint+callback+slack≈24ms）抓住 70ms 设备切换空档，
// 恰好一次恢复。固定 100ms 阈值会漏掉 70ms（15–25s 缓降的根因）。
TEST(PlayoutControllerTest, RenderGapThresholdCatches70msDeviceSwitch)
{
    constexpr std::uint32_t F = 96; // PCM 2ms
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 4 * 2.0; // T=4 槽
    policy.reanchor_after_rejects = 1000;
    policy.restart_lead_ms = 15.0;
    auto created = PlayoutController::create(55, F, 8, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    c->set_render_gap_threshold_ns(24'000'000ull); // 端点几何阈值
    auto payload = [](std::uint64_t s) {
        return std::vector<std::byte>(static_cast<std::size_t>(F) * 8,
            static_cast<std::byte>(s + 1));
    };
    std::vector<std::byte> out(static_cast<std::size_t>(F) * 8);
    std::uint64_t now = 1'000'000'000ull;
    for (std::uint16_t s = 0; s <= 9; ++s) {
        ASSERT_EQ(c->push(s, s * F, 0x1u, aqua::net::kRtpPayloadTypePcm, payload(s), now),
            aqua::net::PacketStorePushResult::Accepted);
        now += 2'000'000ull;
    }
    (void)c->pull(out, now); // 开播，建立 last_pull
    // 70ms 渲染空档：设备停回调，内容积压（lead 冲高）
    now += 70'000'000ull;
    for (std::uint16_t s = 10; s <= 50; ++s) {
        (void)c->push(s, s * F, 0x1u, aqua::net::kRtpPayloadTypePcm, payload(s), now);
    }
    (void)c->pull(out, now); // gap 70ms > 24ms 且 lead 远超 target+15 → 一次恢复
    EXPECT_EQ(c->render_gap_events(), 1u) << "70ms 空档应被几何阈值抓住并恢复一次";
}

// ---- u64 媒体序号 + exact media 直通 ----
// u16 旧路径（extend_rtp_sequence）在 gap>半窗（32768 槽）时选错 wrap：
// 70000→110000 会被重扩展成 44464（见 PacketStoreTest.SequenceWrapLatchOnLargeGap）。
// u64 重载不走重扩展：extended 就是媒体序号本身。
TEST(PlayoutControllerTest, U64PushLargeGapMapsExtendedWithoutReanchor)
{
    auto c = make_controller(64);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->push(70000ull, 70000ull * kFrameCount, 70000u * kFrameCount, 0x1234u,
                  aqua::net::kRtpPayloadTypePcm, payload_for(70000), 1),
        aqua::net::PacketStorePushResult::Accepted);
    EXPECT_EQ(c->frontier(), 70000u);
    EXPECT_EQ(c->media_frontier(), 70000ull * kFrameCount);
    std::vector<std::byte> out(static_cast<std::size_t>(kFrameCount) * kFrameBytes);
    (void)c->pull(out, 0); // 锚定并播出槽 70000
    EXPECT_EQ(c->play_sequence(), 70001u);

    // 40000 槽大 gap：超容量 → OOW，但 extended 必须是 110000（不是 44464），
    // 且不触发 spurious reanchor、不动播放头。
    EXPECT_EQ(c->push(110000ull, 110000ull * kFrameCount, 110000u * kFrameCount, 0x1234u,
                  aqua::net::kRtpPayloadTypePcm, payload_for(110000), 2),
        aqua::net::PacketStorePushResult::OutOfWindow);
    EXPECT_EQ(c->frontier(), 110000u) << "u64 直通：110000 不应被重扩展成 44464";
    EXPECT_EQ(c->media_frontier(), 70000ull * kFrameCount) << "越窗拒绝不推进 exact media 前沿";
    EXPECT_EQ(c->reanchor_count(), 0u);
    EXPECT_EQ(c->play_sequence(), 70001u);
    // OOW 退出走 DropToTarget（取代 legacy 自由前进）。
    // 前向重锚：抽干态（frontier_empty）OOW 必满足前向谓词（A≥floor+cap ⇒
    // A_frames>H+(cap−T)F）→ 落点 A_frames−T_frames=880000（T=0），不是旧 H−T。
    const auto r = c->pull(out, 0);
    EXPECT_EQ(r.silence_frames, kFrameCount);
    EXPECT_EQ(r.state, PlayoutState::DropToTarget);
    EXPECT_EQ(c->drop_events(), 1u);
    EXPECT_EQ(c->play_sequence(), 110000u) << "前向重锚锚到达头 A−T";
    EXPECT_EQ(c->last_drop_reason(), aqua::audio::DropReason::ForwardReanchor);
    EXPECT_EQ(c->reanchor_count(), 0u) << "drop 与网络缺口重锚分开计数";
}

// exact relative media + 完整元数据必须经 u64 重载原样入库：生产路径走完整
// PacketStoreInput，而不是 store 的 push_u64 便利重载（后者 ts/ssrc 为 0）。
// media_frame 只存不用（sub-slot 由后续消费）；u16 旧路径 media_frame 保持 0。
TEST(PlayoutControllerTest, U64PushStoresExactMediaAndFullMetadata)
{
    auto c = make_controller();
    ASSERT_NE(c, nullptr);
    constexpr std::uint64_t kMediaFrame = 4 * kFrameCount + 7; // frame_index=4，亚槽余数 7
    ASSERT_EQ(c->push(4ull, kMediaFrame, 1234u, 0xABCDu,
                  aqua::net::kRtpPayloadTypePcm, payload_for(4), 1),
        aqua::net::PacketStorePushResult::Accepted);
    // pull_sequence 直拷调用方缓冲（瘦结果 + 元数据）。
    std::array<std::byte, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES> buf { };
    const auto pulled = c->pull_sequence(4, buf);
    ASSERT_EQ(pulled.kind, aqua::net::PacketStorePullKind::Packet);
    EXPECT_EQ(pulled.extended_sequence, 4u);
    EXPECT_EQ(pulled.media_frame, kMediaFrame) << "exact relative media 必须原样取出";
    EXPECT_EQ(pulled.timestamp, 1234u);
    EXPECT_EQ(pulled.ssrc, 0xABCDu);
    EXPECT_EQ(pulled.raw_sequence, 4u); // wire 诊断 = u16 截断
    EXPECT_EQ(c->media_frontier(), kMediaFrame);

    // u16 旧路径行为不变：media_frame 默认 0，也不推进 media 前沿。
    push_audio(*c, 5);
    const auto legacy = c->pull_sequence(5, buf);
    ASSERT_EQ(legacy.kind, aqua::net::PacketStorePullKind::Packet);
    EXPECT_EQ(legacy.media_frame, 0u);
    EXPECT_EQ(c->media_frontier(), kMediaFrame);
}

// 连续流跨 65535→65536：u64 天然不需要 wrap 处理，播放/拒绝路径与 u16 语义一致。
TEST(PlayoutControllerTest, U64PushPlaysAcrossTheU16Wrap)
{
    auto c = make_controller();
    ASSERT_NE(c, nullptr);
    for (std::uint64_t seq = 65534; seq <= 65537; ++seq) {
        ASSERT_EQ(c->push(seq, seq * kFrameCount, static_cast<std::uint32_t>(seq * kFrameCount),
                      0x1234u, aqua::net::kRtpPayloadTypePcm, payload_for(seq), seq),
            aqua::net::PacketStorePushResult::Accepted)
            << "seq=" << seq;
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kFrameCount) * kFrameBytes * 4);
    const auto r = c->pull(out, 0);
    EXPECT_EQ(r.frames_filled, 4u * kFrameCount);
    EXPECT_EQ(r.silence_frames, 0u) << "四槽都是真实包，不应出静音";
    EXPECT_EQ(r.missing_slots, 0u);
    EXPECT_EQ(c->play_sequence(), 65538u);
    EXPECT_EQ(c->frontier(), 65537u);
    EXPECT_EQ(c->reanchor_count(), 0u);
}

// ---- 3:1 锁相盲区 + no_content 落点压制区（端到端 45s 杂音的两个叠加缺陷）----
// 实测指纹（写进注释防误读）：episode 期间 arr2spk 26→11.5ms、play_age≈1ms 不是健康信号，
// 是"贴着前沿播 fill"——lead=0、play≈frontier、late≈360/s、acc≈140/s（3:1）。

// 红测试：3:1 late:accepted 锁相 + lead=0 + store 后方空。
// WASAPI 量化消费 × 平滑到达的离散复现：每周期 3 Late(P-3..P-1) + 1 Accepted(P)，
// pull 4 槽（1 real + 3 fill），play+=4，偏移守恒。deficit 旧算法 3-3×1=0 恒不触发；
// late 分数窗 + lead<target 不衰减的组合必须在 ~400ms 内自愈。
TEST(PlayoutControllerTest, LateFractionLockPhaseReanchorsWithinWindow)
{
    constexpr std::uint32_t F = 96, FB = 8;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 2.0; // T=6 槽（12ms）
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0;
    policy.late_reanchor_ms = 100.0;
    auto created = PlayoutController::create(55, F, FB, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    auto payload = [](std::uint64_t s) {
        return std::vector<std::byte>(static_cast<std::size_t>(F) * FB, static_cast<std::byte>(s + 1));
    };
    std::uint64_t now = 1'000'000'000ull;
    auto push = [&](std::uint64_t s) {
        return c->push(static_cast<std::uint16_t>(s), static_cast<std::uint32_t>(s) * F, 0x1u,
            aqua::net::kRtpPayloadTypePcm, payload(s), now);
    };
    // 建立播放头：推 0..15，一次消费 16 槽 → play 领先、lead=0、store 后方空。
    // （T=6 会 startup jump-to-target，play 落点动态取，不写死。）
    for (std::uint64_t s = 0; s <= 15; ++s) {
        push(s);
        now += 2'000'000ull;
    }
    std::vector<std::byte> out16(static_cast<std::size_t>(F) * FB * 16);
    (void)c->pull(out16, now);
    const std::uint64_t P0 = c->play_sequence();
    ASSERT_GT(P0, 15u);
    ASSERT_EQ(c->lead_frames(), 0u);
    const auto reanc_before = c->reanchor_count();

    // 锁相 60 周期（480ms）：3 Late + 1 Accepted，pull 4 槽，play+=4。
    std::vector<std::byte> out4(static_cast<std::size_t>(F) * FB * 4);
    std::uint64_t P = P0;
    for (int cycle = 0; cycle < 60; ++cycle) {
        for (int i = 3; i >= 1; --i) {
            push(P - i);
            now += 2'000'000ull;
        }
        push(P);
        now += 2'000'000ull;
        (void)c->pull(out4, now);
        P += 4;
    }
    EXPECT_GT(c->reanchor_count(), reanc_before)
        << "3:1 锁相（lead=0、deficit 旧算法净零）必须在窗口内后退重锚自愈，而非等 45s";
    // source 不写死：starving 关衰减后 deficit 与 fraction 双信号，谁先满足谁触发。
    // 3:1@500pps 时 fraction 50 样本=100ms 早于 deficit 50 late=133ms；短暂 burst 则 deficit 先到。
    const auto def_posts = c->reanchor_deficit_posts();
    const auto frac_posts = c->reanchor_fraction_posts();
    EXPECT_TRUE(def_posts > 0 || frac_posts > 0)
        << "触发源必须是 deficit 或 fraction（实测 deficit=" << def_posts
        << " fraction=" << frac_posts << "）";
    EXPECT_LT(c->play_sequence(), P) << "播放头应已后退对齐到达流";
}

// 强制 fraction 用例：低速率（200pps，5ms/包）+ 55% late + lead<target + 窗内 loss 掩盖增长。
// fraction 50 样本=250ms 先于 deficit 50 late≈454ms → fraction 先触发、deficit 被重置不触发。
// 证明 fraction 路径真实可用（高速 3:1 由测试 A 覆盖，此处低速强制 fraction 先到）。
TEST(PlayoutControllerTest, LateFractionFiresFirstAtLowRate)
{
    constexpr std::uint32_t F = 96, FB = 8;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 20 * 2.0; // T=20：使后退落点 seen-T 落在播放头后（accepted 散布前方）
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0;
    policy.late_reanchor_ms = 100.0;
    auto created = PlayoutController::create(55, F, FB, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    auto payload = [](std::uint64_t s) {
        return std::vector<std::byte>(static_cast<std::size_t>(F) * FB, static_cast<std::byte>(s + 1));
    };
    std::uint64_t now = 1'000'000'000ull;
    auto push = [&](std::uint64_t s) {
        return c->push(static_cast<std::uint16_t>(s), static_cast<std::uint32_t>(s) * F, 0x1u,
            aqua::net::kRtpPayloadTypePcm, payload(s), now);
    };
    // 建立播放头领先、store 后方空（长流回收低位槽）。
    for (std::uint64_t s = 0; s <= 70; ++s) {
        push(s);
        now += 5'000'000ull;
    }
    std::vector<std::byte> out71(static_cast<std::size_t>(F) * FB * 71);
    (void)c->pull(out71, now);
    std::uint64_t P = c->play_sequence();
    ASSERT_GT(P, 70u);
    ASSERT_EQ(c->lead_frames(), 0u);
    const auto reanc_before = c->reanchor_count();
    // 每周期 11 Late(P-11..P-1) + 9 Accepted(P..P+8) = 55% late，pull 20 槽，play+=20。
    // 5ms/包 → 200pps；fraction 50 样本=250ms，deficit 50 late≈454ms。
    std::vector<std::byte> out20(static_cast<std::size_t>(F) * FB * 20);
    for (int cycle = 0; cycle < 6; ++cycle) {
        for (int i = 11; i >= 1; --i) {
            push(P - i);
            now += 5'000'000ull;
        }
        for (int i = 0; i < 9; ++i) {
            push(P + i);
            now += 5'000'000ull;
        }
        (void)c->pull(out20, now);
        P += 20;
    }
    EXPECT_GT(c->reanchor_count(), reanc_before) << "55% late 持续流必须自愈";
    EXPECT_GT(c->reanchor_fraction_posts(), 0u) << "低速下 fraction 应先触发";
    EXPECT_EQ(c->reanchor_deficit_posts(), 0u) << "fraction 先触发并重置 deficit，deficit 不应触发";
    EXPECT_LT(c->play_sequence(), P) << "播放头应已后退";
}

// 红测试：隔离压制区——lead=0（published）+ store 后方空 + 前方有 Ready 包。
// 后退落点 seen-T 被 first_available clamp 抬到 >=playhead → 旧代码每次压制。
// no_content 跳过 clamp，落点 seen-T 空洞应被应用。
TEST(PlayoutControllerTest, BackwardReanchorNotSuppressedWhenNoContentBehindPlayhead)
{
    constexpr std::uint32_t F = 96, FB = 8;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 2.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0;
    policy.late_reanchor_ms = 100.0;
    auto created = PlayoutController::create(55, F, FB, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    auto payload = [](std::uint64_t s) {
        return std::vector<std::byte>(static_cast<std::size_t>(F) * FB, static_cast<std::byte>(s + 1));
    };
    std::uint64_t now = 1'000'000'000ull;
    // 推超过容量（55）的流，使低位槽被模复用回收——消费后 store 后方真正空
    // （first_available=nullopt），复现实机"跑了很久"的几何，而非短测试的陈旧 Ready。
    for (std::uint64_t s = 0; s <= 70; ++s) {
        c->push(static_cast<std::uint16_t>(s), static_cast<std::uint32_t>(s) * F, 0x1u,
            aqua::net::kRtpPayloadTypePcm, payload(s), now);
        now += 2'000'000ull;
    }
    std::vector<std::byte> out71(static_cast<std::size_t>(F) * FB * 71);
    (void)c->pull(out71, now); // play 领先、published lead=0、store 后方空
    const std::uint64_t P0 = c->play_sequence();
    ASSERT_GT(P0, 70u);
    ASSERT_EQ(c->lead_frames(), 0u);
    // 前方放一个 Ready 包（Accepted 未消费）→ first_available=P0+2 >= play（后方无存货）。
    ASSERT_EQ(c->push(P0 + 2, static_cast<std::uint32_t>(P0 + 2) * F, 0x1u,
                  aqua::net::kRtpPayloadTypePcm, payload(P0 + 2), now),
        aqua::net::PacketStorePushResult::Accepted);
    const auto supp_before = c->reanchor_suppressed();
    const auto reanc_before = c->reanchor_count();
    // 模拟 detector 投递后退请求（apply 会重算 target=seen-T=(P0+2)-6 < P0）。
    c->request_reanchor(0, PlayoutReanchorReason::LateBurst);
    std::vector<std::byte> out(static_cast<std::size_t>(F) * FB);
    (void)c->pull(out, now); // apply 入口 published lead=0 → no_content
    EXPECT_GT(c->reanchor_count(), reanc_before)
        << "lead=0 后方空时后退请求不应被 first_available clamp 压制";
    EXPECT_EQ(c->reanchor_suppressed(), supp_before) << "压制计数不应增长";
    EXPECT_LT(c->play_sequence(), P0) << "播放头应后退到 seen-T";
}

// 绿测试 B（经典几何）：store 空（first_available=nullopt）、播放头领先、连续 Late。
// 经典后退路径必须仍应用且 suppressed=0——clamp 豁免不能破坏它。
TEST(PlayoutControllerTest, ClassicLateBurstEmptyStoreAppliesWithoutSuppression)
{
    constexpr std::uint32_t F = 96, FB = 8;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0;
    policy.pcm_fill_ms = 0.0;
    policy.late_reanchor_ms = 1.0; // ~6 包阈值
    auto created = PlayoutController::create(32, F, FB, std::byte { 0 }, policy,
        AudioEncoding::PCM_F32LE);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    auto payload = [](std::uint64_t s) {
        return std::vector<std::byte>(static_cast<std::size_t>(F) * FB, static_cast<std::byte>(s + 1));
    };
    std::vector<std::byte> out(static_cast<std::size_t>(F) * FB);
    c->push(0, 0, 0x1u, aqua::net::kRtpPayloadTypePcm, payload(0), 1'000'000'000ull);
    (void)c->pull(out, 1'000'000'000ull);
    for (int i = 0; i < 20; ++i) {
        (void)c->pull(out, 1'000'000'000ull + static_cast<std::uint64_t>(i + 1) * 10'000'000ull);
    }
    ASSERT_GT(c->play_sequence(), 10u);
    const auto supp_before = c->reanchor_suppressed();
    for (std::uint64_t s = 1; s <= 8; ++s) {
        c->push(static_cast<std::uint16_t>(s), static_cast<std::uint32_t>(s) * F, 0x1u,
            aqua::net::kRtpPayloadTypePcm, payload(s), 0);
    }
    (void)c->pull(out, 1'000'000'000ull + 400'000'000ull);
    EXPECT_EQ(c->reanchor_count(), 1u) << "经典连续 Late 后退仍应用";
    EXPECT_EQ(c->reanchor_suppressed(), supp_before) << "经典几何不应被压制";
}

// 绿测试 C：正常薄 lead + 偶发 Late（20%，远低于 50% 分数阈值）不误触发。
TEST(PlayoutControllerTest, NormalThinLeadJitterDoesNotTriggerFraction)
{
    constexpr std::uint32_t F = 96, FB = 8;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 2.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0;
    policy.late_reanchor_ms = 100.0;
    auto created = PlayoutController::create(55, F, FB, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    auto payload = [](std::uint64_t s) {
        return std::vector<std::byte>(static_cast<std::size_t>(F) * FB, static_cast<std::byte>(s + 1));
    };
    std::vector<std::byte> out(static_cast<std::size_t>(F) * FB);
    std::uint64_t now = 1'000'000'000ull;
    auto push = [&](std::uint64_t s) {
        return c->push(static_cast<std::uint16_t>(s), static_cast<std::uint32_t>(s) * F, 0x1u,
            aqua::net::kRtpPayloadTypePcm, payload(s), now);
    };
    for (std::uint64_t s = 0; s <= 20; ++s) {
        push(s);
        now += 2'000'000ull;
    }
    (void)c->pull(out, now);
    // 每周期 8 Accepted + 2 Late（20%），lead 在 target 附近波动。
    std::uint64_t seq = 21;
    for (int cycle = 0; cycle < 80; ++cycle) {
        for (int i = 0; i < 8; ++i) {
            push(seq++);
            now += 2'000'000ull;
            (void)c->pull(out, now);
        }
        push(seq - 40);
        now += 2'000'000ull;
        (void)c->pull(out, now);
        push(seq - 38);
        now += 2'000'000ull;
        (void)c->pull(out, now);
    }
    EXPECT_EQ(c->reanchor_count(), 0u) << "正常薄 lead 偶发 Late（20%）不应触发后退重锚";
}

// ---- 亚槽洞精确（u64 media_frame，F=8）----

// 包精确起点 m=k×F+r（亚槽余数 r）：P<m 的洞 [P,m) 精确出静音，不再被槽量化丢掉。
TEST(PlayoutControllerTest, SubSlotHoleBeforePacketIsPreserved)
{
    auto c = make_controller(); // F=8, FB=4, fill off
    ASSERT_NE(c, nullptr);
    const auto p0 = payload_for(0);
    const auto p1 = payload_for(1);
    ASSERT_EQ(c->push(0ull, 0ull, 0u, 0x1u, aqua::net::kRtpPayloadTypePcm, p0, 1),
        aqua::net::PacketStorePushResult::Accepted);
    // seq1 mf11 = 8+3 → m=11，亚槽余数 3（源跳 11 帧而非 8）
    ASSERT_EQ(c->push(1ull, 11ull, 11u, 0x1u, aqua::net::kRtpPayloadTypePcm, p1, 2),
        aqua::net::PacketStorePushResult::Accepted);
    std::vector<std::byte> out(19 * 4); // 8 + 3 洞 + 8
    const auto r = c->pull(out, 0);
    EXPECT_EQ(r.frames_filled, 19u);
    EXPECT_EQ(r.silence_frames, 3u) << "亚槽洞 [8,11) 精确 3 帧";
    for (std::uint32_t i = 0; i < 8; ++i) {
        EXPECT_EQ(out[i * 4], p0[i * 4]) << "packet0 frame " << i;
    }
    for (std::uint32_t i = 8; i < 11; ++i) {
        EXPECT_EQ(out[i * 4], std::byte { 0 }) << "hole frame " << i;
    }
    for (std::uint32_t i = 0; i < 8; ++i) {
        EXPECT_EQ(out[(11 + i) * 4], p1[i * 4]) << "packet1 frame " << i;
    }
    EXPECT_EQ(c->play_sequence(), 2u);
}

// 累积亚槽余数：每包 r+=3，洞逐段精确（8+3+8+3+8+3+8=41 帧，9 静音）。
TEST(PlayoutControllerTest, SubSlotRemaindersAccumulatePrecisely)
{
    auto c = make_controller();
    ASSERT_NE(c, nullptr);
    for (std::uint64_t s = 0; s < 4; ++s) {
        const auto mf = s * 11; // m=0,11,22,33（每包余数 +3）
        const auto p = payload_for(s);
        ASSERT_EQ(c->push(s, mf, static_cast<std::uint32_t>(mf), 0x1u,
                      aqua::net::kRtpPayloadTypePcm, p, s + 1),
            aqua::net::PacketStorePushResult::Accepted);
    }
    std::vector<std::byte> out(41 * 4);
    const auto r = c->pull(out, 0);
    EXPECT_EQ(r.frames_filled, 41u);
    EXPECT_EQ(r.silence_frames, 9u) << "3 段亚槽洞各 3 帧";
    EXPECT_EQ(c->play_sequence(), 4u);
}

// 对齐 u64 流（m=k×F，余数 0）：无亚槽洞，逐字节 exact（回归护栏）。
TEST(PlayoutControllerTest, AlignedU64StreamHasNoSubSlotHole)
{
    auto c = make_controller();
    ASSERT_NE(c, nullptr);
    for (std::uint64_t s = 0; s < 5; ++s) {
        const auto p = payload_for(s);
        ASSERT_EQ(c->push(s, s * 8, static_cast<std::uint32_t>(s * 8), 0x1u,
                      aqua::net::kRtpPayloadTypePcm, p, s + 1),
            aqua::net::PacketStorePushResult::Accepted);
    }
    std::vector<std::byte> out(40 * 4);
    const auto r = c->pull(out, 0);
    EXPECT_EQ(r.frames_filled, 40u);
    EXPECT_EQ(r.silence_frames, 0u);
    EXPECT_EQ(r.missing_slots, 0u);
    for (std::uint64_t s = 0; s < 5; ++s) {
        const auto p = payload_for(s);
        for (std::uint32_t i = 0; i < 8; ++i) {
            EXPECT_EQ(out[(s * 8 + i) * 4], p[i * 4]);
        }
    }
}

// ---- 亚槽洞源/网络分类 + 槽当量 conceal 计数 ----

// 源亚槽洞（marker 佐证恢复包精确起点 gap_until_media）→ conceal_src，静音，不计 loss。
TEST(PlayoutControllerTest, SourceSubSlotHoleCountsConcealSource)
{
    auto c = make_controller(); // F=8, fill off
    ASSERT_NE(c, nullptr);
    const auto p0 = payload_for(0);
    ASSERT_EQ(c->push(0ull, 0ull, 0u, 0x1u, aqua::net::kRtpPayloadTypePcm, p0, 1),
        aqua::net::PacketStorePushResult::Accepted);
    std::vector<std::byte> out8(8 * 4);
    (void)c->pull(out8, 0); // P=8，播完 seq0
    c->note_source_gap(0); // 源静默
    const auto p1 = payload_for(1);
    // 恢复包 m=11（亚槽余数 3）→ gap_until_media=11
    ASSERT_EQ(c->push(1ull, 11ull, 11u, 0x1u, aqua::net::kRtpPayloadTypePcm, p1, 2),
        aqua::net::PacketStorePushResult::Accepted);
    std::vector<std::byte> out(11 * 4); // 洞 3 + 包 8
    const auto r = c->pull(out, 0);
    EXPECT_EQ(r.silence_frames, 3u);
    EXPECT_GE(c->conceal_source_slots(), 1u) << "源亚槽洞计 conceal_src";
    EXPECT_EQ(c->conceal_loss_slots(), 0u);
}

// 网络亚槽洞（无 marker）→ conceal_loss + fill（与槽级 Missing 共用时间域渲染器），不计 src。
TEST(PlayoutControllerTest, NetworkSubSlotHoleCountsConcealLossAndFills)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0; // fill on
    auto created = PlayoutController::create(32, 8, 4, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    const auto p0 = payload_for(0);
    ASSERT_EQ(c->push(0ull, 0ull, 0u, 0x1u, aqua::net::kRtpPayloadTypePcm, p0, 1),
        aqua::net::PacketStorePushResult::Accepted);
    std::vector<std::byte> out8(8 * 4);
    (void)c->pull(out8, 0); // P=8，历史里已有真实 PCM
    const auto p1 = payload_for(1);
    ASSERT_EQ(c->push(1ull, 11ull, 11u, 0x1u, aqua::net::kRtpPayloadTypePcm, p1, 2),
        aqua::net::PacketStorePushResult::Accepted); // 无 marker → 网络
    std::vector<std::byte> out(11 * 4);
    const auto r = c->pull(out, 0);
    EXPECT_EQ(c->conceal_source_slots(), 0u);
    EXPECT_GE(c->conceal_loss_slots(), 1u) << "网络亚槽洞计 conceal_loss";
    EXPECT_GE(r.fill_slots, 1u) << "网络亚槽洞帧粒度 fill";
}

// 槽当量计数单调增：多个亚槽洞 → conceal_loss_slots_ 逐洞 +1（fill_growing 窗内增量联动）。
TEST(PlayoutControllerTest, SubSlotHolesGrowConcealLossSlotEquivalent)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 50.0;
    auto created = PlayoutController::create(32, 8, 4, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    // seq0 mf0, seq1 mf11, seq2 mf22, seq3 mf33（每包余数 +3，无 marker → 网络洞）
    for (std::uint64_t s = 0; s < 4; ++s) {
        const auto p = payload_for(s);
        ASSERT_EQ(c->push(s, s * 11, static_cast<std::uint32_t>(s * 11), 0x1u,
                      aqua::net::kRtpPayloadTypePcm, p, s + 1),
            aqua::net::PacketStorePushResult::Accepted);
    }
    std::vector<std::byte> out(41 * 4);
    (void)c->pull(out, 0);
    // 3 个亚槽洞：[8,11) 触槽 1（1）、[19,22) 触槽 2（1）、[30,33) 跨槽 3/4（2）→ 槽当量 4。
    EXPECT_EQ(c->conceal_loss_slots(), 4u) << "洞触及每槽 +1（跨槽洞计多槽）";
    EXPECT_EQ(c->conceal_source_slots(), 0u);
}

// ---- 重锚精确落点 P=H−T + Missing 长洞跳 ----

// u64 backward 重锚由 DropToTarget 接管（push 不再投递、手动 LateBurst
// 不承接）。有内容的修剪落点 P_t=H−T（H=media_frontier+F 亚槽），P_t 槽内偏移保留；
// Starved 超时若目标范围含有被跳过但仍 Ready 的槽，则保持播放头单调并重新预缓冲。
// 前向重锚迁移：抽干态 OOW 必触发前向重锚（A−T 落点，见 playout_stopgap_test.cpp 硬回归），
// 本用例改 hold 超时触发（目标区间无隐藏 Ready 槽）以覆盖 H−T 亚槽精确落点。
TEST(PlayoutControllerTest, DropToTargetLandsExactMediaDepthT)
{
    constexpr std::uint32_t F = 96, FB = 8;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 2.0; // T=6 槽=576 帧
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    policy.late_reanchor_ms = 100.0;
    auto created = PlayoutController::create(55, F, FB, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    auto payload = [](std::uint64_t s) {
        return std::vector<std::byte>(static_cast<std::size_t>(F) * FB, static_cast<std::byte>(s + 1));
    };
    // u64 seq0..10，media_frame=seq×96+50（亚槽余数 50）→ media_frontier=1010。
    for (std::uint64_t s = 0; s <= 10; ++s) {
        const auto mf = s * 96 + 50;
        ASSERT_EQ(c->push(s, mf, static_cast<std::uint32_t>(mf), 0x1u,
                      aqua::net::kRtpPayloadTypePcm, payload(s), s + 1),
            aqua::net::PacketStorePushResult::Accepted);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(F) * FB * 12);
    (void)c->pull(out, 0); // 开播跳 P=H−T=530，消费 12 槽 → P=1682（抽干越前沿）
    const auto H = c->media_frontier() + F; // 1010+96=1106（亚槽 +F）
    EXPECT_EQ(H, 1106u);
    ASSERT_GT(c->playhead_media(), 530u);
    // hold 超时触发 DropToTarget（A≈H：last_seen=10 → A_frames=960<H，前向谓词假）。
    // hold_cap=min(110−12−2,200)=96ms=4608 帧；每拍交付 1152 帧 → 4 拍 hold 后超时。
    aqua::audio::PlayoutPullResult r { };
    bool dropped = false;
    for (int i = 0; i < 10 && !dropped; ++i) {
        r = c->pull(out, 1'000'000'000ull + static_cast<std::uint64_t>(i) * 2'000'000ull);
        dropped = r.state == PlayoutState::DropToTarget;
    }
    EXPECT_TRUE(dropped);
    EXPECT_EQ(c->drop_events(), 1u);
    EXPECT_EQ(c->reanchor_count(), 0u) << "DropToTarget 与网络缺口重锚分开计数";
    EXPECT_EQ(c->playhead_media(), 530u) << "P_t=H−T=530 精确，不槽量化到 5×96=480";
    EXPECT_EQ(c->play_sequence(), 5u) << "k_t=floor(530/96)=5";
    EXPECT_EQ(H - c->playhead_media(), 576u) << "精确 BL==T（576 帧）";
    EXPECT_EQ(c->lead_frames(), 576u) << "exact BL gate ready，published_lead=精确 BL";
    EXPECT_EQ(c->last_drop_reason(), aqua::audio::DropReason::HoldTimeout);
    EXPECT_EQ(c->forward_reanchors(), 0u);
}

// Missing 长洞（>cap）精确跳 P=m_next−T（first_available_media 真值），深度==T。
TEST(PlayoutControllerTest, MissingLongHoleJumpsToNextMinusTarget)
{
    constexpr std::uint32_t F = 96, FB = 8;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 2 * 2.0; // T=2 槽=192 帧
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    policy.max_plc_ms = 50.0; // cap=25 包=2400 帧
    auto created = PlayoutController::create(55, F, FB, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    auto payload = [](std::uint64_t s) {
        return std::vector<std::byte>(static_cast<std::size_t>(F) * FB, static_cast<std::byte>(s + 1));
    };
    // seq0/1/2 起播；exact startup 跳 P=H−T=288−192=96，消费 3 槽后 P=384。
    for (std::uint64_t s = 0; s <= 2; ++s) {
        ASSERT_EQ(c->push(s, s * 96, static_cast<std::uint32_t>(s * 96), 0x1u,
                      aqua::net::kRtpPayloadTypePcm, payload(s), s + 1),
            aqua::net::PacketStorePushResult::Accepted);
    }
    std::vector<std::byte> out1(static_cast<std::size_t>(F) * FB * 3);
    (void)c->pull(out1, 0);
    EXPECT_EQ(c->playhead_media(), 384u);
    // 再推 seq30 m=2880（已 started，不触发 startup jump），长洞 2496>cap2400。
    ASSERT_EQ(c->push(30ull, 2880ull, 2880u, 0x1u, aqua::net::kRtpPayloadTypePcm, payload(30), 4),
        aqua::net::PacketStorePushResult::Accepted);
    // 长洞跳：P 384→2880−192=2688，静音 2304 帧。
    std::vector<std::byte> out2(2304 * FB);
    const auto r = c->pull(out2, 0);
    EXPECT_EQ(r.silence_frames, 2304u);
    EXPECT_EQ(r.missing_slots, 24u) << "2304 帧静音跨 24 个 96 帧槽，不能只计一次 Missing";
    EXPECT_EQ(c->playhead_media(), 2688u) << "P=m_next−T=2688";
    EXPECT_EQ(2880u - c->playhead_media(), 192u) << "跳后深度==T";
}

// 验收：479/480/481 亚槽跳变循环不累积偏移、不触发量化 late_burst。
// 旧槽量化播放头会把亚槽余数丢成隐性速率误差→累积偏移→late_burst；exact P 跟踪 mf 无漂移。
TEST(PlayoutControllerTest, NoQuantizationLateBurstOnSubSlotStream)
{
    constexpr std::uint32_t F = 96, FB = 8;
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 2.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    policy.late_reanchor_ms = 100.0;
    auto created = PlayoutController::create(55, F, FB, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    auto payload = [](std::uint64_t s) {
        return std::vector<std::byte>(static_cast<std::size_t>(F) * FB, static_cast<std::byte>(s + 1));
    };
    std::uint64_t mf = 0;
    std::vector<std::byte> out(static_cast<std::size_t>(481) * FB);
    for (int i = 0; i < 40; ++i) {
        const std::uint32_t step = (i % 3 == 0) ? 479 : (i % 3 == 1) ? 480
                                                                     : 481;
        mf += step;
        const auto seq = mf / F;
        ASSERT_EQ(c->push(seq, mf, static_cast<std::uint32_t>(mf), 0x1u,
                      aqua::net::kRtpPayloadTypePcm, payload(seq), i + 1),
            aqua::net::PacketStorePushResult::Accepted);
        // 消费 step 帧（== mf 增量），播放头精确跟踪 mf，不跑前/落后。
        (void)c->pull(std::span<std::byte>(out.data(), static_cast<std::size_t>(step) * FB), 0);
    }
    EXPECT_EQ(c->reanchor_count(), 0u) << "亚槽跳变循环不应触发量化 late_burst（exact P 无累积偏移）";
    EXPECT_EQ(c->forward_jumps(), 0u) << "无未声明前推";
}

// ---- Recover 状态机骨架 + Starved hold（u64 exact 路径）----
//
// Starved（H≤P、无 marker、无 producer OOW）
// 时 P 完全不动、不 pull、输出静音；hold 期 forward_jumps 豁免、lead/BL 仍发布（=0）。
// u16 槽基路径保持冻结（旧边界依赖 stall 期 P 自由前进），hold 只走 has_u64_media。

namespace {

constexpr std::uint32_t kHoldF = 96; // 2 ms 槽
constexpr std::uint32_t kHoldFB = 4; // f32 单声道

std::vector<std::byte> hold_payload(std::uint64_t s)
{
    return std::vector<std::byte>(static_cast<std::size_t>(kHoldF) * kHoldFB,
        static_cast<std::byte>((s + 1) & 0xFF));
}

std::unique_ptr<PlayoutController> make_hold_controller(double target_ms, double fill_ms)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = target_ms;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = fill_ms;
    policy.late_reanchor_ms = 100.0;
    auto created = PlayoutController::create(55, kHoldF, kHoldFB, std::byte { 0 }, policy,
        AudioEncoding::PCM_F32LE);
    EXPECT_TRUE(created.has_value());
    return created.has_value() ? std::move(*created) : nullptr;
}

void push_aligned(PlayoutController& c, std::uint64_t s, std::uint64_t arrival)
{
    const auto mf = s * kHoldF;
    EXPECT_EQ(c.push(s, mf, static_cast<std::uint32_t>(mf), 0x1u,
                  aqua::net::kRtpPayloadTypePcm, hold_payload(s), arrival),
        aqua::net::PacketStorePushResult::Accepted)
        << "seq=" << s;
}

} // namespace

// 必测 1：hold 5 拍 → P 不动、forward_jumps 不增、无 xrun（每拍交付满帧）、恢复后 BL 正确。
// 修复前（legacy no_content 自由前进）：5 拍把 P 推过前沿 480 帧，恢复包全 Late、BL 错 → 红。
TEST(PlayoutControllerTest, StarvedHoldFreezesPlayheadAndRecoversAtDepth)
{
    auto c = make_hold_controller(6 * 2.0, 0.0); // T=6 槽=576 帧，fill off
    ASSERT_NE(c, nullptr);
    // 建线：seq0..11 对齐流，H = 11×96 + 96 = 1152。
    for (std::uint64_t s = 0; s <= 11; ++s) {
        push_aligned(*c, s, s + 1);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB); // 每拍 1 槽
    // 首拍开播跳 P=H−T=576，消费 96 → P=672；再 5 拍抽干到 P=1152=H。
    (void)c->pull(out, 0);
    for (int i = 0; i < 5; ++i) {
        (void)c->pull(out, 0);
    }
    ASSERT_EQ(c->playhead_media(), 1152u) << "构造：抽干到前沿 P=H=1152";
    const auto hold_p = c->playhead_media();
    const auto fj_before = c->forward_jumps();

    // hold 5 拍：P 完全不动、每拍交付满帧（无 xrun）、forward_jumps 不增、BL 发布 0。
    for (int i = 0; i < 5; ++i) {
        const auto r = c->pull(out, 0);
        EXPECT_EQ(r.frames_filled, kHoldF) << "hold 拍 " << i << " 必须交付满帧（无 xrun）";
        EXPECT_EQ(r.silence_frames, kHoldF) << "hold 输出静音";
        EXPECT_EQ(r.missing_slots, 0u) << "hold 不 pull、不计掩盖";
        EXPECT_EQ(c->playhead_media(), hold_p) << "hold 拍 " << i << " P 必须不动";
        EXPECT_EQ(c->forward_jumps(), fj_before) << "hold 期 forward_jumps 豁免";
        EXPECT_EQ(c->lead_frames(), 0u) << "hold 期 BL=H−P≤0 发布 0";
        EXPECT_EQ(c->state(), PlayoutState::Starved) << "hold 拍状态 Starved";
    }

    // 恢复：seq12..17 对齐到达（H=1728），P 从冻结点续播，BL 精确回到 H−P。
    for (std::uint64_t s = 12; s <= 17; ++s) {
        push_aligned(*c, s, 100 + s);
    }
    const auto r = c->pull(out, 0);
    EXPECT_EQ(c->playhead_media(), 1248u) << "恢复首拍 P=1152+96";
    EXPECT_EQ(r.silence_frames, 0u) << "恢复播真实音频";
    EXPECT_EQ(c->lead_frames(), 480u) << "恢复后 BL=H−P=1728−1248=480";
    EXPECT_EQ(c->forward_jumps(), fj_before) << "恢复推进 96==交付 96，不前推";
    EXPECT_EQ(c->reanchor_count(), 0u) << "hold→恢复零重锚";
    EXPECT_EQ(c->state(), PlayoutState::Content) << "恢复回到 Content";
}

// 必测 2：同帧数（192 帧）下 P<m 走 conceal（P 前进 + 掩盖计数）、H≤P 走 hold（P 不动 +
// 零掩盖），两条路径不混。修复前 H≤P 用例自由前进 → 红。
TEST(PlayoutControllerTest, KnownHoleConcealsWhileFrontierEmptyHolds)
{
    constexpr std::uint32_t kPullFrames = 192;
    std::vector<std::byte> out(static_cast<std::size_t>(kPullFrames) * kHoldFB);

    // A：已知亚槽洞 P<m 且 H>P → Conceal，P 前进、网络洞计 conceal_loss。
    {
        auto c = make_hold_controller(0.0, 50.0); // T=0 立即开播，fill on
        ASSERT_NE(c, nullptr);
        const auto p0 = hold_payload(0);
        const auto p1 = hold_payload(1);
        ASSERT_EQ(c->push(0ull, 0ull, 0u, 0x1u, aqua::net::kRtpPayloadTypePcm, p0, 1),
            aqua::net::PacketStorePushResult::Accepted);
        // seq1 m=99（亚槽余数 3）→ H=195>P，洞 [96,99)。
        ASSERT_EQ(c->push(1ull, 99ull, 99u, 0x1u, aqua::net::kRtpPayloadTypePcm, p1, 2),
            aqua::net::PacketStorePushResult::Accepted);
        const auto r = c->pull(out, 0);
        EXPECT_EQ(r.frames_filled, kPullFrames);
        EXPECT_EQ(c->playhead_media(), 192u) << "Conceal：P 前进（洞后继续播）";
        EXPECT_GE(c->conceal_loss_slots(), 1u) << "已知网络洞计 conceal_loss";
        EXPECT_GE(r.fill_slots, 1u) << "网络洞帧粒度 fill";
        EXPECT_EQ(c->state(), PlayoutState::Conceal) << "P<m 且 H>P 走 Conceal";
    }

    // B：前沿无内容 H≤P（同 192 帧）→ Starved hold，P 不动、零掩盖。
    {
        auto c = make_hold_controller(0.0, 50.0);
        ASSERT_NE(c, nullptr);
        push_aligned(*c, 0, 1);
        push_aligned(*c, 1, 2); // 对齐流 H=192
        (void)c->pull(out, 0); // 抽干 P=192=H（Content 拍）
        ASSERT_EQ(c->playhead_media(), 192u);
        const auto hold_p = c->playhead_media();
        const auto loss_before = c->conceal_loss_slots();
        const auto fj_before = c->forward_jumps();
        const auto r = c->pull(out, 0); // H≤P → hold
        EXPECT_EQ(r.frames_filled, kPullFrames) << "hold 交付满帧（无 xrun）";
        EXPECT_EQ(r.silence_frames, kPullFrames) << "hold 输出静音";
        EXPECT_EQ(r.missing_slots, 0u) << "hold 不计掩盖（与 Conceal 不混）";
        EXPECT_EQ(c->playhead_media(), hold_p) << "Starved：P 完全不动";
        EXPECT_EQ(c->conceal_loss_slots(), loss_before) << "hold 零掩盖计数";
        EXPECT_EQ(c->forward_jumps(), fj_before) << "hold forward_jumps 豁免";
        EXPECT_EQ(c->state(), PlayoutState::Starved) << "H≤P 走 Starved hold（与 Conceal 不混）";
    }
}

// ---- SourceSilence marker ratchet（u64 exact，P 随 marker 单调前进）----
//
// marker 确认源静默时 P=max(P, marker_media−T) + floor 同步（不是 hold）；
// 两 marker 间 P 不动；marker 丢失末次+名义率外推，>2×周期转 Starved；BL>0 有内容走
// Content 不 ratchet。长静默恢复零重锚/depth==T（floor 随 ratchet 同步，恢复包非 OOW）。

namespace {

constexpr std::uint64_t kMarkerPeriodNs = 100'000'000ull; // CLOCK_MARKER_THROTTLE
constexpr std::uint64_t kMarkerFrames = 4800;             // 100ms × 48k
constexpr std::uint64_t kSilenceT = 576;                  // T=6 槽×96

std::unique_ptr<PlayoutController> make_silence_controller(double fill_ms = 0.0)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 2.0; // T=6 槽=576 帧
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = fill_ms;
    policy.late_reanchor_ms = 100.0;
    policy.restart_gap_ms = 10000; // 隔离 ratchet：禁渲染断流重锚干扰
    auto created = PlayoutController::create(55, kHoldF, kHoldFB, std::byte { 0 }, policy,
        AudioEncoding::PCM_F32LE);
    EXPECT_TRUE(created.has_value());
    return created.has_value() ? std::move(*created) : nullptr;
}

void seed_content(PlayoutController& c, SourceClockTracker& tracker, std::uint64_t n)
{
    for (std::uint64_t s = 0; s < n; ++s) {
        const auto mf = s * kHoldF;
        EXPECT_EQ(c.push(s, mf, static_cast<std::uint32_t>(mf), 0x1u,
                      aqua::net::kRtpPayloadTypePcm, hold_payload(s), s + 1),
            aqua::net::PacketStorePushResult::Accepted);
        tracker.observe(s, static_cast<std::uint32_t>(mf), 0x1u,
            static_cast<std::int64_t>(s + 1));
        tracker.publish(s * kHoldF, 0, 0, 0);
    }
}

void drain_to_frontier(PlayoutController& c)
{
    std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
    (void)c.pull(out, 1'000'000'000ull); // 开播跳 P=H−T，消费 96
    for (int i = 0; i < 5; ++i) {
        (void)c.pull(out, 1'000'000'000ull + static_cast<std::uint64_t>(i + 1) * 2'000'000ull);
    }
}

void feed_marker(PlayoutController& c, SourceClockTracker& tracker, std::uint64_t media,
    std::uint64_t now_ns)
{
    tracker.note_marker(static_cast<std::uint32_t>(media), 0x1u,
        static_cast<std::int64_t>(now_ns));
    tracker.publish(c.play_sequence() * kHoldF, 0, 0, 0);
}

} // namespace

// 长静默（600ms > capacity 110ms）：P 钉 S−T、两 marker 间不动、SourceSilence 不落 Starved、
// forward_jumps 豁免；恢复零重锚 + depth==T（floor 随 ratchet 同步 → 恢复包 Accepted 非 OOW）。
TEST(PlayoutControllerTest, SourceSilenceRatchetPinsPlayheadAndRecoversZeroReanchor)
{
    SourceClockTracker tracker(48000);
    auto c = make_silence_controller();
    ASSERT_NE(c, nullptr);
    c->set_source_clock(&tracker);
    seed_content(*c, tracker, 12); // H=1152
    drain_to_frontier(*c);
    ASSERT_EQ(c->playhead_media(), 1152u) << "构造：抽干到 P=H=1152";
    c->note_source_gap(0); // marker 确认源静默
    const auto fj0 = c->forward_jumps();
    std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
    std::uint64_t now = 2'000'000'000ull;
    std::uint64_t S = 1152;
    for (int k = 0; k < 6; ++k) {
        S += kMarkerFrames;
        feed_marker(*c, tracker, S, now);
        const auto r = c->pull(out, now);
        EXPECT_EQ(c->state(), PlayoutState::SourceSilence) << "marker 态 SourceSilence（不落 Starved）";
        EXPECT_EQ(c->playhead_media(), S - kSilenceT) << "P 钉 S−T（100ms 内）";
        EXPECT_EQ(r.silence_frames, kHoldF) << "SourceSilence 输出静音";
        EXPECT_EQ(c->reanchor_count(), 0u) << "ratchet 不是重锚";
        EXPECT_EQ(c->forward_jumps(), fj0) << "ratchet 前推豁免";
        // 两 marker 间（+50ms < 周期）P 不动、不回拨。
        (void)c->pull(out, now + 50'000'000ull);
        EXPECT_EQ(c->playhead_media(), S - kSilenceT) << "两 marker 间 P 不动";
        EXPECT_EQ(c->state(), PlayoutState::SourceSilence);
        EXPECT_EQ(c->forward_jumps(), fj0);
        now += kMarkerPeriodNs;
    }
    // 恢复：内容在末次 marker 位置 S resume。floor 已随 ratchet 推到 P 槽 → Accepted（非 OOW）。
    const auto seq = S / kHoldF;
    ASSERT_EQ(c->push(seq, S, static_cast<std::uint32_t>(S), 0x1u,
                  aqua::net::kRtpPayloadTypePcm, hold_payload(seq), now),
        aqua::net::PacketStorePushResult::Accepted)
        << "floor 同步：恢复包必须 Accepted 非 OOW";
    tracker.observe(seq, static_cast<std::uint32_t>(S), 0x1u, static_cast<std::int64_t>(now));
    tracker.publish(c->play_sequence() * kHoldF, 0, 0, 0);
    const auto r = c->pull(out, now); // 播 T 深度洞首 96 帧（源静音），P 前进 96
    EXPECT_EQ(c->reanchor_count(), 0u) << "长静默恢复零重锚";
    EXPECT_EQ(c->lead_frames(), kSilenceT) << "恢复 depth==T（延迟不变）";
    EXPECT_EQ(c->forward_jumps(), fj0);
    EXPECT_EQ(r.silence_frames, kHoldF) << "T 深度洞按源静音掩盖";
}

// marker 丢失：>1 周期名义率外推（P 继续前进），>2×周期无 marker/内容 → Starved（P 完全不动）。
TEST(PlayoutControllerTest, SourceSilenceMarkerLossExtrapolatesThenStarves)
{
    SourceClockTracker tracker(48000);
    auto c = make_silence_controller();
    ASSERT_NE(c, nullptr);
    c->set_source_clock(&tracker);
    seed_content(*c, tracker, 12);
    drain_to_frontier(*c);
    c->note_source_gap(0);
    const auto fj0 = c->forward_jumps();
    std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
    const std::uint64_t now = 2'000'000'000ull;
    feed_marker(*c, tracker, 5952, now); // S=1152+4800
    (void)c->pull(out, now);
    EXPECT_EQ(c->playhead_media(), 5952u - kSilenceT); // 5376
    EXPECT_EQ(c->state(), PlayoutState::SourceSilence);
    // +150ms（周期<elapsed<2×周期）：末次 marker + 名义率外推 S=5952+48000×0.15=13152。
    (void)c->pull(out, now + 150'000'000ull);
    EXPECT_EQ(c->playhead_media(), 13152u - kSilenceT) << "marker 丢失名义率外推 P=12576";
    EXPECT_EQ(c->state(), PlayoutState::SourceSilence);
    EXPECT_EQ(c->forward_jumps(), fj0);
    // +250ms（>2×周期）：转 Starved，P 完全不动（冻结在外推落点）。
    (void)c->pull(out, now + 250'000'000ull);
    EXPECT_EQ(c->state(), PlayoutState::Starved) << ">2×周期无 marker → Starved";
    EXPECT_EQ(c->playhead_media(), 13152u - kSilenceT) << "Starved P 冻结";
    EXPECT_EQ(c->forward_jumps(), fj0);
    (void)c->pull(out, now + 260'000'000ull);
    EXPECT_EQ(c->state(), PlayoutState::Starved);
    EXPECT_EQ(c->playhead_media(), 13152u - kSilenceT) << "Starved hold P 仍不动";
}

TEST(PlayoutControllerTest, SourceSilenceMarkerLossHoldTimeoutDropsToTarget)
{
    SourceClockTracker tracker(48000);
    auto c = make_silence_controller();
    ASSERT_NE(c, nullptr);
    c->set_source_clock(&tracker);
    seed_content(*c, tracker, 12);
    drain_to_frontier(*c);
    c->note_source_gap(0);
    std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
    const std::uint64_t now = 2'000'000'000ull;
    feed_marker(*c, tracker, 5952, now);
    (void)c->pull(out, now);
    (void)c->pull(out, now + 150'000'000ull);
    const auto starved = c->pull(out, now + 250'000'000ull);
    ASSERT_EQ(starved.state, PlayoutState::Starved);

    aqua::audio::PlayoutPullResult dropped;
    for (int i = 0; i < 60; ++i) {
        dropped = c->pull(out, now + 260'000'000ull + static_cast<std::uint64_t>(i) * 1'000'000ull);
        if (dropped.state == PlayoutState::DropToTarget) {
            break;
        }
    }
    ASSERT_EQ(dropped.state, PlayoutState::DropToTarget);
    EXPECT_EQ(c->last_drop_reason(), aqua::audio::DropReason::HoldTimeout);
    EXPECT_EQ(c->drop_events(), 1u);
    EXPECT_EQ(c->playhead_media(), 1152u - kSilenceT);
    EXPECT_EQ(dropped.drop_frames, 13152u - 1152u);
    EXPECT_FALSE(dropped.fast_start);
}

// BL>0（前沿有内容）时收到 marker 仍走 Content，不 ratchet（避免有声时拨头跳变）。
TEST(PlayoutControllerTest, SourceSilenceMarkerWithContentAheadStaysContent)
{
    SourceClockTracker tracker(48000);
    auto c = make_silence_controller();
    ASSERT_NE(c, nullptr);
    c->set_source_clock(&tracker);
    seed_content(*c, tracker, 21); // H=2016
    std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
    (void)c->pull(out, 1'000'000'000ull); // 开播 P=H−T=1440，消费 96 → P=1536，lead=480>0
    ASSERT_EQ(c->playhead_media(), 1536u);
    ASSERT_GT(c->lead_frames(), 0u);
    c->note_source_gap(0); // marker 在有内容时到达
    feed_marker(*c, tracker, 3000, 2'000'000'000ull);
    (void)c->pull(out, 2'000'000'000ull);
    EXPECT_EQ(c->state(), PlayoutState::Content) << "BL>0 走 Content（不 SourceSilence）";
    EXPECT_EQ(c->playhead_media(), 1632u) << "按消费前进 96，不 ratchet 到 marker−T=2424";
    EXPECT_EQ(c->reanchor_count(), 0u);
}

// ---- DropToTarget（clamp 不落 H）+ 卡死 vs dip + hold_cap/OOW 退出 ----
//
// P=clamp(H−T, first_available_media, H)（永远减 T，可用内容<T 落最早可用
// +fast_start）；floor 推 P 槽、清槽淡入、drop_events/frames 计数。触发：高水位
// (BL>T+max(10ms,p99)≥2拍)/OOW/卡死(late分数>0.5+fill增)/hold_cap 超时。瞬时 dip→hold。

namespace {

// 推 u64 对齐包并喂 tracker（可选）。
void push_u64_aligned(PlayoutController& c, std::uint64_t s, std::uint64_t arr)
{
    const auto mf = s * kHoldF;
    EXPECT_EQ(c.push(s, mf, static_cast<std::uint32_t>(mf), 0x1u,
                  aqua::net::kRtpPayloadTypePcm, hold_payload(s), arr),
        aqua::net::PacketStorePushResult::Accepted)
        << "seq=" << s;
}

} // namespace

// 高水位（BL_ewma>T+high_water 持续≥2拍）→ DropToTarget P=H−T（精确，不落 H），drop 计数。
// 高水位判据改用 bl_ewma（stage 每拍喂）；单测直接 note_bl_ewma_ms 驱动。
TEST(PlayoutControllerTest, DropToTargetHighWaterLandsExactDepthT)
{
    auto c = make_silence_controller();
    ASSERT_NE(c, nullptr);
    for (std::uint64_t s = 0; s <= 11; ++s) {
        push_u64_aligned(*c, s, s + 1); // H=1152
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
    (void)c->pull(out, 1'000'000'000ull); // 开播 P=576，消费 96 → P=672
    ASSERT_EQ(c->playhead_media(), 672u);
    // 积压内容：seq12..40 → H=3936，BL=3264（68ms）> T+high_water(12+10=22ms)。
    for (std::uint64_t s = 12; s <= 40; ++s) {
        push_u64_aligned(*c, s, 100 + s);
    }
    c->note_bl_ewma_ms(68.0);
    (void)c->pull(out, 1'000'100'000ull); // 高水位第 1 拍（不 drop，需≥2）
    EXPECT_EQ(c->drop_events(), 0u);
    c->note_bl_ewma_ms(68.0);
    std::vector<std::byte> empty;
    const auto r = c->pull(empty, 1'000'200'000ull); // 第 2 拍 → drop，空缓冲观测落点
    EXPECT_EQ(c->state(), PlayoutState::DropToTarget);
    EXPECT_EQ(c->drop_events(), 1u);
    EXPECT_EQ(c->playhead_media(), 3936u - kSilenceT) << "P=H−T=3360 精确（不落 H=3936）";
    EXPECT_EQ(c->lead_frames(), kSilenceT) << "drop 后 depth==T";
    EXPECT_GT(c->drop_frames(), 0u) << "计 drop_frames";
    EXPECT_GT(r.drop_frames, 0u);
    EXPECT_FALSE(r.fast_start) << "可用内容充足，非 fast_start";
    EXPECT_EQ(c->last_drop_reason(), aqua::audio::DropReason::HighWater);
}

// H−T < first_available_media：可用内容<T → 落最早可用 + fast_start（不落 H，depth<T）。
TEST(PlayoutControllerTest, DropToTargetClampsToFirstAvailableFastStart)
{
    auto c = make_silence_controller();
    ASSERT_NE(c, nullptr);
    for (std::uint64_t s = 0; s <= 5; ++s) {
        push_u64_aligned(*c, s, s + 1); // H=576==T → 开播 P=H−T=0（不跳槽，seq0 也被消费）
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
    for (int i = 0; i < 6; ++i) {
        (void)c->pull(out, 1'000'000'000ull + static_cast<std::uint64_t>(i) * 2'000'000ull);
    }
    ASSERT_EQ(c->playhead_media(), 576u); // 抽干 P=H_old=576，k0..k5 全消费（无陈旧 Ready）
    // 只有 seq20（mf1920）在前方：H=2016，first_available=1920，H−T=1440<1920。
    // 洞 1344<cap2400 → 不触发 Missing 长洞跳（隔离 DropToTarget clamp）。
    push_u64_aligned(*c, 20, 2);
    c->note_bl_ewma_ms(30.0); // BL=1440 帧=30ms > T+high_water=22ms
    (void)c->pull(out, 1'000'100'000ull); // 高水位第 1 拍
    c->note_bl_ewma_ms(30.0);
    std::vector<std::byte> empty;
    const auto r = c->pull(empty, 1'000'200'000ull); // 第 2 拍 → drop
    EXPECT_EQ(c->state(), PlayoutState::DropToTarget);
    EXPECT_EQ(c->playhead_media(), 1920u) << "clamp 到 first_available=1920（H−T=1440 之前无内容）";
    EXPECT_TRUE(r.fast_start) << "可用内容<T → fast_start";
    EXPECT_EQ(c->lead_frames(), 96u) << "depth=H−P=96<T（不落 H=2016 depth0）";
    EXPECT_EQ(c->drop_events(), 1u);
    EXPECT_EQ(c->last_drop_reason(), aqua::audio::DropReason::HighWater);
}

// hold_cap 超时 → DropToTarget（不再 legacy 自由前进）：无隐藏 Ready 槽时落到 H−T。
TEST(PlayoutControllerTest, DropToTargetOnHoldCapTimeout)
{
    auto c = make_silence_controller();
    ASSERT_NE(c, nullptr);
    for (std::uint64_t s = 0; s <= 11; ++s) {
        push_u64_aligned(*c, s, s + 1);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
    (void)c->pull(out, 0);
    for (int i = 0; i < 5; ++i) {
        (void)c->pull(out, 0);
    }
    ASSERT_EQ(c->playhead_media(), 1152u); // 抽干 P=H，Starved hold
    // hold_cap=min(110−12−2,200)=96ms=4608 帧=48 拍。hold 到超时 → drop。
    bool dropped = false;
    for (int i = 0; i < 60 && !dropped; ++i) {
        const auto r = c->pull(out, 0);
        if (r.state == PlayoutState::DropToTarget) {
            dropped = true;
        }
    }
    EXPECT_TRUE(dropped) << "hold_cap 超时必须 DropToTarget（不 legacy 自由前进）";
    EXPECT_EQ(c->drop_events(), 1u);
    EXPECT_EQ(c->playhead_media(), 1152u - kSilenceT) << "超时 drop P=H−T=576";
    EXPECT_EQ(c->last_drop_reason(), aqua::audio::DropReason::HoldTimeout);
    EXPECT_EQ(c->forward_reanchors(), 0u) << "A≈H（真断流）不前跳";
}

// 退化几何（ptime ≥ 20ms、headroom 折槽为 1、T 顶到 T_max）：capacity−T−F == 0，
// hold_cap 下界取一个包 → hold_cap == capacity−T == 唯一余量。第一拍 Starved 必须
// 仍然 hold（修复前 hold_cap=0 → 第一拍即 DropToTarget，hold 语义整段消失），
// 第二拍 hold_frames 吃满唯一余量 → DropToTarget。等界由本测试钉住。
TEST(PlayoutControllerTest, DegenerateGeometryHoldStillHoldsOneBeat)
{
    constexpr std::uint32_t kDegF = 960; // 20 ms 槽 @48k
    constexpr std::uint32_t kDegFB = 4;  // f32 单声道
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 60.0; // 顶到 T_max = capacity−1 槽 = 60ms
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    policy.late_reanchor_ms = 100.0;
    // 容量 4 槽 = 80ms（PLAYOUT_MIN_CAPACITY_SLOTS）：capacity−T−F = 80−60−20 = 0，
    // hold_cap 下界取一个包 → hold_cap == capacity−T == 唯一余量（1 槽）。
    auto created = PlayoutController::create(4, kDegF, kDegFB, std::byte { 0 }, policy,
        AudioEncoding::PCM_F32LE);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    for (std::uint64_t s = 0; s <= 3; ++s) {
        const auto mf = s * kDegF;
        ASSERT_EQ(c->push(s, mf, static_cast<std::uint32_t>(mf), 0x1u,
                      aqua::net::kRtpPayloadTypePcm,
                      std::vector<std::byte>(static_cast<std::size_t>(kDegF) * kDegFB,
                          static_cast<std::byte>((s + 1) & 0xFF)),
                      s + 1),
            aqua::net::PacketStorePushResult::Accepted);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kDegF) * kDegFB);
    for (int i = 0; i < 3; ++i) {
        (void)c->pull(out, 0); // 开播 P=H−T=1 槽，三拍抽干到 P=H=3840
    }
    ASSERT_EQ(c->playhead_media(), 3840u);

    const auto beat1 = c->pull(out, 0);
    EXPECT_EQ(beat1.state, PlayoutState::Starved) << "退化几何第一拍仍必须 hold";
    EXPECT_EQ(c->playhead_media(), 3840u) << "hold 拍 P 不动";
    EXPECT_EQ(beat1.silence_frames, kDegF) << "hold 拍交付满帧静音";
    EXPECT_EQ(c->drop_events(), 0u) << "第一拍不得 DropToTarget（hold_cap=0 的旧病）";

    const auto beat2 = c->pull(out, 0);
    EXPECT_EQ(beat2.state, PlayoutState::DropToTarget) << "第二拍吃满唯一余量后 drop";
    EXPECT_EQ(c->playhead_media(), 3840u - 3 * kDegF) << "drop 落点 P=H−T";
    EXPECT_EQ(c->drop_events(), 1u);
    EXPECT_EQ(c->last_drop_reason(), aqua::audio::DropReason::HoldTimeout);
}

// producer OOW → DropToTarget。前向重锚：抽干态 OOW 必满足前向谓词（A≥floor+cap ⇒
// A_frames>H+(cap−T)F）→ 落点 A_frames−T_frames=9600−576=9024（绕过 H clamp），
// 不是旧 H−T=576（旧落点会让后续包永远 OOW → 锁死自激）。
TEST(PlayoutControllerTest, DropToTargetOnProducerOutOfWindow)
{
    auto c = make_silence_controller();
    ASSERT_NE(c, nullptr);
    for (std::uint64_t s = 0; s <= 11; ++s) {
        push_u64_aligned(*c, s, s + 1);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
    (void)c->pull(out, 0);
    for (int i = 0; i < 5; ++i) {
        (void)c->pull(out, 0);
    }
    ASSERT_EQ(c->playhead_media(), 1152u);
    // 远前方包越窗（floor≈12，capacity55 → seq100 OOW），consecutive_out_of_window_>0。
    EXPECT_EQ(c->push(100ull, 9600ull, 9600u, 0x1u, aqua::net::kRtpPayloadTypePcm,
                  hold_payload(100), 200),
        aqua::net::PacketStorePushResult::OutOfWindow);
    std::vector<std::byte> empty;
    const auto r = c->pull(empty, 0);
    EXPECT_EQ(c->state(), PlayoutState::DropToTarget) << "OOW 退出走 DropToTarget";
    EXPECT_EQ(c->drop_events(), 1u);
    EXPECT_EQ(c->playhead_media(), 9600u - kSilenceT) << "前向重锚 P=A−T=9024";
    EXPECT_EQ(c->last_drop_reason(), aqua::audio::DropReason::ForwardReanchor);
    EXPECT_EQ(c->forward_reanchors(), 1u);
    EXPECT_FALSE(r.fast_start) << "前跳 re-prefill，不 fast_start";
}

// 卡死（late分数>0.5 + fill增长）→ DropToTarget；瞬时 dip（late分数低）→ Starved hold 不跳。
TEST(PlayoutControllerTest, DropToTargetStuckVsTransientDip)
{
    // dip：无 late（分数 0）→ hold，P 不动，不 drop。
    {
        auto c = make_silence_controller(50.0);
        ASSERT_NE(c, nullptr);
        for (std::uint64_t s = 0; s <= 11; ++s) {
            push_u64_aligned(*c, s, s + 1);
        }
        std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
        (void)c->pull(out, 0);
        for (int i = 0; i < 5; ++i) {
            (void)c->pull(out, 0);
        }
        const auto p0 = c->playhead_media();
        for (int i = 0; i < 5; ++i) {
            const auto r = c->pull(out, 0);
            EXPECT_EQ(r.state, PlayoutState::Starved) << "瞬时 dip 继续 hold";
            EXPECT_EQ(c->playhead_media(), p0) << "dip P 不动";
        }
        EXPECT_EQ(c->drop_events(), 0u) << "dip 不 drop";
    }
    // 卡死：构造 late分数>0.5 + fill增长 → 状态机卡死判据触发 DropToTarget。
    // 隔离验证：u64 的旧 push 投递已移除（信号仍发布），双跑遮蔽消失
    // → 卡死唯一出口是 DropToTarget（drop_events>0），不再走 backward reanchor（reanchor 不增）。
    {
        auto c = make_silence_controller(50.0); // fill on
        ASSERT_NE(c, nullptr);
        // 建线并抽干，期间缺槽 fill 抬 conceal_loss（fill_growing 窗内增量）。
        for (std::uint64_t s = 0; s <= 11; ++s) {
            if (s == 8) {
                continue; // seq8 缺 → 先播 seq6/7 真实槽再 fill（历史已有真实 PCM）
            }
            push_u64_aligned(*c, s, s + 1);
        }
        std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
        std::uint64_t now = 1'000'000'000ull;
        (void)c->pull(out, now);
        for (int i = 0; i < 6; ++i) {
            now += 2'000'000ull;
            (void)c->pull(out, now); // 抽干（seq8 fill → conceal_loss 增长）
        }
        ASSERT_GT(c->conceal_loss_slots(), 0u) << "构造：fill 发生";
        const auto reanc_before = c->reanchor_count();
        // 大量 Late（落后 playhead）+ 少量 Accepted → late分数>0.5（喂 late 分数窗）。
        const auto ph = c->play_sequence();
        for (int i = 0; i < 60; ++i) {
            now += 2'000'000ull;
            const auto seq = (i % 4 == 3) ? ph + 1 : ph - 1 - (i % 3);
            (void)c->push(seq, seq * kHoldF, static_cast<std::uint32_t>(seq * kHoldF), 0x1u,
                aqua::net::kRtpPayloadTypePcm, hold_payload(seq), now);
            (void)c->pull(out, now);
        }
        EXPECT_GT(c->drop_events(), 0u) << "卡死（late分数>0.5+fill增）隔离走 DropToTarget";
        EXPECT_EQ(c->reanchor_count(), reanc_before) << "u64 不再走 backward reanchor";
        EXPECT_EQ(c->last_drop_reason(), aqua::audio::DropReason::StarvedStuck)
            << "触发源细分：卡死支（A≈H，非 forward）";
    }
}

// ---- Resync（generation/SSRC 变化 → 控制线程编排 reset → Prebuffer）----
//
// generation/SSRC 变化（tracker 快照判定，ts 回退不单独判）→ pull 置
// resync_pending_ + 输出静音（不在 pull reset）；控制线程双方静止后 service_resync()
// → reset → Prebuffer 重新攒 T。resync_events 与 drop/reanchor 分开计数。

namespace {

void push_ssrc(PlayoutController& c, SourceClockTracker& tracker, std::uint64_t s,
    std::uint32_t ssrc, std::uint64_t arr)
{
    const auto mf = s * kHoldF;
    EXPECT_EQ(c.push(s, mf, static_cast<std::uint32_t>(mf), ssrc,
                  aqua::net::kRtpPayloadTypePcm, hold_payload(s), arr),
        aqua::net::PacketStorePushResult::Accepted)
        << "seq=" << s;
    tracker.observe(s, static_cast<std::uint32_t>(mf), ssrc, static_cast<std::int64_t>(arr));
    tracker.publish(s * kHoldF, 0, 0, 0);
}

} // namespace

// SSRC 变化 → tracker generation++ → Resync（pull 静音等待）→ service_resync → Prebuffer
// 重新攒 T → Content；resync_events=1 且 drop/reanchor=0（区分）。
TEST(PlayoutControllerTest, ResyncOnGenerationChangeRebuffersToTarget)
{
    SourceClockTracker tracker(48000);
    auto c = make_silence_controller();
    ASSERT_NE(c, nullptr);
    c->set_source_clock(&tracker);
    for (std::uint64_t s = 0; s <= 11; ++s) {
        push_ssrc(*c, tracker, s, 0x1u, s + 1); // 流 ssrc=1，H=1152
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
    (void)c->pull(out, 1'000'000'000ull); // 开播 Content
    EXPECT_EQ(c->state(), PlayoutState::Content);
    const auto p_before = c->playhead_media();

    // SSRC 变化（ssrc=2）→ tracker generation++（身份变化）。
    tracker.observe(0, 0, 0x2u, 2'000'000'000ull);
    tracker.publish(0, 0, 0, 0);
    const auto r = c->pull(out, 2'000'000'000ull);
    EXPECT_TRUE(c->resync_pending()) << "generation 变化置 resync_pending";
    EXPECT_EQ(r.state, PlayoutState::Resync);
    EXPECT_EQ(c->playhead_media(), p_before) << "Resync 等待期 P 不动（不 pull）";
    EXPECT_EQ(r.silence_frames, kHoldF) << "Resync 输出静音";
    EXPECT_EQ(c->resync_events(), 0u) << "尚未编排 reset，不计 resync_events";

    // 控制线程编排（测试直接调用，双方静止由测试保证）：reset → Prebuffer。
    c->service_resync();
    EXPECT_FALSE(c->resync_pending());
    EXPECT_EQ(c->resync_events(), 1u);
    EXPECT_EQ(c->drop_events(), 0u) << "resync 与 drop 分开计数";
    EXPECT_EQ(c->reanchor_count(), 0u) << "resync 与网络重锚分开计数";

    // reset 后 Prebuffer 重新攒 T：新流 ssrc=2 推 seq0..4（H=480<T=576）→ holding。
    for (std::uint64_t s = 0; s <= 4; ++s) {
        push_ssrc(*c, tracker, s, 0x2u, 3'000'000'000ull + s);
    }
    const auto pre = c->pull(out, 3'000'000'000ull);
    EXPECT_TRUE(pre.holding) << "reset 后重新 Prebuffer（H<T 不放行）";
    EXPECT_EQ(c->state(), PlayoutState::Prebuffer);
    // 攒够 T（seq5 → H=576）→ 开播 Content。
    push_ssrc(*c, tracker, 5, 0x2u, 3'000'000'100ull);
    const auto go = c->pull(out, 3'000'000'100ull);
    EXPECT_FALSE(go.holding) << "攒够 T 后开播";
    EXPECT_EQ(c->state(), PlayoutState::Content);
    EXPECT_FALSE(c->resync_pending()) << "新流 generation 重新锚定，不再 Resync";
}

// ts 回退（同 SSRC，late/reorder）不改变 generation → 不 Resync（避免亚槽/大 gap 误判）。
TEST(PlayoutControllerTest, TsRegressionWithoutGenerationChangeDoesNotResync)
{
    SourceClockTracker tracker(48000);
    auto c = make_silence_controller();
    ASSERT_NE(c, nullptr);
    c->set_source_clock(&tracker);
    for (std::uint64_t s = 0; s <= 11; ++s) {
        push_ssrc(*c, tracker, s, 0x1u, s + 1);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
    (void)c->pull(out, 1'000'000'000ull);
    // 同 SSRC 的旧 ts（回退/乱序）：generation 不变。
    tracker.observe(5, 100, 0x1u, 2'000'000'000ull);
    tracker.publish(c->play_sequence() * kHoldF, 0, 0, 0);
    const auto r = c->pull(out, 2'000'000'000ull);
    EXPECT_FALSE(c->resync_pending()) << "ts 回退（同 SSRC）不触发 Resync";
    EXPECT_NE(r.state, PlayoutState::Resync);
    EXPECT_EQ(c->resync_events(), 0u);
}

// ---- Resync 硬回归（旧流残留 × 锁死地雷）----
//
// 旧流高 A（last_seen_extended_）+ 旧 arrival_gap_p99 + 旧漂移地板收敛档 + 旧 5s 评估
// 相位 → generation 变化 → service_resync **复用同一 controller** → 新流低 frame_index。
// reset() 若清漏增补字段：新流抽干拍前向重锚判据 `A×F > H+(cap−T)×F` 恒真 →
// 伪 ForwardReanchor 把播放头锚到旧流 A−T → 新包全 Late/OOW（锁死自激形态）。
// 本测试在旧 reset()（不清 A 等）下必失败、新 reset() 下必通过。
TEST(PlayoutControllerTest, ResyncResetClearsStaleStreamStateNoFalseForwardReanchor)
{
    SourceClockTracker tracker(48000);
    auto c = make_silence_controller(); // cap=55，T=6 槽=576 帧，packet_ms=2
    ASSERT_NE(c, nullptr);
    c->set_source_clock(&tracker);
    c->set_test_forced_target_slots(0); // test 钩子 reset 不清，必须显式关

    // ---- 旧流状态构造 ----
    // 推 30001 包（seq0..30000，60s 名义节奏）：A=30000 巨大；ts 按 +0.2% 源率推进
    // 喂 tracker 连续漂移窗 ≥60s → drift_valid（收敛档前置）。每批 40 推 + 40 槽拉，
    // 播放头恒落后前沿 5 槽（窗口不越界、状态恒 Content）。
    constexpr std::uint64_t kOldMaxSeq = 30000;
    const auto push_old = [&](std::uint64_t s) {
        const auto mf = s * kHoldF;
        const auto ts = static_cast<std::uint32_t>(
            1000 + std::llround(static_cast<double>(mf) * 1.0001));
        const auto arr = s * 2'000'000ull;
        EXPECT_EQ(c->push(s, mf, ts, 0x1u, aqua::net::kRtpPayloadTypePcm, hold_payload(s), arr),
            aqua::net::PacketStorePushResult::Accepted)
            << "old seq=" << s;
        tracker.observe(s, ts, 0x1u, static_cast<std::int64_t>(arr));
        tracker.publish(mf, 0, 0, 0);
    };
    std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
    std::uint64_t next_seq = 0;
    for (; next_seq < 55; ++next_seq) {
        push_old(next_seq);
    }
    (void)c->pull(out, 0); // 开播 P=H−T，留 5 槽余量
    while (next_seq <= kOldMaxSeq) {
        std::uint32_t batch = 0;
        for (; batch < 40 && next_seq <= kOldMaxSeq; ++batch, ++next_seq) {
            push_old(next_seq);
        }
        std::vector<std::byte> batch_out(static_cast<std::size_t>(batch) * kHoldF * kHoldFB);
        (void)c->pull(batch_out, 0);
    }
    ASSERT_TRUE(tracker.snapshot().drift_valid) << "构造：60s 连续漂移窗已 valid";
    ASSERT_EQ(c->frontier(), kOldMaxSeq) << "构造：旧流 A=30000（含拒绝包前沿）";
    ASSERT_EQ(c->state(), PlayoutState::Content) << "构造：旧流有内容（clean eval 前提）";
    // 旧 arrival_gap_p99=40ms + 7 次干净评估（5s 间隔）：收敛档地板 = 4+2+40+2 = 48ms，
    // 评估相位停在 130s（5s 门会推迟下一次评估到 135s）。
    for (int k = 0; k < 7; ++k) {
        c->update_target({ 0.0, 0.0, 0, 40.0 },
            100'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
    }
    EXPECT_NEAR(c->drift_floor_ms(), 48.0, 0.5) << "构造：旧流收敛档地板 48ms";
    EXPECT_GT(c->target_slots(), 6u) << "构造：旧流评估已抬 T（reset 应重播种回 6）";

    // ---- generation 变化 → Resync → service_resync（复用同一 controller）----
    constexpr std::uint64_t kResyncNs = 131'000'000'000ull;
    tracker.observe(0, 0, 0x2u, static_cast<std::int64_t>(kResyncNs));
    tracker.publish(0, 0, 0, 0);
    const auto rs = c->pull(out, kResyncNs);
    ASSERT_TRUE(c->resync_pending()) << "generation 变化置 resync_pending";
    ASSERT_EQ(rs.state, PlayoutState::Resync);
    c->service_resync();
    EXPECT_EQ(c->resync_events(), 1u);

    // ---- reset 覆盖直断 ----
    EXPECT_EQ(c->frontier(), 0u)
        << "旧流残留地雷：last_seen_extended_ 必须清零——旧 A=30000 残留会让前向重锚判据恒真";
    EXPECT_DOUBLE_EQ(c->drift_floor_ms(), 0.0) << "旧漂移地板诊断原子必须清零";
    EXPECT_EQ(c->target_slots(), 6u) << "T 重播种为 policy 默认（不带旧流抬升）";

    // ---- 新流（ssrc=2，seq 从 0 起）正常开播，不 Late/OOW ----
    // 新流到达紧跟 generation 变化时刻（漂移锚点不被空档污染）。
    for (std::uint64_t s = 0; s <= 4; ++s) {
        push_ssrc(*c, tracker, s, 0x2u, kResyncNs + s * 2'000'000ull);
    }
    const auto pre = c->pull(out, kResyncNs + 8'000'000ull);
    EXPECT_TRUE(pre.holding) << "新流重新 Prebuffer（H=480<T=576）";
    EXPECT_EQ(c->state(), PlayoutState::Prebuffer);
    push_ssrc(*c, tracker, 5, 0x2u, kResyncNs + 10'000'000ull);
    const auto go = c->pull(out, kResyncNs + 10'000'000ull);
    EXPECT_FALSE(go.holding) << "攒够 T 开播";
    EXPECT_EQ(c->state(), PlayoutState::Content);
    EXPECT_EQ(go.late, 0u) << "新流开播不得有 Late 误计";
    EXPECT_EQ(go.out_of_window, 0u) << "新流开播不得有 OOW 误计";
    EXPECT_EQ(c->drop_events(), 0u) << "干净开播零 drop";
    EXPECT_EQ(c->reanchor_count(), 0u) << "干净开播零重锚";
    EXPECT_EQ(c->forward_reanchors(), 0u);
    EXPECT_EQ(c->consecutive_out_of_window(), 0u);
    EXPECT_EQ(c->stream_restart_reanchor_count(), 0u) << "resync 空档不得误判断流重锚";

    // ---- high_water 用 10ms 下限（arrival_gap_p99 已回 −1）----
    // 积压 BL_ewma=27ms：新流判据 T+max(10,−1)=22ms → 2 拍 DropToTarget(HighWater)；
    // 旧 p99=40 残留则阈值 52ms → 永不触发（掩盖真 HighWater）。
    for (std::uint64_t s = 6; s <= 15; ++s) {
        push_ssrc(*c, tracker, s, 0x2u, kResyncNs + s * 2'000'000ull);
    }
    std::uint64_t now = kResyncNs + 32'000'000ull;
    c->note_bl_ewma_ms(27.0);
    (void)c->pull(out, now); // 高水位第 1 拍（需 ≥2）
    EXPECT_EQ(c->drop_events(), 0u);
    now += 2'000'000ull;
    c->note_bl_ewma_ms(27.0);
    const auto hw = c->pull(out, now);
    EXPECT_EQ(hw.state, PlayoutState::DropToTarget)
        << "arrival_gap_p99 复位 → high_water 退 10ms 下限，27ms 积压必须触发";
    EXPECT_EQ(c->last_drop_reason(), aqua::audio::DropReason::HighWater);
    EXPECT_EQ(c->drop_events(), 1u);
    EXPECT_EQ(c->playhead_media(), 1536u - kSilenceT) << "P=H−T=960（新流坐标，非旧 A−T）";
    EXPECT_EQ(c->forward_reanchors(), 0u);

    // ---- 新流首次评估立即执行（last_target_eval_ns_ 已清 0）----
    // now=131.036s 距旧评估相位 130s 仅 1.036s：旧代码 5s 门推迟到 135s（地板停 48）；
    // 新代码相位清 0 → 立即评估，未建立 gap 回退 block=10 → 冷启地板 4+2+10+2=18ms。
    c->update_target({ 0.0, 0.0, 0, -1.0 }, kResyncNs + 36'000'000ull);
    EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5)
        << "新流首评估必须立即执行（不被旧 5s 相位推迟），地板按新流输入重算";
    // 当前控制律（fast attack）：desired=ceil(18ms/2ms)=9 槽 > reset 种子 6 槽 → 首评估
    // 即快攻击抬 T 到地板 9 槽（gap=6ms<=25ms 帽，1 拍）。旧 2 票慢升此拍仍 6 槽。
    // 前跳落点 H−T 随之用当前控制律的 T（核心断言"新流坐标 H−T 非旧 A−T"不变）。
    const auto t_first_eval = c->target_slots();
    EXPECT_EQ(t_first_eval, 9u) << "快攻击：地板 18ms 驱动 T 6->9 槽（1 评估）";

    // ---- 前向重锚地雷拍——新流抽干 + hold 超时，不得伪 ForwardReanchor ----
    // 抽干到前沿（拍数随前跳落点不同，按 lead 收敛循环）；bl_ewma 每拍喂真实 BL
    // （模拟 stage 行为，避免残留 27ms 反复触发高水位）。
    for (int i = 0; i < 20 && c->lead_frames() > 0; ++i) {
        now += 2'000'000ull;
        c->note_bl_ewma_ms(static_cast<double>(c->lead_frames()) * 1000.0 / 48000.0);
        (void)c->pull(out, now);
    }
    ASSERT_EQ(c->lead_frames(), 0u) << "构造：新流抽干到前沿";
    // hold_cap=min(110−T_ms−2,200)：T=9 槽=18ms → 90ms=45 拍 → HoldTimeout drop_beat。
    // 此拍前向重锚判据读 A：新代码 A=15（新流）→ 1440 > 1536+(cap−T)×F 不成立 → 正常
    // HoldTimeout P=H−T；旧代码 A=30000 残留 → 2880000 > 6240 恒真 → 伪 ForwardReanchor。
    bool dropped = false;
    for (int i = 0; i < 60 && !dropped; ++i) {
        now += 2'000'000ull;
        c->note_bl_ewma_ms(0.0);
        const auto r = c->pull(out, now);
        dropped = r.state == PlayoutState::DropToTarget;
    }
    EXPECT_TRUE(dropped) << "hold 超时必须走 DropToTarget";
    EXPECT_EQ(c->forward_reanchors(), 0u)
        << "旧流残留地雷：旧流 A 残留 → 前向重锚判据恒真 → 伪 ForwardReanchor 锚到旧 A−T（锁死自激）";
    EXPECT_EQ(c->last_drop_reason(), aqua::audio::DropReason::HoldTimeout);
    EXPECT_EQ(c->playhead_media(), 1536u)
        << "隐藏旧槽会重播时保持 P，并等待新流达到 T 后恢复";
    EXPECT_EQ(c->drop_events(), 2u);

    // ---- drop 后新流继续收包不 Late/OOW（锁死自激链断死）----
    for (std::uint64_t s = 16; s <= 24; ++s) {
        now += 2'000'000ull;
        push_ssrc(*c, tracker, s, 0x2u, now); // 旧代码 floor=29994 → 这里全 Late
    }
    now += 2'000'000ull;
    const auto rec = c->pull(out, now);
    EXPECT_EQ(rec.state, PlayoutState::Content) << "新流恢复 Content，不被旧 A 锁死";
    EXPECT_EQ(rec.late, 0u) << "锁死自激形态：伪 ForwardReanchor 后新包全 Late";
    EXPECT_EQ(rec.out_of_window, 0u);
    EXPECT_EQ(c->consecutive_out_of_window(), 0u);
    EXPECT_EQ(c->reanchor_count(), 0u);
    EXPECT_EQ(c->forward_reanchors(), 0u);
    EXPECT_EQ(c->resync_events(), 1u);
}

// ---- PI 接口预留（后续控制律使用）+ diag surface ----

// rate_target_ms() 暴露速率环设定值（target_slots×packet_ms），exact BL（lead_frames）
// 是 PI 输入；只暴露设定值，不改 T/rate 行为。
TEST(PlayoutControllerTest, RateTargetMsExposesSettingValue)
{
    auto c = make_silence_controller(); // T=6 槽，packet_ms=2.0
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->target_slots(), 6u);
    EXPECT_DOUBLE_EQ(c->packet_ms(), 2.0);
    EXPECT_DOUBLE_EQ(c->rate_target_ms(), 12.0) << "rate_target_ms = target_slots × packet_ms";
    // exact BL 输入接口存在（lead_frames=H−P）；PI 控制律后续实现，此处仅接口预留。
    EXPECT_EQ(c->lead_frames(), 0u);
}

// source_drift() 读 tracker 快照——冷启动/静默 invalid→0（FF=0，PI 独自扛），
// valid→漂移比例（ppm×1e-6）。u64 分支消费，u16 不读。
TEST(PlayoutControllerTest, SourceDriftReadsTrackerAndGatesOnValidity)
{
    SourceClockTracker tracker(48000);
    PlayoutPolicyConfig policy;
    auto created = PlayoutController::create(32, 8, 4, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& c = **created;
    EXPECT_EQ(c.source_drift(), 0.0) << "无 tracker → 0";
    c.set_source_clock(&tracker);
    EXPECT_EQ(c.source_drift(), 0.0) << "冷启动 invalid → 0";
    // 注入 +100ppm 连续 60s → drift_valid（真实晶振量级）。
    for (int i = 0; i <= 30000; ++i) {
        const auto off = static_cast<std::uint32_t>(std::llround(i * 96.0 * 1.0001));
        tracker.observe(static_cast<std::uint64_t>(i), 1000u + off, 0x1u,
            static_cast<std::int64_t>(i) * 2'000'000);
    }
    tracker.publish(0, 0, 0, 0);
    ASSERT_TRUE(tracker.snapshot().drift_valid);
    EXPECT_NEAR(c.source_drift(), 0.0001, 0.00002) << "valid → 漂移比例";
    // 源静默 → invalid → FF=0。
    tracker.note_marker(1000u + 30001u * 96u, 0x1u, 30001ll * 2'000'000);
    tracker.publish(0, 0, 0, 0);
    EXPECT_EQ(c.source_drift(), 0.0) << "静默 invalid → FF=0";
}

// ---- T 地板漂移项（两档 + 30s 收敛门；只在收敛档用 FF 误差界）----
//
// 地板拿到的 drift 与 stage 喂的 drift_ff 同源（source_drift()），
// |drift−drift_ff| 恒 0 会让地板项归零、T 在 PI/FF 真正消误差前过早压低。改用两档：
//   收敛档（drift_valid 且过 30s 干净窗）：drift_used = ff_error_bound(0.04%) → 4ms 项；
//   其余（!drift_valid，或 valid 未收敛）：drift_used = cold_bound(0.04%)。
// **raw drift_ppm 任何情况下都不进地板**：drift_valid 只表示窗长/样本够了，不等于网络干净；
//   udp_impair 的随机延迟/乱序会沿 arrival 估计出数千 ppm 假漂移。30s 干净收敛前地板恒用
//   冷启界，真实漂移由 rate 环 FF/PI 吸收；这样 random delay/reorder 不能把 target 顶到 T_max。
// drift_floor = drift_used×TC_floor(10s) + packet(2) + block + margin(2)。
// block 与几何地板同源（实测 gap_p99，未建立 fallback capture_block_ms=10）；
//   cold_bound 0.2%→0.04%（400ppm 覆盖真实晶振 worst-case，2000ppm 是 20× 过保守）。
// 下面测试喂 gap_p99=-1（block fallback 10）：冷启档/未收敛 18ms、收敛档 18ms（两界同值）；
//   两档切换由 drift_floor_converged() 观测。仅 u64；u16 纯 P 冻结（drift_floor 恒 0）。
//   实测 block 同源 / 小估计冷启界 / 10s 跌速的新行为由其后测试覆盖。

namespace {

constexpr std::uint32_t kDriftF = 96; // 2ms @48k
constexpr std::uint32_t kDriftFB = 4;
constexpr std::int64_t kDriftPktNs = 2'000'000;

std::unique_ptr<PlayoutController> make_drift_controller()
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 12.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(64, kDriftF, kDriftFB, std::byte { 0 }, policy,
        AudioEncoding::PCM_F32LE);
    EXPECT_TRUE(created.has_value());
    return created.has_value() ? std::move(*created) : nullptr;
}

// 推一个 u64 包置 has_u64_media（动态标志，首 u64 push 置位）。
void enable_u64(PlayoutController& c)
{
    std::vector<std::byte> payload(static_cast<std::size_t>(kDriftF) * kDriftFB, std::byte { 1 });
    EXPECT_EQ(c.push(0ull, 0ull, 1000u, 0x1u, aqua::net::kRtpPayloadTypePcm, payload,
                  1'000'000ull),
        aqua::net::PacketStorePushResult::Accepted);
    EXPECT_TRUE(c.has_u64_media());
}

// 连续注入 drift（源率偏移）：seq=start..start+n-1，ts 按 (1+drift) 推进、arrival 按名义 2ms。
// start 用于续喂同一连续窗（不重播种锚点）。
void feed_drift(SourceClockTracker& t, int start, int n, double drift)
{
    for (int i = 0; i < n; ++i) {
        const auto seq = static_cast<std::uint64_t>(start + i);
        const auto off = static_cast<std::uint32_t>(std::llround(seq * 96.0 * (1.0 + drift)));
        t.observe(seq, 1000u + off, 0x1u, static_cast<std::int64_t>(seq) * kDriftPktNs);
    }
    t.publish(0, 0, 0, 0);
}

// 一次干净评估（无丢包/无 stall/arrival 未建立）。now_ns 必须 >0 且每次 +5s 过评估门。
void eval_clean(PlayoutController& c, std::uint64_t now_ns)
{
    c.update_target({ 0.0, 0.0, 0, -1.0 }, now_ns);
}

} // namespace

// 收敛档：drift_valid 且过 30s 干净窗 → drift_used = ff_error_bound ≠ 0（4ms 项，地板 18ms）。
TEST(PlayoutControllerTest, DriftFloorConvergedTierIsErrorBoundNotZero)
{
    SourceClockTracker tracker(48000);
    auto c = make_drift_controller();
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    c->set_source_clock(&tracker);
    feed_drift(tracker, 0, 30001, 0.0001); // +0.2% 连续 60s → drift_valid
    ASSERT_TRUE(tracker.snapshot().drift_valid);
    for (int k = 0; k < 7; ++k) {
        eval_clean(*c, 5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
    }
    EXPECT_TRUE(c->drift_floor_converged()) << "6 次干净评估（30s）后进入收敛档";
    // 4ms 漂移项 + packet2 + block10 + margin2 = 18ms；漂移项 ≠ 0（不是同值相减归零）。
    EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5) << "收敛档 = FF 误差界 0.04%×10s + 14ms";
    EXPECT_GT(c->drift_floor_ms(), 14.0) << "drift_used ≠ 0：地板漂移项必须存在";
}

// 冷启/无效档回归：!drift_valid（下包络窗未成熟）→ drift_used = cold_bound，全量估计不进地板。
// 喂 40s（跨度 <50s 成熟门）→ invalid。新估计器对超 ±500ppm 的伪影直接拒收（tracker
// SanityGuard 测试覆盖），故 raw 污染到不了地板；这里验证 invalid → 冷启界 18ms。
TEST(PlayoutControllerTest, DriftFloorColdTierIgnoresInvalidRawDrift)
{
    SourceClockTracker tracker(48000);
    auto c = make_drift_controller();
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    c->set_source_clock(&tracker);
    feed_drift(tracker, 0, 20000, 0.0001); // +100ppm 40s：窗未成熟（跨度<50s）→ invalid
    ASSERT_FALSE(tracker.snapshot().drift_valid);
    EXPECT_LT(std::abs(tracker.snapshot().drift_ppm), 500.0) << "未成熟窗不发布大估计";
    for (int k = 0; k < 7; ++k) {
        eval_clean(*c, 5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
    }
    const double t_max_ms = static_cast<double>(c->max_target_slots()) * c->packet_ms();
    ASSERT_GT(t_max_ms, 30.0) << "构造：T_max 远高于冷启地板";
    EXPECT_FALSE(c->drift_floor_converged()) << "invalid 永不收敛";
    EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5)
        << "invalid → 冷启界 0.04%×10s + 14ms；2% 污染估计不得进地板";
    EXPECT_LT(c->drift_floor_ms(), 30.0) << "旧行为会到 214ms → 被 T_max 钳到 108ms";
}

// 30s 收敛门 + 回归：valid 只表示"窗长/样本够了"，不授权 raw drift。
// 有效但未收敛 + 2%（≈20000ppm）→ 地板必须是冷启界 18ms，不是 raw 的 214ms/T_max；
// 连续 6 次干净评估（30s）后才进入收敛档（drift_floor_converged() 证明），地板仍 18ms
// （收敛档 FF 误差界与冷启界同为 400ppm）。
TEST(PlayoutControllerTest, DriftFloorDowngradesOnlyAfter30sCleanWindow)
{
    SourceClockTracker tracker(48000);
    auto c = make_drift_controller();
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    c->set_source_clock(&tracker);
    feed_drift(tracker, 0, 30001, 0.0001); // +100ppm 连续 60s → valid（未收敛）
    ASSERT_TRUE(tracker.snapshot().drift_valid);
    EXPECT_NEAR(std::abs(tracker.snapshot().drift_ppm), 100.0, 15.0) << "有真实估计（≈100ppm）";
    const double t_max_ms = static_cast<double>(c->max_target_slots()) * c->packet_ms();
    ASSERT_GT(t_max_ms, 30.0) << "构造：T_max 远高于冷启地板";
    ASSERT_FALSE(c->drift_floor_converged());
    eval_clean(*c, 5'000'000'000ull); // 第 1 次干净评估（1 票）
    EXPECT_FALSE(c->drift_floor_converged()) << "valid 首拍不得立即收敛";
    EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5)
        << "valid 未收敛 → 冷启界 0.04%×10s + 14ms；2% raw 不得进地板";
    EXPECT_LT(c->drift_floor_ms(), 30.0)
        << "旧行为 2% 会到 214ms → 被 T_max 钳到 108ms";
    EXPECT_LT(c->drift_floor_ms(), t_max_ms) << "valid 未收敛不得顶到 T_max";
    for (int k = 0; k < 4; ++k) {
        eval_clean(*c, 10'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
        EXPECT_FALSE(c->drift_floor_converged()) << "5 票仍未收敛";
        EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5);
    }
    // 第 6 票（30s）才进入收敛档；两界同值，地板数值不变。
    eval_clean(*c, 30'000'000'000ull);
    EXPECT_TRUE(c->drift_floor_converged()) << "连续 6 次干净评估（30s）后才收敛";
    EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5) << "收敛档 FF 误差界（与冷启界同值）";
}

// 切歌清档：收敛后 marker 静默 → drift_valid=false → 收敛票清零、地板回冷启界（raw 不进地板）；
// 再喂 60s 才 valid（未收敛，raw 仍不进地板）→ drift_floor_converged() 必须仍为 false，
// 证明收敛票确已清零（不残留 true）；须再连续 6 次干净评估才重新收敛。
TEST(PlayoutControllerTest, DriftFloorSongSwitchIgnoresRawDriftWhenInvalid)
{
    SourceClockTracker tracker(48000);
    auto c = make_drift_controller();
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    c->set_source_clock(&tracker);
    feed_drift(tracker, 0, 30001, 0.0001);
    for (int k = 0; k < 7; ++k) {
        eval_clean(*c, 5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
    }
    ASSERT_TRUE(c->drift_floor_converged()) << "先收敛";
    ASSERT_NEAR(c->drift_floor_ms(), 18.0, 0.5);
    tracker.note_marker(1000u + 30001u * 96u, 0x1u, 30001ll * kDriftPktNs); // 切歌/静默
    tracker.publish(0, 0, 0, 0);
    ASSERT_FALSE(tracker.snapshot().drift_valid);
    EXPECT_NEAR(std::abs(tracker.snapshot().drift_ppm), 100.0, 15.0)
        << "静默期 raw 估计暂留（≈100ppm，下一内容包重播种清零）";
    eval_clean(*c, 40'000'000'000ull);
    EXPECT_FALSE(c->drift_floor_converged()) << "切歌 invalid → 收敛票清零";
    EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5)
        << "切歌 invalid → 冷启界；raw 100ppm 不得进地板";
    // 续喂到 valid（新连续窗）：若收敛票未清，会被误判仍收敛；raw 也不得进地板。
    feed_drift(tracker, 30001, 30001, 0.0001);
    ASSERT_TRUE(tracker.snapshot().drift_valid);
    eval_clean(*c, 45'000'000'000ull);
    EXPECT_FALSE(c->drift_floor_converged()) << "valid 未收敛 → 收敛票已清（不残留 true）";
    EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5) << "valid 未收敛 → 冷启界，raw 不进地板";
    // 新窗重新攒票：再 5 次干净评估（共 6 票 / 30s）才收敛。
    for (int k = 0; k < 4; ++k) {
        eval_clean(*c, 50'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
    }
    EXPECT_FALSE(c->drift_floor_converged()) << "5 票仍未收敛";
    eval_clean(*c, 70'000'000'000ull);
    EXPECT_TRUE(c->drift_floor_converged()) << "新窗重新攒满 6 票才收敛";
}

// T 变化永不移动 P：update_target 改地板/设定值，播放头不动。
TEST(PlayoutControllerTest, DriftFloorChangesTargetNotPlayhead)
{
    SourceClockTracker tracker(48000);
    auto c = make_drift_controller();
    ASSERT_NE(c, nullptr);
    c->set_source_clock(&tracker);
    std::vector<std::byte> payload(static_cast<std::size_t>(kDriftF) * kDriftFB, std::byte { 1 });
    for (std::uint64_t s = 0; s < 12; ++s) {
        const auto mf = s * kDriftF;
        ASSERT_EQ(c->push(s, mf, static_cast<std::uint32_t>(1000u + mf), 0x1u,
                      aqua::net::kRtpPayloadTypePcm, payload, (s + 1) * 2'000'000ull),
            aqua::net::PacketStorePushResult::Accepted);
    }
    ASSERT_TRUE(c->has_u64_media());
    std::vector<std::byte> out(static_cast<std::size_t>(kDriftF) * kDriftFB);
    (void)c->pull(out, 1'000'000'000ull); // 开播，建立播放头
    const auto p0 = c->playhead_media();
    feed_drift(tracker, 0, 30001, 0.0001);
    for (int k = 0; k < 7; ++k) {
        eval_clean(*c, 5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
    }
    EXPECT_EQ(c->playhead_media(), p0) << "update_target 只改设定值，永不移动 P";
    EXPECT_GT(c->drift_floor_ms(), 0.0) << "地板漂移项确实生效（u64）";
}

// u16 不受影响：纯 P 冻结，drift_floor 恒 0（即使 tracker drift_valid）。
TEST(PlayoutControllerTest, DriftFloorU16PathUnaffected)
{
    SourceClockTracker tracker(48000);
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 12.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(64, kDriftF, kDriftFB, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& c = **created;
    c.set_source_clock(&tracker);
    push_audio(c, 0); // u16 push → has_u64_media=false
    ASSERT_FALSE(c.has_u64_media());
    feed_drift(tracker, 0, 30001, 0.0001);
    ASSERT_TRUE(tracker.snapshot().drift_valid);
    for (int k = 0; k < 7; ++k) {
        eval_clean(c, 5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
    }
    EXPECT_EQ(c.drift_floor_ms(), 0.0) << "u16 纯 P 冻结：地板漂移项恒 0";
}

// ---- clean 窗验收（真实 JitterEstimator → loss_events 接线）----
// 接线后 TargetInput.loss_events = estimates.loss_gap_events（回填后的真丢包），
// 不再是 gap_events 全量。三条验收：乱序回填不清票 / 真丢包清票 / stall 伴随缺口
// 经 stall_clean 合取项仍清票。全部驱动真实生产类（controller + estimator），
// 先收敛到 18ms 档再注入事件观察地板档位。

namespace {

// 生产构造 estimator（2ms 包，Core 解析出的最终毫秒门 = max(5×2, 15) = 15ms）。
aqua::audio::JitterEstimator make_clean_window_estimator()
{
    return aqua::audio::JitterEstimator(48000, kDriftF, 15.0);
}

// 30 个干净 2ms 包热身（首包建锚点）。游标由调用方持有。
void warmup_estimator(aqua::audio::JitterEstimator& est, std::uint64_t& seq,
    std::int64_t& arrival_ns)
{
    for (int i = 0; i < 30; ++i) {
        est.observe(seq, static_cast<std::uint32_t>((seq + 1) * kDriftF), 0x1u, arrival_ns);
        ++seq;
        arrival_ns += kDriftPktNs;
    }
}

// 收敛到 18ms 档（drift_valid + 7 次干净评估），返回控制器。
void converge_drift_floor(PlayoutController& c, SourceClockTracker& tracker)
{
    feed_drift(tracker, 0, 30001, 0.0001); // +0.2% 连续 60s → drift_valid
    ASSERT_TRUE(tracker.snapshot().drift_valid);
    for (int k = 0; k < 7; ++k) {
        eval_clean(c, 5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
    }
    ASSERT_TRUE(c.drift_floor_converged());
    ASSERT_NEAR(c.drift_floor_ms(), 18.0, 0.5);
}

} // namespace

// 验收1：乱序回填 → loss_gap_events 不增（gap_events 照计），clean 窗不清票，
// 地板留在收敛档 18ms。反事实对照：若仍接 gap_events（旧接线）同场景会清票。
// 新控制律下两档界同值（18ms），档位由 drift_floor_converged() 直接观测。
TEST(PlayoutControllerTest, CleanWindowReorderBackfillDoesNotResetVotes)
{
    SourceClockTracker tracker(48000);
    auto c = make_drift_controller();
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    c->set_source_clock(&tracker);
    converge_drift_floor(*c, tracker);

    auto est = make_clean_window_estimator();
    std::uint64_t seq = 0;
    std::int64_t arrival = 1'000'000'000;
    warmup_estimator(est, seq, arrival);
    // 5 包乱序块：缺口观测后 5 包全部在 50ms 窗内补到。
    const auto first_missing = seq;
    seq += 5;
    arrival += 5 * kDriftPktNs;
    est.observe(seq, static_cast<std::uint32_t>((seq + 1) * kDriftF), 0x1u,
        arrival + kDriftPktNs); // 恢复包准点：diff≈0 → pure loss 前提
    ++seq;
    const auto t_gap = arrival + kDriftPktNs;
    for (std::uint64_t k = 0; k < 5; ++k) {
        est.observe(first_missing + k, 0, 0x1u, t_gap + 5'000'000 * (k + 1));
    }
    est.observe(seq - 1, 0, 0x1u, t_gap + 200'000'000); // flush（重复包探针）
    const auto e = est.estimates();
    ASSERT_EQ(e.gap_events, 1u) << "gap 全量口径：乱序缺口确实被观测";
    ASSERT_EQ(e.loss_gap_events, 0u) << "全回填 → 不是丢包";

    // 新接线：loss_events = loss_gap_events → 无新丢包 → 票数延续、档位不弹。
    c->update_target({ 0.0, 0.0, e.loss_gap_events, -1.0 }, 40'000'000'000ull);
    EXPECT_TRUE(c->drift_floor_converged()) << "乱序回填不得重置 clean 窗";
    EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5);
    c->update_target({ 0.0, 0.0, e.loss_gap_events, -1.0 }, 45'000'000'000ull);
    EXPECT_TRUE(c->drift_floor_converged());
    EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5);

    // 反事实（旧接线缺陷复现）：同一 estimator 输出若接 gap_events=1 → 清票弹回未收敛档。
    c->update_target({ 0.0, 0.0, e.gap_events, -1.0 }, 50'000'000'000ull);
    EXPECT_FALSE(c->drift_floor_converged()) << "对照：gap_events 接线会误清票（旧接线的缺陷）";
    EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5) << "未收敛档仍是冷启界（两界同值）";
}

// 验收2：真丢包（超窗未回填）→ loss_gap_events 自增 → clean 窗清票，
// 收敛档立即弹回未收敛档（drift 仍 valid，但 raw 不进地板 → 冷启界 18ms）；
// 后续干净评估须重新攒 6 票（30s）才降档。
TEST(PlayoutControllerTest, CleanWindowTrueLossResetsVotes)
{
    SourceClockTracker tracker(48000);
    auto c = make_drift_controller();
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    c->set_source_clock(&tracker);
    converge_drift_floor(*c, tracker);

    auto est = make_clean_window_estimator();
    std::uint64_t seq = 0;
    std::int64_t arrival = 1'000'000'000;
    warmup_estimator(est, seq, arrival);
    seq += 5; // 真丢 5 包：无任何回填
    arrival += 5 * kDriftPktNs;
    est.observe(seq, static_cast<std::uint32_t>((seq + 1) * kDriftF), 0x1u,
        arrival + kDriftPktNs);
    ++seq;
    est.observe(seq - 1, 0, 0x1u, arrival + kDriftPktNs + 200'000'000); // 超窗 flush
    const auto e = est.estimates();
    ASSERT_EQ(e.gap_events, 1u);
    ASSERT_EQ(e.loss_gap_events, 1u) << "超窗未回填 → 真丢包承诺";
    ASSERT_EQ(e.loss_gap_packets, 5u);

    c->update_target({ 0.0, 0.0, e.loss_gap_events, -1.0 }, 40'000'000'000ull);
    EXPECT_FALSE(c->drift_floor_converged()) << "真丢包 → 清票弹回未收敛档";
    EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5) << "未收敛档 = 冷启界（raw 不进地板）";
    // 下一拍 loss_events 持平（无新丢包）→ 重新攒票，但 1 票不足以降档。
    c->update_target({ 0.0, 0.0, e.loss_gap_events, -1.0 }, 45'000'000'000ull);
    EXPECT_FALSE(c->drift_floor_converged()) << "降档须重新连续 6 次干净评估";
    EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5);
}

// 验收3：stall 伴随缺口 → loss_gap_events 不增（excess_gap 排除），但
// stall_peak>0 → stall_clean=false → 合取保护仍清票。丢包账干净不代表网络干净。
TEST(PlayoutControllerTest, CleanWindowStallGapResetsViaStallConjunct)
{
    SourceClockTracker tracker(48000);
    auto c = make_drift_controller();
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    c->set_source_clock(&tracker);
    converge_drift_floor(*c, tracker);

    auto est = make_clean_window_estimator();
    std::uint64_t seq = 0;
    std::int64_t arrival = 1'000'000'000;
    warmup_estimator(est, seq, arrival);
    seq += 5; // 5 缺失 + 20ms 净延迟（diff=20 > 15 → stall，非 loss_gap）
    arrival += 5 * kDriftPktNs;
    est.observe(seq, static_cast<std::uint32_t>((seq + 1) * kDriftF), 0x1u,
        arrival + kDriftPktNs + 20'000'000);
    ++seq;
    const auto e = est.estimates();
    ASSERT_EQ(e.gap_events, 1u) << "stall 伴随缺口照计 gap";
    ASSERT_EQ(e.loss_gap_events, 0u) << "excess_gap → 不进 loss 账（也不进 pending）";
    ASSERT_EQ(e.stall_events, 1u);
    ASSERT_GT(e.stall_peak_ms, 15.0);

    // loss_clean=true 但 stall_clean=false → 合取不满足 → 清票弹回未收敛档。
    c->update_target({ 0.0, e.stall_peak_ms, e.loss_gap_events, -1.0 }, 40'000'000'000ull);
    EXPECT_FALSE(c->drift_floor_converged()) << "stall 合取项保护：丢包账干净也要清票";
    EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5) << "未收敛档 = 冷启界";
}

// ---- 地板 block 同源 + cold_bound 降到晶振 worst-case + 地板驱动 10s 跌速 ----

// 漂移地板 block 与几何地板同源：喂实测 gap_p99=3ms → 收敛地板 4+2+3+2=11ms（非写死 10ms 的 18ms）。
TEST(PlayoutControllerTest, DriftFloorBlockSameSourceAsGeometricFloor)
{
    SourceClockTracker tracker(48000);
    auto c = make_drift_controller();
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    c->set_source_clock(&tracker);
    feed_drift(tracker, 0, 30001, 0.0001); // +0.2% 连续 60s → drift_valid
    ASSERT_TRUE(tracker.snapshot().drift_valid);
    for (int k = 0; k < 7; ++k) {
        c->update_target({ 0.0, 0.0, 0, 3.0 },
            5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
    }
    EXPECT_TRUE(c->drift_floor_converged());
    EXPECT_NEAR(c->drift_floor_ms(), 11.0, 0.5) << "收敛档 4ms + packet2 + 实测 block3 + margin2";
    EXPECT_LT(c->drift_floor_ms(), 14.0) << "block 同源后不再是写死 10ms 的 18ms";
}

// cold_bound 0.2%→0.04%：小估计（100ppm）无效档 → **只用** cold_bound 400ppm（raw 不进地板）→ 4ms 项。
// block fallback 10（gap 未建立）→ 地板 18ms；旧 2000ppm 界会给 34ms。
TEST(PlayoutControllerTest, DriftFloorColdBoundLoweredToCrystalWorstCase)
{
    SourceClockTracker tracker(48000);
    auto c = make_drift_controller();
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    c->set_source_clock(&tracker);
    feed_drift(tracker, 0, 5000, 0.0001); // 100ppm 仅 10s → invalid（窗<60s），小估计
    ASSERT_FALSE(tracker.snapshot().drift_valid);
    ASSERT_LT(std::abs(tracker.snapshot().drift_ppm), 400.0) << "估计 <400ppm 界";
    for (int k = 0; k < 7; ++k) {
        eval_clean(*c, 5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
    }
    EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5) << "无效档只用 0.04% 冷启界 → 4ms 项 + 14ms";
    EXPECT_LT(c->drift_floor_ms(), 30.0) << "不再给 2000ppm worst-case 白留 34ms";
}

// 两处修正合效果：冷启档 + 小估计 + 实测 block3 → 地板 4+2+3+2=11ms（冷启 34→~11ms）。
TEST(PlayoutControllerTest, DriftFloorColdTierMeasuredBlockSmallDrift)
{
    SourceClockTracker tracker(48000);
    auto c = make_drift_controller();
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    c->set_source_clock(&tracker);
    feed_drift(tracker, 0, 5000, 0.0001); // invalid，小估计
    ASSERT_FALSE(tracker.snapshot().drift_valid);
    for (int k = 0; k < 7; ++k) {
        c->update_target({ 0.0, 0.0, 0, 3.0 },
            5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
    }
    EXPECT_NEAR(c->drift_floor_ms(), 11.0, 0.5) << "冷启档同源 block3 + 400ppm 界 → 11ms";
}

// 当前控制律：floor-driven descent is FAST fall (20ms/eval cap, frames-exact),
// replacing the legacy 2-vote/10s -1 slot channel. desired pinned at the floor (clean
// tail/stall, gap3 -> floor 11ms/6 slots); T starts above the floor. A 12ms gap (<=20ms
// cap) closes in ONE eval (5s); the 20ms cap binds only for gaps >20ms (ptime matrix).
// source_clock unset -> cold-tier floor stable (no tier-drop interference).
TEST(PlayoutControllerTest, FloorDrivenDescentFastFallU64)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 24.0; // 12 槽起步，高于地板 6 槽
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(64, kDriftF, kDriftFB, std::byte { 0 }, policy,
        AudioEncoding::PCM_F32LE);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    enable_u64(*c); // has_u64_media；不设 source_clock → 冷启档 → 400ppm 界
    const auto start = c->target_slots();
    ASSERT_GT(start, 6u) << "起步须高于地板 6 槽才有下降空间";
    // 地板 = 400ppm×10s + packet2 + 实测 block3 + margin2 = 11ms → 6 槽；desired 钉地板。
    // 干净窗（loss0/stall0/非 Starved）→ 快降门控通过；gap=12ms<=20ms 帽 → 一拍到地板。
    c->update_target({ 0.0, 0.0, 0, 3.0 }, 5'000'000'000ull);
    EXPECT_EQ(c->target_slots(), 6u) << "12ms gap <= 20ms 帽 → 1 次评估（5s）到地板（非旧 10s/槽）";
    EXPECT_EQ(c->target_frames(), 6u * kDriftF) << "frames-exact：6 槽×96 帧（控制态单一真相）";
    EXPECT_DOUBLE_EQ(c->target_reserve_ms(), 0.0) << "无攻击买入 → reserve 恒 0（不棘轮）";
    c->update_target({ 0.0, 0.0, 0, 3.0 }, 10'000'000'000ull);
    c->update_target({ 0.0, 0.0, 0, 3.0 }, 15'000'000'000ull);
    c->update_target({ 0.0, 0.0, 0, 3.0 }, 20'000'000'000ull);
    EXPECT_EQ(c->target_slots(), 6u) << "钉在地板（无 sawtooth、无棘轮）";
}

// 当前控制律帽绑定：gap > 20ms 时每拍降步长恰 20ms（frames-exact，有效 4ms/s）。
// 起步 40ms/20 槽，地板 11ms/6 槽 → gap=28ms：第 1 拍降 20ms（10 槽）→ 10 槽，第 2 拍
// 降余下 8ms → 6 槽。验证 20ms 帽按时间量（非槽）绑定、frames 精确累减。
TEST(PlayoutControllerTest, FloorDrivenFastFallCapBindsAt20msU64)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 40.0; // 20 槽起步
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(64, kDriftF, kDriftFB, std::byte { 0 }, policy,
        AudioEncoding::PCM_F32LE);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    enable_u64(*c);
    ASSERT_EQ(c->target_slots(), 20u);
    // 地板 11ms/6 槽，desired 钉地板；gap=28ms > 20ms 帽。
    c->update_target({ 0.0, 0.0, 0, 3.0 }, 5'000'000'000ull);
    EXPECT_EQ(c->target_slots(), 10u) << "第 1 拍降 20ms=10 槽（帽绑定，非整 gap）";
    EXPECT_EQ(c->target_frames(), 10u * kDriftF) << "frames-exact 累减 960 帧（20ms×48k）";
    c->update_target({ 0.0, 0.0, 0, 3.0 }, 10'000'000'000ull);
    EXPECT_EQ(c->target_slots(), 6u) << "第 2 拍降余下 8ms → 地板（2 拍=10s，28ms gap）";
}

// 对照：抖动驱动下降（desired 仍在地板之上）保持 6 票/30s，保留 anti-sawtooth。
TEST(PlayoutControllerTest, JitterDrivenDescentKeeps30sChannelU64)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 40.0; // 20 槽起步
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(64, kDriftF, kDriftFB, std::byte { 0 }, policy,
        AudioEncoding::PCM_F32LE);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    enable_u64(*c);
    const auto start = c->target_slots();
    ASSERT_GT(start, 13u);
    // tail_p99=20 → jitter20 + block3 + packet2 = 25ms → desired 13 槽 > 地板 6 槽（抖动驱动）。
    for (int k = 0; k < 5; ++k) {
        c->update_target({ 20.0, 0.0, 0, 3.0 },
            5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
        EXPECT_EQ(c->target_slots(), start) << "前 5 票不降（阈值 6）";
    }
    c->update_target({ 20.0, 0.0, 0, 3.0 }, 30'000'000'000ull);
    EXPECT_EQ(c->target_slots(), start - 1u) << "第 6 票才降 1 槽（30s/槽，抖动驱动慢放）";
}

// ---- Control-law anchor tests (frames-exact) ----
namespace {

// Build a u64 controller at an arbitrary ptime (frame_count F @48k). cap=64 keeps
// T_max well above the 50ms test steps so the attack/fall caps (not T_max) bind.
// target_floor_ms=0 -> the drift floor governs; source_clock unset -> cold tier
// (400ppm bound) so the floor is stable across clean evals.
std::unique_ptr<PlayoutController> make_control_law_controller(std::uint32_t F, double initial_ms)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = initial_ms;
    policy.target_floor_ms = 0.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(64, F, 4, std::byte { 0 }, policy,
        AudioEncoding::PCM_F32LE);
    EXPECT_TRUE(created.has_value());
    return created.has_value() ? std::move(*created) : nullptr;
}

// Flip has_u64_media() with one u64 push at the controller's ptime.
void enable_u64_ptime(PlayoutController& c, std::uint32_t F)
{
    std::vector<std::byte> payload(static_cast<std::size_t>(F) * 4, std::byte { 1 });
    EXPECT_EQ(c.push(0ull, 0ull, 1000u, 0x1u, aqua::net::kRtpPayloadTypePcm, payload,
                  1'000'000ull),
        aqua::net::PacketStorePushResult::Accepted);
    EXPECT_TRUE(c.has_u64_media());
}

} // namespace

// frames-exact fast attack, ptime-independent: a 50ms desired gap closes in
// ceil(50/25)=2 evals (10s) at EVERY ptime (2/2.5/5/10/20ms). The first eval rises
// EXACTLY 1200 frames (25ms*48k/1000) regardless of F — proving frames-exact
// accumulation, NOT the legacy whole-slot +1 quantization (which at 20ms ptime
// would give 960 frames/beat and degrade to ~15s, the "degenerate" note).
TEST(PlayoutControllerTest, FastAttackFramesExactPtimeMatrixU64)
{
    constexpr std::uint32_t kRate = 48000;
    constexpr std::uint64_t kRiseCapFrames = 1200; // 25ms * 48k / 1000
    const std::uint32_t ptimes[] = { 96, 120, 240, 480, 960 }; // 2/2.5/5/10/20ms
    for (const auto F : ptimes) {
        const double ptime_ms = static_cast<double>(F) * 1000.0 / kRate;
        SCOPED_TRACE(::testing::Message() << "ptime F=" << F << " (" << ptime_ms << "ms)");
        auto c = make_control_law_controller(F, 30.0);
        ASSERT_NE(c, nullptr);
        enable_u64_ptime(*c, F);
        // Settle at desired_ms=30 (tail=30-ptime, block0): cur=ceil(30/ptime).
        for (int k = 0; k < 3; ++k) {
            c->update_target({ 30.0 - ptime_ms, 0.0, 0, 0.0 },
                5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
        }
        const auto cur_slots0 = c->target_slots();
        const double cur_ms0 = static_cast<double>(cur_slots0) * ptime_ms;
        const auto frames0 = c->target_frames();
        EXPECT_EQ(frames0, static_cast<std::uint64_t>(cur_slots0) * F);
        // Step desired up by exactly 50ms: tail = cur_ms0 + 50 - ptime (block0).
        const double tail_step = cur_ms0 + 50.0 - ptime_ms;
        const auto desired_slots = static_cast<std::uint32_t>(
            std::ceil((cur_ms0 + 50.0) / ptime_ms));
        const auto desired_frames = static_cast<std::uint64_t>(desired_slots) * F;
        ASSERT_GT(desired_frames, frames0);
        // Eval 1: gap >= 2400 frames (50ms) at every ptime -> the 25ms cap binds
        // and the rise is EXACTLY 1200 frames (frames-exact, ptime-independent).
        const std::uint64_t gap0 = desired_frames - frames0;
        c->update_target({ tail_step, 0.0, 0, 0.0 }, 20'000'000'000ull);
        const auto frames1 = c->target_frames();
        EXPECT_EQ(frames1 - frames0, std::min(gap0, kRiseCapFrames))
            << "rise step = min(gap_frames, 25ms cap), frames-exact";
        EXPECT_EQ(frames1 - frames0, kRiseCapFrames)
            << "25ms cap binds at every ptime (1200 frames, NOT whole-slot quantized)";
        // Eval 2: cur T enters desired±1 slot within ceil(50/25)=2 evals (10s).
        // (±1 slot absorbs the derived ceil quantization; at 20ms ptime the slot
        // view converges in 2 evals while frames keep catching up.)
        c->update_target({ tail_step, 0.0, 0, 0.0 }, 25'000'000'000ull);
        const auto cur_slots2 = c->target_slots();
        EXPECT_LE(cur_slots2, desired_slots) << "never overshoots desired";
        EXPECT_GE(cur_slots2 + 1u, desired_slots)
            << "0->50ms converges within 2 evals (10s), ptime-independent";
    }
}

// Fast fall cap ptime matrix: floor-driven descent drops <= 20ms
// (960 frames @48k) per eval at EVERY ptime; at 20ms ptime the cap is exactly
// 1 slot/beat (the coarsest geometry). Frames-exact decrement, monotone, no
// sawtooth, reserve 0 (no attack bought a cushion).
TEST(PlayoutControllerTest, FastFallCapPtimeMatrixU64)
{
    constexpr std::uint32_t kRate = 48000;
    constexpr std::uint64_t kFallCapFrames = 960; // 20ms * 48k / 1000
    const std::uint32_t ptimes[] = { 96, 120, 240, 480, 960 };
    for (const auto F : ptimes) {
        const double ptime_ms = static_cast<double>(F) * 1000.0 / kRate;
        SCOPED_TRACE(::testing::Message() << "ptime F=" << F << " (" << ptime_ms << "ms)");
        auto c = make_control_law_controller(F, 80.0); // start high above the floor
        ASSERT_NE(c, nullptr);
        enable_u64_ptime(*c, F);
        // desired pinned at floor (tail0/stall0/block0 -> floor=6+ptime ms).
        const auto floor_slots = static_cast<std::uint32_t>(
            std::ceil((6.0 + ptime_ms) / ptime_ms));
        const auto max_slot_drop = static_cast<std::uint32_t>(std::ceil(20.0 / ptime_ms)) + 1u;
        auto prev_slots = c->target_slots();
        ASSERT_GT(prev_slots, floor_slots);
        for (int k = 0; k < 16; ++k) {
            const auto before = c->target_frames();
            c->update_target({ 0.0, 0.0, 0, 0.0 },
                5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
            const auto after = c->target_frames();
            const auto cur_slots = c->target_slots();
            if (after < before) {
                EXPECT_LE(before - after, kFallCapFrames)
                    << "per-beat fall <= 20ms cap (frames-exact, time not slots)";
                EXPECT_LE(prev_slots - cur_slots, max_slot_drop)
                    << "derived slot drop within ±1 of 20ms/ptime quantization";
            }
            EXPECT_LE(cur_slots, prev_slots) << "monotone non-increasing (no sawtooth)";
            prev_slots = cur_slots;
            if (cur_slots <= floor_slots) {
                break;
            }
        }
        EXPECT_EQ(c->target_slots(), floor_slots) << "fast fall reaches the floor";
        EXPECT_DOUBLE_EQ(c->target_reserve_ms(), 0.0) << "no attack -> reserve 0";
    }
}

// The independent reserve decays LINEARLY to 0 over a 30s
// clean window (6 consecutive 5s evals), on its OWN vote counter (NOT
// drift_floor_clean_votes_). No permanent ratchet: after 30s clean a fall returns
// all the way to the floor. The drift floor stays at its cold-tier 11ms throughout
// (source_clock unset), proving the two clean-vote counters are independent.
TEST(PlayoutControllerTest, ReserveDecaysOver30sCleanNoRatchetU64)
{
    constexpr std::uint32_t F = 96; // 2ms
    auto c = make_control_law_controller(F, 12.0); // 6 slots start
    ASSERT_NE(c, nullptr);
    enable_u64_ptime(*c, F);
    // block3 -> floor = 4+2+3+2 = 11ms = 6 slots. Attack desired to 30ms (15 slots)
    // via tail=25 (25+3+2=30): gap=18ms=864 frames <= 25ms cap -> ONE eval attack.
    c->update_target({ 25.0, 0.0, 0, 3.0 }, 5'000'000'000ull);
    EXPECT_EQ(c->target_slots(), 15u) << "fast attack buys 15 slots in one eval";
    EXPECT_EQ(c->target_frames(), 15u * F);
    // reserve base = risen - floor = (15-6)*96 = 864 frames = 18ms. Hold desired==cur
    // (clean: stall0/loss0) -> reserve decays 18->0 linearly over 6 clean evals (30s).
    constexpr double kBaseMs = 18.0;
    double prev_reserve = kBaseMs;
    for (int k = 1; k <= 6; ++k) {
        c->update_target({ 25.0, 0.0, 0, 3.0 },
            5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
        const double expect = kBaseMs * static_cast<double>(6 - k) / 6.0;
        EXPECT_NEAR(c->target_reserve_ms(), expect, 0.01)
            << "linear reserve decay at clean eval " << k;
        EXPECT_LT(c->target_reserve_ms(), prev_reserve) << "monotone decay (no ratchet)";
        EXPECT_EQ(c->target_slots(), 15u)
            << "reserve decay alone does not move T while desired==cur";
        prev_reserve = c->target_reserve_ms();
    }
    EXPECT_DOUBLE_EQ(c->target_reserve_ms(), 0.0) << "30s clean -> reserve fully decayed";
    // Independent counter: drift floor stayed at cold-tier 11ms while reserve decayed.
    EXPECT_NEAR(c->drift_floor_ms(), 11.0, 0.5);
    // No ratchet: once reserve is 0, a clean fall returns all the way to the floor.
    c->update_target({ 0.0, 0.0, 0, 3.0 }, 40'000'000'000ull);
    EXPECT_EQ(c->target_slots(), 6u) << "fall to floor (reserve 0, no permanent cushion)";
    EXPECT_DOUBLE_EQ(c->target_reserve_ms(), 0.0);
}

// Floor/block ALONE (no tail, no stall) raising desired triggers the
// SAME fast attack (5ms/s), not the legacy +1 slot/10s slow climb. This is the
// floor/block scenario (floor 10->24ms, block16) that the legacy "only stall/tail"
// wording missed.
TEST(PlayoutControllerTest, FloorBlockOnlyStepFastAttackU64)
{
    constexpr std::uint32_t F = 96; // 2ms
    auto c = make_control_law_controller(F, 12.0); // 6 slots
    ASSERT_NE(c, nullptr);
    enable_u64_ptime(*c, F);
    // block3 settles floor=11ms/6 slots, desired=floor (tail0/stall0).
    c->update_target({ 0.0, 0.0, 0, 3.0 }, 5'000'000'000ull);
    EXPECT_EQ(c->target_slots(), 6u);
    // Step BLOCK 3->40ms (no tail/stall): floor=4+2+40+2=48ms=24 slots, desired=24.
    // gap = 24-6 = 18 slots = 36ms -> ceil(36/25)=2 evals at 5ms/s.
    c->update_target({ 0.0, 0.0, 0, 40.0 }, 10'000'000'000ull);
    EXPECT_GE(c->target_slots(), 15u)
        << "floor/block-only fast attack: >=9 slots in one eval (legacy was +1)";
    EXPECT_LE(c->target_frames() - 6u * F, 1200u) << "rise capped at 25ms (1200 frames)";
    c->update_target({ 0.0, 0.0, 0, 40.0 }, 15'000'000'000ull);
    EXPECT_EQ(c->target_slots(), 24u) << "converges to floor/block desired in 2 evals (10s)";
    EXPECT_EQ(c->target_frames(), 24u * F);
}

// u16 FROZEN path bit-exact under the current control law: no frames state,
// no reserve, pure P +1 slot / 2-vote rise / 6-vote fall (the legacy law).
// has_u64_media()=false (no u64 push) keeps the else branch; the current law's
// frames/reserve/fast caps never engage.
TEST(PlayoutControllerTest, U16FrozenPathUnchangedByControlLaw)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 30.0; // 6 slots @5ms
    policy.target_floor_ms = 0.0;
    auto created = PlayoutController::create(32, 240, 4, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    ASSERT_FALSE(c->has_u64_media()) << "no u64 push -> frozen u16 path";
    EXPECT_EQ(c->target_slots(), 6u);
    EXPECT_EQ(c->target_frames(), 0u) << "u16: no frames control state";
    EXPECT_DOUBLE_EQ(c->target_reserve_ms(), 0.0) << "u16: no reserve channel";
    std::uint64_t now = 1'000'000'000ull;
    // Heavy jitter raises desired above cur. u16 rise needs 2 votes (+1 slot only).
    now += 5'000'000'000ull;
    c->update_target({ 40.0, 0.0 }, now);
    EXPECT_EQ(c->target_slots(), 6u) << "u16 first eval only counts a vote (no fast attack)";
    EXPECT_EQ(c->target_frames(), 0u);
    now += 5'000'000'000ull;
    c->update_target({ 40.0, 0.0 }, now);
    EXPECT_EQ(c->target_slots(), 7u) << "u16 +1 slot after 2 votes (10s), NOT 25ms fast attack";
    EXPECT_DOUBLE_EQ(c->target_reserve_ms(), 0.0);
    // u16 fall needs 6 votes (-1 slot), unchanged by B.
    for (int k = 0; k < 5; ++k) {
        now += 5'000'000'000ull;
        c->update_target({ 2.0, 0.0 }, now);
        EXPECT_EQ(c->target_slots(), 7u) << "u16 <6 votes no fall";
    }
    now += 5'000'000'000ull;
    c->update_target({ 2.0, 0.0 }, now);
    EXPECT_EQ(c->target_slots(), 6u) << "u16 -1 slot after 6 votes (30s)";
    EXPECT_EQ(c->target_frames(), 0u);
    EXPECT_DOUBLE_EQ(c->target_reserve_ms(), 0.0);
}

// ---- 漂移地板无上限击穿 T_max（clamp 反转）——u64 防御性钳制 ----
// 因果链：地板项无上界（延迟阶跃的实测 block 可达数百 ms）→ drift_floor 推到数百 ms →
// target_ms_for 的 hi_ms=max(lo_ms,max_target_ms) 让上界给下界让位（clamp 反转）→
// desired/rise 突破 T_max 乃至 capacity → 前向重锚谓词 t_slots<capacity 永假，复活锁死自激。
// 修复只在 controller 侧 u64 门控内钳 floor/desired/rise；policy 纯函数与 u16 不动。
// 新控制律下 raw drift 不进地板，能越过 T_max 的只剩实测 block，故用 block 触发同一钳制。

// 安全帽：valid 污染漂移 5%（≈50000ppm）首拍只给冷启界 18ms（raw 不进地板）；
// 再用实测 block=200ms 把 drift_floor 推到 4+2+200+2=208ms ≫ T_max=108ms，必须钳到 T_max
// （否则 target_ms_for 的 clamp 反转会让 T 击穿 cap）。
TEST(PlayoutControllerTest, DriftFloorCappedAtTMax)
{
    SourceClockTracker tracker(48000);
    auto c = make_drift_controller();
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    c->set_source_clock(&tracker);
    feed_drift(tracker, 0, 30001, 0.0001); // 60s → valid；估计 ≈100ppm（raw 不进地板）
    ASSERT_TRUE(tracker.snapshot().drift_valid);
    EXPECT_NEAR(std::abs(tracker.snapshot().drift_ppm), 100.0, 15.0) << "有真实估计";
    const double t_max_ms = static_cast<double>(c->max_target_slots()) * c->packet_ms();
    // 先验证 raw 不进地板：正常 block → 冷启界 18ms（不是 5% 对应的 514ms/T_max）。
    eval_clean(*c, 5'000'000'000ull);
    EXPECT_FALSE(c->drift_floor_converged());
    EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5)
        << "valid 未收敛 + 5% raw → 冷启界，不是 raw 的 514ms/T_max";
    // 实测 block=200ms → 地板 208ms，每拍都钳到 T_max（含 30s 后收敛档）。
    for (int k = 0; k < 5; ++k) {
        c->update_target({ 0.0, 0.0, 0, 200.0 },
            10'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
        EXPECT_NEAR(c->drift_floor_ms(), t_max_ms, 0.01)
            << "dfloor 诊断必须反映钳制后的实际地板（=T_max=108ms），eval #" << k;
    }
    EXPECT_TRUE(c->drift_floor_converged()) << "30s 干净窗后已收敛，钳制依旧";
    EXPECT_NEAR(c->drift_floor_ms(), t_max_ms, 0.01);
}

// 同 setup 长跑 200 次评估：T 从 6 槽爬到 54（T_max）后停住，绝不进 64（capacity，
// 前向重锚谓词失效）。每拍递增 loss_events 使 clean 窗不成立 → 收敛门永不满足；
// 地板由实测 block=200ms 顶到 T_max（raw 5% 已被忽略，冷启界本身不会超 T_max）。
// desired 无诊断访问器，其 ≤T_max 由 current 上界间接覆盖（rise 每轮朝 desired 逼近）。
TEST(PlayoutControllerTest, TargetNeverExceedsTMaxUnderPollutedDrift)
{
    SourceClockTracker tracker(48000);
    auto c = make_drift_controller();
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    c->set_source_clock(&tracker);
    feed_drift(tracker, 0, 30001, 0.0001); // 60s → valid；raw 100ppm 不进地板
    ASSERT_TRUE(tracker.snapshot().drift_valid);
    EXPECT_NEAR(std::abs(tracker.snapshot().drift_ppm), 100.0, 15.0);
    const auto t_max = c->max_target_slots(); // 54
    const auto cap = c->capacity_slots();     // 64
    ASSERT_LT(t_max, cap);
    const double t_max_ms = static_cast<double>(t_max) * c->packet_ms();
    for (int k = 0; k < 200; ++k) {
        c->update_target({ 0.0, 0.0, static_cast<std::uint64_t>(k + 1), 200.0 },
            5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
        EXPECT_FALSE(c->drift_floor_converged()) << "loss 递增 → clean 窗不成立，eval #" << k;
        EXPECT_NEAR(c->drift_floor_ms(), t_max_ms, 0.01) << "地板恒钳在 T_max，eval #" << k;
        EXPECT_LE(c->target_slots(), t_max) << "T 不得击穿安全帽，eval #" << k;
        EXPECT_LT(c->target_slots(), cap) << "前向重锚谓词 t<capacity 必须保持可满足，eval #" << k;
    }
    EXPECT_EQ(c->target_slots(), t_max) << "钳制恰在 T_max：地板仍驱动 T 抬到安全帽，不被过度压低";
}

// ---- stall 三分类集成层 ----
// 隔离路径：loss 不经 stall_peak/block/tail 抬 T——TargetInput 的 tail/stall/arrival 取自
//     真实 estimator 输出，但 loss_events 与 drift 输入显式固定（隔离 clean_window：
//     整包直用 estimator 输出会让 loss_events 动收敛票；该路径另有独立覆盖）。
// loss→clean_window→收敛票的路径仍存在，但 raw drift 已不进地板，故 loss 不再间接抬高地板。

namespace {

// 生产口径 estimator（floor=15 → 阈值 15ms @2ms 包）+ 确定性 feeder。
struct EstFeeder {
    aqua::audio::JitterEstimator est;
    std::uint64_t seq = 0;
    std::uint32_t ts = 0;
    std::int64_t arrival = 1'000'000'000;

    EstFeeder()
        : est(48000, kDriftF, 15.0)
    {
    }

    void packet(double extra_ms = 0.0)
    {
        ts += kDriftF;
        arrival += kDriftPktNs + static_cast<std::int64_t>(extra_ms * 1'000'000.0);
        est.observe(seq, ts, 0x1u, arrival);
        ++seq;
    }

    void skip(std::uint32_t count)
    {
        ts += count * kDriftF;
        arrival += static_cast<std::int64_t>(count) * kDriftPktNs;
        seq += count;
    }
};

} // namespace

// 丢10包 burst 序列 vs 干净序列，tail/stall/arrival 经真实 estimator →
// target_slots() 逐拍一致。旧分类下 loss 恢复包 stall_peak=22（RAW）→
// desired 抬到 13 槽 → 2 票后 T 分叉，本测试旧代码下必失败。
TEST(PlayoutControllerTest, LossBurstDoesNotRaiseTargetViaStallBlockTail)
{
    auto clean_c = make_drift_controller();
    auto loss_c = make_drift_controller();
    ASSERT_NE(clean_c, nullptr);
    ASSERT_NE(loss_c, nullptr);
    enable_u64(*clean_c);
    enable_u64(*loss_c);
    // drift 输入固定：两侧都不挂 tracker → 恒冷启档（只用 400ppm 界），
    // 地板只依赖固定几何/block，不随 loss 变。
    EstFeeder clean;
    EstFeeder loss;
    for (int i = 0; i < 200; ++i) { // 过 128 样本冷启动门：tail/arrival P99 真实发布
        clean.packet();
        loss.packet();
    }
    std::uint64_t now = 5'000'000'000ull;
    for (int beat = 0; beat < 10; ++beat) {
        for (int i = 0; i < 150; ++i) {
            if (beat == 3 && i == 0) {
                loss.skip(10); // 连续丢 10 包（生产 15ms 门需 ≥7 包才触发 RAW gap）
            }
            clean.packet();
            loss.packet();
        }
        const auto ec = clean.est.estimates();
        const auto el = loss.est.estimates();
        // loss_events 显式固定 0：隔离 clean_window（该通路另有独立覆盖）。
        clean_c->update_target({ ec.tail_p99_ms, ec.stall_peak_ms, 0, ec.arrival_gap_p99_ms }, now);
        loss_c->update_target({ el.tail_p99_ms, el.stall_peak_ms, 0, el.arrival_gap_p99_ms }, now);
        EXPECT_EQ(clean_c->target_slots(), loss_c->target_slots())
            << "beat " << beat << "：loss 不得经 stall/block/tail 抬 T";
        now += 5'000'000'000ull;
    }
    const auto el = loss.est.estimates();
    EXPECT_EQ(el.gap_events, 1u) << "丢包 burst 确实发生（不是没注入）";
    EXPECT_EQ(el.loss_gap_events, 1u) << "三分类把 burst 归纯丢包";
    EXPECT_DOUBLE_EQ(el.stall_peak_ms, 0.0) << "纯丢包不得喂 stall_peak";
}

// loss→clean_window 路径（独立，回归护栏）：固定 tail/stall/arrival，仅变 loss_events——
// loss 递增拍仍重置收敛票（drift_floor_converged_ → false）；但 raw drift 已不进地板，
// 未收敛档 = 冷启界 18ms，loss 不再间接抬高地板（旧的 loss→地板抬升路径已关闭）。
TEST(PlayoutControllerTest, LossEventsStillResetDriftFloorCleanWindow)
{
    SourceClockTracker tracker(48000);
    auto c = make_drift_controller();
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    c->set_source_clock(&tracker);
    feed_drift(tracker, 0, 30001, 0.0001); // +100ppm 连续 60s → valid
    ASSERT_TRUE(tracker.snapshot().drift_valid);
    EXPECT_NEAR(std::abs(tracker.snapshot().drift_ppm), 100.0, 15.0);
    for (int k = 0; k < 7; ++k) {
        eval_clean(*c, 5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull);
    }
    ASSERT_TRUE(c->drift_floor_converged()) << "先收敛";
    ASSERT_NEAR(c->drift_floor_ms(), 18.0, 0.5) << "先收敛（收敛档 4ms 项 + 14ms）";
    // 仅 loss_events 递增（tail/stall/arrival 与 drift 输入全固定）。
    c->update_target({ 0.0, 0.0, 1, -1.0 }, 40'000'000'000ull);
    EXPECT_FALSE(c->drift_floor_converged())
        << "loss 递增 → clean 窗口重置 → 收敛票清零";
    EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5)
        << "未收敛档 = 冷启界；raw 2000ppm 不再进地板";
}

// ---- 饱和计数跨线程发布 ----
// TargetInput 末四项播放侧反馈 observe-only：只记录+诊断，零控制副作用。
// A 段四字段恒 0 vs B 段剧烈变化，其余输入（tail/stall/loss/arrival/drift/几何）
// 全固定 → target_slots() 必须逐拍一致；obs 访问器必须如实反映 B 段值（通道通）。

namespace {

// B 段第 k 拍的剧烈变化 observe 值（lead 高 / late 大 / saturated 增 / conceal 增）。
PlayoutController::TargetInput obs_input(int k)
{
    PlayoutController::TargetInput in;
    // 控制输入固定：tail=30 → desired 19 槽 > 初始 6 槽，T 会真实爬升（非空转对照）。
    in.tail_p99_ms = 30.0;
    in.stall_peak_ms = 0.0;
    in.loss_events = 0;
    in.arrival_gap_p99_ms = 6.0;
    in.lead_frames = 100'000ull + static_cast<std::uint64_t>(k) * 997ull;
    in.late_deficit = 5'000 + static_cast<std::int64_t>(k) * 131;
    in.rate_saturated = static_cast<std::uint64_t>(k) * 3ull;
    in.conceal_loss_slots = static_cast<std::uint64_t>(k) * 7ull + 11ull;
    return in;
}

} // namespace

// 值不改 T：A（obs 恒 0）与 B（obs 剧烈变化）逐拍 target_slots/drift_floor 完全一致。
// 若任一 obs 字段泄漏进 target_ms_for/地板/投票/clean_window，本测试必分叉。
TEST(PlayoutControllerTest, ObserveOnlyFieldsDoNotChangeTarget)
{
    SourceClockTracker tracker_a(48000);
    SourceClockTracker tracker_b(48000);
    auto a = make_drift_controller();
    auto b = make_drift_controller();
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    enable_u64(*a);
    enable_u64(*b);
    a->set_source_clock(&tracker_a);
    b->set_source_clock(&tracker_b);
    // drift 输入两侧相同（+0.2% 连续 60s → valid，走 u64 漂移地板/clean_window 分支）。
    feed_drift(tracker_a, 0, 30001, 0.0001);
    feed_drift(tracker_b, 0, 30001, 0.0001);
    ASSERT_TRUE(tracker_a.snapshot().drift_valid);
    ASSERT_TRUE(tracker_b.snapshot().drift_valid);
    const auto start = a->target_slots();
    for (int k = 0; k < 12; ++k) {
        const auto now = 5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull;
        auto in_a = obs_input(k);
        in_a.lead_frames = 0;
        in_a.late_deficit = 0;
        in_a.rate_saturated = 0;
        in_a.conceal_loss_slots = 0;
        a->update_target(in_a, now);
        b->update_target(obs_input(k), now);
        EXPECT_EQ(a->target_slots(), b->target_slots())
            << "beat " << k << "：observe-only 字段不得改 T";
        EXPECT_DOUBLE_EQ(a->drift_floor_ms(), b->drift_floor_ms())
            << "beat " << k << "：observe-only 字段不得动漂移地板";
    }
    EXPECT_GT(a->target_slots(), start) << "T 确实爬升过（对照非空转：rise 投票在跑）";
}

// 通道通：obs 访问器如实记录输入快照——含 5s 门早退拍与 forced-T 早退拍
// （记录点在两处早退之前）。obs_lead_frames_ 同 strand plain 读（测试即 push strand）。
TEST(PlayoutControllerTest, ObserveChannelRecordsInputSnapshot)
{
    auto c = make_drift_controller();
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    const auto expect_recorded = [](const PlayoutController& ctl,
                                     const PlayoutController::TargetInput& in, int beat) {
        EXPECT_EQ(ctl.obs_lead_frames(), in.lead_frames) << "beat " << beat;
        EXPECT_EQ(ctl.obs_late_deficit(), in.late_deficit) << "beat " << beat;
        EXPECT_EQ(ctl.obs_rate_saturated(), in.rate_saturated) << "beat " << beat;
        EXPECT_EQ(ctl.obs_conceal_loss_slots(), in.conceal_loss_slots) << "beat " << beat;
    };
    // 正常评估拍。
    auto in = obs_input(1);
    c->update_target(in, 5'000'000'000ull);
    expect_recorded(*c, in, 1);
    // 5s 门早退拍（+1s < 5s）：不评估但仍必须记录。
    in = obs_input(2);
    c->update_target(in, 6'000'000'000ull);
    expect_recorded(*c, in, 2);
    // forced-T 早退拍：绕过 eval/涨跌，仍必须记录；T 被钩子钳到 forced 值。
    c->set_test_forced_target_slots(20);
    in = obs_input(3);
    c->update_target(in, 12'000'000'000ull);
    expect_recorded(*c, in, 3);
    EXPECT_EQ(c->target_slots(), 20u) << "forced-T 钩子语义不受记录点影响";
    c->set_test_forced_target_slots(0);
    // 再来一个正常评估拍，确认快照随输入更新（不是只记首拍）。
    in = obs_input(4);
    c->update_target(in, 20'000'000'000ull);
    expect_recorded(*c, in, 4);
}

// ---- target trace：target_generation / 硬动作现场（TGT_EVAL / TGT_CHG 的关联键）----
//
// 不变量：**gen 不变 ⇒ T 不变**；每次实际变更（rise/fall_floor/fall_jitter/forced/
// reset 重播种）恰好 +1。日志行本身不可断言（宏 + spdlog），这里钉住其数据源。

// u64 路径：地板驱动快降 → gen=1；同一输入再评估（T 不变）→ gen 仍 1；
// 随后 floor/block 抬高 desired 的快攻回升 → gen=2。
TEST(PlayoutControllerTest, TargetGenerationBumpsOnActualRiseAndFall)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 24.0; // 12 槽起步，高于地板 6 槽
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(64, kDriftF, kDriftFB, std::byte { 0 }, policy,
        AudioEncoding::PCM_F32LE);
    ASSERT_TRUE(created.has_value());
    auto c = std::move(*created);
    enable_u64(*c);
    ASSERT_EQ(c->target_slots(), 12u);
    ASSERT_EQ(c->target_generation(), 0u) << "构造后的初始 T 不是变更（gen 从 0 起）";

    // 地板 11ms/6 槽，desired 钉地板；12ms gap ≤ 20ms 帽 → 一拍落到 6 槽。
    c->update_target({ 0.0, 0.0, 0, 3.0 }, 5'000'000'000ull);
    ASSERT_EQ(c->target_slots(), 6u);
    EXPECT_EQ(c->target_generation(), 1u) << "首次实际 fall 必须 +1";

    // 同一输入（T 不变）：代次不得增长——否则 trace 会把 hold 当成新代次。
    c->update_target({ 0.0, 0.0, 0, 3.0 }, 10'000'000'000ull);
    ASSERT_EQ(c->target_slots(), 6u);
    EXPECT_EQ(c->target_generation(), 1u) << "T 不变 ⇒ gen 不变";

    // block 40ms → 地板 48ms/24 槽，desired=24 → 快攻回升（单拍 ≤25ms）。
    c->update_target({ 0.0, 0.0, 0, 40.0 }, 15'000'000'000ull);
    EXPECT_GT(c->target_slots(), 6u) << "快攻必须真的抬高 T";
    EXPECT_EQ(c->target_generation(), 2u) << "实际 rise 必须 +1";
}

// forced-T 测试钩子：钉住值变化才产生新代次；同一钉住值重复调用（钩子每包调用）
// 不得把 gen 打成流量；放开后回到评估路径的首次变更继续 +1；reset 重播种到
// 不同 T 也是实际变更（"gen 不变 ⇒ T 不变"在会话边界仍成立）。
TEST(PlayoutControllerTest, TargetGenerationTracksForcedHookAndReset)
{
    auto c = make_drift_controller();
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    ASSERT_EQ(c->target_slots(), 6u);
    ASSERT_EQ(c->target_generation(), 0u);

    c->set_test_forced_target_slots(20);
    c->update_target({ 0.0, 0.0, 0, -1.0 }, 1'000'000'000ull);
    ASSERT_EQ(c->target_slots(), 20u);
    EXPECT_EQ(c->target_generation(), 1u) << "forced 钉住值实际变化 → +1";
    // 钩子每包都会被调用：值不变时不能产生新代次（否则 gen 变成包计数）。
    c->update_target({ 0.0, 0.0, 0, -1.0 }, 2'000'000'000ull);
    EXPECT_EQ(c->target_generation(), 1u) << "同一 forced 值重复应用不算变更";

    // 放开钩子：首个评估拍从 20 槽向地板回落（20ms 帽未一次到 6 槽）。
    c->set_test_forced_target_slots(0);
    c->update_target({ 0.0, 0.0, 0, 3.0 }, 5'000'000'000ull);
    EXPECT_LT(c->target_slots(), 20u);
    EXPECT_EQ(c->target_generation(), 2u) << "放开后的首次实际 fall → +1";

    // reset 把 T 重播种回策略初始值（12ms/6 槽），与当前值不同 → 也是实际变更。
    const auto before_reset = c->target_generation();
    c->reset();
    EXPECT_EQ(c->target_slots(), 6u);
    EXPECT_EQ(c->target_generation(), before_reset + 1u)
        << "reset 重播种到不同 T 必须推进代次（trace 不变量）";
}

// DropToTarget 硬动作现场：reason 之外还要能读出动作时生效的 T、它的代次、
// 以及动作**前**的水位（槽），三者与 drive 它的输入对得上。
TEST(PlayoutControllerTest, DropToTargetRecordsTargetAndPreDropLead)
{
    auto c = make_silence_controller();
    ASSERT_NE(c, nullptr);
    for (std::uint64_t s = 0; s <= 11; ++s) {
        push_u64_aligned(*c, s, s + 1); // H=1152
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
    (void)c->pull(out, 1'000'000'000ull); // 开播 P=576，消费 96 → P=672
    ASSERT_EQ(c->playhead_media(), 672u);
    // 积压内容：seq12..40 → H=3936。第 1 拍高水位 pull 消费 96 帧（P 672→768），
    // 第 2 拍（空缓冲）在入口看到动作前 lead = 3936−768 = 3168 帧 = 33 槽。
    for (std::uint64_t s = 12; s <= 40; ++s) {
        push_u64_aligned(*c, s, 100 + s);
    }
    c->note_bl_ewma_ms(68.0);
    (void)c->pull(out, 1'000'100'000ull); // 高水位第 1 拍（不 drop）
    ASSERT_EQ(c->drop_events(), 0u);
    c->note_bl_ewma_ms(68.0);
    std::vector<std::byte> empty;
    (void)c->pull(empty, 1'000'200'000ull); // 第 2 拍 → HighWater drop

    ASSERT_EQ(c->last_drop_reason(), aqua::audio::DropReason::HighWater);
    EXPECT_EQ(c->last_drop_target_slots(), 6u) << "动作时生效的 T = 6 槽";
    EXPECT_EQ(c->last_drop_target_gen(), c->target_generation())
        << "硬动作现场必须带当时的 T 代次";
    EXPECT_EQ(c->last_drop_lead_slots(), 33u)
        << "lead 是动作前水位（(3936−768)/96=33），不是落点后的 depth";
}

// ---- 手工 target 硬下限（--floor-target-ms / policy.target_floor_min_ms）----
//
// opt-in 高级旋钮，0 = off（生产默认）。>0 时
//   effective_floor = max(geometric_floor, drift_floor, floor_target)
// 且起步/prefill/reset 的 target 也抬到 floor；它不改 drift 估计/FF、不新增评估
// 节拍。下面是控制器层的语义边界（F=96/2ms 槽，capacity 64 ⇒ T_max=108ms）。

namespace {

std::unique_ptr<PlayoutController> make_floor_controller(double floor_ms, double initial_ms)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = initial_ms;
    policy.target_floor_min_ms = floor_ms;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(64, kDriftF, kDriftFB, std::byte { 0 }, policy,
        AudioEncoding::PCM_F32LE);
    EXPECT_TRUE(created.has_value());
    return created.has_value() ? std::move(*created) : nullptr;
}

// u16 legacy push（无 media_sequence）：payload 与 kDriftF/kDriftFB 对齐。
void push_u16_aligned(PlayoutController& c, std::uint64_t s)
{
    const std::vector<std::byte> payload(
        static_cast<std::size_t>(kDriftF) * kDriftFB, static_cast<std::byte>(1));
    EXPECT_EQ(c.push(static_cast<std::uint16_t>(s), static_cast<std::uint32_t>(s * kDriftF),
                  0x1u, aqua::net::kRtpPayloadTypePcm, payload, s * kDriftPktNs),
        aqua::net::PacketStorePushResult::Accepted)
        << "seq=" << s;
}

} // namespace

// clean 链路上 target 恒不跌破 floor；floor 只保持该值，不产生周期性变更。
// 对照（floor=0）同一输入落到公式地板 12ms，差异完全来自 floor。
TEST(PlayoutControllerTest, FloorTargetHoldsMinimumOnCleanEvaluations)
{
    auto floored = make_floor_controller(20.0, 0.0);
    ASSERT_NE(floored, nullptr);
    enable_u64(*floored);
    // 起步 target 也尊重下限：ceil(20ms / 2ms) = 10 槽。
    ASSERT_EQ(floored->target_slots(), 10u) << "起步 target 不得低于请求下限";
    ASSERT_EQ(floored->target_generation(), 0u);

    for (int k = 0; k < 6; ++k) {
        const auto now = 5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull;
        floored->update_target({ 2.0, 0.0, 0, -1.0 }, now);
        EXPECT_GE(static_cast<double>(floored->target_slots()) * floored->packet_ms(), 20.0)
            << "clean eval #" << k << " 不得跌破 floor";
        EXPECT_EQ(floored->target_slots(), 10u) << "clean eval #" << k;
        EXPECT_EQ(floored->target_generation(), 0u)
            << "floor 只保持，不引入周期性 target 变更";
    }

    auto plain = make_floor_controller(0.0, 0.0);
    ASSERT_NE(plain, nullptr);
    enable_u64(*plain);
    ASSERT_EQ(plain->target_slots(), 0u);
    eval_clean(*plain, 5'000'000'000ull);
    EXPECT_EQ(plain->target_slots(), 9u)
        << "无 floor：同一输入落到冷启漂移地板 18ms（< 20ms）";
    EXPECT_LT(static_cast<double>(plain->target_slots()) * plain->packet_ms(), 20.0);
}

// 漂移/速率隔离：floor 不参与 drift 估计、不改 drift_floor 诊断与 FF 源
// （source_drift 是 stage 喂给速率环的前馈）。对照两侧输入完全相同。
TEST(PlayoutControllerTest, FloorTargetDoesNotPerturbDriftFloorOrFeedForward)
{
    SourceClockTracker tracker_floored(48000);
    SourceClockTracker tracker_plain(48000);
    auto floored = make_floor_controller(20.0, 12.0);
    auto plain = make_floor_controller(0.0, 12.0);
    ASSERT_NE(floored, nullptr);
    ASSERT_NE(plain, nullptr);
    enable_u64(*floored);
    enable_u64(*plain);
    floored->set_source_clock(&tracker_floored);
    plain->set_source_clock(&tracker_plain);
    feed_drift(tracker_floored, 0, 30001, 0.0001); // +0.2% 连续 60s → drift_valid
    feed_drift(tracker_plain, 0, 30001, 0.0001);
    ASSERT_TRUE(tracker_floored.snapshot().drift_valid);
    ASSERT_TRUE(tracker_plain.snapshot().drift_valid);

    for (int k = 0; k < 7; ++k) {
        const auto now = 5'000'000'000ull + static_cast<std::uint64_t>(k) * 5'000'000'000ull;
        eval_clean(*floored, now);
        eval_clean(*plain, now);
        EXPECT_DOUBLE_EQ(floored->drift_floor_ms(), plain->drift_floor_ms())
            << "eval #" << k << "：floor target 不得改漂移地板估计";
        EXPECT_EQ(floored->drift_floor_converged(), plain->drift_floor_converged())
            << "eval #" << k << "：收敛档门控不受 floor 影响";
        EXPECT_DOUBLE_EQ(floored->source_drift(), plain->source_drift())
            << "eval #" << k << "：FF 源（source_drift）不受 floor 影响";
        EXPECT_EQ(floored->target_slots(), 10u)
            << "eval #" << k << "：floor 恒保持 20ms，无周期性变更";
    }
    EXPECT_TRUE(floored->drift_floor_converged());
    EXPECT_NEAR(floored->drift_floor_ms(), 18.0, 0.5) << "漂移地板仍是 18ms";
    EXPECT_EQ(plain->target_slots(), 9u) << "无 floor 时由 18ms 漂移地板驱动（9 槽）";
    EXPECT_EQ(floored->target_generation(), 0u) << "起步已在 floor，后续无实际变更";
}

// 起步/prefill 交互：floor 抬到起步 target 后，prefill 门槛与开播落点都按 floor
// 生效——9 包（864 帧）不够 10 槽×96=960 帧，不得以低于 floor 的深度开播。
TEST(PlayoutControllerTest, FloorTargetIsHonoredFromStartupPrefillAndReset)
{
    auto c = make_floor_controller(20.0, 0.0);
    ASSERT_NE(c, nullptr);
    // 构造期媒体路径尚未确认（has_u64_media()==false），floor 不参与 u16/未知会话。
    ASSERT_EQ(c->target_slots(), 0u);

    for (std::uint64_t s = 0; s < 9; ++s) {
        push_u64_aligned(*c, s, s + 1);
    }
    EXPECT_EQ(c->target_slots(), 10u)
        << "首个 u64 包确认 exact-media 后，起步 target 才补抬到 floor";
    std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
    const auto holding = c->pull(out, 1'000'000'000ull);
    EXPECT_TRUE(holding.holding) << "prefill 门槛必须用抬到 floor 的起步 target";
    EXPECT_EQ(c->playhead_media(), 0u) << "低于 floor 时播放头不得开始";

    push_u64_aligned(*c, 9, 10);
    const auto started = c->pull(out, 1'002'000'000ull);
    ASSERT_GT(started.frames_filled, 0u);
    EXPECT_EQ(c->start_lead_slots(), 10u) << "开播落点必须 ≥ floor";
    EXPECT_DOUBLE_EQ(static_cast<double>(c->start_lead_slots()) * c->packet_ms(), 20.0);

    // resync/新会话的 reset 重播种也必须回到 floor，而不是策略 initial_target_ms(0)。
    c->update_target({ 30.0, 0.0, 0, -1.0 }, 5'000'000'000ull);
    ASSERT_GT(c->target_slots(), 10u) << "先抬离 floor";
    c->reset();
    EXPECT_EQ(c->target_slots(), 10u) << "reset 重播种也必须尊重 floor";
}

// floor=0 明确关闭：目标轨迹与基线一致（12ms 起步 → 18ms 漂移地板/9 槽），
// 保证生产默认没有行为变化。
TEST(PlayoutControllerTest, ZeroFloorTargetKeepsLegacyTrajectory)
{
    auto c = make_floor_controller(0.0, 12.0);
    ASSERT_NE(c, nullptr);
    enable_u64(*c);
    ASSERT_EQ(c->target_slots(), 6u) << "floor=0 时起步仍是策略初始值";
    eval_clean(*c, 5'000'000'000ull);
    EXPECT_EQ(c->target_slots(), 9u) << "与基线一致：18ms 漂移地板驱动 9 槽";
    EXPECT_EQ(c->target_generation(), 1u);
    EXPECT_NEAR(c->drift_floor_ms(), 18.0, 0.5);
    eval_clean(*c, 10'000'000'000ull);
    EXPECT_EQ(c->target_slots(), 9u);
    EXPECT_EQ(c->target_generation(), 1u) << "T 不变 ⇒ gen 不变";
}

// u16 legacy 冻结路径：floor=20ms 与 floor=0 的整条轨迹必须逐位相同。
// 这是"手工下限只服务 u64 exact-media 生产路径"的核心回归：起步 target、
// 每次评估的 T/gen、开播落点与 reset 重播种都不得因 floor 改变。
TEST(PlayoutControllerTest, U16FloorTargetIsIgnoredAndBitIdenticalToZeroFloor)
{
    auto floored = make_floor_controller(20.0, 12.0);
    auto plain = make_floor_controller(0.0, 12.0);
    ASSERT_NE(floored, nullptr);
    ASSERT_NE(plain, nullptr);
    ASSERT_FALSE(floored->has_u64_media());
    ASSERT_FALSE(plain->has_u64_media());
    EXPECT_EQ(floored->target_slots(), plain->target_slots())
        << "u16 起步 target 不得被 floor 抬起";
    EXPECT_EQ(floored->target_slots(), 6u) << "仍是策略 initial_target_ms=12ms/2ms";

    for (std::uint64_t s = 0; s < 12; ++s) {
        push_u16_aligned(*floored, s);
        push_u16_aligned(*plain, s);
    }
    ASSERT_FALSE(floored->has_u64_media()) << "u16 push 不得置 u64 标志";

    // 混合抖动驱动的涨/跌票输入：任何 floor 泄漏都会把 effective_floor 抬到
    // 20ms/10 槽并改变 T 轨迹（u16 不受 6 票降门控的 floor_driven 快降）。
    const double tails[] = { 0.0, 20.0, 3.0, 0.0, 30.0, 0.0, 8.0, 0.0 };
    for (int k = 0; k < 8; ++k) {
        const auto now = 5'000'000'000ull
            + static_cast<std::uint64_t>(k) * 5'000'000'000ull;
        floored->update_target({ tails[k], 0.0, 0, -1.0 }, now);
        plain->update_target({ tails[k], 0.0, 0, -1.0 }, now);
        EXPECT_EQ(floored->target_slots(), plain->target_slots())
            << "eval #" << k;
        EXPECT_EQ(floored->target_generation(), plain->target_generation())
            << "eval #" << k;
        EXPECT_DOUBLE_EQ(floored->drift_floor_ms(), plain->drift_floor_ms())
            << "eval #" << k << "：u16 无漂移地板通道";
    }

    std::vector<std::byte> out(static_cast<std::size_t>(kDriftF) * kDriftFB);
    const auto floored_pull = floored->pull(out, 1'000'000'000ull);
    const auto plain_pull = plain->pull(out, 1'000'000'000ull);
    EXPECT_EQ(floored_pull.frames_filled, plain_pull.frames_filled);
    EXPECT_EQ(floored_pull.silence_frames, plain_pull.silence_frames);
    EXPECT_EQ(floored->start_lead_slots(), plain->start_lead_slots())
        << "开播落点不得被 floor 改变";

    floored->reset();
    plain->reset();
    EXPECT_EQ(floored->target_slots(), plain->target_slots())
        << "reset 重播种同样不得应用 floor";
    EXPECT_EQ(floored->target_slots(), 6u);
}

// ---- 固定毫秒 target（--fixed-target-ms）的起步/prefill/reset 播种 ----
//
// runtime 在会话几何边界把 fixed_ms 解析成槽数（slots_for_ms_ceil），经
// policy.fixed_initial_target_slots 交给 controller；controller 只做结构性上限
// （capacity−1），不套 capacity×2/3、也不借用 floor/几何地板。下面钉住
// "起步 = prefill = reset = 该槽数"这条路径（自适应评估在 runtime 侧根本不调用）。

namespace {

std::unique_ptr<PlayoutController> make_fixed_slots_controller(std::uint32_t fixed_slots,
    std::uint32_t capacity = 64)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 0.0; // 固定槽数优先，不靠 ms 折槽
    policy.fixed_initial_target_slots = fixed_slots;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(capacity, kDriftF, kDriftFB, std::byte { 0 },
        policy, AudioEncoding::PCM_F32LE);
    EXPECT_TRUE(created.has_value());
    return created.has_value() ? std::move(*created) : nullptr;
}

void push_u64_fixed(PlayoutController& c, std::uint64_t s)
{
    const std::vector<std::byte> payload(
        static_cast<std::size_t>(kDriftF) * kDriftFB, static_cast<std::byte>(1));
    EXPECT_EQ(c.push(s, s * kDriftF, static_cast<std::uint32_t>(s * kDriftF), 0x1u,
                  aqua::net::kRtpPayloadTypePcm, payload, s * 2'000'000ull),
        aqua::net::PacketStorePushResult::Accepted)
        << "seq=" << s;
}

} // namespace

// 固定 7 槽（14ms @2ms 槽）：构造即 7 槽；6 包不够 prefill、7 包才开播且落点 7 槽。
TEST(PlayoutControllerTest, FixedTargetSlotsSeedStartupAndPrefill)
{
    auto c = make_fixed_slots_controller(7);
    ASSERT_NE(c, nullptr);
    EXPECT_EQ(c->target_slots(), 7u) << "起步 target = 解析后的固定槽数";
    EXPECT_EQ(c->target_generation(), 0u) << "构造初始 T 不是变更";

    for (std::uint64_t s = 0; s < 6; ++s) {
        push_u64_fixed(*c, s);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kDriftF) * kDriftFB);
    const auto holding = c->pull(out, 1'000'000'000ull);
    EXPECT_TRUE(holding.holding) << "6 槽 < 固定 7 槽：prefill 必须继续等";
    EXPECT_EQ(c->playhead_media(), 0u);

    push_u64_fixed(*c, 6);
    const auto started = c->pull(out, 1'002'000'000ull);
    ASSERT_GT(started.frames_filled, 0u);
    EXPECT_EQ(c->start_lead_slots(), 7u) << "开播落点 = 固定槽数";
    EXPECT_DOUBLE_EQ(static_cast<double>(c->start_lead_slots()) * c->packet_ms(), 14.0);
    EXPECT_EQ(c->target_slots(), 7u);
    EXPECT_EQ(c->target_generation(), 0u) << "固定模式不评估：T 不产生变更";
}

// reset（resync/新会话）必须重播种回同一个固定槽数，而不是策略 initial_target_ms(0)。
TEST(PlayoutControllerTest, FixedTargetSlotsReseedOnReset)
{
    auto c = make_fixed_slots_controller(7);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->target_slots(), 7u);

    // 用 test-only 强制槽钩子把 T 钉离固定值（模拟"reset 前 T 已经变了"），
    // 放开钩子后 reset 必须回到固定槽数。
    c->set_test_forced_target_slots(20);
    c->update_target({ 0.0, 0.0, 0, -1.0 }, 1'000'000'000ull);
    ASSERT_EQ(c->target_slots(), 20u);
    c->set_test_forced_target_slots(0);
    c->reset();
    EXPECT_EQ(c->target_slots(), 7u) << "reset 重播种 = 固定槽数";
}

// 固定槽数只受结构容量（capacity−1）约束：capacity 8 时 20 槽被钳到 7；
// 不套 capacity×2/3（=5），也不被几何地板/floor 抬高或压低。
TEST(PlayoutControllerTest, FixedTargetSlotsClampOnlyByStructuralCapacity)
{
    auto wide = make_fixed_slots_controller(50, 64);
    ASSERT_NE(wide, nullptr);
    EXPECT_EQ(wide->target_slots(), 50u)
        << "64 槽窗口：不套 2/3 比例（42），固定值原样保留";

    auto narrow = make_fixed_slots_controller(20, 8);
    ASSERT_NE(narrow, nullptr);
    EXPECT_EQ(narrow->target_slots(), 7u) << "结构上限 = capacity−1";
}

// 0 = 不写固定槽数：target_slots 仍按 initial_target_ms 折槽（默认路径逐位不变）。
TEST(PlayoutControllerTest, ZeroFixedTargetSlotsKeepsMillisecondInitialTarget)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 24.0; // 12 槽 @2ms
    policy.fixed_initial_target_slots = 0;
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(64, kDriftF, kDriftFB, std::byte { 0 }, policy,
        AudioEncoding::PCM_F32LE);
    ASSERT_TRUE(created.has_value());
    EXPECT_EQ((*created)->target_slots(), 12u);
}

namespace {

std::unique_ptr<PlayoutController> make_sample_rate_target_controller()
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 30.0;
    policy.reanchor_after_rejects = 1000;
    policy.pcm_fill_ms = 0.0;
    auto created = PlayoutController::create(64, kDriftF, kDriftFB, std::byte { 0 }, policy,
        AudioEncoding::PCM_F32LE);
    EXPECT_TRUE(created.has_value());
    return created.has_value() ? std::move(*created) : nullptr;
}

void push_u64_sample_rate_target(PlayoutController& controller, std::uint64_t sequence)
{
    const std::vector<std::byte> payload(
        static_cast<std::size_t>(kDriftF) * kDriftFB, std::byte { 1 });
    ASSERT_EQ(controller.push(sequence, sequence * kDriftF,
                  static_cast<std::uint32_t>(sequence * kDriftF), 0x1u,
                  aqua::net::kRtpPayloadTypePcm, payload, sequence + 1),
        aqua::net::PacketStorePushResult::Accepted);
}

} // namespace

// 构造期只能按 48k 默认几何播种；runtime 接入真实会话率后，只要尚未开播且
// target 未被控制律改动，就必须用真实 packet_ms 重算同一个 startup target。
// 44.1/96/192k 分别得到 14/30/60 槽，48k 基线保持 15 槽且代次不变。
TEST(PlayoutControllerTest, InitialTargetAndPrefillFollowFirstSessionSampleRate)
{
    struct Case {
        std::uint32_t rate;
        std::uint32_t target_slots;
    };
    constexpr Case cases[] = {
        { 44100, 14 },
        { 96000, 30 },
        { 192000, 60 },
        { 48000, 15 },
    };

    for (const auto& test : cases) {
        SCOPED_TRACE(test.rate);
        auto controller = make_sample_rate_target_controller();
        ASSERT_NE(controller, nullptr);
        controller->set_sample_rate(test.rate);
        EXPECT_EQ(controller->target_slots(), test.target_slots);
        EXPECT_EQ(controller->target_generation(), 0u);
        EXPECT_EQ(controller->target_changes(), 0u);

        for (std::uint64_t sequence = 0; sequence + 1 < test.target_slots; ++sequence) {
            push_u64_sample_rate_target(*controller, sequence);
        }
        std::vector<std::byte> out(
            static_cast<std::size_t>(kDriftF) * kDriftFB, std::byte { 0 });
        const auto holding = controller->pull(out, 1'000'000'000ull);
        EXPECT_TRUE(holding.holding) << "真实采样率下的 prefill 门槛必须与 startup target 一致";
        EXPECT_EQ(controller->playhead_media(), 0u);

        push_u64_sample_rate_target(*controller, test.target_slots - 1);
        const auto started = controller->pull(out, 1'002'000'000ull);
        ASSERT_GT(started.frames_filled, 0u);
        EXPECT_EQ(controller->start_lead_slots(), test.target_slots);
        EXPECT_EQ(controller->target_slots(), test.target_slots);
        EXPECT_EQ(controller->target_generation(), 0u);
    }
}

// 首次真实采样率设置不得覆盖已经发生的运行期 target 变更。
TEST(PlayoutControllerTest, InitialTargetReseedPreservesChangedTarget)
{
    auto controller = make_sample_rate_target_controller();
    ASSERT_NE(controller, nullptr);
    std::uint64_t now = 1'000'000'000ull;
    controller->update_target({ 200.0, 0.0 }, now += 5'000'000'000ull);
    controller->update_target({ 200.0, 0.0 }, now += 5'000'000'000ull);
    const auto changed = controller->target_slots();
    const auto generation = controller->target_generation();
    ASSERT_NE(changed, 15u);

    controller->set_sample_rate(192000);
    EXPECT_EQ(controller->target_slots(), changed);
    EXPECT_EQ(controller->target_generation(), generation);
}

// 首次真实采样率设置不得覆盖已经开播的会话 target。
TEST(PlayoutControllerTest, InitialTargetReseedPreservesStartedTarget)
{
    auto controller = make_sample_rate_target_controller();
    ASSERT_NE(controller, nullptr);
    for (std::uint64_t sequence = 0; sequence < 15; ++sequence) {
        push_u64_sample_rate_target(*controller, sequence);
    }
    std::vector<std::byte> out(
        static_cast<std::size_t>(kDriftF) * kDriftFB, std::byte { 0 });
    ASSERT_GT(controller->pull(out, 1'000'000'000ull).frames_filled, 0u);
    const auto started_target = controller->target_slots();
    const auto generation = controller->target_generation();

    controller->set_sample_rate(192000);
    EXPECT_EQ(controller->target_slots(), started_target);
    EXPECT_EQ(controller->target_generation(), generation);
}

// 全断流（不再有新包）且起播跳过的数据不在 H−T 回拨范围内时，既有 Starved 循环保持不变。
TEST(PlayoutControllerTest, TotalStallRewindsPlayheadButNeverReplaysAudio)
{
    auto c = make_hold_controller(6 * 2.0, 40.0); // PCM fill 开：掩盖可用才测得出重播
    ASSERT_NE(c, nullptr);
    for (std::uint64_t s = 0; s <= 11; ++s) {
        push_aligned(*c, s, s + 1);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
    for (int i = 0; i < 8; ++i) {
        (void)c->pull(out, 0); // 抽干到前沿 P=H
    }

    std::uint64_t now = 1'000'000'000ull;
    std::uint32_t non_silence_beats = 0;
    std::uint64_t min_playhead = c->playhead_media();
    for (int i = 0; i < 400; ++i) {
        now += 2'000'000ull;
        const auto r = c->pull(out, now);
        if (r.silence_frames != kHoldF) {
            ++non_silence_beats;
        }
        min_playhead = std::min(min_playhead, c->playhead_media());
    }

    EXPECT_EQ(non_silence_beats, 0u) << "断流期回拨段必须全静音：出现非静音即重播旧音频";
    EXPECT_GT(c->drop_events(), 1u) << "全断流必然反复触发 DropToTarget";
    EXPECT_LT(min_playhead, 1152u) << "目标范围无隐藏 Ready 槽时保留 H−T 行为";
}

// Starved drop 若回拨会重新暴露起播时被跳过的 Ready 槽，则应保持 P 并等新数据重新预缓冲。
TEST(PlayoutControllerTest, StarvedDropRebuffersWithoutReplayingStartupSkippedSlots)
{
    auto c = make_hold_controller(6 * 2.0, 0.0); // 起播 T=6 槽
    ASSERT_NE(c, nullptr);
    for (std::uint64_t s = 0; s <= 11; ++s) {
        push_aligned(*c, s, s + 1);
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kHoldF) * kHoldFB);
    (void)c->pull(out, 0); // 起播 P=576，跳过 seq0..5，消费 seq6
    ASSERT_EQ(c->playhead_media(), 672u);

    c->set_test_forced_target_slots(20);
    c->update_target({ }, 1'000'000'000ull);
    ASSERT_EQ(c->target_slots(), 20u);

    // 消费 seq7..11 到 H=1152，再等 Starved hold 耗尽。
    for (int i = 0; i < 5; ++i) {
        (void)c->pull(out, 0);
    }
    ASSERT_EQ(c->playhead_media(), 1152u);
    bool dropped = false;
    std::uint64_t now = 1'000'000'000ull;
    for (int i = 0; i < 100 && !dropped; ++i) {
        now += 2'000'000ull;
        dropped = c->pull(out, now).state == PlayoutState::DropToTarget;
    }
    ASSERT_TRUE(dropped);
    EXPECT_EQ(c->playhead_media(), 1152u) << "Starved 不得倒退到 H−T 暴露旧槽";

    const auto held = c->pull(out, now + 2'000'000ull);
    EXPECT_EQ(held.state, PlayoutState::Prebuffer);
    EXPECT_EQ(held.silence_frames, kHoldF);
    EXPECT_TRUE(std::all_of(out.begin(), out.end(), [](std::byte b) { return b == std::byte { 0 }; }))
        << "没有新包时旧 Ready 槽必须保持不可播";

    // 新流量累计到 T=20 槽后重新开播，且播放头不倒退。
    for (std::uint64_t s = 12; s < 32; ++s) {
        push_aligned(*c, s, s + 1);
    }
    const auto resumed = c->pull(out, now + 4'000'000ull);
    EXPECT_EQ(resumed.state, PlayoutState::Content);
    EXPECT_EQ(resumed.silence_frames, 0u);
    EXPECT_GT(c->playhead_media(), 1152u);
}
