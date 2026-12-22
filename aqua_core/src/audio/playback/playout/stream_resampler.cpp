#include "aqua/audio/playback/playout/stream_resampler.h"

#include "audio/format/pcm_sample_codec.h"

#include <algorithm>
#include <cmath>

namespace aqua::audio {

namespace {

    // Catmull-Rom：p0..p3 是等距的四个点，t ∈ [0,1) 位于 p1 与 p2 之间。
    [[nodiscard]] inline float cubic(float p0, float p1, float p2, float p3, float t) noexcept
    {
        const float a = -0.5F * p0 + 1.5F * p1 - 1.5F * p2 + 0.5F * p3;
        const float b = p0 - 2.5F * p1 + 2.0F * p2 - 0.5F * p3;
        const float c = -0.5F * p0 + 0.5F * p2;
        return ((a * t + b) * t + c) * t + p1;
    }

} // namespace

void StreamResampler::configure(std::uint32_t channels, std::uint32_t max_frames,
    double max_ratio) noexcept
{
    // 控制线程一次性预分配。最坏界与 StorePlaybackStage 的
    // scratch 同口径 ceil(max_frames×(1+max_ratio))，再留 8 帧 margin（3 帧
    // 历史/前瞻 + compact 残留 + 预算余量）。reserve 只增不减：设备切换后
    // 重新 configure 不会缩容，也就不会在后续 RT 路径上触发再分配。
    reset(channels);
    const auto bound_frames = max_frames != 0 ? max_frames : kMaxFramesPerProcess;
    const auto ratio = max_ratio > 0.0 ? max_ratio : 0.0;
    const auto worst = static_cast<std::size_t>(
                           std::ceil(static_cast<double>(bound_frames) * (1.0 + ratio)))
        + 8u;
    buffer_.reserve(worst * channels_);
    float_scratch_.reserve(worst * channels_);
    preallocated_ = true;
}

void StreamResampler::reset(std::uint32_t channels) noexcept
{
    channels_ = std::clamp<std::uint32_t>(channels, 1, AUDIO_FORMAT_MAX_CHANNELS);
    buffer_.clear(); // clear 保留 capacity：configure 过的实例 reset 后仍不分配
    size_ = 0;
    head_ = 0.0;
    primed_ = false;
}

void StreamResampler::reset() noexcept
{
    buffer_.clear(); // 同上：保留 capacity
    size_ = 0;
    head_ = 0.0;
    primed_ = false;
}

std::uint32_t StreamResampler::usable_frames() const noexcept
{
    if (size_ == 0) {
        return 0;
    }
    const auto consumed = static_cast<std::uint32_t>(head_);
    return consumed >= size_ ? 0 : size_ - consumed;
}

std::uint32_t StreamResampler::frames_needed(
    std::uint32_t out_frames, double ratio) const noexcept
{
    if (channels_ == 0 || out_frames == 0) {
        return 0;
    }
    const double speed = ratio > 0.0 ? ratio : 1.0;
    // 需要的源帧数（向上取整）+ 3 帧历史/前瞻，再扣掉缓冲里还没消费的。
    const auto wanted = static_cast<std::uint32_t>(
                            std::ceil(static_cast<double>(out_frames) / speed))
        + 3u;
    const auto have = usable_frames();
    return wanted > have ? wanted - have : 0;
}

void StreamResampler::push_f32(std::span<const float> in, std::uint32_t frames) noexcept
{
    if (channels_ == 0 || frames == 0) {
        return;
    }
    const auto need = static_cast<std::size_t>(size_ + frames) * channels_;
    // 预分配实例在 RT 上永不扩容。need 超 capacity 属配置错误——丢弃
    // 本次 push 并计数（兜底），绝不分配。未 configure（legacy/单测）保持扩容。
    if (preallocated_ && need > buffer_.capacity()) {
        capacity_overflows_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (buffer_.size() < need) {
        buffer_.resize(need); // 预分配实例：need ≤ capacity ⇒ 无分配
    }
    const auto count = static_cast<std::size_t>(frames) * channels_;
    const auto n = std::min(count, in.size());
    std::copy_n(in.begin(), n, buffer_.begin() + static_cast<std::size_t>(size_) * channels_);
    // 只前进**真正拷进去的**整帧数：in 比 frames*channels 短时，按 frames 前进会把
    // 未写入的旧样本当成新数据播出去（静默的错音，不是崩溃）。
    size_ += static_cast<std::uint32_t>(n / channels_);
}

void StreamResampler::push_s16(std::span<const std::int16_t> in, std::uint32_t frames) noexcept
{
    if (channels_ == 0 || frames == 0) {
        return;
    }
    const auto need = static_cast<std::size_t>(size_ + frames) * channels_;
    // 同 push_f32——预分配实例 RT 永不扩容，超容量丢弃 + 计数。
    if (preallocated_ && need > buffer_.capacity()) {
        capacity_overflows_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (buffer_.size() < need) {
        buffer_.resize(need); // 预分配实例：need ≤ capacity ⇒ 无分配
    }
    const auto count = static_cast<std::size_t>(frames) * channels_;
    const auto n = std::min(count, in.size());
    auto* dst = buffer_.data() + static_cast<std::size_t>(size_) * channels_;
    for (std::size_t i = 0; i < n; ++i) {
        dst[i] = static_cast<float>(in[i]) * (1.0F / 32768.0F);
    }
    size_ += static_cast<std::uint32_t>(n / channels_); // 同上：只记实际拷入的整帧
}

void StreamResampler::push_pcm(std::span<const std::byte> in, std::uint32_t frames,
    AudioEncoding encoding) noexcept
{
    const auto bytes_per_sample = pcm_bytes_per_sample(encoding);
    if (channels_ == 0 || frames == 0 || bytes_per_sample == 0) {
        return;
    }
    const auto frame_bytes = static_cast<std::size_t>(bytes_per_sample) * channels_;
    const auto available_frames = static_cast<std::uint32_t>(in.size() / frame_bytes);
    const auto count_frames = std::min(frames, available_frames);
    if (count_frames == 0) return;
    const auto need = static_cast<std::size_t>(size_ + count_frames) * channels_;
    if (preallocated_ && need > buffer_.capacity()) {
        capacity_overflows_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (buffer_.size() < need) {
        buffer_.resize(need);
    }
    const auto count = static_cast<std::size_t>(count_frames) * channels_;
    auto* dst = buffer_.data() + static_cast<std::size_t>(size_) * channels_;
    for (std::size_t i = 0; i < count; ++i) {
        dst[i] = pcm_decode_sample(in.data() + i * bytes_per_sample, encoding);
    }
    size_ += count_frames;
}

void StreamResampler::pull_f32(std::span<float> out, std::uint32_t out_frames, double ratio) noexcept
{
    if (channels_ == 0 || out_frames == 0) {
        return;
    }
    out_frames = std::min(out_frames, kMaxFramesPerProcess);
    const std::size_t out_count = static_cast<std::size_t>(out_frames) * channels_;
    if (out.size() < out_count) {
        return;
    }
    const double speed = ratio > 0.0 ? ratio : 1.0;
    // step = 每个输出帧前进多少源帧：speed>1 时前进更多（播快、消耗更多源）。
    const double step = speed;

    // 历史：从第 1 帧开始读（需要 p0），因此先确认至少 3 帧。
    if (!primed_) {
        if (size_ < 3) {
            std::fill_n(out.begin(), out_count, 0.0F);
            return;
        }
        head_ = 1.0;
        primed_ = true;
    }
    // 速率比可能在拍间变化：从分数比例切回 1.0 时 head_ 仍可能带小数。
    // 只有整数头才满足 Catmull-Rom 的 p1 直拷等价条件。
    const bool exact_unity = speed == 1.0 && head_ == std::floor(head_);

    std::uint32_t produced = 0;
    if (exact_unity) {
        // head 从 1.0 开始且每次 +1.0，在 kMaxFramesPerProcess 内恒为整数；
        // 循环外分支避免给 1.0003 等通用路径增加逐帧判断。
        while (produced < out_frames) {
            const auto i = static_cast<std::uint32_t>(head_);
            if (i + 2 >= size_) {
                break; // 输入不足：调用方应多推几帧（frames_needed 会算进去）
            }
            const auto base = static_cast<std::size_t>(i) * channels_;
            // Catmull-Rom 在整数位置就是 p1。直拷避免每帧四次乘加，同时保持
            // 1 帧群延迟、同一 p1/p2 前瞻检查和 head_+=1 的 compact 状态机。
            for (std::uint32_t ch = 0; ch < channels_; ++ch) {
                out[static_cast<std::size_t>(produced) * channels_ + ch]
                    = buffer_[base + ch];
            }
            head_ += step;
            ++produced;
        }
    } else {
        while (produced < out_frames) {
            const auto i = static_cast<std::uint32_t>(head_);
            if (i + 2 >= size_) {
                break; // 输入不足：调用方应多推几帧（frames_needed 会算进去）
            }
            const auto t = static_cast<float>(head_ - static_cast<double>(i));
            const auto base = static_cast<std::size_t>(i) * channels_;
            for (std::uint32_t ch = 0; ch < channels_; ++ch) {
                const float p0 = buffer_[base - channels_ + ch];
                const float p1 = buffer_[base + ch];
                const float p2 = buffer_[base + channels_ + ch];
                const float p3 = buffer_[base + 2 * channels_ + ch];
                out[static_cast<std::size_t>(produced) * channels_ + ch]
                    = cubic(p0, p1, p2, p3, t);
            }
            head_ += step;
            ++produced;
        }
    }
    // 输入耗尽时用最后一个样本补齐（正常情况下不会发生：调用方按 frames_needed 推）。
    // 注意：这里保持的是"最后一个样本的直流"，不是淡出——改成淡出会改变
    // PlayoutBenchTest 的偏斜收敛曲线（该测试以此为基线），需要单独评估。
    if (produced < out_frames) {
        if (size_ != 0) {
            const auto last = static_cast<std::size_t>(size_ - 1) * channels_;
            for (auto i = produced; i < out_frames; ++i) {
                for (std::uint32_t ch = 0; ch < channels_; ++ch) {
                    out[static_cast<std::size_t>(i) * channels_ + ch] = buffer_[last + ch];
                }
            }
        } else {
            // primed_ 但缓冲已空：既没有 p0/p1 也没有"最后样本"可补。此时
            // 输出必须显式写静音——out 是设备回调给的缓冲，不写就是上一轮的
            // 残留数据（可闻的垃圾音）。音频回调契约要求未填满部分为静音，
            // 不能依赖"调用方每拍必先 push"这一外部时序假设。
            std::fill_n(out.begin() + static_cast<std::ptrdiff_t>(produced) * channels_,
                static_cast<std::size_t>(out_frames - produced) * channels_, 0.0F);
        }
    }
    compact();
}

void StreamResampler::pull_s16(std::span<std::int16_t> out, std::uint32_t out_frames, double ratio) noexcept
{
    if (channels_ == 0 || out_frames == 0) {
        return;
    }
    out_frames = std::min(out_frames, kMaxFramesPerProcess);
    const std::size_t out_count = static_cast<std::size_t>(out_frames) * channels_;
    if (out.size() < out_count) {
        return;
    }
    // 复用 float 路径：先是浮点输出，再量化回 s16（clamp + 四舍五入）。
    // 预分配实例 RT 永不扩容；scratch 装不下属配置错误 → 兜底静音 + 计数。
    if (preallocated_ && out_count > float_scratch_.capacity()) {
        capacity_overflows_.fetch_add(1, std::memory_order_relaxed);
        std::fill_n(out.begin(), out_count, static_cast<std::int16_t>(0));
        return;
    }
    if (float_scratch_.size() < out_count) {
        float_scratch_.resize(out_count); // 预分配实例：≤ capacity ⇒ 无分配
    }
    pull_f32(std::span<float>(float_scratch_.data(), out_count), out_frames, ratio);
    for (std::size_t i = 0; i < out_count; ++i) {
        const float clamped = std::clamp(float_scratch_[i], -1.0F, 1.0F);
        out[i] = static_cast<std::int16_t>(std::lround(clamped * 32767.0F));
    }
}

void StreamResampler::pull_pcm(std::span<std::byte> out, std::uint32_t out_frames,
    double ratio, AudioEncoding encoding) noexcept
{
    const auto bytes_per_sample = pcm_bytes_per_sample(encoding);
    if (channels_ == 0 || out_frames == 0 || bytes_per_sample == 0) {
        return;
    }
    out_frames = std::min(out_frames, kMaxFramesPerProcess);
    const std::size_t out_count = static_cast<std::size_t>(out_frames) * channels_;
    const std::size_t out_bytes = out_count * bytes_per_sample;
    if (out.size() < out_bytes) {
        return;
    }
    if (preallocated_ && out_count > float_scratch_.capacity()) {
        capacity_overflows_.fetch_add(1, std::memory_order_relaxed);
        const auto silence = encoding == AudioEncoding::PCM_U8 ? std::byte { 0x80 } : std::byte { };
        std::fill_n(out.begin(), out_bytes, silence);
        return;
    }
    if (float_scratch_.size() < out_count) {
        float_scratch_.resize(out_count);
    }
    pull_f32(std::span<float>(float_scratch_.data(), out_count), out_frames, ratio);
    for (std::size_t i = 0; i < out_count; ++i) {
        pcm_encode_sample(out.data() + i * bytes_per_sample, encoding, float_scratch_[i]);
    }
}

void StreamResampler::compact() noexcept
{
    // 保留读取位置之前的 3 帧作为历史（cubic 需要 p0/p1），其余丢弃。
    if (size_ == 0) {
        return;
    }
    const auto consumed = static_cast<std::uint32_t>(head_);
    if (consumed <= 3) {
        return;
    }
    const auto drop = consumed - 3;
    if (drop >= size_) {
        size_ = 0;
        head_ = 0.0;
        return;
    }
    const auto drop_samples = static_cast<std::size_t>(drop) * channels_;
    const auto remain_samples = static_cast<std::size_t>(size_ - drop) * channels_;
    std::copy(buffer_.begin() + static_cast<std::ptrdiff_t>(drop_samples),
        buffer_.begin() + static_cast<std::ptrdiff_t>(drop_samples + remain_samples),
        buffer_.begin());
    size_ -= drop;
    head_ -= static_cast<double>(drop);
}

} // namespace aqua::audio
