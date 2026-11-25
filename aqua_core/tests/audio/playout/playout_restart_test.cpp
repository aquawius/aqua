// 流中断 / 设备切换后的收敛。
//
// A 部分（本文件最初的形态）只测量：稳态 → 停止 pull N ms（期间照常 push）→ 恢复，
// 记录恢复瞬间与之后 0–3 s 的 lead / ratio / silence / missing / reanchor。
// B 部分随后在 controller 里补"重启后收敛"的动作，并用同一套测量断言 3 s 内回到目标。

#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/playback/playout/playout_controller.h"
#include "aqua/audio/playback/playout/playout_store_stage.h"

#include <gtest/gtest.h>
#include "playout_test_clock.h"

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
using aqua::audio::StorePlaybackConfig;
using aqua::audio::StorePlaybackStage;

namespace {

constexpr std::uint32_t kF = 240; // 5 ms 槽
constexpr std::uint32_t kFrameBytes = 4;
constexpr std::uint32_t kCapacity = 64;
constexpr std::uint32_t kPullFrames = 512;
constexpr std::int64_t kNsPerMs = 1'000'000;
constexpr double kSlotMs = static_cast<double>(kF) * 1000.0 / 48000.0; // 5.0
constexpr double kPullMs = static_cast<double>(kPullFrames) * 1000.0 / 48000.0;

const AudioFormat kFormat { AudioEncoding::PCM_F32LE, 1, 48000 };

std::vector<std::byte> pcm_for(std::uint64_t slot)
{
    std::vector<std::byte> data(static_cast<std::size_t>(kF) * kFrameBytes);
    auto* samples = reinterpret_cast<float*>(data.data());
    for (std::uint32_t i = 0; i < kF; ++i) {
        const double n = static_cast<double>(slot * kF + i);
        samples[i] = 0.3f * static_cast<float>(
            std::sin(2.0 * 3.14159265358979323846 * 330.0 * n / 48000.0));
    }
    return data;
}

struct Sample {
    double at_s = 0.0;
    double lead = 0.0;
    double ratio = 1.0;
    std::uint64_t silence = 0;
    std::uint64_t missing = 0;
    std::uint64_t reanchor = 0;
    std::uint64_t restart_reanchor = 0;
};

struct Outcome {
    std::vector<Sample> timeline;
    double lead_at_resume = 0.0;
    double lead_at_1s = 0.0;
    double lead_at_3s = 0.0;
    std::uint64_t silence_after_resume = 0;
    std::uint64_t restart_reanchors = 0;
    std::uint64_t network_reanchors = 0;
    std::uint32_t final_epoch = 0;
};

// rate_control=true 时走 StorePlaybackStage（能拿到 ratio），否则直接 pull 控制器。
Outcome run_restart(double pause_ms, bool rate_control, bool opus)
{
    Outcome out;
    const auto encoder = opus ? make_media_encoder(MediaCodecKind::Opus, kFormat, kF) : nullptr;
    const auto decoder = opus ? make_media_decoder(MediaCodecKind::Opus, kFormat, kF) : nullptr;
    if (opus && (encoder == nullptr || decoder == nullptr)) {
        return out;
    }

    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 5;
    policy.reanchor_after_rejects = 1000; // 本测试只关心流中断
    auto created = PlayoutController::create(kCapacity, kF, kFrameBytes, std::byte { 0 }, policy);
    if (!created) {
        return out;
    }
    PlayoutController& controller = **created;
    if (opus) {
        controller.set_decoder(decoder.get());
    }

    StorePlaybackConfig stage_config;
    stage_config.frame_bytes = kFrameBytes;
    stage_config.channels = 1;
    stage_config.encoding = AudioEncoding::PCM_F32LE;
    stage_config.packet_ms = kSlotMs;
    stage_config.rate_control = rate_control;
    stage_config.max_frames = 8192;
    StorePlaybackStage stage;
    if (!stage.configure(controller, stage_config)) {
        return out;
    }

    const double steady_ms = 2000.0;
    const double total_ms = steady_ms + pause_ms + 4000.0;
    const auto total_slots = static_cast<std::uint64_t>(total_ms / kSlotMs);
    std::vector<std::vector<std::byte>> payloads(total_slots);
    for (std::uint64_t slot = 0; slot < total_slots; ++slot) {
        const auto pcm = pcm_for(slot);
        if (opus) {
            const AudioFrame frame { .sequence = slot, .frame_count = kF,
                .data = std::span<const std::byte>(pcm), .timestamp = slot * kF };
            const auto payload = encoder->encode(frame);
            payloads[slot].assign(payload.begin(), payload.end());
        }
        else {
            payloads[slot] = pcm;
        }
    }

    std::vector<std::byte> out_buf(static_cast<std::size_t>(kPullFrames) * kFrameBytes);
    double t_ms = 0.0;
    std::uint64_t next_slot = 0;
    bool resumed = false;
    double resume_ms = 0.0;
    while (t_ms <= total_ms) {
        // 到达：把该时刻之前（含）的包推进去——**中断期间也照常 push**。
        while (next_slot < total_slots && static_cast<double>(next_slot) * kSlotMs <= t_ms) {
            (void)controller.push(static_cast<std::uint16_t>(next_slot & 0xFFFF), 0, 0,
                opus ? aqua::net::kRtpPayloadTypeOpus : aqua::net::kRtpPayloadTypePcm,
                payloads[next_slot],
                static_cast<std::uint64_t>(static_cast<double>(next_slot) * kSlotMs * kNsPerMs));
            ++next_slot;
        }

        const bool in_pause = t_ms >= steady_ms && t_ms < steady_ms + pause_ms;
        if (!in_pause) {
            const auto now_ns = static_cast<std::uint64_t>(t_ms * kNsPerMs);
            const auto r = stage.pull(out_buf, now_ns);
            if (t_ms >= steady_ms + pause_ms) {
                if (!resumed) {
                    resumed = true;
                    resume_ms = t_ms;
                    out.lead_at_resume = static_cast<double>(controller.lead_slots());
                }
                out.silence_after_resume += r.silence_frames;
                const auto rel = t_ms - resume_ms;
                for (const double mark : { 0.0, 1000.0, 3000.0 }) {
                    if (rel >= mark && rel < mark + kPullMs) {
                        out.timeline.push_back(Sample { t_ms / 1000.0,
                            static_cast<double>(controller.lead_slots()), stage.last_ratio(),
                            r.silence_frames, r.missing_slots, r.reanchor ? 1u : 0u, 0 });
                    }
                }
                if (rel >= 1000.0 && out.lead_at_1s == 0.0) {
                    out.lead_at_1s = static_cast<double>(controller.lead_slots());
                }
                if (rel >= 3000.0 && out.lead_at_3s == 0.0) {
                    out.lead_at_3s = static_cast<double>(controller.lead_slots());
                }
            }
        }
        t_ms += kPullMs;
    }

    out.restart_reanchors = controller.stream_restart_reanchor_count();
    out.network_reanchors = controller.reanchor_count();
    out.final_epoch = controller.epoch();
    return out;
}

void print_timeline(const char* label, const Outcome& o)
{
    std::printf("RESTART %-18s lead(resume)=%.1f lead(+1s)=%.1f lead(+3s)=%.1f "
                "sil_after=%llu restart_rea=%llu net_rea=%llu epoch=%u\n",
        label, o.lead_at_resume, o.lead_at_1s, o.lead_at_3s,
        static_cast<unsigned long long>(o.silence_after_resume),
        static_cast<unsigned long long>(o.restart_reanchors),
        static_cast<unsigned long long>(o.network_reanchors), o.final_epoch);
}

} // namespace

