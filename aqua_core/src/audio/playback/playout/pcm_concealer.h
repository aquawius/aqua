#ifndef AQUA_AUDIO_PLAYBACK_PLAYOUT_PCM_CONCEALER_H
#define AQUA_AUDIO_PLAYBACK_PLAYOUT_PCM_CONCEALER_H

#include "aqua/audio/audio_format.h"
#include "aqua/config/playout_config.h"
#include "aqua/logger/logger.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <new>
#include <vector>

namespace aqua::audio {

// ============================ 时间域 PCM 掩盖 ============================
//
// 只吃**真实解码 PCM**（SlotKind::Valid）。历史环固定 40ms：容量按会话采样率
// 换算成 ceil(40ms×rate/1000) 帧（48k=1920、96k=3840、192k=7680），构造期按初始
// 采样率预分配；create() 早于真实会话采样率时，set_sample_rate 在开播前一次性
// 补足。采样率上限 AUDIO_FORMAT_MAX_SAMPLE_RATE（768k → 30720 帧/声道），所以
// 40ms 在任何合法采样率下都不会被截断。历史从不写回掩盖输出，因此不会
// 出现"重复已衰减语料 → g^N"的污染。
//
// 40ms 历史只提供上下文/能量（gain0 的 EMA 对比）；**重播模板是最近 10ms**
// （ceil(10ms×rate/1000) 帧，受真实历史帧数限制，48k=480、96k=960）。一次掩盖
// 从"最近 10ms 的起点"开始、只循环这 10ms：20ms 缺口 = 最近 10ms 播两遍，
// 而不是从 40ms 前开始播一段 20ms 的旧语料（那实际是 40–20ms 前的音频）。
// 合成是模板循环 + 1.33ms 循环接缝 crossfade；没有 WSOLA/FFT/phase vocoder，
// 也不做瞬态检测（P2）。
//
// 增益是**时间**的函数，按秒/帧推进，不按槽：
//   g(t) = gain0 · 2^(-0.5·t/10ms)                    0 ≤ t ≤ min(40ms, 0.8·cap)
//   g(t) = gain_end · ½(1+cos(π·u))                   remainder → 0 at cap
// 默认 cap=50ms 时就是 0–40ms 指数、40–50ms 余弦 0.25→0，cap 处严格 0。
// gain0 由真实音频的通道平均均方 EMA（τ=200ms）与最近 10ms 均方比值得出，
// 只衰减不放大（clamp 到 [0.5, 1.0]；静音门内保持 1.0）。
namespace {

    int silence_byte_value(std::byte value) noexcept
    {
        return static_cast<int>(std::to_integer<unsigned int>(value));
    }

    constexpr double kPcmHistoryMs = config::PLAYOUT_PCM_HISTORY_MS;
    constexpr double kPcmTemplateMs = config::PLAYOUT_PCM_TEMPLATE_MS; // 重播模板 = 最近 10ms
    constexpr double kPcmExponentialMs = config::PLAYOUT_PCM_EXPONENTIAL_MS; // 2^(-0.5·t/10ms)
    constexpr double kPcmEnergyTauMs = config::PLAYOUT_PCM_ENERGY_TAU_MS;
    constexpr double kPcmSilenceMsq = config::PLAYOUT_PCM_SILENCE_MSQ; // 约 -80dBFS

// 历史环容量只由毫秒决定：ceil(40ms × rate / 1000) 帧，至少 1 帧。上限沿用
// 会话格式的 AUDIO_FORMAT_MAX_SAMPLE_RATE（768k），避免异常 rate 直接放大
// 一次分配；合法会话在格式校验阶段已被同一个上限拒绝，因此不会截断 40ms。
    std::uint32_t pcm_history_capacity_for_rate(std::uint32_t rate) noexcept
    {
        if (rate == 0) {
            return 1;
        }
        const auto bounded_rate = std::min(rate, AUDIO_FORMAT_MAX_SAMPLE_RATE);
        const double frames = std::ceil(kPcmHistoryMs * static_cast<double>(bounded_rate) / 1000.0);
        return static_cast<std::uint32_t>(std::max(1.0, frames));
    }

// 模板容量 = ceil(10ms × rate / 1000) 帧，至少 1 帧；与历史容量同一个 rate 上限，
// 且 ceil 保证 10ms 不会被取整偷短（48k=480、96k=960、192k=1920）。
    std::uint32_t pcm_template_frames_for_rate(std::uint32_t rate) noexcept
    {
        if (rate == 0) {
            return 1;
        }
        const auto bounded_rate = std::min(rate, AUDIO_FORMAT_MAX_SAMPLE_RATE);
        const double frames = std::ceil(kPcmTemplateMs * static_cast<double>(bounded_rate) / 1000.0);
        return static_cast<std::uint32_t>(std::max(1.0, frames));
    }

} // namespace

class PcmConcealer final {
public:
    // 40ms 历史容量按会话采样率换算；构造期与 set_sample_rate 的容量增长时
    // 分配，pull 路径零分配。768k / 8ch f32 约 1MiB（64ch 上限约 7.5MiB）。
    PcmConcealer(std::uint32_t channels, std::uint32_t sample_rate, double cap_ms,
        std::uint32_t fade_frames)
        : channels_(std::max(1u, channels))
        , cap_ms_(cap_ms)
        , fade_frames_cap_(fade_frames)
        , history_capacity_frames_(pcm_history_capacity_for_rate(sample_rate))
        , history_(static_cast<std::size_t>(history_capacity_frames_)
                  * std::max(1u, channels),
              0.0f)
        , last_output_(std::max(1u, channels), 0.0f)
        , splice_from_(std::max(1u, channels), 0.0f)
    {
        set_rate(sample_rate);
    }

