// MediaEncoder / MediaDecoder 的几何契约：
//   - 输入/输出恒为 F 个 sample frame；
//   - PCM passthrough 零拷贝（返回的 span 就是输入）；
//   - 几何不符 = 空 span（失败），工厂对非法几何/未实现 codec 返回 nullptr。

#include "aqua/audio/codec/media_codec.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <span>
#include <vector>

namespace {

using aqua::audio::AudioEncoding;
using aqua::audio::AudioFormat;
using aqua::audio::AudioFrame;
using aqua::audio::make_media_decoder;
using aqua::audio::make_media_encoder;
using aqua::audio::MediaCodecKind;

constexpr std::uint32_t kFrames = 4;
const AudioFormat kFormat { AudioEncoding::PCM_F32LE, 2, 48000 }; // 8B / frame

TEST(MediaCodecTest, PcmEncoderIsZeroCopyPassthrough)
{
    const auto encoder = make_media_encoder(MediaCodecKind::Pcm, kFormat, kFrames);
    ASSERT_NE(encoder, nullptr);
    EXPECT_EQ(encoder->codec(), MediaCodecKind::Pcm);

    std::array<std::byte, kFrames * 8> pcm { };
    pcm.fill(std::byte { 0x3C });
    const AudioFrame frame { .sequence = 7, .frame_count = kFrames,
        .data = pcm, .timestamp = 1234 };

    const auto payload = encoder->encode(frame);
    ASSERT_EQ(payload.size(), pcm.size());
    EXPECT_EQ(payload.data(), pcm.data()) << "PCM 编码不应发生拷贝";
    EXPECT_TRUE(std::ranges::equal(payload, pcm));
}

TEST(MediaCodecTest, PcmEncoderRejectsGeometryMismatch)
{
    const auto encoder = make_media_encoder(MediaCodecKind::Pcm, kFormat, kFrames);
    ASSERT_NE(encoder, nullptr);

    std::array<std::byte, kFrames * 8> pcm { };
    EXPECT_TRUE(encoder->encode(AudioFrame { 1, kFrames - 1, pcm }).empty())
        << "frame_count 与构造期 F 不符";
    EXPECT_TRUE(encoder->encode(AudioFrame { 1, kFrames,
                                   std::span<const std::byte>(pcm).first(pcm.size() - 1) })
                    .empty())
        << "字节数不是 F × frame_bytes";
}

// Opus 只有 1/2 声道映射：多于 2 声道时必须**在工厂拒绝**，不能构造出一个
// 内部编码器为空的非空对象——那会表现为"连得上、握手成功、永远没声音"。
TEST(MediaCodecTest, OpusEncoderRejectsMoreThanTwoChannels)
{
    auto eight = kFormat;
    eight.channels = 8;
    EXPECT_EQ(make_media_encoder(MediaCodecKind::Opus, eight, kFrames), nullptr);
    // 3 声道同样在工厂被拒（同样早于帧长校验，不依赖 kFormat 的采样率/帧长）。
    auto three = kFormat;
    three.channels = 3;
    EXPECT_EQ(make_media_encoder(MediaCodecKind::Opus, three, kFrames), nullptr);
}

TEST(MediaCodecTest, PcmDecoderIsZeroCopyAndEnforcesFrameCount)
{
    const auto decoder = make_media_decoder(MediaCodecKind::Pcm, kFormat, kFrames);
    ASSERT_NE(decoder, nullptr);
    EXPECT_EQ(decoder->codec(), MediaCodecKind::Pcm);

    std::array<std::byte, kFrames * 8> payload { };
    payload.fill(std::byte { 0x11 });

    const auto pcm = decoder->decode(payload, kFrames);
    ASSERT_EQ(pcm.size(), payload.size());
    EXPECT_EQ(pcm.data(), payload.data());
    EXPECT_TRUE(std::ranges::equal(pcm, payload));

    EXPECT_TRUE(decoder->decode(payload, kFrames - 1).empty())
        << "请求帧数与解码器几何不符";
    EXPECT_TRUE(decoder->decode(std::span<const std::byte>(payload).first(8), kFrames).empty())
        << "payload 字节数不是 F × frame_bytes";
}

TEST(MediaCodecTest, FactoryRejectsInvalidGeometryAndUnimplementedCodec)
{
    EXPECT_EQ(make_media_encoder(MediaCodecKind::Pcm, AudioFormat { }, kFrames), nullptr);
    EXPECT_EQ(make_media_decoder(MediaCodecKind::Pcm, AudioFormat { }, kFrames), nullptr);
    EXPECT_EQ(make_media_encoder(MediaCodecKind::Pcm, kFormat, 0), nullptr);

    // Opus 的非法几何（这里是 kFrames=4，不是合法帧长）同样必须明确失败。
    EXPECT_EQ(make_media_encoder(MediaCodecKind::Opus, kFormat, kFrames), nullptr);
    EXPECT_EQ(make_media_decoder(MediaCodecKind::Opus, kFormat, kFrames), nullptr);
}

} // namespace

// ---- Opus（S7）----