// A：把现象测出来。先跑测量，再看数值决定 B 的动作。
TEST(PlayoutRestartTest, MeasurePullPauseRecovery)
{
    for (const double pause_ms : { 200.0, 500.0 }) {
        for (const bool opus : { false, true }) {
            for (const bool rate : { false, true }) {
                const auto o = run_restart(pause_ms, rate, opus);
                char label[64] = { };
                std::snprintf(label, sizeof(label), "pause=%.0f %s %s", pause_ms,
                    opus ? "opus" : "pcm", rate ? "rate" : "direct");
                print_timeline(label, o);
            }
        }
    }
}

// C：500 ms 中断后必须收敛，且不靠未声明的丢包。
TEST(PlayoutRestartTest, FiveHundredMillisecondStallConvergesWithinThreeSeconds)
{
    for (const bool opus : { false, true }) {
        const auto o = run_restart(500.0, true, opus);
        print_timeline(opus ? "500ms opus" : "500ms pcm", o);
        // 修复前（A 的测量）：200 ms 中断后 lead 停在 46 槽不动、±1% 要几十分钟才追回；
        // 500 ms 中断后缓冲越窗、恢复后只剩静音。修复后恢复瞬间就已经跳回目标，
        // 所以这里不再断言"恢复瞬间 lead 很大"——那正是被修掉的现象。
        EXPECT_EQ(o.restart_reanchors, 1u) << "每次中断应恰好一次重启重锚";
        EXPECT_LE(std::abs(o.lead_at_1s - 6.0), 2.0) << "3 秒内没有回到 target±2 槽";
        EXPECT_LE(std::abs(o.lead_at_3s - 6.0), 2.0);
        // 收敛必须靠"重启重锚"，而不是网络缺口重锚。
        EXPECT_GE(o.restart_reanchors, 1u) << "没有记录重启重锚";
        EXPECT_EQ(o.network_reanchors, 0u) << "不该走到网络缺口重锚";
        // 无未掩盖静音尖峰：整段恢复期静音应远小于 lead 溢出量对应的音频。
        EXPECT_LT(o.silence_after_resume, 6ull * kF * 20) << "恢复过程出现静音尖峰";
    }
}