    // 只在控制线程/构造期调用（set_sample_rate）。create() 发生在会话采样率
    // 已知之前（默认 48k），所以带真实率的 set_sample_rate 可能在这里一次性
    // 扩到 40ms 容量：控制线程、开播前完成，pull 路径仍零分配。
    void set_rate(std::uint32_t rate) noexcept
    {
        if (rate == 0) {
            return;
        }
        const auto wanted_capacity = pcm_history_capacity_for_rate(rate);
        if (wanted_capacity > history_capacity_frames_) {
            try {
                history_.assign(
                    static_cast<std::size_t>(wanted_capacity) * channels_, 0.0f);
                history_capacity_frames_ = wanted_capacity;
                clear_history_state();
            } catch (const std::bad_alloc&) {
                // 只可能在 OOM 时走到这里：保留旧容量，窗口会短于 40ms。
                // 用稳定错误日志留下证据，不静默截断。
                log_error_fmt(
                    "event=playout.conceal_history_alloc_failed rate={} wanted_frames={} "
                    "capacity_frames={}",
                    rate, wanted_capacity, history_capacity_frames_);
            }
        } else if (wanted_capacity < history_capacity_frames_) {
            // 缩容不释放存储（换回高采样率时不用再分配），但环的模基数变了，
            // 旧索引/历史样本必须丢弃。
            history_capacity_frames_ = wanted_capacity;
            clear_history_state();
        }
        rate_ = rate;
        history_window_frames_ = std::min(history_capacity_frames_, wanted_capacity);
        ten_ms_frames_ = std::max(1u,
            static_cast<std::uint32_t>(
                std::llround(kPcmTemplateMs * static_cast<double>(rate) / 1000.0)));
        template_cap_frames_ = pcm_template_frames_for_rate(rate);
        ema_alpha_ = 1.0 - std::exp(-1.0 / (kPcmEnergyTauMs * 1e-3 * static_cast<double>(rate)));
        recompute_cap();
        end_episode();
    }

    void set_fade_frames(std::uint32_t frames) noexcept { fade_frames_cap_ = frames; }
    void set_splice(bool enabled) noexcept { splice_enabled_ = enabled; }
    [[nodiscard]] std::uint32_t cap_frames() const noexcept { return cap_frames_; }
    [[nodiscard]] std::uint32_t history_window_frames() const noexcept
    {
        return history_window_frames_;
    }
    // 重播模板容量（最近 10ms）；真实可用模板还受 history_frames() 限制。
    [[nodiscard]] std::uint32_t template_cap_frames() const noexcept
    {
        return template_cap_frames_;
    }
    [[nodiscard]] bool has_history() const noexcept { return history_frames() != 0; }

    [[nodiscard]] bool can_render() const noexcept
    {
        return has_history() && cap_frames_ != 0 && elapsed_frames_ < cap_frames_;
    }

    void push_real_frame(const float* values) noexcept
    {
        if (values == nullptr || history_.empty()) {
            return;
        }
        const auto base = history_write_ * channels_;
        double msq = 0.0;
        for (std::uint32_t ch = 0; ch < channels_; ++ch) {
            const auto v = values[ch];
            history_[base + ch] = v;
            msq += static_cast<double>(v) * static_cast<double>(v);
        }
        msq /= static_cast<double>(channels_);
        history_write_ = (history_write_ + 1) % history_capacity_frames_;
        if (history_count_ < history_capacity_frames_) {
            ++history_count_;
        }
        if (!ema_seeded_) {
            ema_msq_ = msq;
            ema_seeded_ = true;
        } else {
            ema_msq_ += ema_alpha_ * (msq - ema_msq_);
        }
    }