TEST(MediaCodecTest, OpusRoundTripsAFrameOfAudio)
{
    constexpr std::uint32_t kOpusFrames = 480; // 10ms
    auto encoder = make_media_encoder(MediaCodecKind::Opus, kFormat, kOpusFrames);
    auto decoder = make_media_decoder(MediaCodecKind::Opus, kFormat, kOpusFrames);
    ASSERT_NE(encoder, nullptr);
    ASSERT_NE(decoder, nullptr);
    EXPECT_EQ(encoder->codec(), MediaCodecKind::Opus);

    // 单帧往返会被 codec 的 lookahead 吃掉一部分能量（第一帧还在预处理里），
    // 所以喂 10 帧、只统计后 9 帧：这才是流上的稳态。
    std::vector<std::byte> pcm(kFormat.bytes_for_frames(kOpusFrames));
    auto* samples = reinterpret_cast<float*>(pcm.data());
    double src_energy = 0.0;
    double dst_energy = 0.0;
    std::size_t payload_total = 0;
    for (std::uint32_t frame_index = 0; frame_index < 10; ++frame_index) {
        for (std::uint32_t i = 0; i < kOpusFrames; ++i) {
            const auto n = frame_index * kOpusFrames + i;
            const float v = 0.5F * std::sin(2.0F * 3.14159265F * 1000.0F
                * static_cast<float>(n) / 48000.0F);
            samples[2 * i] = v;
            samples[2 * i + 1] = v;
        }
        const auto payload = encoder->encode(AudioFrame { frame_index, kOpusFrames, pcm });
        ASSERT_FALSE(payload.empty()) << "frame " << frame_index;
        payload_total += payload.size();
        const auto decoded = decoder->decode(payload, kOpusFrames);
        ASSERT_EQ(decoded.size(), pcm.size()) << "解码必须恰好还原 F 帧";
        if (frame_index == 0) {
            continue; // 第一帧含 lookahead，不计能量
        }
        const auto* out = reinterpret_cast<const float*>(decoded.data());
        for (std::uint32_t i = 0; i < kOpusFrames; ++i) {
            for (std::uint32_t ch = 0; ch < 2; ++ch) {
                const double s = samples[2 * i + ch];
                const double d = out[2 * i + ch];
                src_energy += s * s;
                dst_energy += d * d;
            }
        }
    }
    EXPECT_LT(payload_total / 10, 1400u) << "Opus payload 应远小于 PCM 的 3840 字节/帧";
    EXPECT_GT(dst_energy, src_energy * 0.8) << "src=" << src_energy << " dst=" << dst_energy;
    EXPECT_LT(dst_energy, src_energy * 1.2) << "src=" << src_energy << " dst=" << dst_energy;
}

TEST(MediaCodecTest, OpusSupportsS16AsWellAsF32)
{
    const AudioFormat s16 { AudioEncoding::PCM_S16LE, 2, 48000 };
    auto encoder = make_media_encoder(MediaCodecKind::Opus, s16, 960);
    auto decoder = make_media_decoder(MediaCodecKind::Opus, s16, 960);
    ASSERT_NE(encoder, nullptr);
    ASSERT_NE(decoder, nullptr);

    std::vector<std::byte> pcm(s16.bytes_for_frames(960), std::byte { 0 });
    auto* samples = reinterpret_cast<std::int16_t*>(pcm.data());
    for (std::uint32_t i = 0; i < 960; ++i) {
        const auto v = static_cast<std::int16_t>(8000.0 * std::sin(
            2.0 * 3.14159265 * 440.0 * static_cast<double>(i) / 48000.0));
        samples[2 * i] = v;
        samples[2 * i + 1] = v;
    }
    const auto payload = encoder->encode(AudioFrame { 1, 960, pcm });
    ASSERT_FALSE(payload.empty());
    const auto decoded = decoder->decode(payload, 960);
    ASSERT_EQ(decoded.size(), pcm.size());
}

TEST(MediaCodecTest, OpusRejectsForeignGeometry)
{
    // 44.1k：Opus 原生 48k，不做隐式重采样。
    const AudioFormat rate44 { AudioEncoding::PCM_F32LE, 2, 44100 };
    EXPECT_EQ(make_media_encoder(MediaCodecKind::Opus, rate44, 480), nullptr);
    EXPECT_EQ(make_media_decoder(MediaCodecKind::Opus, rate44, 480), nullptr);

    // s24：Opus 原生只有 s16/f32。
    const AudioFormat s24 { AudioEncoding::PCM_S24LE, 2, 48000 };
    EXPECT_EQ(make_media_encoder(MediaCodecKind::Opus, s24, 480), nullptr);

    // 非法帧长（175 是 PCM 的 auto-F，不是 Opus 帧长）。
    EXPECT_EQ(make_media_encoder(MediaCodecKind::Opus, kFormat, 175), nullptr);
    EXPECT_NE(make_media_encoder(MediaCodecKind::Opus, kFormat, 960), nullptr);
}

