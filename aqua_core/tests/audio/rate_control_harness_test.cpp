// 确定性 harness（S5 接入排查）：固定包序列 + 固定 pull 节拍，验证"执行器路径"的记账。
//
// 为什么不用环回：环回里设备时钟差 ~0.7%，无法区分"记账错了"与"时钟本来就不一样"。
// 这里没有任何墙钟：每次 pull 恰好补 k 帧的源内容，所以"从 JB 消耗了多少帧"必须
// 精确等于 k/ratio（ratio=1 时就是 k），任何系统性偏差都是记账 bug。

#include "aqua/audio/buffer/jitter_buffer.h"
#include "aqua/audio/buffer/stream_resampler.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace {

using aqua::audio::AudioEncoding;
using aqua::audio::AudioFormat;
using aqua::audio::AudioFrame;
using aqua::audio::JitterBuffer;
using aqua::audio::JitterBufferConfig;
using aqua::audio::StreamResampler;

constexpr std::uint32_t kFrames = 175; // F
constexpr std::uint32_t kChannels = 1;
constexpr std::uint32_t kFrameBytes = kChannels * 4; // f32
constexpr std::uint32_t kPull = 336; // 一次 playback callback
constexpr std::uint32_t kPulls = 200;

AudioFormat make_format()
{
    return AudioFormat { AudioEncoding::PCM_F32LE, kChannels, 48000 };
}

JitterBufferConfig make_config()
{
    JitterBufferConfig c;
    c.capacity_slots = 30;
    c.format = make_format();
    c.frame_count = kFrames;
    return c;
}

std::vector<std::byte> make_payload(std::uint8_t fill)
{
    std::vector<std::byte> data(static_cast<std::size_t>(kFrames) * kFrameBytes);
    std::fill(data.begin(), data.end(), static_cast<std::byte>(fill));
    return data;
}

struct HarnessResult {
    std::uint64_t consumed_from_jb = 0; // 从 JB 拉走的源帧数
    std::uint64_t produced = 0; // 交给设备的输出帧数
    double last_ratio = 1.0;
};

// 预填 20 槽，然后以"每次 pull 补 1.92 槽"的节奏跑 kPulls 次。
HarnessResult run(double ratio)
{
    auto jb = JitterBuffer::create(make_config());
    if (!jb) {
        return { };
    }
    std::uint64_t seq = 0;
    for (int i = 0; i < 20; ++i) {
        auto payload = make_payload(static_cast<std::uint8_t>(seq + 1));
        (void)(*jb)->push(AudioFrame { seq, kFrames, std::span<const std::byte>(payload) });
        ++seq;
    }

    StreamResampler resampler;
    resampler.reset(kChannels);

    HarnessResult result;
    std::vector<std::byte> scratch(static_cast<std::size_t>(kPull + 16) * kFrameBytes);
    std::vector<std::byte> out(static_cast<std::size_t>(kPull) * kFrameBytes);
    double pending_source = 0.0;

    for (std::uint32_t pull = 0; pull < kPulls; ++pull) {
        // 每次 pull 期间到达 kPull 帧的源内容（与真实链路同节奏）。
        pending_source += static_cast<double>(kPull);
        while (pending_source >= static_cast<double>(kFrames)) {
            auto payload = make_payload(static_cast<std::uint8_t>(seq + 1));
            (void)(*jb)->push(AudioFrame { seq, kFrames, std::span<const std::byte>(payload) });
            ++seq;
            pending_source -= static_cast<double>(kFrames);
        }

        const auto want = resampler.frames_needed(kPull, ratio);
        if (want != 0) {
            const auto bytes = static_cast<std::size_t>(want) * kFrameBytes;
            if (bytes > scratch.size()) {
                return { };
            }
            const auto pulled = (*jb)->pull(std::span<std::byte>(scratch.data(), bytes));
            result.consumed_from_jb += pulled.frames_filled;
            resampler.push_f32(
                std::span<const float>(reinterpret_cast<const float*>(scratch.data()),
                    static_cast<std::size_t>(want) * kChannels),
                want);
        }
        resampler.pull_f32(
            std::span<float>(reinterpret_cast<float*>(out.data()),
                static_cast<std::size_t>(kPull) * kChannels),
            kPull, ratio);
        result.produced += kPull;
        result.last_ratio = ratio;
    }
    return result;
}

