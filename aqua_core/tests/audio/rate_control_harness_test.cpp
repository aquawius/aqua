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