TEST(MediaCodecTest, OpusDecoderRejectsEmptyAndBatGeometry)
{
    auto decoder = make_media_decoder(MediaCodecKind::Opus, kFormat, 480);
    ASSERT_NE(decoder, nullptr);
    EXPECT_TRUE(decoder->decode({ }, 480).empty());
    EXPECT_TRUE(decoder->decode(std::span<const std::byte>(reinterpret_cast<const std::byte*>("x"), 1), 480).empty());
    EXPECT_TRUE(decoder->decode(std::span<const std::byte>(reinterpret_cast<const std::byte*>("x"), 1), 960).empty());
}

// CodecTiming：直方图分位数与"读后清零"的契约。
// 它决定 P3 的架构分叉（解码放 callback 还是 worker），所以数字本身也要有测试。
TEST(CodecTimingTest, PercentilesAndReset)
{
    aqua::audio::CodecTiming timing;
    EXPECT_EQ(timing.take().count, 0u);

    // 97 次 50µs + 3 次 500µs。
    // 只有 1 个长尾时 p99 在数学上仍等于 50µs（101 个样本里第 99 个是 50µs），
    // 要用 3% 的长尾才能让 p99 落进 tail 桶。
    for (int i = 0; i < 97; ++i) {
        timing.note(50'000);
    }
    for (int i = 0; i < 3; ++i) {
        timing.note(500'000);
    }

    const auto stats = timing.take();
    EXPECT_EQ(stats.count, 100u);
    // 50µs 落在 12 号桶（4µs 宽，中值 50µs）。
    EXPECT_NEAR(stats.p50_us, 50.0, 4.0);
    // 3% 长尾 → p99 落在 500µs 那一档（4µs 桶的中值 502）。
    EXPECT_GT(stats.p99_us, 400.0);
    EXPECT_NEAR(stats.max_us, 500.0, 0.1);
    EXPECT_NEAR(stats.mean_us, (97.0 * 50.0 + 3.0 * 500.0) / 100.0, 1.0);

    // take() 是窗口统计：读后清零。
    const auto again = timing.take();
    EXPECT_EQ(again.count, 0u);
    EXPECT_EQ(again.p50_us, 0.0);
}

// 单个样本：ceil(1*0.5)=1，p50/p99 都必须落在这一格里。
// 截断版本会得到 target=0，从而把唯一的样本报成 0——启动后的第一个窗口就会踩到。
TEST(CodecTimingTest, SingleSampleReportsItsOwnBucket)
{
    aqua::audio::CodecTiming timing;
    timing.note(50'000); // 50µs，落在 12 号桶

    const auto stats = timing.take();
    EXPECT_EQ(stats.count, 1u);
    EXPECT_NEAR(stats.p50_us, 48.0, 5.0);
    EXPECT_NEAR(stats.p99_us, 48.0, 5.0);
    EXPECT_NEAR(stats.max_us, 50.0, 0.1);
    EXPECT_NEAR(stats.mean_us, 50.0, 0.1);
}
// 协商出来的码率必须真的作用到编码器上：否则握手如实回了 96 kbps，
// 编码器却按默认值跑——客户端看到的是一个没有被使用的数字。
TEST(MediaCodecTest, OpusEncoderAppliesTheNegotiatedBitrate)
{
    constexpr std::uint32_t kOpusFrames = 240; // 5 ms @48k
    const AudioFormat format { AudioEncoding::PCM_S16LE, 2, 48000 };

    // 噪声信号：编码器无法压缩，包大小会贴着目标码率。
    std::vector<std::int16_t> samples(static_cast<std::size_t>(kOpusFrames) * 2);
    std::uint32_t state = 0x12345678u;
    for (auto& sample : samples) {
        state = state * 1664525u + 1013904223u;
        sample = static_cast<std::int16_t>((state >> 16) & 0xFFFF);
    }
    const auto pcm = std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(samples.data()), samples.size() * sizeof(std::int16_t));
    const AudioFrame frame { .sequence = 0, .frame_count = kOpusFrames, .data = pcm };

    const auto total_bytes_for = [&](std::uint32_t kbps) {
        const auto encoder = make_media_encoder(MediaCodecKind::Opus, format, kOpusFrames, kbps);
        EXPECT_NE(encoder, nullptr);
        std::size_t total = 0;
        for (int i = 0; i < 40; ++i) {
            total += encoder->encode(frame).size();
        }
        return total;
    };

    const auto low = total_bytes_for(32);
    const auto high = total_bytes_for(128);
    EXPECT_GT(low, 0u);
    EXPECT_GT(high, 0u);
    EXPECT_GT(high, low * 2) << "128 kbps 的包总量应明显大于 32 kbps（low=" << low
                             << " high=" << high << "）";
}

// 与编码器同一条规则：多声道必须在工厂被拒，而不是返回一个永远解不出帧的对象。
TEST(MediaCodecTest, OpusDecoderRejectsMoreThanTwoChannels)
{
    auto eight = kFormat;
    eight.channels = 8;
    EXPECT_EQ(make_media_decoder(MediaCodecKind::Opus, eight, 240), nullptr);
}