TEST(RateControlHarness, UnityRatioConsumesExactlyTheProducedFrames)
{
    const auto r = run(1.0);
    // ratio = 1：消耗必须等于产出。允许极小的稳态余量（≤ 一个 pull 的量），
    // 但不允许系统性漂移（200 次 pull 累积偏 1% 就是 672 帧）。
    EXPECT_EQ(r.produced, static_cast<std::uint64_t>(kPulls) * kPull);
    const auto diff = static_cast<std::int64_t>(r.consumed_from_jb)
        - static_cast<std::int64_t>(r.produced);
    EXPECT_GE(diff, -static_cast<std::int64_t>(kPull));
    EXPECT_LE(diff, static_cast<std::int64_t>(kPull));
}

TEST(RateControlHarness, FasterRatioConsumesCorrespondinglyMore)
{
    constexpr double kRatio = 1.002;
    const auto r = run(kRatio);
    // 播快 = 每输出帧消耗更多源帧。
    const auto expected = static_cast<double>(r.produced) * kRatio;
    const auto diff = std::abs(static_cast<double>(r.consumed_from_jb) - expected);
    // 允许 ±1 帧/pull 的量化余量。
    EXPECT_LT(diff, static_cast<double>(kPulls) * 1.0) << "consumed=" << r.consumed_from_jb
                                                      << " expected=" << expected;
}

TEST(RateControlHarness, NoUnderrunWhenTheSourceKeepsUp)
{
    // 源按 1:1 供给时，JB 不应该欠载（欠载计数是 JB 内部的；这里用"从 JB 拉到的
    // 帧数 == 请求帧数"间接验证：pull 返回的 frames_filled 若小于请求，就是缺口）。
    auto jb = JitterBuffer::create(make_config());
    ASSERT_TRUE(jb.has_value());
    std::uint64_t seq = 0;
    for (int i = 0; i < 30; ++i) {
        auto payload = make_payload(static_cast<std::uint8_t>(seq + 1));
        (void)(*jb)->push(AudioFrame { seq, kFrames, std::span<const std::byte>(payload) });
        ++seq;
    }
    std::vector<std::byte> out(static_cast<std::size_t>(kPull) * kFrameBytes);
    for (int i = 0; i < 50; ++i) {
        const auto r = (*jb)->pull(out);
        EXPECT_EQ(r.frames_filled, kPull);
        EXPECT_EQ(r.silence_frames, 0u);
        auto payload = make_payload(static_cast<std::uint8_t>(seq + 1));
        (void)(*jb)->push(AudioFrame { seq, kFrames, std::span<const std::byte>(payload) });
        ++seq;
        auto payload2 = make_payload(static_cast<std::uint8_t>(seq + 1));
        (void)(*jb)->push(AudioFrame { seq, kFrames, std::span<const std::byte>(payload2) });
        ++seq;
    }
}

} // namespace

