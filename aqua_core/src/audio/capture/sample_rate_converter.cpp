#include "aqua/audio/capture/sample_rate_converter.h"

#include "aqua/audio/audio_format.h"

#include <speex/speex_resampler.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>
#include <vector>

namespace aqua::audio {
namespace {

    [[nodiscard]] constexpr std::uint32_t bytes_per_sample_for(AudioEncoding encoding) noexcept
    {
        switch (encoding) {
        case AudioEncoding::PCM_S16LE:
            return 2;
        case AudioEncoding::PCM_F32LE:
            return 4;
        default:
            return 0;
        }
    }

} // namespace

// speexdsp 的句柄与它的 C 类型只出现在这里：公共头不泄漏 SpeexResamplerState。
struct SampleRateConverter::State {
    SpeexResamplerState* handle = nullptr;
    ~State()
    {
        if (handle != nullptr) {
            speex_resampler_destroy(handle);
        }
    }
};

SampleRateConverter::SampleRateConverter(const SampleRateConverterConfig& config) noexcept
    : input_rate_(config.input_rate)
    , output_rate_(config.output_rate)
    , channels_(config.channels)
    , encoding_(config.encoding)
{
}

std::expected<std::unique_ptr<SampleRateConverter>, AudioError> SampleRateConverter::create(
    const SampleRateConverterConfig& config)
{
    if (config.input_rate == 0 || config.output_rate == 0 || config.channels == 0
        || config.channels > 8) {
        return std::unexpected(AudioError::InvalidArgument);
    }
    // 只做 codec 硬性要求的那一种转换：这两种布局 Opus 编码器能吃，别的编码一律拒绝，
    // 免得"顺手转一下"变成隐式行为（PCM 永远直通，见 doc/decisions.md §10）。
    if (bytes_per_sample_for(config.encoding) == 0) {
        return std::unexpected(AudioError::FormatUnsupported);
    }
    if (config.quality < 0 || config.quality > 10) {
        return std::unexpected(AudioError::InvalidArgument);
    }

    std::unique_ptr<SampleRateConverter> converter { new SampleRateConverter(config) };
    if (converter->identity()) {
        // 同采样率：不需要 speexdsp 状态，process() 退化为拷贝。
        return converter;
    }

    auto state = std::make_unique<State>();
    int error = 0;
    state->handle = speex_resampler_init(config.channels, config.input_rate,
        config.output_rate, config.quality, &error);
    if (state->handle == nullptr || error != RESAMPLER_ERR_SUCCESS) {
        return std::unexpected(AudioError::BackendFailed);
    }
    converter->state_ = std::move(state);
    converter->measure_latency();
    return converter;
}

SampleRateConverter::~SampleRateConverter() = default;

SampleRateConverter::Progress SampleRateConverter::process(
    std::span<const std::byte> input, std::span<std::byte> output) noexcept
{
    const std::uint32_t bytes_per_sample = bytes_per_sample_for(encoding_);
    if (bytes_per_sample == 0 || channels_ == 0) {
        return { };
    }
    const std::size_t frame_bytes = static_cast<std::size_t>(bytes_per_sample) * channels_;
    if (frame_bytes == 0) {
        return { };
    }

    const auto in_frames = static_cast<std::uint32_t>(input.size() / frame_bytes);
    const auto out_capacity = static_cast<std::uint32_t>(output.size() / frame_bytes);
    if (in_frames == 0 || out_capacity == 0) {
        return { };
    }

    if (identity()) {
        const auto frames = std::min(in_frames, out_capacity);
        std::memcpy(output.data(), input.data(), static_cast<std::size_t>(frames) * frame_bytes);
        return Progress { .consumed_frames = frames, .produced_frames = frames };
    }
    if (state_ == nullptr || state_->handle == nullptr) {
        // 非 identity 却拿不到句柄：**绝不能直通**——那等于把 44.1k 当 48k 播。
        // create() 失败会返回 error，正常路径到不了这里；真到了就产出 0 帧，
        // 让上层看到"没数据"而不是"错误率的数据"。
        return { };
    }

    spx_uint32_t in_len = in_frames;
    spx_uint32_t out_len = out_capacity;
    int rc = RESAMPLER_ERR_SUCCESS;
    if (encoding_ == AudioEncoding::PCM_F32LE) {
        rc = speex_resampler_process_interleaved_float(state_->handle,
            reinterpret_cast<const float*>(input.data()), &in_len,
            reinterpret_cast<float*>(output.data()), &out_len);
    } else {
        rc = speex_resampler_process_interleaved_int(state_->handle,
            reinterpret_cast<const spx_int16_t*>(input.data()), &in_len,
            reinterpret_cast<spx_int16_t*>(output.data()), &out_len);
    }
    if (rc != RESAMPLER_ERR_SUCCESS) {
        // 失败时 in_len/out_len 的语义不可靠：一律报 0，让调用方按"没数据"处理，
        // 而不是把垃圾长度当成真实消耗/产出。
        return { };
    }
    return Progress { .consumed_frames = in_len, .produced_frames = out_len };
}

void SampleRateConverter::reset() noexcept
{
    if (state_ != nullptr && state_->handle != nullptr) {
        (void)speex_resampler_reset_mem(state_->handle);
    }
}

double SampleRateConverter::latency_ms() const noexcept
{
    return latency_ms_;
}

// 为什么要自己测：speexdsp 1.2.1 的 win32/libspeexdsp.def 没有导出
// speex_resampler_get_input_latency / _output_latency（上游 .def 落后于头文件），
// 动态链接下调用它们会 LNK2019；而静态包（Android）里有这两个符号。与其按平台分叉，
// 不如用一次脉冲响应把群延迟量出来：对任意平台、任意 quality 都成立，且测的是真实值。
void SampleRateConverter::measure_latency() noexcept
{
    if (state_ == nullptr || state_->handle == nullptr
        || bytes_per_sample_for(encoding_) == 0) {
        latency_ms_ = 0.0;
        return;
    }
    constexpr std::uint32_t kFrames = 512; // 足够覆盖 quality 10 的滤波器长度
    const std::size_t samples = static_cast<std::size_t>(kFrames) * channels_;
    std::vector<float> in(samples, 0.0f);
    std::vector<float> out(samples * 4, 0.0f);
    if (encoding_ == AudioEncoding::PCM_F32LE) {
        in[0] = 0.5f;
        spx_uint32_t in_len = kFrames;
        spx_uint32_t out_len = static_cast<spx_uint32_t>(out.size() / channels_);
        (void)speex_resampler_process_interleaved_float(state_->handle, in.data(), &in_len,
            out.data(), &out_len);
        std::size_t peak = 0;
        float peak_value = 0.0f;
        for (std::size_t i = 0; i < static_cast<std::size_t>(out_len) * channels_; ++i) {
            const float magnitude = std::abs(out[i]);
            if (magnitude > peak_value) {
                peak_value = magnitude;
                peak = i;
            }
        }
        const auto peak_frame = static_cast<std::uint32_t>(peak / channels_);
        latency_ms_ = output_rate_ > 0
            ? static_cast<double>(peak_frame) * 1000.0 / static_cast<double>(output_rate_)
            : 0.0;
    } else {
        // int16 路径：用同样的脉冲测一次（幅度取满量程的一半，避免削波）。
        std::vector<spx_int16_t> in16(samples, 0);
        std::vector<spx_int16_t> out16(samples * 4, 0);
        in16[0] = 16384;
        spx_uint32_t in_len = kFrames;
        spx_uint32_t out_len = static_cast<spx_uint32_t>(out16.size() / channels_);
        (void)speex_resampler_process_interleaved_int(state_->handle, in16.data(), &in_len,
            out16.data(), &out_len);
        std::size_t peak = 0;
        int peak_value = 0;
        for (std::size_t i = 0; i < static_cast<std::size_t>(out_len) * channels_; ++i) {
            const int magnitude = std::abs(static_cast<int>(out16[i]));
            if (magnitude > peak_value) {
                peak_value = magnitude;
                peak = i;
            }
        }
        const auto peak_frame = static_cast<std::uint32_t>(peak / channels_);
        latency_ms_ = output_rate_ > 0
            ? static_cast<double>(peak_frame) * 1000.0 / static_cast<double>(output_rate_)
            : 0.0;
    }
    // 测量本身污染了滤波器状态；归一化后必须清掉，否则首帧会带着脉冲的尾巴。
    (void)speex_resampler_reset_mem(state_->handle);
}

std::uint32_t SampleRateConverter::output_frames_for(std::uint32_t input_frames) const noexcept
{
    if (identity() || input_rate_ == 0) {
        return input_frames;
    }
    // 向上取整：n 帧输入可能产出小数帧，分配缓冲必须覆盖那一帧，
    // 否则调用方按"理论帧数"分配会短一帧（44.1k 的 88 帧 → 95.8，取 95 就少了）。
    const auto num = static_cast<std::uint64_t>(input_frames) * output_rate_;
    const auto frames = (num + input_rate_ - 1) / input_rate_;
    return static_cast<std::uint32_t>(frames);
}

} // namespace aqua::audio