    // 结束一集（保留历史）；下一集从 t=0 重新开始。
    void end_episode() noexcept
    {
        active_ = false;
        elapsed_frames_ = 0;
        read_remaining_ = 0;
        splice_total_ = 0;
        splice_remaining_ = 0;
    }

    // 时间线跳变/源断档/会话重置：旧时间线的 PCM 不得作为新时间线的语料。
    void reset_history() noexcept
    {
        clear_history_state();
        end_episode();
    }

    // 渲染到交织 float；返回实际渲染帧数（可能因 cap 提前结束）。
    std::uint32_t render(float* out, std::uint32_t frames) noexcept
    {
        if (out == nullptr || frames == 0 || cap_frames_ == 0 || !has_history()) {
            return 0;
        }
        if (!active_) {
            begin();
        }
        if (!active_ || elapsed_frames_ >= cap_frames_) {
            return 0;
        }
        std::uint32_t rendered = 0;
        while (rendered < frames && elapsed_frames_ < cap_frames_) {
            const float gain
                = gain0_ * static_cast<float>(envelope(elapsed_frames_));
            for (std::uint32_t ch = 0; ch < channels_; ++ch) {
                const float src = history_[read_index_ * channels_ + ch];
                float v = src * gain;
                if (splice_remaining_ != 0 && splice_total_ != 0) {
                    // t 在最后一个淡化帧到 1：整段是完整斜坡，末样本不被额外压低。
                    const float t = static_cast<float>(
                                        splice_total_ - splice_remaining_ + 1)
                        / static_cast<float>(splice_total_);
                    v = splice_from_[ch] * (1.0f - t) + v * t;
                }
                out[rendered * channels_ + ch] = v;
                last_output_[ch] = v;
            }
            if (splice_remaining_ != 0) {
                --splice_remaining_;
            }
            ++elapsed_frames_;
            ++rendered;
            read_index_ = (read_index_ + 1) % history_capacity_frames_;
            if (read_remaining_ != 0) {
                --read_remaining_;
            }
            if (read_remaining_ == 0 && elapsed_frames_ < cap_frames_) {
                // 模板环回：回到"最近 10ms"的起点重复，接缝用一段 crossfade，避免
                // 模板周期在环回点产生咔哒。历史 40ms 只用于能量，不参与重播。
                const auto window = template_frames();
                if (window == 0) {
                    break;
                }
                read_index_ = (history_write_ + history_capacity_frames_ - window)
                    % history_capacity_frames_;
                read_remaining_ = window;
                splice_total_ = splice_enabled_ ? std::min(fade_frames_cap_, window) : 0u;
                splice_remaining_ = splice_total_;
                for (std::uint32_t ch = 0; ch < channels_; ++ch) {
                    splice_from_[ch] = last_output_[ch];
                }
            }
        }
        return rendered;
    }

    [[nodiscard]] float last_output(std::uint32_t ch) const noexcept
    {
        return ch < last_output_.size() ? last_output_[ch] : 0.0f;
    }

private:
    [[nodiscard]] std::uint32_t history_frames() const noexcept
    {
        return std::min(history_count_, history_window_frames_);
    }

    // 重播模板 = min(真实历史帧数, 最近 10ms 容量)。缺口刚开始、历史不足 10ms 时
    // 用全部真实历史，不补零也不回退到 40ms。
    [[nodiscard]] std::uint32_t template_frames() const noexcept
    {
        return std::min(history_frames(), template_cap_frames_);
    }

    // 清空环形历史/能量 EMA；容量变化（采样率变化）与显式 reset 共用。
    void clear_history_state() noexcept
    {
        history_write_ = 0;
        history_count_ = 0;
        ema_msq_ = 0.0;
        ema_seeded_ = false;
    }

    void recompute_cap() noexcept
    {
        if (!std::isfinite(cap_ms_) || cap_ms_ <= 0.0) {
            cap_frames_ = 0;
            return;
        }
        // 毫秒→帧只允许一条换算策略：std::llround 四舍五入到最近帧（44.1k/15ms =
        // 661.5 → 662）。cap 是"最多掩盖多久"的上限，取最近帧而不是 static_cast
        // 静默截断（截断会把 661.5 变成 661，比声明值短一帧且不同采样率下不对称）。
        // 10s 结构性上限，避免异常配置把 uint32 撑爆；正常 50ms 远小于它。
        // 0 帧仍表示关闭（cap_ms<=0 / 非有限 / 小到不足半帧）。
        const double frames = std::min(cap_ms_ * static_cast<double>(rate_) / 1000.0,
            static_cast<double>(rate_) * 10.0);
        cap_frames_ = static_cast<std::uint32_t>(std::llround(frames));
    }