// ---- Opus 几何（F=480、pull=336、包每 10ms、pull 每 7ms）----
//
// 目的：把"JB 在 Opus 几何下是否稳"与"Opus 解码路径是否引入额外缺口"分开。
// 这里没有任何墙钟、没有解码器：包按时到达、pull 按固定节拍调用。
// 如果这条用例干净而端到端仍有缺口，问题就在解码/入队路径，而不是槽几何。
TEST(RateControlHarness, OpusGeometryStaysStableWithOnTimePackets)
{
    JitterBufferConfig config;
    config.capacity_slots = 11;
    config.format = AudioFormat { AudioEncoding::PCM_S16LE, 2, 48000 };
    config.frame_count = 480; // F=480（10ms）
    auto jb = JitterBuffer::create(config);
    ASSERT_TRUE(jb.has_value());

    constexpr std::uint32_t kOpusFrames = 480;
    constexpr std::uint32_t kPullFrames = 336; // 0.7 槽
    constexpr std::uint32_t kPullBytes = kPullFrames * 2 * 2; // s16 × 2ch
    constexpr std::uint32_t kPacketBytes = kOpusFrames * 2 * 2;

    std::uint64_t seq = 0;
    auto push_one = [&]() {
        std::vector<std::byte> payload(kPacketBytes, static_cast<std::byte>((seq + 1) & 0xFF));
        const bool ok = (*jb)->push(AudioFrame { seq, kOpusFrames,
            std::span<const std::byte>(payload.data(), payload.size()) });
        ++seq;
        return ok;
    };
    // 预滚 6 个包（60ms）
    for (int i = 0; i < 6; ++i) {
        ASSERT_TRUE(push_one());
    }

    std::vector<std::byte> out(kPullBytes);
    std::uint64_t t_us = 0;
    std::uint64_t next_packet_us = 10000;
    std::uint32_t silence_total = 0;
    std::uint32_t worst_lead = 0;
    for (int pull = 0; pull < 400; ++pull) {
        t_us += 7000; // 一次 pull 的间隔
        while (next_packet_us <= t_us) {
            push_one();
            next_packet_us += 10000; // 包每 10ms 一个
        }
        const auto r = (*jb)->pull(out);
        EXPECT_EQ(r.frames_filled, kPullFrames);
        silence_total += r.silence_frames;
        worst_lead = std::max(worst_lead, static_cast<std::uint32_t>((*jb)->lead_slots()));
    }
    // 包按时到达时不应有任何缺口。
    EXPECT_EQ(silence_total, 0u) << "lead_max=" << worst_lead;
    // 水位应稳定在有界范围内（不单调漂移）。
    EXPECT_LE(worst_lead, 9u);
}

// 同一几何 + **到达抖动**（主机调度抖动的模型：每个包 0..15ms 的额外延迟）。
// 目的：确认"有抖动时 JB 是否仍能靠缓冲吸收"——如果这里干净，端到端 Opus 的
// 缺口就只能来自解码/入队路径（例如解码器引入的额外延迟或帧数不符）。
TEST(RateControlHarness, OpusGeometryToleratesArrivalJitter)
{
    JitterBufferConfig config;
    config.capacity_slots = 11;
    config.format = AudioFormat { AudioEncoding::PCM_S16LE, 2, 48000 };
    config.frame_count = 480;
    auto jb = JitterBuffer::create(config);
    ASSERT_TRUE(jb.has_value());

    constexpr std::uint32_t kOpusFrames = 480;
    constexpr std::uint32_t kPullFrames = 336;
    constexpr std::uint32_t kPullBytes = kPullFrames * 2 * 2;
    constexpr std::uint32_t kPacketBytes = kOpusFrames * 2 * 2;

    std::uint64_t seq = 0;
    auto push_one = [&]() {
        std::vector<std::byte> payload(kPacketBytes, static_cast<std::byte>((seq + 1) & 0xFF));
        (void)(*jb)->push(AudioFrame { seq, kOpusFrames,
            std::span<const std::byte>(payload.data(), payload.size()) });
        ++seq;
    };
    // 预滚 8 个包（80ms），给抖动留余量。
    for (int i = 0; i < 8; ++i) {
        push_one();
    }

    // 确定性伪随机（xorshift），避免 std::random 的平台差异。
    std::uint32_t rng = 0x12345678u;
    auto next_jitter_us = [&rng]() {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        return static_cast<std::uint64_t>(rng % 15000u); // 0..15ms
    };

    std::vector<std::byte> out(kPullBytes);
    std::uint64_t t_us = 0;
    std::uint64_t next_packet_us = 10000;
    std::uint64_t next_arrival_us = 10000;
    std::uint32_t silence_total = 0;
    for (int pull = 0; pull < 400; ++pull) {
        t_us += 7000;
        while (next_arrival_us <= t_us) {
            push_one();
            next_packet_us += 10000;
            // 下一个包的到达时刻 = 名义时刻 + 抖动（可能乱序，但这里只建模延迟）。
            next_arrival_us = next_packet_us + next_jitter_us();
        }
        const auto r = (*jb)->pull(out);
        silence_total += r.silence_frames;
    }
    // 80ms 的预滚应该足以吸收 15ms 的到达抖动。
    EXPECT_EQ(silence_total, 0u) << "jittered arrivals should stay inside the buffer";
}