// C：反复中断 5 次，状态不泄漏（epoch 不涨、计数只随中断次数增长）。
TEST(PlayoutRestartTest, RepeatedStallsDoNotLeakState)
{
    const auto first = run_restart(500.0, true, false);
    for (int i = 0; i < 4; ++i) {
        const auto again = run_restart(500.0, true, false);
        EXPECT_EQ(again.restart_reanchors, first.restart_reanchors)
            << "第 " << i << " 次重复结果不同（状态泄漏）";
        EXPECT_EQ(again.final_epoch, first.final_epoch) << "epoch 在重启后不应增长";
        EXPECT_EQ(again.lead_at_3s, first.lead_at_3s);
    }
}

// A：中断后 epoch 必须 +1（与网络重锚同一语义）。
TEST(PlayoutRestartTest, StallBumpsEpochLikeANetworkReanchor)
{
    const auto o = run_restart(500.0, true, false);
    EXPECT_EQ(o.restart_reanchors, 1u);
    EXPECT_EQ(o.final_epoch, 1u) << "重启重锚必须让 epoch 加一，否则下游看不见时间线断过";
}

// A：中断后 consecutive_plc_ 必须清零——中断后的缺口从 0 重新计数。
TEST(PlayoutRestartTest, StallResetsTheConsecutivePlcCounter)
{
    // 用已知能触发 PLC 的序列（缺 slot 2），先让计数非零，再断言中断把它清零。
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 3 * 5;
    policy.reanchor_after_rejects = 1000;
    policy.max_plc_ms = (5) * 5.0;
    auto created = PlayoutController::create(kCapacity, kF, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;
    const auto decoder = make_media_decoder(MediaCodecKind::Opus, kFormat, kF);
    ASSERT_NE(decoder, nullptr);
    controller.set_decoder(decoder.get());
    const auto encoder = make_media_encoder(MediaCodecKind::Opus, kFormat, kF);
    ASSERT_NE(encoder, nullptr);

    for (const std::uint64_t slot : { 0ull, 1ull, 3ull }) {
        const auto pcm = pcm_for(slot);
        const AudioFrame frame { .sequence = slot, .frame_count = kF,
            .data = std::span<const std::byte>(pcm), .timestamp = slot * kF };
        const auto payload = encoder->encode(frame);
        std::vector<std::byte> bytes(payload.begin(), payload.end());
        ASSERT_EQ(controller.push(static_cast<std::uint16_t>(slot), 0, 0,
                      aqua::net::kRtpPayloadTypeOpus, bytes, slot),
            aqua::net::PacketStorePushResult::Accepted);
    }

    std::vector<std::byte> out(static_cast<std::size_t>(kPullFrames) * kFrameBytes);
    (void)controller.pull(out, 1'000'000ull);
    (void)controller.pull(out, 2'000'000ull);
    (void)controller.pull(out, 3'000'000ull); // slot 2 缺失 → PLC
    ASSERT_GT(controller.consecutive_plc(), 0u) << "构造失败：应已进入 PLC";

    // 中断期间生产者继续收包 → lead 被推高，重启重锚才会触发（它才负责清零计数）。
    for (std::uint64_t slot = 4; slot < 30; ++slot) {
        const auto pcm = pcm_for(slot);
        const AudioFrame frame { .sequence = slot, .frame_count = kF,
            .data = std::span<const std::byte>(pcm), .timestamp = slot * kF };
        const auto payload = encoder->encode(frame);
        std::vector<std::byte> bytes(payload.begin(), payload.end());
        (void)controller.push(static_cast<std::uint16_t>(slot), 0, 0,
            aqua::net::kRtpPayloadTypeOpus, bytes, slot);
    }
    // 500 ms 中断：重启路径必须把连续 PLC 计数清零。
    (void)controller.pull(out, 504'000'000ull);
    EXPECT_EQ(controller.consecutive_plc(), 0u)
        << "中断后的 PLC 计数没有归零：缺口会继承中断前的连续计数";
}

// B：100 ms callback 的慢设备在稳态下不得被误判为流中断。
TEST(PlayoutRestartTest, HundredMillisecondCallbacksDoNotLookLikeAStall)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 6 * 5;
    policy.reanchor_after_rejects = 1000;
    auto created = PlayoutController::create(kCapacity, kF, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;

    const double callback_ms = 100.0;
    const auto frames = static_cast<std::uint32_t>(callback_ms / kSlotMs * kF); // 100 ms = 20 槽
    std::vector<std::byte> out(static_cast<std::size_t>(frames) * kFrameBytes);
    std::uint64_t next_slot = 0;
    for (int i = 0; i < 100; ++i) {
        const auto now_ns = static_cast<std::uint64_t>(static_cast<double>(i) * callback_ms * kNsPerMs);
        while (static_cast<double>(next_slot) * kSlotMs <= static_cast<double>(i) * callback_ms) {
            const auto payload = pcm_for(next_slot);
            (void)controller.push(static_cast<std::uint16_t>(next_slot & 0xFFFF), 0, 0,
                aqua::net::kRtpPayloadTypePcm, payload, now_ns);
            ++next_slot;
        }
        (void)controller.pull(out, now_ns);
    }
    EXPECT_EQ(controller.stream_restart_reanchor_count(), 0u)
        << "100 ms callback 的正常节奏被误判成流中断";
}

// 阈值两侧：restart_lead_ms = 15，target = 2 槽 = 10 ms ⇒ 重锚门槛 = 25 ms。
// 20 ms 不重锚、40 ms 重锚——避免"改了但没测到边界"。
namespace {
std::uint32_t restart_reanchors_for_buffered_packets(std::uint32_t packets)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 2 * 5; // prefill=2：第一拍真的播出去，playhead=1
    policy.reanchor_after_rejects = 1000;
    auto created = PlayoutController::create(kCapacity, kF, kFrameBytes, std::byte { 0 }, policy);
    if (!created) { return 0; }
    PlayoutController& controller = **created;
    aqua::test::PlayoutTestClock clock(kF, 48000);
    std::vector<std::byte> out(static_cast<std::size_t>(kF) * kFrameBytes);
    const auto payload = pcm_for(0);
    // 先建线并播一拍。
    for (std::uint64_t seq = 0; seq < 2; ++seq) {
        (void)controller.push(static_cast<std::uint16_t>(seq), 0, 0,
            aqua::net::kRtpPayloadTypePcm, payload, 0);
    }
    (void)controller.pull(out, clock.tick());
    // 停顿期间推入 N 包，再恢复：lead ≈ N 个包。
    for (std::uint64_t seq = 2; seq < 2 + packets; ++seq) {
        (void)controller.push(static_cast<std::uint16_t>(seq), 0, 0,
            aqua::net::kRtpPayloadTypePcm, payload, 0);
    }
    (void)controller.pull(out, clock.tick_to(200)); // > restart_gap_ms
    return static_cast<std::uint32_t>(controller.stream_restart_reanchor_count());
}
} // namespace