    void begin() noexcept
    {
        const auto window = template_frames();
        if (window == 0 || cap_frames_ == 0) {
            return;
        }
        active_ = true;
        elapsed_frames_ = 0;
        read_index_ = (history_write_ + history_capacity_frames_ - window)
            % history_capacity_frames_;
        read_remaining_ = window;
        splice_total_ = splice_enabled_ ? std::min(fade_frames_cap_, window) : 0u;
        splice_remaining_ = splice_total_;
        const auto newest
            = (history_write_ + history_capacity_frames_ - 1) % history_capacity_frames_;
        for (std::uint32_t ch = 0; ch < channels_; ++ch) {
            splice_from_[ch] = history_[newest * channels_ + ch];
            last_output_[ch] = splice_from_[ch];
        }
        // gain0 仍用 40ms 历史的最后 10ms 均方与 EMA 比值（历史长度不改变口径）。
        gain0_ = static_cast<float>(compute_gain0(history_frames()));
    }

    // 真实音频的短期/中期能量比：只允许衰减（放大留到后续版本）。
    [[nodiscard]] double compute_gain0(std::uint32_t window) const noexcept
    {
        const auto n = std::min(window, ten_ms_frames_);
        double last_msq = 0.0;
        for (std::uint32_t i = 0; i < n; ++i) {
            const auto index = (history_write_ + history_capacity_frames_ - n + i)
                % history_capacity_frames_;
            for (std::uint32_t ch = 0; ch < channels_; ++ch) {
                const auto v = static_cast<double>(history_[index * channels_ + ch]);
                last_msq += v * v;
            }
        }
        if (n == 0 || channels_ == 0) {
            return 1.0;
        }
        last_msq /= static_cast<double>(n * channels_);
        if (last_msq < kPcmSilenceMsq || ema_msq_ < kPcmSilenceMsq) {
            return 1.0; // 静音门：没有可信能量就不做能量匹配
        }
        return std::clamp(std::sqrt(ema_msq_ / last_msq), 0.5, 1.0);
    }

    // 以帧为单位的时间包络；cap 处严格 0。
    [[nodiscard]] double envelope(std::uint64_t elapsed) const noexcept
    {
        if (cap_ms_ <= 0.0 || rate_ == 0) {
            return 0.0;
        }
        const double t_ms = static_cast<double>(elapsed) * 1000.0
            / static_cast<double>(rate_);
        if (t_ms >= cap_ms_) {
            return 0.0;
        }
        const double decay_end = std::min(40.0, 0.8 * cap_ms_);
        if (t_ms <= decay_end) {
            return std::exp2(-0.5 * t_ms / kPcmExponentialMs);
        }
        const double g_end = std::exp2(-0.5 * decay_end / kPcmExponentialMs);
        const double span = std::max(1e-9, cap_ms_ - decay_end);
        const double u = std::clamp((t_ms - decay_end) / span, 0.0, 1.0);
        return g_end * 0.5 * (1.0 + std::cos(3.14159265358979323846 * u));
    }

    std::uint32_t channels_;
    double cap_ms_ = config::PLAYOUT_DEFAULT_PCM_FILL_MS;
    std::uint32_t rate_ = config::DEFAULT_AUDIO_SAMPLE_RATE;
    std::uint32_t cap_frames_ = 0;
    std::uint32_t history_window_frames_ = 0;
    std::uint32_t ten_ms_frames_ = 1;
    std::uint32_t template_cap_frames_ = 1; // 最近 10ms（ceil）；重播只用这一段
    std::uint32_t fade_frames_cap_ = 0;
    bool splice_enabled_ = true;
    std::uint32_t history_capacity_frames_ = 0;
    std::vector<float> history_;
    std::size_t history_write_ = 0;
    std::uint32_t history_count_ = 0;
    double ema_alpha_ = 0.0;
    double ema_msq_ = 0.0;
    bool ema_seeded_ = false;
    bool active_ = false;
    std::uint64_t elapsed_frames_ = 0;
    std::uint32_t read_index_ = 0;
    std::uint32_t read_remaining_ = 0;
    std::uint32_t splice_total_ = 0;
    std::uint32_t splice_remaining_ = 0;
    float gain0_ = 1.0f;
    std::vector<float> last_output_;
    std::vector<float> splice_from_;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_PLAYBACK_PLAYOUT_PCM_CONCEALER_H
