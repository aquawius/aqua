#ifndef AQUA_AUDIO_FORMAT_SAMPLE_RATE_CONVERTER_H
#define AQUA_AUDIO_FORMAT_SAMPLE_RATE_CONVERTER_H

// 采样率归一（FormatStage 的唯一实现）。
//
// 存在理由：Opus 只能以 48 kHz 编码，而采集设备的原生采样率可能是 44.1 kHz 或别的值。
// 这条转换是**codec 的硬性要求**，不是"客户端想要什么就转什么"——后者属于零隐式转换的
// 红线（见 doc/decisions.md §10）：PCM 永远直通，任何客户端不支持的组合在
// 握手阶段就被拒绝。
//
// 用 speexdsp：流式、块长任意（能直接吃 packetizer 切出来的 2/5 ms 块）、群延迟可查询。
// 它**不做**声道映射、不做位深转换——只接受 s16/f32 的 interleaved 帧，别的编码直接拒绝，
// 避免"顺手转一下"的隐式行为。
//
// 线程契约：只在持有它的那条音频/编码线程上调用；process() 无分配、无锁。

#include "aqua/audio/audio_error.h"
#include "aqua/audio/audio_format.h"
#include "aqua/config/audio_config.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>

namespace aqua::audio {

struct SampleRateConverterConfig {
    std::uint32_t input_rate = config::DEFAULT_AUDIO_SAMPLE_RATE;
    std::uint32_t output_rate = config::DEFAULT_AUDIO_SAMPLE_RATE;
    std::uint32_t channels = config::DEFAULT_AUDIO_CHANNELS;
    // 只接受 PCM_S16LE / PCM_F32LE：这是 Opus 编码器能吃的两种布局。
    AudioEncoding encoding = config::DEFAULT_AUDIO_ENCODING;
    // speexdsp 质量 0..10。5 是"音乐可接受、CPU 很低"的折中；10 只在离线场景考虑。
    int quality = config::DEFAULT_RESAMPLER_QUALITY;
};

class SampleRateConverter final {
public:
    [[nodiscard]] static std::expected<std::unique_ptr<SampleRateConverter>, AudioError>
    create(const SampleRateConverterConfig& config);

    SampleRateConverter(const SampleRateConverter&) = delete;
    SampleRateConverter& operator=(const SampleRateConverter&) = delete;
    ~SampleRateConverter();

    // 一次转换的结果。consumed 是输入帧（每声道采样数）的消耗量，produced 是输出帧数。
    // 输出跨度不足时 produced 会小于理论值，调用方应把剩余输入留到下一拍——本类不做内部排队。
    struct Progress {
        std::uint32_t consumed_frames = 0;
        std::uint32_t produced_frames = 0;
    };

    // input/output 都是 interleaved 帧；两者的编码必须等于 create() 时给的 encoding。
    [[nodiscard]] Progress process(std::span<const std::byte> input,
        std::span<std::byte> output) noexcept;

    // 首帧对齐时的暂态：清空内部状态（流重启 / 设备切换后调用）。
    void reset() noexcept;

    // 群延迟（毫秒）：input_latency / in_rate + output_latency / out_rate。
    // 必须进入延迟账本，否则"能跑"会被误当成"没有代价"。
    [[nodiscard]] double latency_ms() const noexcept;

    [[nodiscard]] bool identity() const noexcept { return input_rate_ == output_rate_; }
    [[nodiscard]] std::uint32_t input_rate() const noexcept { return input_rate_; }
    [[nodiscard]] std::uint32_t output_rate() const noexcept { return output_rate_; }
    [[nodiscard]] std::uint32_t channels() const noexcept { return channels_; }

    // 输入 n 帧理论会产生多少输出帧（含换算余数，不含延迟）。
    [[nodiscard]] std::uint32_t output_frames_for(std::uint32_t input_frames) const noexcept;

private:
    SampleRateConverter(const SampleRateConverterConfig& config) noexcept;
    struct State; // speexdsp 句柄；定义在 .cpp，头文件不泄漏 C 结构体
    // 群延迟：实测值（见 .cpp 的 measure_latency()），不是从 speexdsp 内部推的。
    void measure_latency() noexcept;
    double latency_ms_ = 0.0;
    std::unique_ptr<State> state_;
    std::uint32_t input_rate_ = config::DEFAULT_AUDIO_SAMPLE_RATE;
    std::uint32_t output_rate_ = config::DEFAULT_AUDIO_SAMPLE_RATE;
    std::uint32_t channels_ = config::DEFAULT_AUDIO_CHANNELS;
    AudioEncoding encoding_ = config::DEFAULT_AUDIO_ENCODING;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_FORMAT_SAMPLE_RATE_CONVERTER_H