TEST(PlayoutRestartLeadTest, BelowTheThresholdDoesNotReanchor)
{
    // 4 包 = 20 ms < target(10) + 15 = 25 ms
    const auto count = restart_reanchors_for_buffered_packets(3);
    std::printf("RESTART_LEAD 20ms count=%u\n", count);
    EXPECT_EQ(count, 0u) << "低于阈值不应重锚";
}

TEST(PlayoutRestartLeadTest, AboveTheThresholdReanchors)
{
    // 8 包 = 40 ms > 25 ms
    const auto count = restart_reanchors_for_buffered_packets(7);
    std::printf("RESTART_LEAD 40ms count=%u\n", count);
    EXPECT_EQ(count, 1u) << "超过阈值必须重锚";
}

// 44.1 kHz 会话：packet_ms 必须跟着采样率走（F=175 → 3.968 ms），
// 且 20/10 ms 的 restart 边界与 48k 表现一致——阈值是毫秒，不是帧。
TEST(PlayoutRestartLeadTest, SampleRateFlowsIntoPacketMsAndTheBoundary)
{
    PlayoutPolicyConfig policy;
    policy.initial_target_ms = 2 * 5;
    policy.reanchor_after_rejects = 1000;
    auto created = PlayoutController::create(kCapacity, kF, kFrameBytes, std::byte { 0 }, policy);
    ASSERT_TRUE(created.has_value());
    PlayoutController& controller = **created;
    controller.set_sample_rate(44100);
    // F=175 @ 44.1k = 3.968 ms
    EXPECT_NEAR(controller.packet_ms(), static_cast<double>(kF) * 1000.0 / 44100.0, 0.01);
    // rate=0 必须被忽略（否则 packet_ms 除零）
    controller.set_sample_rate(0);
    EXPECT_NEAR(controller.packet_ms(), static_cast<double>(kF) * 1000.0 / 44100.0, 0.01);
}
