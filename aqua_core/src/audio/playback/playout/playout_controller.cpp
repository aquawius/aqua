#include "aqua/audio/playback/playout/playout_controller.h"

#include "aqua/audio/audio_format.h"
#include "aqua/audio/playback/playout/source_clock_tracker.h"
#include "aqua/audio/playback/playout/playout_config.h"
#include "aqua/logger/logger.h"
#include "aqua/config/runtime_config.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>

namespace aqua::audio {

// 播放实时线程日志：只在"掩盖 episode / 重锚 / target 变更"这类低频事件打，
// 默认关；Debug preset 打开。宏关闭时分支被预处理掉，RT 路径零成本。
#ifndef AQUA_CLIENT_RT_DEBUG_LOG
#define AQUA_CLIENT_RT_DEBUG_LOG 0
#endif

// 控制面（push strand / reset，非音频 RT）target 决策日志：event=playout.target_eval /
// event=playout.target_chg。
// 与 AQUA_CLIENT_RT_DEBUG_LOG 解耦——target 决策不在 RT 线程上，实验时不需要打开
// 任何 RT 同步日志即可拿到完整 target trace。默认关；Debug preset 打开。
#ifndef AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
#define AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG 0
#endif

namespace {

int silence_byte_value(std::byte value) noexcept
{
    return static_cast<int>(std::to_integer<unsigned int>(value));
}

// 评估门的时间判据（5s 周期门与事件触发限速共用同一语义）：
//   last == 0    → 首次评估，到期；
//   now  <  last → 时钟回退，按 reset 语义到期（相位随之下移）；
//   now  >  last → 只有间隔达到 interval_ns 才到期；
//   now == last  → **不**到期。同一到达时间戳的多个包共享一拍：相等即到期会
//                  让每个包各评估一次，从而绕过 1s 事件限速 / 5s 周期网格。
// 即每次评估都必须消费一个严格更新的时间戳，与推流路径的单调到达时钟一致。
bool eval_interval_due(
    std::uint64_t now_ns, std::uint64_t last_ns, double interval_ns) noexcept
{
    if (last_ns == 0 || now_ns < last_ns) {
        return true;
    }
    return now_ns > last_ns
        && static_cast<double>(now_ns - last_ns) >= interval_ns;
}

// 源时钟 marker 发射周期（与服务端 config::CLOCK_MARKER_THROTTLE 同一线上契约）。
// SourceSilence ratchet 用它判 marker 丢失（>2×周期转 Starved）与名义率外推门。
constexpr std::uint64_t kSourceMarkerPeriodNs
    = static_cast<std::uint64_t>(config::CLOCK_MARKER_THROTTLE.count()) * 1'000'000ull;

} // namespace

namespace {

// 由编码（首选）或 frame_bytes（单声道测试的旧口径）推出样本布局。
// 返回 false = 无法解释这块内存：不做任何样本级 DSP（宁可"没有淡化"，也不能按
// 错误宽度改写音频）。
bool derive_sample_layout(std::uint32_t frame_bytes, audio::AudioEncoding encoding,
    std::uint32_t& bytes_per_sample, std::uint32_t& channels,
    PlayoutController::SampleFormat& format) noexcept
{
    using audio::AudioEncoding;
    std::uint32_t bytes = 0;
    if (encoding == AudioEncoding::PCM_U8) {
        bytes = 1;
        format = PlayoutController::SampleFormat::U8;
    } else if (encoding == AudioEncoding::PCM_S16LE) {
        bytes = 2;
        format = PlayoutController::SampleFormat::S16;
    } else if (encoding == AudioEncoding::PCM_S24LE) {
        bytes = 3;
        format = PlayoutController::SampleFormat::S24;
    } else if (encoding == AudioEncoding::PCM_S32LE) {
        bytes = 4;
        format = PlayoutController::SampleFormat::S32;
    } else if (encoding == AudioEncoding::PCM_F32LE) {
        bytes = 4;
        format = PlayoutController::SampleFormat::F32;
    } else {
        // INVALID：兼容旧口径（单声道 s16 / f32），只从 frame_bytes 推。
        if (frame_bytes == 2) {
            bytes = 2;
            format = PlayoutController::SampleFormat::S16;
        } else if (frame_bytes == 4) {
            bytes = 4;
            format = PlayoutController::SampleFormat::F32;
        } else {
            return false;
        }
        channels = 1;
        bytes_per_sample = bytes;
        return true;
    }
    if (bytes == 0 || frame_bytes == 0 || frame_bytes % bytes != 0) {
        return false;
    }
    channels = frame_bytes / bytes;
    if (channels == 0) {
        return false;
    }
    bytes_per_sample = bytes;
    return true;
}

} // namespace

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
              * std::max(1u, channels), 0.0f)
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
                std::llround(10.0 * static_cast<double>(rate) / 1000.0)));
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

PlayoutController::PlayoutController(std::unique_ptr<net::PacketStore> store,
    std::uint32_t frame_count, std::uint32_t frame_bytes, std::byte silence_byte,
    PlayoutPolicyConfig policy, AudioEncoding encoding) noexcept
    : store_(std::move(store))
    , policy_(policy)
    , capacity_slots_(static_cast<std::uint32_t>(store_->capacity_slots()))
    , frame_count_(frame_count)
    , frame_bytes_(frame_bytes)
    , slot_bytes_(frame_count * frame_bytes)
    , silence_byte_(silence_byte)
{
    if (!derive_sample_layout(frame_bytes, encoding, bytes_per_sample_, channels_,
            sample_format_)) {
        bytes_per_sample_ = 0;
        channels_ = 1;
        sample_format_ = SampleFormat::Unknown;
    }
    last_samples_.assign(std::max(1u, channels_), 0.0f);
    // 起步时允许第一次重锚：把冷却计数预置成"已过冷却窗口"。
    // 冷却按墙钟：0 = 从未重锚，第一枪总是允许。
    last_reanchor_ns_ = 0;
    current_target_slots_.store(startup_target_slots(),
        std::memory_order_relaxed);
    target_floor_ms_.store(policy_.config().target_floor_ms, std::memory_order_relaxed);
}

std::uint32_t PlayoutController::startup_target_slots(bool u64_session) const noexcept
{
    const auto configured = policy_.config().initial_target_slots(packet_ms());
    // 固定毫秒 target（--fixed-target-ms）：槽数由 runtime 在几何边界解析，
    // 这里只做**结构性**上限（target 必须留在窗口内：capacity−1）。不套 capacity×2/3
    // 的产品比例，也不借用 floor/几何地板——固定就是固定，低于几何地板由 runtime
    // warn。u16 legacy 会话同样按固定值起步（固定模式没有 u64/u16 分叉）。
    if (policy_.config().fixed_initial_target_slots != 0) {
        const auto ceiling = capacity_slots_ > 0 ? capacity_slots_ - 1 : 1u;
        return std::min(configured, std::max(1u, ceiling));
    }
    // u16 legacy 冻结路径：手工下限完全不参与播种，返回旧的 configured/startup 值。
    // 会话类型只能由 has_u64_media() 动态判定；构造/首包前调用方传 false。
    const auto floor_min_ms = policy_.config().target_floor_min_ms;
    const auto ptime = packet_ms();
    if (!u64_session || floor_min_ms <= 0.0 || ptime <= 0.0) {
        return configured;
    }
    const auto floor_slots
        = static_cast<std::uint32_t>(std::ceil(floor_min_ms / ptime));
    // 结构性护栏：target 必须留在窗口内（capacity−1）。生产装配在连接期已拒绝
    // floor >= T_max，因此这里不会触发；直接构造 controller 的调用方也不会把
    // 预填充深度推到容量之外。
    const auto ceiling = capacity_slots_ > 0 ? capacity_slots_ - 1 : 1u;
    return std::min(std::max(configured, floor_slots), ceiling);
}

std::uint32_t PlayoutController::startup_target_slots() const noexcept
{
    return startup_target_slots(has_u64_media());
}

PlayoutController::~PlayoutController() = default;

std::expected<std::unique_ptr<PlayoutController>, AudioError>
PlayoutController::create(std::uint32_t capacity_slots, std::uint32_t frame_count,
    std::uint32_t frame_bytes, std::byte silence_byte, PlayoutPolicyConfig policy,
    AudioEncoding encoding)
{
    // 结构性下限：target 下限 = 几何地板 + 1，窗口再小就没有抖动吸收空间，
    // 策略的 [floor, floor] 区间会退化甚至反转。与 CLI/C API 的边界同一个值。
    if (capacity_slots < config::PLAYOUT_MIN_CAPACITY_SLOTS || frame_count == 0
        || frame_bytes == 0) {
        return std::unexpected(AudioError::InvalidArgument);
    }
    auto store = net::PacketStore::create(capacity_slots);
    if (!store) {
        return std::unexpected(store.error() == net::PacketStoreCreateError::InvalidCapacity
                ? AudioError::InvalidArgument
                : AudioError::BackendFailed);
    }
    try {
        auto controller = std::unique_ptr<PlayoutController>(
            new PlayoutController(std::move(*store), frame_count, frame_bytes, silence_byte,
                policy, encoding));
        const auto channels = std::max(1u, controller->channels_);
        controller->current_slot_.assign(controller->slot_bytes_, silence_byte);
        controller->real_frame_scratch_.assign(channels, 0.0f);
        controller->conceal_scratch_.assign(
            static_cast<std::size_t>(frame_count) * channels, 0.0f);
        controller->hole_recovery_last_.assign(channels, 0.0f);
        controller->last_samples_.assign(channels, 0.0f);
        controller->concealer_ = std::make_unique<PcmConcealer>(
            channels, controller->sample_rate_, policy.pcm_fill_ms,
            controller->fade_frames());
        controller->concealer_->set_splice(policy.splice);
        return controller;
    } catch (const std::bad_alloc&) {
        return std::unexpected(AudioError::BackendFailed);
    }
}

// ---------------------------- 生产者（收包线程）----------------------------
net::PacketStorePushResult PlayoutController::push(std::uint16_t raw_sequence,
    std::uint32_t timestamp, std::uint32_t ssrc, std::uint8_t payload_type,
    std::span<const std::byte> payload, std::uint64_t arrival_ns) noexcept
{
    net::PacketStoreInput input;
    input.raw_sequence = raw_sequence;
    input.timestamp = timestamp;
    input.ssrc = ssrc;
    input.payload_type = payload_type;
    input.payload = payload;
    input.arrival_ns = arrival_ns;
    // u16 旧路径：media_sequence=nullopt → store 走 raw_sequence 扩展（当前尚未切换）。
    return push_impl(input);
}

net::PacketStorePushResult PlayoutController::push(std::uint64_t media_sequence,
    std::uint64_t media_frame, std::uint32_t timestamp, std::uint32_t ssrc,
    std::uint8_t payload_type, std::span<const std::byte> payload,
    std::uint64_t arrival_ns) noexcept
{
    net::PacketStoreInput input;
    input.raw_sequence = static_cast<std::uint16_t>(media_sequence & 0xFFFF); // 仅 wire 诊断
    input.media_sequence = media_sequence; // u64 直通，store 不走 extend_rtp_sequence
    input.media_frame = media_frame;       // relative exact media（只存不用，采样级播放头消费）
    input.timestamp = timestamp;
    input.ssrc = ssrc;
    input.payload_type = payload_type;
    input.payload = payload;
    input.arrival_ns = arrival_ns;
    return push_impl(input);
}

net::PacketStorePushResult PlayoutController::push_impl(const net::PacketStoreInput& input) noexcept
{
    const std::uint64_t arrival_ns = input.arrival_ns;
    const bool had_u64_media = store_->has_u64_media();
    std::uint64_t extended = 0;
    const auto result = store_->push(input, extended);
    // 被拒的越窗包也要记：流中断后它们是"数据其实在更远处"的唯一证据。
    {
        std::uint64_t previous = last_seen_extended_.load(std::memory_order_relaxed);
        while (extended > previous
            && !last_seen_extended_.compare_exchange_weak(previous, extended,
                std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
    }

    if (result == net::PacketStorePushResult::Accepted) {
        consecutive_out_of_window_.store(0, std::memory_order_relaxed);
        consecutive_late_.store(0, std::memory_order_relaxed);
        std::uint64_t previous = producer_highest_.load(std::memory_order_relaxed);
        while (extended > previous
            && !producer_highest_.compare_exchange_weak(previous, extended,
                std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
        if (!has_first_accepted_.load(std::memory_order_relaxed)) {
            first_accepted_.store(extended, std::memory_order_relaxed);
            has_first_accepted_.store(true, std::memory_order_release);
        }
        // 内容恢复：若处于源静默，把 gap_until 设为恢复包的**真实 store 序号**
        // （相对 frame_index 坐标），再清标志。播放头滞后于到达前沿，缺口槽还没播到，
        // gap_until 保留到播放头越过它（见 load_next_slot）。
        if (source_silence_.load(std::memory_order_relaxed)) {
            source_gap_until_seq_.store(extended, std::memory_order_relaxed);
            // 亚槽洞分类用恢复包的**精确媒体起点**（含余数），不用槽×F（会漏判
            // 槽内亚槽洞为网络）。u16 legacy media_frame=0 回退 extended×F。
            source_gap_until_media_.store(input.media_frame != 0
                ? input.media_frame
                : extended * frame_count_, std::memory_order_relaxed);
            source_silence_.store(false, std::memory_order_relaxed);
        }
        update_late_deficit(true, arrival_ns);
        // 首个被接受的 u64 包确认本会话走 exact-media 路径：手工下限从这一刻起
        // 适用，把构造期（会话类型未知）的 configured 起步值补抬到 floor。
        // floor=0 时 startup_target_slots(true) 就等于 configured，不写任何状态；
        // forced-T 测试钩子显式优先，不能被这拍重播种覆盖。不递增 target_generation：
        // 这是启动播种，不是运行期变更（与构造期初值同语义）。
        if (!had_u64_media && input.media_sequence.has_value()
            && policy_.config().target_floor_min_ms > 0.0
            && test_forced_target_slots_.load(std::memory_order_relaxed) == 0) {
            const auto seeded = startup_target_slots(true);
            const auto previous_target = current_target_slots_.load(std::memory_order_relaxed);
            if (seeded != previous_target) {
                current_target_slots_.store(seeded, std::memory_order_relaxed);
            }
        }
        return result;
    }

    PlayoutReanchorReason reason = PlayoutReanchorReason::None;
    if (result == net::PacketStorePushResult::OutOfWindow) {
        rejected_out_of_window_.fetch_add(1, std::memory_order_relaxed);
        consecutive_late_.store(0, std::memory_order_relaxed);
        consecutive_out_of_window_.fetch_add(1, std::memory_order_relaxed);
        reason = policy_.reanchor_reason(
            consecutive_out_of_window_.load(std::memory_order_relaxed));
    }
    else if (result == net::PacketStorePushResult::Late) {
        rejected_late_.fetch_add(1, std::memory_order_relaxed);
        consecutive_out_of_window_.store(0, std::memory_order_relaxed);
        // 连续 Late = 播放头结构性领先：发送端在长停顿后从原媒体时钟继续了
        // （见 playout_policy.h 的 LateBurst）。偶发乱序达不到阈值。
        const auto late = consecutive_late_.fetch_add(1, std::memory_order_relaxed) + 1;
        reason = policy_.late_reanchor_reason(late, packet_ms());
        update_late_deficit(false, arrival_ns);
    }
    else {
        return result;
    }

    if (reason == PlayoutReanchorReason::None) {
        return result;
    }
    // u64 恢复由 pull 状态机接管（DropToTarget/Resync），push 不再投递
    // 重锚（避免 push-strand 遮蔽状态机）；u16 legacy 保留原有投递（冻结边界）。
    // 计数（consecutive_out_of_window_/consecutive_late_）已在上面更新，状态机 OOW 判据仍读。
    if (store_->has_u64_media()) {
        return result;
    }
    if (reanchor_request_.load(std::memory_order_relaxed) != 0) {
        dropped_reanchor_requests_.fetch_add(1, std::memory_order_relaxed);
        return result;
    }
    reanchor_target_.store(extended, std::memory_order_relaxed);
    reanchor_request_.store(static_cast<std::uint8_t>(reason), std::memory_order_release);
    if (reason == PlayoutReanchorReason::LateBurst) {
        reanchor_consecutive_posts_.fetch_add(1, std::memory_order_relaxed);
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
        log_debug_fmt(
            "event=playout.reanchor_posted reason=consecutive target_slots={} consecutive_late={}",
            extended, consecutive_late_.load(std::memory_order_relaxed));
#endif
    }
    return result;
}

net::PacketStorePushResult PlayoutController::push(std::uint16_t raw_sequence,
    std::uint8_t payload_type, std::span<const std::byte> payload,
    std::uint64_t arrival_ns) noexcept
{
    return push(raw_sequence, 0, 0, payload_type, payload, arrival_ns);
}

// ---------------------------- 消费者（音频线程）----------------------------
void PlayoutController::request_reanchor(
    std::uint64_t target_sequence, PlayoutReanchorReason reason) noexcept
{
    if (reason == PlayoutReanchorReason::None) {
        return;
    }
    // 已有未处理请求：丢弃本次（与内部请求同一策略，计数可观测）。
    if (reanchor_request_.load(std::memory_order_acquire)
        != static_cast<std::uint8_t>(PlayoutReanchorReason::None)) {
        dropped_reanchor_requests_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    reanchor_target_.store(target_sequence, std::memory_order_relaxed);
    reanchor_request_.store(static_cast<std::uint8_t>(reason), std::memory_order_release);
}

void PlayoutController::note_source_gap(std::uint32_t marker_ts) noexcept
{
    // 只置源静默状态。marker_ts 是**绝对 RTP 坐标**（含随机 offset），不能
    // 直接当 store 的相对 frame_index=(ts−base)/F 用（差 base/F，随机偏前/偏后）。
    // gap_until 改由 push Accepted 用恢复包的真实 store 序号设定。marker_ts 的精确
    // 源时钟跟踪交给 SourceClockTracker。
    (void)marker_ts;
    source_silence_.store(true, std::memory_order_relaxed);
}

void PlayoutController::update_late_deficit(bool accepted, std::uint64_t arrival_ns) noexcept
{
    // late_reanchor_ms<=0 = 关闭后退重锚（A/B / 压力测试）；deficit/分数窗同属后退
    // 重锚，尊重同一开关。
    if (policy_.config().late_reanchor_ms <= 0.0) {
        return;
    }
    const auto lead = published_lead_frames_.load(std::memory_order_relaxed);
    const auto target_frames = static_cast<std::uint64_t>(
        current_target_slots_.load(std::memory_order_relaxed)) * frame_count_;
    const bool starving = lead < target_frames;

    // Accepted 渐衰（-3）只在 lead>=target（健康）时生效。卡死态（lead<target）
    // 不让穿插 Accepted 抵掉信号——3:1 锁相下旧算法 3-3×1=0 恒不触发（历史 e2e 30s 盲区）。
    if (accepted) {
        if (!starving) {
            late_deficit_ = late_deficit_ > 3 ? late_deficit_ - 3 : 0;
        }
    } else {
        ++late_deficit_;
    }

    // late 分数滑动窗（与 deficit 双信号，谁先满足谁触发）。arrival_ns==0（部分单测）
    // 不进窗，避免 u64 下溢。窗内累积 >=50 样本即可评估，不必等满 300ms。
    bool fraction_fire = false;
    if (arrival_ns != 0) {
        while (late_win_count_ > 0) {
            const std::size_t tail = (late_win_head_ + kLateWinCap - late_win_count_) % kLateWinCap;
            // 非单调到达（时钟回退/测试喂负序）：显式判序再做差，避免 arrival_ns
            // 小于窗内时刻时 u64 下溢为巨大值、一次性淘汰整窗；回退按窗口重置
            // 处理——清空该窗从当前到达重新收集。
            if (arrival_ns < late_win_ns_[tail]) {
                late_win_count_ = 0;
                late_win_lates_ = 0;
                break;
            }
            if (arrival_ns - late_win_ns_[tail] <= kLateFractionWindowNs) {
                break;
            }
            if (late_win_late_[tail]) {
                --late_win_lates_;
            }
            --late_win_count_;
        }
        if (late_win_count_ == kLateWinCap) {
            const std::size_t tail = (late_win_head_ + kLateWinCap - late_win_count_) % kLateWinCap;
            if (late_win_late_[tail]) {
                --late_win_lates_;
            }
            --late_win_count_;
        }
        const auto conceal_now = conceal_loss_slots_.load(std::memory_order_relaxed);
        late_win_ns_[late_win_head_] = arrival_ns;
        late_win_late_[late_win_head_] = !accepted;
        late_win_conceal_[late_win_head_] = conceal_now;
        if (!accepted) {
            ++late_win_lates_;
        }
        late_win_head_ = (late_win_head_ + 1) % kLateWinCap;
        ++late_win_count_;
        // fill_growing：窗内 loss 掩盖增量（当前 − 窗内最老样本），不是"自启动以来有过 fill"。
        // 用 conceal_loss_slots_（PCM=fill / Opus=PLC 都覆盖）；fill_slots_ 在 Opus 恒 0 会漏。
        const std::size_t oldest = (late_win_head_ + kLateWinCap - late_win_count_) % kLateWinCap;
        const bool fill_growing = conceal_now > late_win_conceal_[oldest];
        fraction_fire = late_win_count_ >= kLateWinMinSamples
            && late_win_lates_ * 2 > late_win_count_ // late 分数 > 0.5
            && starving && fill_growing;
        // 发布窗内 late 分数 / fill 增长给 pull 线程卡死判据（口径复用）。
        late_fraction_pct_.store(late_win_count_ >= kLateWinMinSamples
                ? static_cast<std::uint32_t>(late_win_lates_ * 100 / late_win_count_) : 0u,
            std::memory_order_relaxed);
        fill_growing_.store(fill_growing, std::memory_order_relaxed);
    }

    // u64 卡死由 pull 状态机判（late_fraction_pct_/fill_growing_ 已发布），
    // push 不再投递 backward（避免遮蔽 DropToTarget）；u16 legacy 保留 deficit/fraction
    // 投递（冻结边界，reanc_src 计数 u16 侧对账用）。
    if (store_->has_u64_media()) {
        return;
    }
    const bool deficit_fire = late_deficit_ >= 50;
    if (!deficit_fire && !fraction_fire) {
        return;
    }
    // buffer 低于 target 才是卡死（playhead 跑前、内容落在后面）;buffer 充足不触发。
    if (!starving) {
        return;
    }
    if (arrival_ns != 0 && late_rate_reanchor_ns_ != 0
        && arrival_ns - late_rate_reanchor_ns_ < 200'000'000ull) {
        return; // cooldown，避免连跳
    }
    if (reanchor_request_.load(std::memory_order_relaxed) != 0) {
        return; // 已有挂起请求
    }
    const auto target = last_seen_extended_.load(std::memory_order_relaxed);
    reanchor_target_.store(target, std::memory_order_relaxed);
    reanchor_request_.store(static_cast<std::uint8_t>(PlayoutReanchorReason::LateBurst),
        std::memory_order_release);
    // 触发源区分：deficit 优先归因（旧信号），否则 fraction。
    if (deficit_fire) {
        reanchor_deficit_posts_.fetch_add(1, std::memory_order_relaxed);
    } else {
        reanchor_fraction_posts_.fetch_add(1, std::memory_order_relaxed);
    }
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
    log_debug_fmt(
        "event=playout.reanchor_posted reason={} target_slots={} lead_frames={} deficit={} late_fraction={}/{}",
        deficit_fire ? "deficit" : "fraction", target, lead, late_deficit_,
        late_win_lates_, late_win_count_);
#endif
    late_deficit_ = 0;
    late_win_count_ = 0;
    late_win_lates_ = 0;
    late_win_head_ = 0;
    late_rate_reanchor_ns_ = arrival_ns;
}

bool PlayoutController::apply_pending_reanchor(std::uint64_t now_ns) noexcept
{
    const auto requested = static_cast<PlayoutReanchorReason>(
        reanchor_request_.load(std::memory_order_acquire));
    if (requested == PlayoutReanchorReason::None) {
        return false;
    }
    auto target = reanchor_target_.load(std::memory_order_relaxed);
    // 先清请求再动状态：生产者看到 None 之后才可能写新的目标序号。
    reanchor_request_.store(0, std::memory_order_release);

    // 去抖 1：冷却窗口内不受理。时钟回退（now_ns < last_reanchor_ns_）不做 u64
    // 差值（会下溢绕过冷却）：与 eval_interval_due 的回退处理对齐——按 reset
    // 语义视为到期（放行），显式判序后正常前进才参与冷却比较。
    if (last_reanchor_ns_ != 0 && now_ns != 0
        && now_ns >= last_reanchor_ns_
        && (now_ns - last_reanchor_ns_) < static_cast<std::uint64_t>(
               policy_.config().effective_cooldown_ms(
                   pull_interval_ewma_ms_.load(std::memory_order_relaxed)) * 1'000'000.0)) {
        reanchor_suppressed_.fetch_add(1, std::memory_order_relaxed);
        reanchor_suppressed_cooldown_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    const bool backward = requested == PlayoutReanchorReason::LateBurst;
    // u64 backward 不再承接（恢复由状态机 DropToTarget/Resync 接管）；
    // u64 的 LateBurst 请求（含手动 request_reanchor）压制。u16 legacy 保留
    // backward（冻结边界）。u64 落点数学已移除（DropToTarget 复用同一 H−T clamp）。
    if (backward && store_->has_u64_media()) {
        reanchor_suppressed_.fetch_add(1, std::memory_order_relaxed);
        reanchor_suppressed_gate_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const auto target_slots = startup_target_slots();
    std::uint64_t p_target = 0;
    std::uint64_t k_target = 0;
    if (backward) {
        // u16 legacy：保持原始槽基落点（last_seen − target，含拒绝包；gate/clamp 按槽），
        // 行为与旧的槽量化路径完全一致（RestartUnderrunRecovery 等依赖此口径）。
        // no_content（lead==0 / prefill）时 store 后方无存货，clamp 会把落点抬到
        // >=playhead 使每次后退被压制（历史 e2e 42 次/15s）。此时允许落在落点空洞。
        const bool no_content = published_lead_frames_.load(std::memory_order_relaxed) == 0
            || !started_;
        const auto seen = last_seen_extended_.load(std::memory_order_relaxed);
        k_target = seen >= target_slots ? seen - target_slots : 0ull;
        if (!no_content) {
            if (const auto first = store_->first_available(); first && k_target < *first) {
                k_target = *first;
            }
        }
        if (!clock_.seeded() || k_target >= clock_.sequence()) {
            reanchor_suppressed_.fetch_add(1, std::memory_order_relaxed);
            reanchor_suppressed_gate_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        p_target = k_target * frame_count_;
    } else if (clock_.seeded() && target <= clock_.sequence()) {
        // 去抖 2：前向重锚的目标必须在播放头之前方（或播放头尚未锚定）。
        reanchor_suppressed_.fetch_add(1, std::memory_order_relaxed);
        reanchor_suppressed_gate_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    // 只动消费者自己的 floor，不 reset、不碰生产者状态 → 无需双方静止。
#if AQUA_CLIENT_RT_DEBUG_LOG
    const auto play_before = clock_.sequence();
#endif
    if (backward) {
        store_->reanchor_play_floor_to(k_target);
        clock_.reanchor_to_media(p_target, k_target); // 保留 P_t 槽内偏移（不槽量化）
    } else {
        store_->advance_play_floor_to(target);
        clock_.reanchor_to(target);
    }
    current_slot_valid_ = false;
    current_slot_arrival_ns_ = 0;
    real_slot_history_pending_ = false; // 重锚丢弃当前时间线的未结算真实槽
    consecutive_out_of_window_.store(0, std::memory_order_relaxed);
    consecutive_late_.store(0, std::memory_order_relaxed);
    // 时间线跳变/重锚：旧时间线的 PCM 不得作为新落点的掩盖语料。
    reset_conceal_state(true);
    late_deficit_ = 0; // 任何重锚后清零，避免新 detector 与原 late_burst 重复触发
#if AQUA_CLIENT_RT_DEBUG_LOG
    log_debug_fmt("event=playout.reanchor reason={} play_from={} play_to={} epoch={}",
        playout_reanchor_reason_name(requested), play_before, clock_.sequence(), clock_.epoch());
#endif
    // 重锚→重新 prefill。不立即开播（started_=false），复用现有 !started_
    // 开播路径等够 T 再以目标深度开播，避免"重锚到前沿、深度 0、随后连续 underrun"。
    started_ = false;
    last_reanchor_ns_ = now_ns;
    pending_reanchor_ = true;
    reanchor_count_.fetch_add(1, std::memory_order_relaxed);
    last_reanchor_reason_.store(static_cast<std::uint8_t>(requested),
        std::memory_order_relaxed);
    published_play_sequence_.store(clock_.sequence(), std::memory_order_relaxed);
    published_epoch_.store(clock_.epoch(), std::memory_order_relaxed);
    published_seeded_.store(clock_.seeded(), std::memory_order_relaxed);
    return true;
}

void PlayoutController::note_target_change(std::uint32_t from_slots,
    std::uint32_t to_slots, std::uint64_t from_frames, std::uint64_t to_frames,
    const char* why, std::uint32_t desired, double reserve_ms,
    std::uint64_t now_ns) noexcept
{
    // 代次只随**实际**变更递增（调用方保证 to != from）。fetch_add 取回新值，
    // 本行与随后的 playout.target_eval 用同一个 target_generation 标签，快照里的
    // target_generation 亦然。
    const auto generation = target_generation_.fetch_add(1, std::memory_order_relaxed) + 1;
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
    log_debug_fmt(
        "event=playout.target_chg t_ns={} target_generation={} from_slots={} to_slots={} "
        "from_frames={} to_frames={} reason={} desired_slots={} reserve_ms={:.1f}",
        now_ns, generation, from_slots, to_slots, from_frames, to_frames, why, desired,
        reserve_ms);
#else
    (void)generation;
    (void)from_slots;
    (void)to_slots;
    (void)from_frames;
    (void)to_frames;
    (void)why;
    (void)desired;
    (void)reserve_ms;
    (void)now_ns;
#endif
}

void PlayoutController::update_target(const TargetInput& input, std::uint64_t now_ns) noexcept
{
    // 发布实测到达节奏 P99 给 pull 线程高水位判据（push 写、pull 读）。
    arrival_gap_p99_ms_.store(input.arrival_gap_p99_ms, std::memory_order_relaxed);
    // observe-only：记录播放侧反馈快照，不进 target_ms_for/地板/投票/clean_window。
    // 在 forced-T/5s 门早退之前记录，早退拍也留痕。obs_lead_frames_ 不发布到 po
    // （po.lead_ms 已直读 lead_frames()），push strand 封闭可 plain；其余三个诊断线程
    // 跨读 → atomic（plain 跨线程读是 data race）。
    obs_lead_frames_ = input.lead_frames;
    obs_late_deficit_.store(input.late_deficit, std::memory_order_relaxed);
    obs_rate_saturated_.store(input.rate_saturated, std::memory_order_relaxed);
    obs_conceal_loss_slots_.store(input.conceal_loss_slots, std::memory_order_relaxed);
    // 删除“丢包立即抬 T”的快攻（历史事故链的初始推动力：乱序被记成 gap_events →
    // 乱序被 estimator 记成 gap_events → 快攻 T+1 → T 顶满旧上限 → H 冻结 → OOW 自激。
    // loss_events 只保留 clean_window 用途（target_eval_loss_events_），不再驱动 T。
    // 测试钩子（test-only，默认 0=off）：强制 T 设定值，钳到旧几何 cap−2
    // （复现锁死必需，不是 T_max），绕过 5s 评估门与涨跌投票。只改设定值，不动播放头。
    if (const auto forced = test_forced_target_slots_.load(std::memory_order_relaxed);
        forced != 0) {
        const auto cap = capacity_slots_ > 2 ? capacity_slots_ - 2 : 1u;
        const auto pinned = std::min(forced, cap);
        const auto previous = current_target_slots_.load(std::memory_order_relaxed);
        current_target_slots_.store(pinned, std::memory_order_relaxed);
        ++target_changes_;
        // 代次只在钉住值真的变化时递增（钩子每包调用一次，不能每包都算新代次）。
        // 强制路径不写 frames 控制态（放开时由 eval 自愈），from/to_frames 用
        // 槽视图派生，reason=forced 标明这不是控制律动作。
        if (pinned != previous) {
            note_target_change(previous, pinned,
                static_cast<std::uint64_t>(previous) * frame_count_,
                static_cast<std::uint64_t>(pinned) * frame_count_, "forced", pinned,
                target_reserve_ms(), now_ns);
        }
        return;
    }
    // 每 5 s 评估一次：target 是设定值，必须是秒级慢变，不能追着抖动摆。
    // 相等时间戳不评估（见 eval_interval_due）——同一到达时刻的多个包只共享一拍，
    // 不能各自把 5s 网格往前推。
    const bool periodic_due = eval_interval_due(now_ns, last_target_eval_ns_,
        static_cast<double>(config::PLAYOUT_TARGET_EVAL_PERIOD_NS));
    // stall 事件触发评估：真实 stall 峰值超过阈值 = 恢复风险已经发生，不能等最多 5s
    // 的下一次网格。它只复用下面同一条评估体（同公式、同 25ms/eval 涨帽、同 clean
    // 门控、同 reserve），不新增控制律分支；u16 冻结路径永不进入。一次触发一次评估，
    // 重复触发受 min_interval 限速（相等时间戳同样被合并，不消耗限速窗口）；与周期
    // 评估同拍时合并为一次，且**不**重排 5s 网格相位（周期相位只由 periodic_due 推进）。
    const auto& event_cfg = policy_.config();
    const bool event_due = event_cfg.event_eval_stall_threshold_ms > 0.0
        && input.stall_peak_ms > event_cfg.event_eval_stall_threshold_ms
        && has_u64_media() && event_cfg.event_eval_min_interval_ms > 0.0
        && eval_interval_due(now_ns, last_event_eval_ns_,
            event_cfg.event_eval_min_interval_ms * 1'000'000.0);
    if (!periodic_due && !event_due) {
        return;
    }
    if (periodic_due) {
        last_target_eval_ns_ = now_ns;
    }
    if (event_due) {
        last_event_eval_ns_ = now_ns;
        // 只进诊断/测试；与 target_changes_ 一样是累计值，reset 不清零。同拍合并
        // （周期 + 事件）也计一次：该次评估确实同时满足了事件触发条件。
        event_eval_count_.fetch_add(1, std::memory_order_relaxed);
    }
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
    // 稳定 token：本次评估由哪条门触发。同拍合并时周期门优先，因此只会是二者之一。
    const char* eval_trigger = periodic_due ? "periodic" : "event";
#endif
    // 真实评估序号（评估门之后）：只进 playout.target_eval，用于把同一次评估的多行日志
    // 与快照对齐。不随 reset 清零（跨会话日志仍可排序）。
    [[maybe_unused]] const auto eval_seq = ++target_eval_seq_;

    // 三项的物理含义（不再有魔法常数）：
    //   tail_p99_ms：网络尾部（实测，来自 estimator）；
    //   block_ms   ：一批到达的粒度——一个采集块在 PCM 上切出 2-3 个包、Opus 上 1 个包；
    //   packet_ms  ：相位余量——下一个包到达之前的那一包。
    const auto geometric_floor_ms = target_floor_ms_.load(std::memory_order_relaxed);
    // block 项用实测到达节奏 P99，与几何地板 sync_geometric_floor 同源
    // （capture_block_frames = gap_p99×rate）；未建立时退回 capture_block_ms。漂移地板与
    // target 公式共用此实测 block——不再让漂移地板单独读写死 10ms（那会把收敛地板抬到 18ms）。
    const auto measured_block_ms = input.arrival_gap_p99_ms >= 0.0
        ? input.arrival_gap_p99_ms
        : policy_.config().capture_block_ms;
    const auto block_ms = std::max(measured_block_ms,
        pull_interval_ewma_ms_.load(std::memory_order_relaxed));
    // T_max 按 has_u64_media() 同一守卫派生——u64 上限
    // cap−headroom（headroom 由 target_headroom_ms=20ms 折槽，2ms 下 55−10=45），
    // u16 冻结路径保持 cap−2。
    // 与 diag 的 tmax/hr 共用 max_target_slots()/target_headroom_slots()，不硬编码。
    // 提前到漂移地板分支之前——地板钳制要读 T_max（它只依赖几何，与地板无关）。
    const auto max_target_ms = has_u64_media()
        ? static_cast<double>(max_target_slots()) * packet_ms()
        : capacity_ms() - 2.0 * packet_ms();
    // 漂移地板项（仅 u64；u16 纯 P 冻结，地板退回几何）。T 地板 = max(几何, 漂移,
    // 手工下限)，只改设定值、永不移动 P。drift_used 只有两档、**不是点估计残差**——
    // 地板拿到的 drift 与 stage 喂的 drift_ff 同源（source_drift()），同值相减恒 0 会让
    // 地板项在 PI/FF 真正消误差前归零、T 过早压低、冷启动/切歌后抽空。
    // 第三项 floor_min_ms = `--floor-target-ms`（opt-in，0 = 关闭）：手工硬
    // 下限，只参与 u64 合成地板，不参与 drift 估计/FF、不新增评估节拍。连接期保证
    // floor_min_ms < T_max，因此 u64 分支把它并入后仍安全地钳到 T_max。
    // u16 legacy 是冻结路径：effective_floor 只取几何地板，不读本项（见下方 else 的
    // 一次性 ignored 诊断），保证 floor>0 时 u16 轨迹与 floor=0 逐位相同。
    const auto floor_min_ms = policy_.config().target_floor_min_ms;
    double effective_floor_ms = geometric_floor_ms;
    // 控制律：clean-window predicate shared by the drift-floor tier gate
    // AND the independent reserve decay (separate vote counters). Captured here BEFORE
    // target_eval_loss_events_ is rewritten below (loss_clean compares against the
    // PREVIOUS eval's loss baseline). u16 frozen path leaves it false (no reserve).
    bool clean_window = false;
    if (has_u64_media()) {
        const auto& cfg = policy_.config();
        const auto sc = source_clock_ != nullptr ? source_clock_->snapshot() : SourceClockSnapshot { };
        const bool drift_valid = sc.valid && sc.drift_valid;
        // clean_window：无新丢包 + 无 stall + 非 Starved（源 gap 已由 drift_valid=false 覆盖）。
        const bool loss_clean = input.loss_events == target_eval_loss_events_;
        const bool stall_clean = input.stall_peak_ms <= 0.0;
        const bool state_clean = state() != PlayoutState::Starved;
        clean_window = loss_clean && stall_clean && state_clean;
        // 降档门控：冷启/未收敛档→收敛档须连续 6 次干净评估（30s）且 drift_valid；任一不满足即
        // 清零弹回冷启档（快攻）。drift_valid 只表示"窗长/样本够了"，不等于"网络干净"：
        // udp_impair 的随机延迟/乱序会污染 arrival-based drift_ppm，valid 也可能是污染值。
        if (drift_valid && loss_clean && stall_clean && state_clean) {
            if (++drift_floor_clean_votes_ >= 6) {
                drift_floor_converged_ = true;
            }
        }
        else {
            drift_floor_clean_votes_ = 0;
            drift_floor_converged_ = false;
        }
        // 两档（raw drift 一律不进地板）：
        //   收敛档（drift_valid 且过 30s 干净窗）→ FF 误差界；
        //   其余（未收敛，含 valid 与 invalid）→ 冷启界。
        // 这是刻意保守：drift_valid 的窗长/样本条件不能证明网络干净；随机延迟/乱序会沿
        // arrival 估计出数千 ppm 的假漂移，曾把 target 地板顶到 T_max（5G/2.4G + udp_impair
        // 实测）。30s 干净收敛前地板恒用冷启界；真实漂移由 rate 环的 FF/PI 吸收，不由地板兜。
        double drift_used = cfg.drift_cold_bound;
        if (drift_floor_converged_) {
            drift_used = cfg.drift_ff_error_bound;
        }
        // block 项与几何地板同源（measured_block_ms），不再读写死 cfg.capture_block_ms。
        const double drift_floor = drift_used * cfg.drift_floor_tc_ms
            + packet_ms() + measured_block_ms + cfg.drift_floor_margin_ms;
        // 安全帽 T_max 不可被下界击穿——drift_floor > T_max 时 target_ms_for 的
        // hi_ms=max(lo,hi) 会让上界给下界让位（clamp 反转），T 突破 cap 使前向重锚失效
        // （否则会复活越窗自激）。raw drift 已不进地板，但 block 项用实测到达 P99
        // （延迟阶跃/积压可达数百 ms）没有上界，仍须防御性钳制；dfloor 诊断存钳制后的值。
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
        if (drift_floor > max_target_ms) {
            log_debug_fmt(
                "event=playout.drift_floor_capped t_ns={} drift_floor_from_ms={:.1f} "
                "drift_floor_to_ms={:.1f}",
                now_ns, drift_floor, max_target_ms);
        }
#endif
        drift_floor_ms_.store(std::min(drift_floor, max_target_ms), std::memory_order_relaxed);
        effective_floor_ms = std::min(
            std::max(std::max(geometric_floor_ms, drift_floor), floor_min_ms), max_target_ms);
    }
    else {
        drift_floor_ms_.store(0.0, std::memory_order_relaxed);
        drift_floor_clean_votes_ = 0;
        drift_floor_converged_ = false;
        // 只报告一次：手工下限已配置，但本会话是 u16 legacy 冻结路径，下限被忽略。
        // 必须等 has_first_accepted_ 后再判——u64 会话的首包 update_target 先于 push
        // 执行，此刻 has_u64_media() 还是 false，不能误报。
        if (floor_min_ms > 0.0
            && has_first_accepted_.load(std::memory_order_relaxed)
            && !floor_target_ignored_logged_.exchange(true, std::memory_order_relaxed)) {
            log_info_fmt("event=playout.floor_target_ignored reason=u16_legacy floor_target_ms={:g}",
                floor_min_ms);
        }
    }
    target_eval_loss_events_ = input.loss_events;
    // 两项取 max 而不是相加：tail 与 stall 量的是同一个物理事件的不同侧面，
    // 相加会重复计。stall 项有上限（见 stall_cap_ms 的理由）。
    const auto target_ms = policy_.config().target_ms_for(input.tail_p99_ms,
        input.stall_peak_ms, block_ms, packet_ms(), max_target_ms, effective_floor_ms);
    // 只做一次换算：clamp 已经在 target_ms_for 里完成，这里不再重算上下限。
    auto desired = std::max(1u,
        static_cast<std::uint32_t>(std::ceil(target_ms / packet_ms())));
    // 安全网（仅 u64）：地板已钳到 T_max，desired 理论上不会超；防 ceil 舍入与
    // 未来公式改动击穿安全帽。u16 冻结路径保持原样。
    if (has_u64_media()) {
        desired = std::min(desired, max_target_slots());
    }



    // 控制律：u64 control state single truth = FRAMES. Rise/fall
    // steps come from the ms gap -> frames exact accumulation (no per-beat whole-slot
    // quantization); the published slot view ceil(frames/F) feeds the unchanged audio
    // read path. Fast attack 5ms/s (25ms/eval cap), floor-driven fast fall 20ms/eval
    // cap (effective 4ms/s), independent reserve decays over a 30s clean window.
    // u16 frozen path keeps slot state + pure P (+1 slot, 2-vote rise / 6-vote
    // fall, cap-2, no floor channel) BIT-EXACT in the else branch.
    const auto current = current_target_slots_.load(std::memory_order_relaxed);
    const auto floor_slots = std::max(1u,
        static_cast<std::uint32_t>(std::ceil(effective_floor_ms / packet_ms())));
    const bool floor_driven_fall = has_u64_media() && desired <= floor_slots;
    const std::uint32_t fall_threshold = floor_driven_fall ? 2u : 6u;
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
    // 本次评估的动作名（稳定 token，不带数字 phase 码）：实际变更用
    // rise/fall_floor/fall_jitter 与 playout.target_chg 的 reason 同一套；未变更用
    // hold/wait_rise/wait_fall/rise_capped/reserve_hold 解释为什么没动。
    const char* eval_decision = "hold";
#endif
    if (has_u64_media()) {
        const auto& cfg = policy_.config();
        const std::uint64_t F = frame_count_;
        const double rate = static_cast<double>(sample_rate_);
        const auto ceil_div = [](std::uint64_t a, std::uint64_t b) -> std::uint64_t {
            return b != 0 ? (a + b - 1) / b : 0ull;
        };
        // Re-seed frames from the published slot view when unseeded or diverged
        // (first u64 eval / forced-T hook release / reset). The forced hook early-
        // returns above WITHOUT touching frames, so this self-heals on release and
        // keeps the hook semantics intact. Steady state: ceil(frames/F)==published.
        if (current_target_frames_ == 0
            || ceil_div(current_target_frames_, F) != static_cast<std::uint64_t>(current)) {
            current_target_frames_ = static_cast<std::uint64_t>(current) * F;
        }
        const std::uint64_t cur_frames = current_target_frames_;
        const std::uint64_t desired_frames = static_cast<std::uint64_t>(desired) * F;
        const std::uint64_t floor_frames = static_cast<std::uint64_t>(floor_slots) * F;
        const std::uint64_t max_frames = static_cast<std::uint64_t>(max_target_slots()) * F;
        // Independent reserve decay: linear to 0 over the clean
        // window. Shares the clean PREDICATE, NOT drift_floor_clean_votes_. Non-clean
        // resets the votes (reserve held at base) -> sustained 30s clean drives it to 0.
        const auto reserve_evals = std::max(1u, static_cast<std::uint32_t>(
            std::llround(cfg.target_reserve_decay_ms / config::PLAYOUT_TARGET_EVAL_PERIOD_MS)));
        if (clean_window) {
            if (target_reserve_clean_votes_ < reserve_evals) {
                ++target_reserve_clean_votes_;
            }
        }
        else {
            target_reserve_clean_votes_ = 0;
        }
        const std::uint64_t reserve_frames = target_reserve_base_frames_
            * (reserve_evals - target_reserve_clean_votes_) / reserve_evals;
        target_reserve_ms_.store(rate > 0.0
                ? static_cast<double>(reserve_frames) * 1000.0 / rate : 0.0,
            std::memory_order_relaxed);
        // Per-eval frame step caps from the ms policy constants (ptime-decoupled):
        // rise 5ms/s * 5s = 25ms; fall 20ms cap (effective 4ms/s headline).
        const std::uint64_t rise_step_cap = static_cast<std::uint64_t>(
            cfg.max_rise_rate_ms_per_s * 5.0 * rate / 1000.0);
        const std::uint64_t fall_step_cap = static_cast<std::uint64_t>(
            cfg.max_fall_step_ms * rate / 1000.0);
        if (desired_frames > cur_frames) {
            // Fast attack: trigger = desired>current gap (incl floor/block alone).
            // loss_events NEVER drives rise (only gates clean_window above) — red line.
            target_fall_votes_ = 0;
            const std::uint64_t gap = desired_frames - cur_frames;
            const std::uint64_t step = std::min(gap, rise_step_cap);
            const std::uint64_t risen = std::min(cur_frames + step, max_frames); // 安全帽钳制
            current_target_frames_ = risen;
            // Record the cushion bought above the then-floor; restart its clean decay.
            target_reserve_base_frames_ = risen > floor_frames ? risen - floor_frames : 0;
            target_reserve_clean_votes_ = 0;
            const auto risen_slots = static_cast<std::uint32_t>(ceil_div(risen, F));
            current_target_slots_.store(risen_slots, std::memory_order_relaxed);
            ++target_changes_;
            if (risen != cur_frames) {
                note_target_change(current, risen_slots, cur_frames, risen, "rise", desired,
                    target_reserve_ms(), now_ns);
            }
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
            eval_decision = risen != cur_frames ? "rise" : "rise_capped";
#endif
        }
        else if (desired_frames < cur_frames) {
            target_rise_votes_ = 0;
            // Clean-gated fall: descent only on clean evidence (loss_clean &&
            // stall_clean && state_clean). No clean window -> hold T (no fall), even
            // when reserve base is 0 (e.g. a high initial seed during a loss burst).
            if (!clean_window) {
                target_fall_votes_ = 0;
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
                eval_decision = "wait_fall";
#endif
            }
            else {
                // Fall target = max(desired, floor+reserve): the reserve holds the bought
                // cushion during the clean window and decays to the floor over 30s.
                const std::uint64_t fall_target = std::max(desired_frames, floor_frames + reserve_frames);
                if (cur_frames > fall_target) {
                    if (floor_driven_fall) {
                        // Floor-driven fast fall: step=min(gap, 20ms cap), frames
                        // exact. Clean-gated: reserve only decays / fall proceeds on clean
                        // evidence (clean_window false -> reserve held at base above).
                        const std::uint64_t gap = cur_frames - fall_target;
                        const std::uint64_t step = std::min(gap, fall_step_cap);
                        const std::uint64_t fallen = cur_frames - step;
                        current_target_frames_ = fallen;
                        const auto fallen_slots = static_cast<std::uint32_t>(ceil_div(fallen, F));
                        current_target_slots_.store(fallen_slots, std::memory_order_relaxed);
                        ++target_changes_;
                        if (fallen != cur_frames) {
                            note_target_change(current, fallen_slots, cur_frames, fallen,
                                "fall_floor", desired, target_reserve_ms(), now_ns);
                        }
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
                        eval_decision = "fall_floor";
#endif
                    }
                    else {
                        // Jitter-driven fall keeps the anti-sawtooth slow release:
                        // 6 votes / 30s, -1 slot (F frames), never below fall_target.
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
                        eval_decision = "wait_fall";
#endif
                        if (++target_fall_votes_ >= 6) {
                            target_fall_votes_ = 0;
                            const std::uint64_t fallen = std::max(cur_frames - F, fall_target);
                            current_target_frames_ = fallen;
                            const auto fallen_slots = static_cast<std::uint32_t>(ceil_div(fallen, F));
                            current_target_slots_.store(fallen_slots, std::memory_order_relaxed);
                            ++target_changes_;
                            if (fallen != cur_frames) {
                                note_target_change(current, fallen_slots, cur_frames, fallen,
                                    "fall_jitter", desired, target_reserve_ms(), now_ns);
                            }
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
                            eval_decision = "fall_jitter";
#endif
                        }
                    }
                }
                else {
                    target_fall_votes_ = 0; // at/below fall target (reserve hold): no fall
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
                    eval_decision = "reserve_hold";
#endif
                }
            }
        }
        else {
            target_rise_votes_ = 0;
            target_fall_votes_ = 0;
        }
    }
    else {
        // ---- u16 FROZEN path (bit-exact): slot state + pure P, cap-2, ----
        // ---- 2-vote rise / 6-vote fall, no floor channel, no frames/reserve. ----
        if (desired > current) {
            target_fall_votes_ = 0;
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
            eval_decision = "wait_rise";
#endif
            if (++target_rise_votes_ >= 2) {
                target_rise_votes_ = 0;
                const auto risen = current + 1;
                current_target_slots_.store(risen, std::memory_order_relaxed);
                ++target_changes_;
                // u16 无 frames 控制态：from/to_frames 由槽视图派生（F 帧/槽）。
                note_target_change(current, risen,
                    static_cast<std::uint64_t>(current) * frame_count_,
                    static_cast<std::uint64_t>(risen) * frame_count_, "rise", desired,
                    target_reserve_ms(), now_ns);
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
                eval_decision = "rise";
#endif
            }
        }
        else if (desired < current) {
            target_rise_votes_ = 0;
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
            eval_decision = "wait_fall";
#endif
            if (++target_fall_votes_ >= fall_threshold) {
                target_fall_votes_ = 0;
                current_target_slots_.store(current - 1, std::memory_order_relaxed);
                ++target_changes_;
                note_target_change(current, current - 1,
                    static_cast<std::uint64_t>(current) * frame_count_,
                    static_cast<std::uint64_t>(current - 1) * frame_count_, "fall_jitter",
                    desired, target_reserve_ms(), now_ns);
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
                eval_decision = "fall_jitter";
#endif
            }
        }
        else {
            target_rise_votes_ = 0;
            target_fall_votes_ = 0;
        }
    }
#if AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG
    // One stable key=value line per real eval (after the eval gate):
    //   t_ns/eval/trigger/event_eval_count —— 时间、评估序号、触发门
    //   （periodic|event；同拍合并 = periodic）、累计事件评估次数
    //   target_generation —— T 代次（与 playout.target_chg / 快照关联键）
    //   tail_p99_ms/stall_peak_ms/loss_events/arrival_gap_p99_ms —— 决策输入（estimator 快照）
    //   block_ms/floor_ms/drift_floor_ms/max_target_ms/target_ms/desired_slots/
    //   current_slots/reserve_ms —— 公式中间量
    //   rise_votes/fall_votes        —— 评估结束时的涨跌票数
    //   floor_driven/decision —— 实际动作名（与 playout.target_chg 的 reason 同一套 token）
    log_debug_fmt(
        "event=playout.target_eval t_ns={} eval={} trigger={} event_eval_count={} target_generation={} tail_p99_ms={:.2f} "
        "stall_peak_ms={:.2f} loss_events={} arrival_gap_p99_ms={:.2f} "
        "block_ms={:.2f} floor_ms={:.1f} drift_floor_ms={:.1f} max_target_ms={:.1f} "
        "target_ms={:.2f} desired_slots={} "
        "current_slots={} reserve_ms={:.1f} rise_votes={} fall_votes={} floor_driven={} decision={}",
        now_ns, eval_seq, eval_trigger,
        event_eval_count_.load(std::memory_order_relaxed),
        target_generation_.load(std::memory_order_relaxed),
        input.tail_p99_ms, input.stall_peak_ms, input.loss_events,
        input.arrival_gap_p99_ms, block_ms, effective_floor_ms,
        drift_floor_ms_.load(std::memory_order_relaxed), max_target_ms, target_ms, desired,
        current, target_reserve_ms(), target_rise_votes_, target_fall_votes_,
        floor_driven_fall ? "true" : "false", eval_decision);
#endif
}

std::uint64_t PlayoutController::restart_threshold_ns() const noexcept
{
    // 地板优先用 runtime 按端点几何设定的渲染断流阈值（endpoint_buffer +
    // callback + slack），比固定 100ms 更能抓住 70–85ms 设备切换空档；未设定退回
    // policy 的 restart_gap_ms。
    const auto configured_ns = render_gap_threshold_ns_.load(std::memory_order_relaxed);
    const auto floor_ns = configured_ns != 0
        ? configured_ns
        : static_cast<std::uint64_t>(policy_.config().restart_gap_ms) * 1'000'000ull;
    const auto ewma_ms = pull_interval_ewma_ms_.load(std::memory_order_relaxed);
    if (ewma_ms <= 0.0) {
        return floor_ns; // 典型间隔尚未建立（第一拍之前）
    }
    // 慢设备（100 ms callback）的正常间隔就是 100 ms：用 3 倍典型间隔把它顶开。
    const auto adaptive_ns = static_cast<std::uint64_t>(3.0 * ewma_ms * 1'000'000.0);
    // 两个操作数的类型在 Android 上不同：floor_ns 来自 `* 1'000'000ull`
    // （unsigned long long），adaptive_ns 来自 static_cast<std::uint64_t>
    // （unsigned long）。GCC 会拒绝推导冲突的 std::max，MSVC 不区分，
    // 所以这里显式指定模板实参——不要改回裸 std::max。
    return std::max<std::uint64_t>(floor_ns, adaptive_ns);
}

std::uint32_t PlayoutController::fill_silence(std::span<std::byte> output,
    std::uint32_t frames) const noexcept
{
    const auto bytes = static_cast<std::size_t>(frames) * frame_bytes_;
    if (bytes == 0 || bytes > output.size()) {
        return 0;
    }
    std::memset(output.data(), silence_byte_value(silence_byte_), bytes);
    return frames;
}

float PlayoutController::sample_at(std::span<const std::byte> buf, std::uint32_t i) const noexcept
{
    const auto offset = static_cast<std::size_t>(i) * bytes_per_sample_;
    if (bytes_per_sample_ == 0 || offset + bytes_per_sample_ > buf.size()) {
        return 0.0f;
    }
    const auto* p = buf.data() + offset;
    switch (sample_format_) {
    case SampleFormat::F32: {
        float v = 0.0f;
        std::memcpy(&v, p, sizeof(v));
        return v;
    }
    case SampleFormat::S16: {
        std::int16_t v = 0;
        std::memcpy(&v, p, sizeof(v));
        return static_cast<float>(v) / 32768.0f;
    }
    case SampleFormat::S24: {
        const auto u = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[0]))
            | (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[1])) << 8)
            | (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[2])) << 16);
        // 显式 24 位符号扩展：不用 u<<8>>8，避免依赖 u32→i32 超范围转换语义；
        // 数值与补码平台上的 u<<8>>8 完全一致。
        std::int32_t v = (u & 0x800000u) ? static_cast<std::int32_t>(u & 0x7FFFFFu) - 0x800000
                                         : static_cast<std::int32_t>(u & 0x7FFFFFu);
        return static_cast<float>(v) / 8388608.0f;
    }
    case SampleFormat::S32: {
        std::int32_t v = 0;
        std::memcpy(&v, p, sizeof(v));
        return static_cast<float>(static_cast<double>(v) / 2147483648.0);
    }
    case SampleFormat::U8:
        return (static_cast<int>(std::to_integer<std::uint8_t>(p[0])) - 128) / 128.0f;
    case SampleFormat::Unknown:
        break;
    }
    return 0.0f;
}

void PlayoutController::set_sample(std::span<std::byte> buf, std::uint32_t i, float v) noexcept
{
    const auto offset = static_cast<std::size_t>(i) * bytes_per_sample_;
    if (bytes_per_sample_ == 0 || offset + bytes_per_sample_ > buf.size()) {
        return;
    }
    auto* p = buf.data() + offset;
    switch (sample_format_) {
    case SampleFormat::F32: {
        std::memcpy(p, &v, sizeof(v));
        return;
    }
    case SampleFormat::S16: {
        const auto scaled = std::clamp(v * 32767.0f, -32768.0f, 32767.0f);
        const auto s = static_cast<std::int16_t>(std::lround(scaled));
        std::memcpy(p, &s, sizeof(s));
        return;
    }
    case SampleFormat::S24: {
        const auto scaled = std::clamp(v * 8388607.0f, -8388608.0f, 8388607.0f);
        const auto s = static_cast<std::int32_t>(std::lround(scaled));
        const auto u = static_cast<std::uint32_t>(s) & 0x00FFFFFFu;
        p[0] = static_cast<std::byte>(u & 0xFF);
        p[1] = static_cast<std::byte>((u >> 8) & 0xFF);
        p[2] = static_cast<std::byte>((u >> 16) & 0xFF);
        return;
    }
    case SampleFormat::S32: {
        const auto clamped = std::clamp(static_cast<double>(v) * 2147483647.0,
            -2147483648.0, 2147483647.0);
        const auto s = static_cast<std::int32_t>(std::llround(clamped));
        std::memcpy(p, &s, sizeof(s));
        return;
    }
    case SampleFormat::U8: {
        const auto scaled = std::clamp(v * 127.0f + 128.0f, 0.0f, 255.0f);
        p[0] = static_cast<std::byte>(static_cast<std::uint8_t>(std::lround(scaled)));
        return;
    }
    case SampleFormat::Unknown:
        return;
    }
}

std::uint32_t PlayoutController::fade_frames() const noexcept
{
    const auto ms = policy_.config().pcm_fade_ms;
    if (ms <= 0.0) {
        return 0;
    }
    const auto frames = static_cast<std::uint32_t>(
        std::llround(ms * static_cast<double>(sample_rate_) / 1000.0));
    return std::min(frames, frame_count_);
}

std::uint64_t PlayoutController::hold_cap_frames() const noexcept
{
    // hold_cap = min(capacity_ms − T_ms − F_ms, 200ms)，必须 < capacity−T，
    // 否则 hold 期 store floor 不动而新内容持续到达会越窗。换算成帧（按当前采样率）。
    const auto pm = packet_ms();
    const auto target_ms = static_cast<double>(
        current_target_slots_.load(std::memory_order_relaxed)) * pm;
    const auto cap_ms = std::min(std::max(0.0, capacity_ms() - target_ms - pm), 200.0);
    return static_cast<std::uint64_t>(cap_ms * static_cast<double>(sample_rate_) / 1000.0);
}

void PlayoutController::set_sample_rate(std::uint32_t rate) noexcept
{
    if (rate == 0) {
        return;
    }
    const bool first_sample_rate = !sample_rate_set_;
    sample_rate_set_ = true;
    sample_rate_ = rate;
    // create() 早于真实会话格式，只能按默认 48k 播种。首次真实率接入时，若
    // 尚未开播且 target 没有实际变更，用同一 startup 规则重算槽数；这是初始
    // 化而不是运行期 T 变更，因此不递增 target_generation_。48k 重算值相同，
    // 既有轨迹逐位不变；forced-T 与已开播/已收敛会话不得被覆盖。
    if (first_sample_rate && !started_
        && target_generation_.load(std::memory_order_relaxed) == 0
        && test_forced_target_slots_.load(std::memory_order_relaxed) == 0) {
        current_target_slots_.store(startup_target_slots(), std::memory_order_relaxed);
    }
    if (concealer_) {
        // 纯参数更新（重算 40ms 历史/10ms 模板窗口与 cap 帧数）；历史保留，当前 episode
        // 结束。帧状态必须和 concealer 的 elapsed 一起归零，避免换采样率后计数器错位。
        reset_conceal_state(false);
        concealer_->set_rate(rate);
        concealer_->set_fade_frames(fade_frames());
    }
}

std::uint32_t PlayoutController::pcm_conceal_cap_frames() const noexcept
{
    return concealer_ ? concealer_->cap_frames() : 0;
}

std::uint32_t PlayoutController::pcm_conceal_history_frames() const noexcept
{
    return concealer_ ? concealer_->history_window_frames() : 0;
}

std::uint32_t PlayoutController::pcm_conceal_template_frames() const noexcept
{
    return concealer_ ? concealer_->template_cap_frames() : 0;
}

std::uint64_t PlayoutController::opus_plc_cap_frames() const noexcept
{
    return static_cast<std::uint64_t>(policy_.config().max_plc_slots(packet_ms()))
        * static_cast<std::uint64_t>(frame_count_);
}

void PlayoutController::reset_conceal_state(bool clear_history) noexcept
{
    concealed_frames_ = 0;
    conceal_mode_ = ConcealMode::None;
    current_slot_conceal_frames_ = 0;
    hole_recovery_pending_ = false;
    if (concealer_) {
        if (clear_history) {
            concealer_->reset_history();
        } else {
            concealer_->end_episode();
        }
    }
}

void PlayoutController::push_real_slot_to_history() noexcept
{
    if (!pcm_conceal_configured() || !concealer_ || channels_ == 0
        || current_slot_.size() != slot_bytes_
        || real_frame_scratch_.size() != channels_) {
        return;
    }
    for (std::uint32_t f = 0; f < frame_count_; ++f) {
        for (std::uint32_t ch = 0; ch < channels_; ++ch) {
            real_frame_scratch_[ch] = sample_at(current_slot_, f * channels_ + ch);
        }
        concealer_->push_real_frame(real_frame_scratch_.data());
    }
}

std::uint32_t PlayoutController::render_pcm_conceal(std::uint32_t frames) noexcept
{
    if (!concealer_ || channels_ == 0
        || conceal_scratch_.size() < static_cast<std::size_t>(frames) * channels_) {
        return 0;
    }
    const auto rendered = concealer_->render(conceal_scratch_.data(), frames);
    if (rendered == 0) {
        return 0;
    }
    conceal_mode_ = ConcealMode::Pcm;
    concealed_frames_ += rendered;
    return rendered;
}

std::uint32_t PlayoutController::write_pcm_conceal(std::span<std::byte> dst,
    std::uint32_t frames, std::uint32_t rendered) noexcept
{
    if (channels_ == 0 || bytes_per_sample_ == 0 || frame_bytes_ == 0) {
        return 0;
    }
    const auto max_frames = static_cast<std::uint32_t>(dst.size() / frame_bytes_);
    frames = std::min(frames, max_frames);
    rendered = std::min(rendered, frames);
    for (std::uint32_t f = 0; f < rendered; ++f) {
        for (std::uint32_t ch = 0; ch < channels_; ++ch) {
            set_sample(dst, f * channels_ + ch,
                conceal_scratch_[static_cast<std::size_t>(f) * channels_ + ch]);
        }
    }
    if (frames > rendered) {
        std::memset(dst.data() + static_cast<std::size_t>(rendered) * frame_bytes_,
            silence_byte_value(silence_byte_),
            static_cast<std::size_t>(frames - rendered) * frame_bytes_);
    }
    return rendered;
}

// 接缝与恢复点的线性接入：前 fade 帧从每个声道给定的 start[ch] 过渡到 buf 原值。
// 按**声道**逐个处理——所有声道共用一个末样本会让右声道淡入到左声道的值
// （立体声第一次接缝就能听出来）。splice=false 时完全不做（硬拼接 A/B）。
void PlayoutController::splice_head(std::span<std::byte> buf, const float* start,
    std::uint32_t max_frames) noexcept
{
    if (!policy_.config().splice || start == nullptr || channels_ == 0
        || bytes_per_sample_ == 0 || frame_bytes_ == 0 || buf.empty()) {
        return;
    }
    auto fade = std::min({ max_frames, fade_frames(), frame_count_ });
    fade = std::min(fade, static_cast<std::uint32_t>(buf.size() / frame_bytes_));
    if (fade == 0) {
        return;
    }
    for (std::uint32_t f = 0; f < fade; ++f) {
        // t 在最后一个淡化帧到达 1：整个淡化窗是一段完整斜坡，末样本不被
        // 额外衰减（否则短包上整槽都会被按 (f/fade) 压低）。
        const float t = static_cast<float>(f + 1) / static_cast<float>(fade);
        for (std::uint32_t ch = 0; ch < channels_; ++ch) {
            const auto index = f * channels_ + ch;
            const float cur = sample_at(buf, index);
            set_sample(buf, index, start[ch] * (1.0f - t) + cur * t);
        }
    }
}

void PlayoutController::apply_hole_recovery_splice() noexcept
{
    if (!hole_recovery_pending_) {
        return;
    }
    hole_recovery_pending_ = false;
    if (!policy_.config().splice || hole_recovery_last_.size() != channels_
        || current_slot_.size() != slot_bytes_) {
        return;
    }
    splice_head(current_slot_, hole_recovery_last_.data(), fade_frames());
}

// 槽缝与恢复点：
//  - Valid：先把**原始真实 PCM**推进历史，再做接缝淡化（历史绝不收掩盖输出）。
//  - Fill（PCM 掩盖）：Concealer 在 t=0 已做自己的 splice；这里不做整槽 1→0 斜坡，
//    只置 continuity_pending_，让下一段真实音频从掩盖末样本淡入。
//  - Plc（Opus）：沿用旧语义（槽内音频，接缝淡化，但不进历史）。
//  - Missing/WrongSize：输出静音，下一段真实音频从 0 淡入。
void PlayoutController::apply_slot_continuity(SlotKind kind) noexcept
{
    // 亚槽洞的 Valid 包：历史推进/episode 结束都推迟到 P==m（洞已补完），恢复
    // crossfade 也由 finalize_deferred_real_slot 用洞的真实末样本做——这里若再按
    // last_samples_ 做一次就会和洞恢复 seam 叠成 double crossfade。
    if (kind == SlotKind::Valid && real_slot_history_pending_) {
        return;
    }
    if (current_slot_.size() != slot_bytes_ || last_samples_.size() != channels_
        || channels_ == 0) {
        return;
    }
    if (kind == SlotKind::Valid) {
        push_real_slot_to_history();
    }
    const bool audio = (kind == SlotKind::Valid || kind == SlotKind::Plc
        || kind == SlotKind::Fill);
    if (!audio) {
        // 输出的是静音（Missing/Marker/WrongSize）：下一段真实音频必须从 0 淡入。
        std::fill(last_samples_.begin(), last_samples_.end(), 0.0f);
        continuity_pending_ = true;
        hole_recovery_pending_ = false;
        return;
    }
    if (kind == SlotKind::Fill) {
        // 掩盖槽的起点淡化由 PcmConcealer 完成（从真实末样本到历史）；这里不再
        // 施加整槽斜坡，也不把掩盖输出当作下一槽的语料。
        continuity_pending_ = true;
    } else if (continuity_pending_) {
        splice_head(current_slot_, last_samples_.data(), fade_frames());
        continuity_pending_ = false;
    } else {
        continuity_pending_ = false;
    }
    // 记录本槽每个声道的末样本，作为下一槽淡入的起点。Fill 槽的末样本可能是
    // cap 后的 0（自然淡入）。
    for (std::uint32_t ch = 0; ch < channels_; ++ch) {
        last_samples_[ch] = sample_at(current_slot_, (frame_count_ - 1) * channels_ + ch);
    }
}

// 亚槽洞结算：调用时 P 已到真实包精确起点 m。洞的模板只可能来自 m 之前的真实
// 历史（defer 期间没有 push/note），所以这里是"先结束 episode、再收真实语料、
// 最后恢复 splice"的唯一顺序点。
void PlayoutController::finalize_deferred_real_slot() noexcept
{
    if (!real_slot_history_pending_) {
        return;
    }
    real_slot_history_pending_ = false;
    // reset_conceal_state 会清 hole_recovery_pending_，恢复决定必须在它之前取。
    const bool recovery = hole_recovery_pending_ || continuity_pending_;
#if AQUA_CLIENT_RT_DEBUG_LOG
    if (concealed_frames_ != 0) {
        log_debug_fmt(
            "event=playout.conceal_end expected_slots={} concealed_frames={} "
            "run_slots={} mode={} deferred=1",
            clock_.sequence(), concealed_frames_, consecutive_plc(), deferred_real_mode_);
    }
#endif
    reset_conceal_state(false); // 洞 episode 到此结束：下一槽级缺口从 t=0/cap 重开
    push_real_slot_to_history(); // 原始真实 PCM，必须在恢复 splice 改写 current_slot_ 前
    if (recovery) {
        // 用洞的实际末样本（PCM fill 末样本 / 静音 0 / PLC 末样本）做唯一一次
        // 恢复 crossfade；不叠加 apply_slot_continuity 的槽尾淡入。
        splice_head(current_slot_, hole_recovery_last_.data(), fade_frames());
    }
    continuity_pending_ = false;
    if (channels_ != 0 && frame_count_ != 0 && last_samples_.size() == channels_
        && current_slot_.size() == slot_bytes_) {
        for (std::uint32_t ch = 0; ch < channels_; ++ch) {
            last_samples_[ch]
                = sample_at(current_slot_, (frame_count_ - 1) * channels_ + ch);
        }
    }
}

PlayoutController::SlotKind PlayoutController::load_next_slot() noexcept
{
    // 理论上 pending 在 P==m 的下一拍开头就结算；这里兜底，绝不让旧槽的 flag
    // 污染新拉到的包。
    if (real_slot_history_pending_) {
        finalize_deferred_real_slot();
    }
    current_slot_valid_ = false;
    current_slot_arrival_ns_ = 0;
    current_slot_conceal_frames_ = 0;
    hole_recovery_pending_ = false;
    const auto expected = clock_.sequence();
    // 真实音频到达：结束掩盖 episode。历史不在这里推进（apply_slot_continuity 先
    // 推原始 PCM 再改接缝），也不清历史（时间线没断）。
    const auto note_real_audio = [&](const char* mode) {
#if AQUA_CLIENT_RT_DEBUG_LOG
        if (concealed_frames_ != 0) {
            log_debug_fmt(
                "event=playout.conceal_end expected_slots={} concealed_frames={} run_slots={} mode={}",
                expected, concealed_frames_, consecutive_plc(), mode);
        }
#else
        (void)mode;
#endif
        reset_conceal_state(false);
    };
    // payload 一次 memcpy 直达 current_slot_（消除旧 8KB
    // StoredPacket 中间结构的每调用清零 + 双拷贝）。Opus 路径解码后就地覆盖；
    // payload 装不下 current_slot_ 时 store 整包不拷（copied_size=0），按几何
    // 错误分类（WrongSize），槽协议照常推进 floor。
    const auto pulled = store_->pull(expected,
        std::span<std::byte>(current_slot_.data(), current_slot_.size()));
    switch (pulled.kind) {
    case net::PacketStorePullKind::Packet: {
        // 喂包精确媒体起点 m（=media_frame，含亚槽余数）。media_frame==0 回退 k×F：
        // u16 legacy 路径 media_frame 默认 0（对齐网格）；u64 帧 0 的 m=0 也==k×F；
        // k>0 的 u64 包 media_frame≥F>0，故 0 唯一对应 u16/帧0，回退安全。
        clock_.set_packet_start(pulled.media_frame != 0
            ? pulled.media_frame
            : expected * frame_count_);
        const auto payload = std::span<const std::byte>(
            current_slot_.data(), pulled.copied_size);
        if (decoder_ != nullptr) {
            // 解码钩子：Opus 等压缩 payload 在这里解成 F 帧 PCM。
            // decode() 返回内部缓冲的 span（不分配），这里只做一次 memcpy。
            if (pulled.copied_size != pulled.payload_size) {
                // payload 超出槽缓冲（几何错误）：store 未拷贝，无法解码。
                decode_fail_slots_.fetch_add(1, std::memory_order_relaxed);
                reset_conceal_state(true);
                current_slot_kind_ = SlotKind::WrongSize;
                return current_slot_kind_;
            }
            const auto pcm = decoder_->decode(payload, frame_count_);
            if (pcm.size() == slot_bytes_) {
                // 直通型解码器（PCM/mock）返回 payload 自身——已在 current_slot_，
                // 跳过自拷贝；Opus 返回内部缓冲，需要一次 memcpy。
                if (pcm.data() != current_slot_.data()) {
                    std::memcpy(current_slot_.data(), pcm.data(), slot_bytes_);
                }
                current_slot_valid_ = true;
                current_slot_arrival_ns_ = pulled.arrival_ns;
                // 亚槽洞：真实包起点 m 在播放头之后。它的 PCM 不能先进历史/结束
                // episode，否则洞 [P,m) 的模板会读到未来样本；推迟到 P==m 结算。
                if (clock_.media_frames() < clock_.packet_start()) {
                    real_slot_history_pending_ = true;
                    deferred_real_mode_ = "decoded";
                } else {
                    note_real_audio("decoded");
                }
                current_slot_kind_ = SlotKind::Valid;
                return current_slot_kind_;
            }
            decode_fail_slots_.fetch_add(1, std::memory_order_relaxed);
            reset_conceal_state(true);
            current_slot_kind_ = SlotKind::WrongSize;
            return current_slot_kind_;
        }
        if (pulled.payload_size == slot_bytes_) {
            // payload 已由 pull 直拷就位（copied_size == payload_size == slot_bytes_），
            // 不再二次 memcpy。
            current_slot_valid_ = true;
            current_slot_arrival_ns_ = pulled.arrival_ns;
            if (clock_.media_frames() < clock_.packet_start()) {
                real_slot_history_pending_ = true;
                deferred_real_mode_ = "pcm";
            } else {
                note_real_audio("pcm");
            }
            current_slot_kind_ = SlotKind::Valid;
            return current_slot_kind_;
        }
        decode_fail_slots_.fetch_add(1, std::memory_order_relaxed);
        reset_conceal_state(true);
        current_slot_kind_ = SlotKind::WrongSize;
        return current_slot_kind_;
    }
    case net::PacketStorePullKind::Missing: {
        // 无包：m 回槽网格 k×F（整槽洞，细化为按下一已知 m 的帧粒度洞）。
        clock_.set_packet_start(expected * frame_count_);
        // 源断档：源静默状态（marker 持续置位）或播放头仍在 gap_until 之前。
        // 长静默抽干（lead→0，播放头追上 gap_until）时靠状态标志;恢复后播放头滞后
        // 于到达前沿的那段缺口靠 gap_until（播放头越过它才清，不在 Accepted 时清）。
        auto gap_until = source_gap_until_seq_.load(std::memory_order_relaxed);
        if (gap_until != 0 && clock_.sequence() >= gap_until) {
            // CAS 清：避免覆盖并发 push Accepted 设的下一个 gap_until。
            source_gap_until_seq_.compare_exchange_strong(gap_until, 0,
                std::memory_order_relaxed);
        }
        const bool is_source = source_silence_.load(std::memory_order_relaxed)
            || (gap_until != 0 && clock_.sequence() < gap_until);
        if (is_source) {
            conceal_source_slots_.fetch_add(1, std::memory_order_relaxed);
            // 源断档前后的音乐不是同一段连续语料：不让恢复后的网络洞重播旧内容。
            reset_conceal_state(true);
            current_slot_kind_ = SlotKind::Missing;
            return current_slot_kind_;
        }
        // 网络丢包 PLC：解码器在（且全局开关开、未超过帧上限）时用外推帧顶替。
        // 帧上限 = max_plc_slots × F，只把旧槽语义换算成帧；max_plc_ms 仍是长洞
        // 跳转/timeline 几何的上限。
        if (decoder_ != nullptr) {
            const auto cap_frames = opus_plc_cap_frames();
            if (policy_.config().concealment && cap_frames != 0
                && concealed_frames_ + frame_count_ <= cap_frames) {
                const auto plc = decoder_->decode_plc(frame_count_);
                if (plc.size() == slot_bytes_) {
#if AQUA_CLIENT_RT_DEBUG_LOG
                    if (concealed_frames_ == 0) {
                        log_debug_fmt(
                            "event=playout.conceal_start expected_slots={} mode=opus_plc "
                            "max_plc_slots={} cap_frames={}",
                            expected, policy_.config().max_plc_slots(packet_ms()),
                            cap_frames);
                    }
#endif
                    std::memcpy(current_slot_.data(), plc.data(), slot_bytes_);
                    current_slot_valid_ = true;
                    concealed_frames_ += frame_count_;
                    conceal_mode_ = ConcealMode::Opus;
                    conceal_loss_slots_.fetch_add(1, std::memory_order_relaxed);
                    current_slot_kind_ = SlotKind::Plc;
                    return current_slot_kind_;
                }
                plc_fail_slots_.fetch_add(1, std::memory_order_relaxed);
                reset_conceal_state(true);
            }
            break; // 关闭/超 cap/失败：静音，不碰 decode_plc 之外的任何计数
        }
        // PCM 掩盖（无解码器）：PcmConcealer 从 40ms 真实历史合成，时间包络由
        // pcm_fill_ms 换算的帧数封顶。没有历史（刚 reset/刚开播）时保持旧语义：
        // 这一槽算 Missing（静音），不伪造语料。
        if (pcm_conceal_configured() && concealer_ && concealer_->can_render()) {
            [[maybe_unused]] const bool first = conceal_mode_ == ConcealMode::None;
            const auto rendered = render_pcm_conceal(frame_count_);
            if (rendered != 0) {
                write_pcm_conceal(std::span<std::byte>(current_slot_.data(),
                                      current_slot_.size()),
                    frame_count_, rendered);
                current_slot_conceal_frames_ = rendered;
                current_slot_valid_ = true;
#if AQUA_CLIENT_RT_DEBUG_LOG
                if (first) {
                    log_debug_fmt(
                        "event=playout.conceal_start expected_slots={} mode=pcm_conceal "
                        "cap_ms={:.3f} cap_frames={}",
                        expected, policy_.config().pcm_fill_ms,
                        pcm_conceal_cap_frames());
                }
#endif
                conceal_loss_slots_.fetch_add(1, std::memory_order_relaxed);
                current_slot_kind_ = SlotKind::Fill;
                return current_slot_kind_;
            }
        }
        break;
    }
    }
    current_slot_kind_ = SlotKind::Missing;
    return current_slot_kind_;
}

double PlayoutController::source_drift() const noexcept
{
    if (source_clock_ == nullptr) {
        return 0.0;
    }
    const auto sc = source_clock_->snapshot();
    if (!sc.valid || !sc.drift_valid) {
        return 0.0; // 冷启动 / 源 gap / 静默：FF=0，PI 独自扛
    }
    return sc.drift_ppm * 1e-6;
}

PlayoutPullResult PlayoutController::pull(std::span<std::byte> output,
    std::uint64_t now_ns) noexcept
{
    PlayoutPullResult result;
    // 入口统一处理挂起的重锚（生产者只投递请求，状态全部在这里改）。
    const bool reanchored = apply_pending_reanchor(now_ns);
    result.reanchor = reanchored || pending_reanchor_;
    pending_reanchor_ = false;
    result.epoch = clock_.epoch();
    result.seeded = clock_.seeded();
    // 拒绝分类是"自上次 pull 以来"的窗口值，读后清零。
    result.late = rejected_late_.exchange(0, std::memory_order_relaxed);
    result.out_of_window = rejected_out_of_window_.exchange(0, std::memory_order_relaxed);
    result.plc_fail_slots = plc_fail_slots_.exchange(0, std::memory_order_relaxed);
    result.decode_fail_slots = decode_fail_slots_.exchange(0, std::memory_order_relaxed);
    result.stream_restart_reanchor = stream_restart_reanchor_.load(std::memory_order_relaxed);

    if (frame_bytes_ == 0 || slot_bytes_ == 0) {
        return result;
    }

    const auto complete_frames = static_cast<std::uint32_t>(output.size() / frame_bytes_);

    // 起始锚定由消费者完成：生产者只发布"首个被接受包的序号"。
    if (!clock_.seeded() && has_first_accepted_.load(std::memory_order_acquire)) {
        clock_.seed(first_accepted_.load(std::memory_order_relaxed), frame_count_);
    }

    // Resync（generation/SSRC 变化，tracker 快照判定）。pull 只置标志 +
    // 输出静音等待，**不在此 reset**（reset 需 push/pull 双方静止，由控制线程编排
    // service_resync）。ts 回退不单独判（亚槽/大 gap 会误判）；generation
    // 变化才 Resync（SSRC 变化由 tracker generation++ 表达）。
    if (source_clock_ != nullptr) {
        const auto sc = source_clock_->snapshot();
        if (sc.valid) {
            if (have_generation_ && sc.generation != last_generation_) {
                resync_pending_.store(true, std::memory_order_release);
            }
            last_generation_ = sc.generation;
            have_generation_ = true;
        }
    }
    if (resync_pending_.load(std::memory_order_acquire)) {
        result.silence_frames = fill_silence(output, complete_frames);
        result.frames_filled = complete_frames;
        state_ = PlayoutState::Resync;
        result.state = state_;
        published_lead_frames_.store(0, std::memory_order_relaxed);
        published_lead_slots_.store(0, std::memory_order_relaxed);
        published_play_sequence_.store(clock_.sequence(), std::memory_order_relaxed);
        published_epoch_.store(clock_.epoch(), std::memory_order_relaxed);
        published_seeded_.store(clock_.seeded(), std::memory_order_relaxed);
        published_state_.store(static_cast<std::uint8_t>(state_), std::memory_order_relaxed);
        return result;
    }

    // 流中断检测：上一次 pull 到现在隔了多久。设备切换/重启会留下这个空档。
    if (now_ns != 0) {
        if (last_pull_ns_ != 0
            && now_ns > last_pull_ns_
            // 严格大于：100 ms callback 的正常间隔恰好等于 restart_gap_ms 的默认值，
            // 用 >= 会把每一次正常 pull 都判成停顿，EWMA 永远建立不起来。
            && (now_ns - last_pull_ns_) > restart_threshold_ns()) {
            const auto target = target_slots();
            const auto seen = std::max(producer_highest_.load(std::memory_order_relaxed),
                last_seen_extended_.load(std::memory_order_relaxed));
            // lead 用帧算（先判大小再相减，避免下溢），再换成毫秒比较。
            const std::uint64_t seen_head = (seen + 1) * frame_count_;
            const std::uint64_t seen_media = clock_.media_frames();
            const std::uint64_t lead_now_frames = clock_.seeded() && seen_head > seen_media
                ? seen_head - seen_media
                : 0ull;
            const double lead_now_ms = static_cast<double>(lead_now_frames) * 1000.0
                / static_cast<double>(sample_rate_);
            const double target_now_ms = static_cast<double>(target) * packet_ms();
            if (lead_now_ms > target_now_ms + policy_.config().restart_lead_ms) {
                const auto desired = seen >= target ? seen - target : 0ull;
                store_->advance_play_floor_to(desired);
                // 与网络缺口重锚统一语义：播放头在时间线上跳了一段 ⇒ epoch++。
                // 否则依赖 epoch 判断"时间线断过"的消费者在设备切换这条路上看不见跳变。
                clock_.reanchor_to(desired);
                current_slot_valid_ = false;
                real_slot_history_pending_ = false; // 设备停顿：未结算槽随旧时间线丢弃
                reset_conceal_state(true);
                consecutive_out_of_window_.store(0, std::memory_order_relaxed);
                stream_restart_reanchor_.fetch_add(1, std::memory_order_relaxed);
                render_gap_events_.fetch_add(1, std::memory_order_relaxed);
                published_play_sequence_.store(clock_.sequence(), std::memory_order_relaxed);
                published_epoch_.store(clock_.epoch(), std::memory_order_relaxed);
                published_lead_slots_.store(target, std::memory_order_relaxed);
            }
        }
        // EWMA 只在"非中断"的拍上更新：否则一次 500 ms 停顿会把典型间隔带偏。
        if (last_pull_ns_ != 0 && now_ns > last_pull_ns_) {
            const auto interval_ms = static_cast<double>(now_ns - last_pull_ns_) / 1'000'000.0;
            // <= 阈值都算正常节拍：100 ms callback 恰好等于阈值，不能被排除在 EWMA 之外。
            if (interval_ms <= static_cast<double>(restart_threshold_ns()) / 1'000'000.0) {
                const auto prev_ewma = pull_interval_ewma_ms_.load(std::memory_order_relaxed);
                pull_interval_ewma_ms_.store(
                    prev_ewma <= 0.0 ? interval_ms : 0.9 * prev_ewma + 0.1 * interval_ms,
                    std::memory_order_relaxed);
            }
        }
        last_pull_ns_ = now_ns;
    }
    const auto highest = producer_highest_.load(std::memory_order_relaxed);
    // 稳态前推检测基准：精确媒体位置 P（帧）。亚槽下 sequence×F+offset 不再等于 P。
    const auto media_before = clock_.media_frames();
    // exact BL 量纲。内容前沿精确媒体 H：u64=media_frontier+F（亚槽），
    // u16=(highest+1)×F（网格，与旧的槽口径等价）。BL=H−P。u16 路径行为不变。
    const bool u64_media = store_->has_u64_media();
    const auto content_head = u64_media
        ? store_->media_frontier() + frame_count_
        : (highest + 1) * frame_count_;
    const auto target_slots = startup_target_slots();
    const auto startup_target_frames = static_cast<std::uint64_t>(target_slots) * frame_count_;

    bool ready;
    if (u64_media) {
        // u64：exact BL（帧）>= startup_target_frames 才开播（修此前发现的槽 gate 5<6 holding 失配）。
        const auto bl = content_head > media_before ? content_head - media_before : 0ull;
        ready = clock_.seeded() && (started_ || bl >= startup_target_frames);
    } else {
        ready = clock_.seeded()
            && policy_.ready_to_play(clock_.seeded(), started_,
                highest >= clock_.sequence() ? highest - clock_.sequence() : 0ull,
                target_slots);
    }
    if (!ready) {
        result.holding = true;
        result.silence_frames = fill_silence(output, complete_frames);
        result.frames_filled = complete_frames;
        state_ = PlayoutState::Prebuffer;
        result.state = state_;
        published_state_.store(static_cast<std::uint8_t>(state_), std::memory_order_relaxed);
        published_seeded_.store(clock_.seeded(), std::memory_order_relaxed);
        return result;
    }

    // 开播即目标深度：**只做一次**。之后播放头只能按实际消耗的槽前进。
    bool started_now = false;
    if (!started_) {
        started_now = true;
        if (u64_media) {
            // u64：精确落点 P=H−T（帧），jump_to_media 保留槽内偏移。
            if (startup_target_frames != 0 && content_head > startup_target_frames) {
                const auto desired_media = content_head - startup_target_frames;
                if (desired_media > clock_.media_frames()) {
                    const auto k = desired_media / frame_count_;
                    store_->advance_play_floor_to(k);
                    clock_.jump_to_media(desired_media, k);
                    current_slot_valid_ = false;
                    start_skip_frames_.store(desired_media - media_before,
                        std::memory_order_relaxed);
                }
            }
        } else if (target_slots != 0 && highest > target_slots) {
            // u16：原始槽基 jump_to（行为不变）。
            const auto desired = highest - target_slots;
            if (desired > clock_.sequence()) {
                const auto skipped = static_cast<std::uint32_t>(desired - clock_.sequence());
                store_->advance_play_floor_to(desired);
                clock_.jump_to(desired);
                current_slot_valid_ = false;
                start_skip_frames_.store(static_cast<std::uint64_t>(skipped) * frame_count_,
                    std::memory_order_relaxed);
            }
        }
        // start_lead = H − P（u64 精确；u16 ==(highest+1)×F−P，与旧口径一致）。
        {
            const std::uint64_t start_media = clock_.media_frames();
            start_lead_frames_.store(content_head > start_media ? content_head - start_media : 0ull,
                std::memory_order_relaxed);
        }
        started_ = true;
    }

    // Recover 状态机（仅 u64 exact；u16 槽基冻结，卡死检测边界依赖 stall 期 P
    // 自由前进）。SourceSilence ratchet / Starved hold / DropToTarget。
    const bool frontier_empty = u64_media && started_
        && content_head <= clock_.media_frames();
    const bool src_silence = source_silence_.load(std::memory_order_relaxed);
    const auto t_frames = static_cast<std::uint64_t>(
        current_target_slots_.load(std::memory_order_relaxed)) * frame_count_;
    const auto p_entry = clock_.media_frames();
    // 高水位判据改用速率环 bl_ewma（τ=75ms EWMA，stage 每拍
    // actuator_.update 后喂入），替代 raw BL——滤掉采集突发与 T 阶跃的 PI 滞后；
    // hold/ratchet 冻结、Reset 重播种为 T → 锁死/静默期不误火。1 拍滞后由 2 拍判据覆盖。
    // high_water_ms 仍 max(10ms, arrival_gap_p99)；持续≥2 拍 → DropToTarget。
    const auto high_water_ms = std::max(10.0, arrival_gap_p99_ms_.load(std::memory_order_relaxed));
    const auto target_ms = static_cast<double>(
        current_target_slots_.load(std::memory_order_relaxed)) * packet_ms();
    const bool high_water = u64_media && started_
        && bl_ewma_ms_.load(std::memory_order_relaxed) > target_ms + high_water_ms;
    high_water_beats_ = high_water ? high_water_beats_ + 1 : 0;

    bool hold_beat = false;
    bool ss_beat = false;   // SourceSilence ratchet 拍（P 声明前进，豁免 forward_jumps）
    bool drop_beat = false; // DropToTarget 拍（P 声明跳变，豁免 forward_jumps）
    // 每个 drop_beat 触发源都写 reason；前向重锚成立时在动作块内覆盖为
    // ForwardReanchor。优先级 oow > stuck > hold（Starved 支）。
    auto drop_reason = DropReason::None;
    if (frontier_empty && src_silence && source_clock_ != nullptr) {
        const auto sc = source_clock_->snapshot();
        // marker 丢失：>2×周期无 marker → 转 Starved（P 完全不动）。
        const bool marker_lost = now_ns != 0 && sc.marker_arrival_ns != 0
            && now_ns > sc.marker_arrival_ns
            && now_ns - sc.marker_arrival_ns > 2 * kSourceMarkerPeriodNs;
        if (marker_lost) {
            if (hold_frames_ < hold_cap_frames()) {
                hold_beat = true;
                hold_frames_ += complete_frames;
            } else {
                drop_beat = true; // hold 预算耗尽兜底
                drop_reason = DropReason::HoldTimeout;
            }
        } else {
            ss_beat = true;
            hold_frames_ = 0;
            // 末次 marker + 名义率外推：超 1 周期未到的 marker 用名义率补 S（两 marker 间
            // elapsed≤周期 → 不外推，P 不动）。v0 不引入时钟估计器。
            std::uint64_t s_est = sc.marker_media;
            if (now_ns != 0 && sc.marker_arrival_ns != 0 && now_ns > sc.marker_arrival_ns) {
                const auto elapsed = now_ns - sc.marker_arrival_ns;
                if (elapsed > kSourceMarkerPeriodNs) {
                    s_est += static_cast<std::uint64_t>(sample_rate_) * elapsed / 1'000'000'000ull;
                }
            }
            const std::uint64_t target = s_est >= t_frames ? s_est - t_frames : 0ull;
            if (target > p_entry) { // 单调只前进、不回拨（回拨会让已输出时间线倒流）
                const auto k = target / frame_count_;
                store_->reanchor_play_floor_to(k); // floor 同步
                clock_.jump_to_media(target, k);   // ratchet 非时间线断裂：不 bump epoch
                current_slot_valid_ = false;       // m 由恢复后 load_next_slot 喂真实值
                real_slot_history_pending_ = false;
            }
        }
    } else if (frontier_empty && !src_silence) {
        // Starved 几何（无 marker）：卡死/OOW/hold 超时 → DropToTarget；瞬时 dip → hold。
        const bool oow = consecutive_out_of_window_.load(std::memory_order_relaxed) != 0;
        const bool stuck = late_fraction_pct_.load(std::memory_order_relaxed) > 50
            && fill_growing_.load(std::memory_order_relaxed);
        if (oow || stuck || hold_frames_ >= hold_cap_frames()) {
            drop_beat = true; // 退出改 DropToTarget（不 legacy 自由前进）
            drop_reason = oow ? DropReason::StarvedOow
                : stuck ? DropReason::StarvedStuck
                        : DropReason::HoldTimeout;
        } else {
            hold_beat = true;
            hold_frames_ += complete_frames;
        }
    } else if (high_water_beats_ >= 2) {
        drop_beat = true; // 高水位积压 → DropToTarget
        drop_reason = DropReason::HighWater;
    } else {
        hold_frames_ = 0; // 有内容/源静默无观测器/prefill：下次饥饿是新 episode
    }
    bool concealed_hole = false;
    fast_start_ = false;
    result.drop_frames = 0;
    result.fast_start = false;

    // DropToTarget 动作：正常支 P=clamp(H−T, first_available_media, H)，
    // 永远减 T 不落 H；可用内容<T 落最早可用 + fast_start。floor 推 P 槽、清槽淡入、计 drop。
    // frontier 抽干且 A 不可达（A−H > 前向余量 (cap−T)×F）时
    // 前向重锚 P=A−T，绕过 H clamp（锁死时 A−T>H，旧 clamp 会把前向重锚压回 H 归零），
    // re-prefill（started_=false，不 fast_start）打破"H 冻结→OOW 自激"。
    if (drop_beat) {
        hold_frames_ = 0;
        const auto t_slots = current_target_slots_.load(std::memory_order_relaxed);
        const auto a_frames = last_seen_extended_.load(std::memory_order_relaxed) * frame_count_;
        // 加法防下溢：不先做 A_frames−H。frontier_empty 已含 u64 && started_。
        const bool forward = frontier_empty && t_slots < capacity_slots_
            && a_frames > content_head + (capacity_slots_ - t_slots) * frame_count_;
        std::uint64_t p_target = forward
            ? (a_frames >= t_frames ? a_frames - t_frames : 0ull)
            : (content_head >= t_frames ? content_head - t_frames : 0ull);
        const auto fam = store_->first_available_media();
        if (fam && p_target < *fam) {
            p_target = *fam; // clamp 到最早可用（只上抬；锁死期 store 空 → 不 clamp）
        }
        if (!forward && p_target > content_head) {
            p_target = content_head; // 仅非 forward 保留 H clamp（forward 必须绕过）
        }
        if (forward) {
            drop_reason = DropReason::ForwardReanchor; // 覆盖触发源初值
            forward_reanchor_count_.fetch_add(1, std::memory_order_relaxed);
        }
        // target trace：把这次硬动作的现场发布给诊断线程（低频，仅 drop 拍写原子）。
        // lead 取**动作前**的 BL（H−P），槽值向上取整，与 po.lead 同口径：
        // 它回答"动作为什么发生/是什么水位触发的"，不是落点后的 depth。
        {
            const auto lead_before_frames = content_head > p_entry ? content_head - p_entry : 0ull;
            last_drop_target_slots_.store(t_slots, std::memory_order_relaxed);
            last_drop_target_gen_.store(target_generation_.load(std::memory_order_relaxed),
                std::memory_order_relaxed);
            last_drop_lead_slots_.store(static_cast<std::uint32_t>(
                    (lead_before_frames + frame_count_ - 1) / frame_count_),
                std::memory_order_relaxed);
        }
        const auto k = p_target / frame_count_;
        store_->reanchor_play_floor_to(k);
        clock_.reanchor_to_media(p_target, k); // 真跳变（丢音频）：epoch++
        current_slot_valid_ = false;
        current_slot_arrival_ns_ = 0;
        real_slot_history_pending_ = false;
        continuity_pending_ = true;
        std::fill(last_samples_.begin(), last_samples_.end(), 0.0f);
        const auto depth = content_head > p_target ? content_head - p_target : 0ull;
        // forward：re-prefill 不 fast_start（下一拍 ready 要求 BL≥T，新包到达后
        // 走 !started_ 的 P=H_new−T 开播）；正常支保持"drop 后立即播"。
        fast_start_ = !forward && depth < t_frames;
        const auto jumped = p_target > p_entry ? p_target - p_entry : p_entry - p_target;
        drop_events_.fetch_add(1, std::memory_order_relaxed);
        drop_frames_.fetch_add(jumped, std::memory_order_relaxed);
        result.drop_frames = jumped;
        result.fast_start = fast_start_;
        consecutive_out_of_window_.store(0, std::memory_order_relaxed);
        reset_conceal_state(true);
        last_drop_reason_.store(static_cast<std::uint8_t>(drop_reason),
            std::memory_order_relaxed);
        if (forward) {
            started_ = false; // re-prefill：等够 T 再开播，避免落点深度 0 连续 underrun
        }
#if AQUA_CLIENT_RT_DEBUG_LOG
        log_debug_fmt(
            "event=playout.drop reason={} content_head_frames={} play_entry_frames={} "
            "first_available_frame={} play_target_frames={} arrival_head_frames={} "
            "target_frames={} epoch={}",
            playout_drop_reason_name(drop_reason), content_head, p_entry,
            fam ? static_cast<std::int64_t>(*fam) : -1, p_target, a_frames, t_frames,
            clock_.epoch());
#endif
    }

    std::uint32_t produced = 0;
    if (hold_beat || ss_beat || drop_beat) {
        // hold（P 冻结）/ss（ratchet 前进）/drop（跳变落点）：本拍不 pull、不推进解码器，
        // 输出静音淡入；drop 落点 P 本拍可观测，下一拍 Content 从落点开播（fast_start）。
        result.silence_frames = fill_silence(output, complete_frames);
        produced = complete_frames;
        current_slot_valid_ = false;
        real_slot_history_pending_ = false;
        continuity_pending_ = true;
        std::fill(last_samples_.begin(), last_samples_.end(), 0.0f);
    }
    while (!hold_beat && !ss_beat && !drop_beat && produced < complete_frames) {
        // 需要新包：当前包无效，或 P 已到/越当前包尾（m+F）。
        if (!current_slot_valid_
            || clock_.media_frames() >= clock_.packet_start() + frame_count_) {
            const auto kind = load_next_slot();
            apply_slot_continuity(kind);
            switch (kind) {
            case SlotKind::Missing:
                ++result.missing_slots;
                break;
            case SlotKind::Plc:
                // 子集语义：missing 是事实（到播放头没有包），PLC 只是其中被顶替的部分。
                ++result.missing_slots;
                ++result.plc_slots;
                plc_slots_.fetch_add(1, std::memory_order_relaxed);
                break;
            case SlotKind::Fill:
                ++result.missing_slots;
                ++result.fill_slots;
                fill_slots_.fetch_add(1, std::memory_order_relaxed);
                break;
            case SlotKind::Valid:
            case SlotKind::WrongSize:
                break;
            }
        }

        // 亚槽洞已补到真实包精确起点 m：此时才结束洞的 conceal episode、把真实槽
        // 推进历史，并做恢复 crossfade。放在取包之后、写真实样本之前，保证洞的
        // 模板只含洞前历史，恢复 splice 用的也是洞的实际末样本。
        if (real_slot_history_pending_
            && clock_.media_frames() >= clock_.packet_start()) {
            finalize_deferred_real_slot();
        }

        const std::uint64_t P = clock_.media_frames();
        const std::uint64_t m = clock_.packet_start();
        auto* dst = output.data() + static_cast<std::size_t>(produced) * frame_bytes_;

        // Missing 长洞精确跳：到下一已知包洞长 > cap → 静音跳到 P=m_next−T（深度 T），
        // 不逐槽掩盖。m_next 用 first_available_media 真值（不用 m+=F 猜测）；store 空
        // （nullopt）不跳，走 no_content 有界静音。跳后 P/k 与 floor 由后续 pull 对齐。
        if (current_slot_kind_ == SlotKind::Missing && !current_slot_valid_) {
            if (const auto m_next = store_->first_available_media(); m_next && *m_next > P) {
                const auto cap_frames = static_cast<std::uint64_t>(
                    policy_.config().max_plc_slots(packet_ms())) * frame_count_;
                if (*m_next - P > cap_frames) {
                    const auto target_frames = static_cast<std::uint64_t>(
                        current_target_slots_.load(std::memory_order_relaxed)) * frame_count_;
                    const auto jump_to = *m_next >= target_frames ? *m_next - target_frames : P;
                    if (jump_to > P) {
                        const auto n = static_cast<std::uint32_t>(
                            std::min<std::uint64_t>(jump_to - P, complete_frames - produced));
                        std::memset(dst, silence_byte_value(silence_byte_),
                            static_cast<std::size_t>(n) * frame_bytes_);
                        result.silence_frames += n;
                        produced += n;
                        const auto newP = P + n;
                        // 当前 Missing 槽已在上面 switch 计数；长洞这次实际输出静音
                        // 可能跨多个槽，只补计其余槽，避免把首槽重复计入。落点之后
                        // 若仍是 Missing，由后续 load_next_slot 按原语义单独计数。
                        const auto first_slot = P / frame_count_;
                        const auto last_slot = (newP - 1) / frame_count_;
                        const auto slots_touched = last_slot - first_slot + 1;
                        result.missing_slots += static_cast<std::uint32_t>(slots_touched - 1);
                        clock_.jump_to_media(newP, newP / frame_count_);
                        current_slot_valid_ = false;
                        continue;
                    }
                }
            }
        }

        // 亚槽洞 [P, m)：P 在包精确起点之前（源亚槽跳变余数）。先出洞，P 推进到 m
        // 再拷包内容。对齐流 m=k×F、P 从 m 起，此分支不触发（与旧的槽量化路径一致）。
        if (P < m) {
            concealed_hole = true; // Content 子态 Conceal：已知洞 P<m 且 H>P
            const auto hole = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(m - P, complete_frames - produced));
            // 槽当量计数：洞触及的网格槽数（亚槽洞通常 1 槽），兼容 conceal 槽口径。
            const std::uint64_t first_slot = P / frame_count_;
            const std::uint64_t last_slot = (m - 1) / frame_count_;
            const auto slots_touched = static_cast<std::uint32_t>(last_slot - first_slot + 1);
            // 分类（exact media）：源静默标志 / P 在恢复包精确起点之前 → 源断档（静音）；
            // 否则网络丢包（fill/PLC）。gap_until_media 含亚槽余数（槽×F 会漏判槽内洞）。
            const auto gap_until_media = source_gap_until_media_.load(std::memory_order_relaxed);
            const bool is_source = source_silence_.load(std::memory_order_relaxed)
                || (gap_until_media != 0 && P < gap_until_media);
            std::span<std::byte> dst_span(dst, static_cast<std::size_t>(hole) * frame_bytes_);
            if (is_source) {
                std::memset(dst, silence_byte_value(silence_byte_), dst_span.size());
                result.silence_frames += hole;
                conceal_source_slots_.fetch_add(slots_touched, std::memory_order_relaxed);
                reset_conceal_state(true);
            } else if (decoder_ == nullptr && pcm_conceal_configured() && concealer_
                && concealer_->can_render()) {
                // 网络丢包 PCM：与槽级 Missing 同一个 PcmConcealer，按帧写 dst；
                // 洞结束后再对真实包开头做恢复 crossfade（不破坏 current_slot_ 原值）。
                std::uint32_t concealed = 0;
                while (concealed < hole) {
                    const auto chunk = std::min(hole - concealed, frame_count_);
                    [[maybe_unused]] const bool first = conceal_mode_ == ConcealMode::None;
                    const auto rendered = render_pcm_conceal(chunk);
                    if (rendered == 0) {
                        break;
                    }
                    auto* chunk_dst = dst + static_cast<std::size_t>(concealed) * frame_bytes_;
                    std::span<std::byte> chunk_span(
                        chunk_dst, static_cast<std::size_t>(chunk) * frame_bytes_);
                    write_pcm_conceal(chunk_span, chunk, rendered);
                    concealed += rendered;
#if AQUA_CLIENT_RT_DEBUG_LOG
                    if (first) {
                        log_debug_fmt(
                            "event=playout.conceal_start expected_slots={} mode=pcm_conceal "
                            "hole_frames={} cap_ms={:.3f} cap_frames={}",
                            clock_.sequence(), hole, policy_.config().pcm_fill_ms,
                            pcm_conceal_cap_frames());
                    }
#endif
                    if (rendered < chunk) {
                        break; // cap 用尽：本洞剩余部分静音
                    }
                }
                if (concealed != 0) {
                    if (concealed < hole) {
                        std::memset(dst + static_cast<std::size_t>(concealed) * frame_bytes_,
                            silence_byte_value(silence_byte_),
                            static_cast<std::size_t>(hole - concealed) * frame_bytes_);
                        result.silence_frames += hole - concealed;
                    }
                    conceal_loss_slots_.fetch_add(slots_touched, std::memory_order_relaxed);
                    fill_slots_.fetch_add(slots_touched, std::memory_order_relaxed);
                    result.fill_slots += slots_touched;
                    hole_recovery_pending_ = true;
                    const bool trailing_silence = concealed < hole;
                    for (std::uint32_t ch = 0; ch < channels_; ++ch) {
                        hole_recovery_last_[ch] = trailing_silence
                            ? 0.0f
                            : concealer_->last_output(ch);
                    }
                } else {
                    std::memset(dst, silence_byte_value(silence_byte_), dst_span.size());
                    result.silence_frames += hole;
                    conceal_loss_slots_.fetch_add(slots_touched, std::memory_order_relaxed);
                }
            } else if (decoder_ != nullptr) {
                // Opus 亚槽洞 PLC：外推 F 帧取洞帧（hole>F 分多次 PLC，每次 continue）。
                const auto n = std::min(hole, frame_count_);
                const auto cap_frames = opus_plc_cap_frames();
                if (policy_.config().concealment && cap_frames != 0
                    && concealed_frames_ + n <= cap_frames) {
                    const auto plc = decoder_->decode_plc(frame_count_);
                    if (plc.size() == slot_bytes_) {
                        std::memcpy(dst, plc.data(),
                            static_cast<std::size_t>(n) * frame_bytes_);
                        const auto touched = static_cast<std::uint32_t>(
                            (P + n - 1) / frame_count_ - P / frame_count_ + 1);
                        concealed_frames_ += n;
                        conceal_mode_ = ConcealMode::Opus;
                        conceal_loss_slots_.fetch_add(touched, std::memory_order_relaxed);
                        plc_slots_.fetch_add(touched, std::memory_order_relaxed);
                        result.plc_slots += touched;
                        result.missing_slots += touched;
                        if (real_slot_history_pending_) {
                            // 洞的真实末样本（PLC 帧尾），供 P==m 的恢复 crossfade。
                            const auto* last_frame
                                = dst + static_cast<std::size_t>(n - 1) * frame_bytes_;
                            const std::span<const std::byte> frame(last_frame, frame_bytes_);
                            for (std::uint32_t ch = 0; ch < channels_; ++ch) {
                                hole_recovery_last_[ch] = sample_at(frame, ch);
                            }
                        }
                        produced += n;
                        (void)clock_.advance(n);
                        continue;
                    }
                    plc_fail_slots_.fetch_add(1, std::memory_order_relaxed);
                    reset_conceal_state(true);
                }
                std::memset(dst, silence_byte_value(silence_byte_), dst_span.size());
                result.silence_frames += hole;
                conceal_loss_slots_.fetch_add(slots_touched, std::memory_order_relaxed);
            } else {
                // 网络丢包无 fill/无 PLC（关闭或超 cap）：静音 + conceal_loss。
                std::memset(dst, silence_byte_value(silence_byte_), dst_span.size());
                result.silence_frames += hole;
                conceal_loss_slots_.fetch_add(slots_touched, std::memory_order_relaxed);
            }
            result.missing_slots += slots_touched;
            produced += hole;
            // 洞的实际末样本（PCM fill / 静音 0 / 失败静音）——deferred Valid 包在
            // P==m 的恢复 crossfade 只能从这里出发，不能再用槽级 last_samples_。
            if (real_slot_history_pending_) {
                const auto* last_frame
                    = dst + static_cast<std::size_t>(hole - 1) * frame_bytes_;
                const std::span<const std::byte> frame(last_frame, frame_bytes_);
                for (std::uint32_t ch = 0; ch < channels_; ++ch) {
                    hole_recovery_last_[ch] = sample_at(frame, ch);
                }
            }
            (void)clock_.advance(hole); // P→m，不跨包尾
            if (!real_slot_history_pending_ && clock_.media_frames() == m
                && hole_recovery_pending_) {
                apply_hole_recovery_splice();
            }
            continue;
        }

        // m ≤ P < m+F：从包内偏移 P−m 帧拷（不再整槽拷）。
        const auto remaining = clock_.frames_remaining_in_packet();
        const auto want = std::min<std::uint32_t>(complete_frames - produced, remaining);
        if (want == 0) {
            break;
        }
        if (current_slot_valid_) {
            const auto src_offset = static_cast<std::size_t>(P - m) * frame_bytes_;
            auto copied = want;
            if (current_slot_kind_ == SlotKind::Fill
                && current_slot_conceal_frames_ < frame_count_) {
                // cap 可能落在槽中间：槽尾是数字静音，按 silence 记账（不是内容）。
                const auto offset = static_cast<std::uint32_t>(P - m);
                const auto concealed_left = offset < current_slot_conceal_frames_
                    ? current_slot_conceal_frames_ - offset
                    : 0u;
                copied = std::min(want, concealed_left);
            }
            if (copied != 0) {
                std::memcpy(dst, current_slot_.data() + src_offset,
                    static_cast<std::size_t>(copied) * frame_bytes_);
            }
            if (copied != want) {
                std::memset(dst + static_cast<std::size_t>(copied) * frame_bytes_,
                    silence_byte_value(silence_byte_),
                    static_cast<std::size_t>(want - copied) * frame_bytes_);
                result.silence_frames += want - copied;
            }
            if (result.play_age_ns == 0 && now_ns != 0 && current_slot_arrival_ns_ != 0
                && now_ns > current_slot_arrival_ns_) {
                result.play_age_ns = now_ns - current_slot_arrival_ns_;
            }
        }
        else {
            std::memset(dst, silence_byte_value(silence_byte_),
                static_cast<std::size_t>(want) * frame_bytes_);
            result.silence_frames += want;
        }
        produced += want;
        if (clock_.advance(want) != 0) {
            current_slot_valid_ = false;
        }
    }

    result.frames_filled = produced;
    if (static_cast<std::size_t>(produced) * frame_bytes_ < output.size()) {
        const auto tail = output.size() - static_cast<std::size_t>(produced) * frame_bytes_;
        std::memset(output.data() + static_cast<std::size_t>(produced) * frame_bytes_,
            silence_byte_value(silence_byte_), tail);
    }

    // 稳态前推检测：本拍播放头前进的**帧数**必须恰好等于它交付的帧数。
    // 用帧总数而不是槽数比较，否则部分槽的 pull 会跨过槽边界而被误报。
    // hold（P 不动）/SourceSilence ratchet/DropToTarget（P 声明前进/跳变）拍
    // 交付静音或跳变后内容，判据豁免。
    if (!started_now && !hold_beat && !ss_beat && !drop_beat) {
        const auto frames_after = clock_.media_frames();
        if (frames_after - media_before != produced) {
            forward_jumps_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // 本拍 Recover 状态分类（DropToTarget 跳变优先；SourceSilence ratchet；
    // Starved 含 marker 丢失转 hold；Conceal 是 Content 子态）。
    if (drop_beat) {
        state_ = PlayoutState::DropToTarget;
    } else if (ss_beat) {
        state_ = PlayoutState::SourceSilence;
    } else if (hold_beat) {
        state_ = PlayoutState::Starved;
    } else if (concealed_hole) {
        state_ = PlayoutState::Conceal;
    } else {
        state_ = PlayoutState::Content;
    }
    result.state = state_;

    // 口径与播放窗口对齐：lead_slots = highest - playhead + 1，即"已缓冲的槽数"。
    // 未锚定时为 0。这条差一槽曾让 store 与播放窗口的每次对比都系统性偏一槽（3.58 ms）。
    // lead 以**帧**为真值：(highest + 1) * F - media_frames()。
    // 减掉槽内偏移，lead_ms 才有亚包分辨率——速率环死区 3 ms，槽化会喂进比死区还粗的信号。
    // lead = 最高已接受序号那一整包的末尾 - 播放头的媒体位置。
    // **必须先判大小再相减**：started_ 之后缺包槽照样推进时钟，播放头越过 highest
    // 是常态；直接做 uint64 减法会下溢成 ~1.8e19，经 /F 与 uint32 截断变成 1e9 量级
    // 的随机 lead，速率环被喂进 3.8e17 ms 的误差、ratio 直接顶到限幅。
    // 抽干时 lead 就是 0，不是回绕。
    if (!clock_.seeded()) {
        result.lead_frames = 0;
    }
    else {
        // exact BL = H − P（u64 H=media_frontier+F 亚槽；u16 H=(highest+1)×F
        // 与旧槽口径等价）。卡死检测的 starving/late_burst/fraction 读此值，随 exact 量纲。
        const std::uint64_t media = clock_.media_frames();
        result.lead_frames = content_head > media ? content_head - media : 0;
    }
    // 槽值只作派生显示：先向上取整，再饱和到 uint32。
    result.lead_slots = result.lead_frames == 0
        ? 0u
        : static_cast<std::uint32_t>(std::min<std::uint64_t>(
              (result.lead_frames + frame_count_ - 1) / frame_count_,
              std::numeric_limits<std::uint32_t>::max()));
    published_lead_slots_.store(result.lead_slots, std::memory_order_relaxed);
    published_lead_frames_.store(result.lead_frames, std::memory_order_relaxed);

    // 开播深度以帧为准，槽值由帧派生（ceil），与稳态 lead 同口径。
    result.start_lead_frames = start_lead_frames_.load(std::memory_order_relaxed);
    result.start_skip_frames = start_skip_frames_.load(std::memory_order_relaxed);
    result.start_lead_slots = result.start_lead_frames == 0
        ? 0u
        : static_cast<std::uint32_t>(
              (result.start_lead_frames + frame_count_ - 1) / frame_count_);
    result.start_skip_slots = result.start_skip_frames == 0
        ? 0u
        : static_cast<std::uint32_t>(
              (result.start_skip_frames + frame_count_ - 1) / frame_count_);
    // lead 分布：1 ms 一桶。桶号用帧换算（lead_frames × packet_ms / F），
    // 不用"槽数 × packet_ms"——后者把亚包精度扔掉了，而亚包精度正是速率环
    // 死区（3 ms）能工作的前提。
    {
        const double lead_ms = result.lead_frames == 0
            ? 0.0
            : static_cast<double>(result.lead_frames) * packet_ms() / static_cast<double>(frame_count_);
        const auto bucket = static_cast<std::size_t>(
            std::min<std::uint64_t>(static_cast<std::uint64_t>(std::llround(lead_ms)),
                static_cast<std::uint64_t>(kLeadBuckets - 1)));
        lead_hist_[bucket].fetch_add(1, std::memory_order_relaxed);
        lead_samples_.fetch_add(1, std::memory_order_relaxed);
        const auto initial_slots = policy_.config().initial_target_slots(packet_ms());
        const double initial_target_ms = static_cast<double>(initial_slots) * packet_ms();
        if (initial_slots != 0 && lead_ms > 2.0 * initial_target_ms) {
            lead_over_double_target_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    published_play_sequence_.store(clock_.sequence(), std::memory_order_relaxed);
    published_epoch_.store(clock_.epoch(), std::memory_order_relaxed);
    published_seeded_.store(clock_.seeded(), std::memory_order_relaxed);
    published_state_.store(static_cast<std::uint8_t>(state_), std::memory_order_relaxed);
    return result;
}

PlayoutController::LeadStats PlayoutController::take_lead_stats() noexcept
{
    LeadStats stats;
    stats.samples = lead_samples_.exchange(0, std::memory_order_relaxed);
    stats.over_double_target = lead_over_double_target_.exchange(0, std::memory_order_relaxed);
    std::array<std::uint32_t, kLeadBuckets> histogram { };
    for (std::size_t i = 0; i < kLeadBuckets; ++i) {
        histogram[i] = lead_hist_[i].exchange(0, std::memory_order_relaxed);
    }
    if (stats.samples == 0) {
        return stats;
    }
    const auto percentile = [&](double q) {
        const auto scaled = std::ceil(static_cast<double>(stats.samples) * q);
        const auto target = static_cast<std::uint64_t>(scaled < 1.0 ? 1.0 : scaled);
        std::uint64_t cumulative = 0;
        for (std::size_t i = 0; i < kLeadBuckets; ++i) {
            cumulative += histogram[i];
            if (cumulative >= target) {
                return static_cast<double>(i);
            }
        }
        return static_cast<double>(kLeadBuckets - 1);
    };
    // 桶宽 1 ms，桶号即毫秒；溢出并入末桶（256 ms 封顶）。
    // p50_slots / p99_slots 是派生显示值（ms / packet_ms），既有读者无需改动。
    stats.p50_ms = percentile(0.50);
    stats.p99_ms = percentile(0.99);
    const auto pm = packet_ms();
    stats.p50_slots = pm > 0.0 ? stats.p50_ms / pm : 0.0;
    stats.p99_slots = pm > 0.0 ? stats.p99_ms / pm : 0.0;
    return stats;
}

void PlayoutController::reset() noexcept
{
    // 调用方保证双方静止（新会话、换流）。
    // store_->reset() 会清 has_u64_media()（新会话动态重判），但 reset 重播种发生
    // 在同一会话边界内：手工下限是否适用沿用**重置前**的会话类型，u64 会话不会
    // 因为清标志而在 reset 时丢掉 floor；u16 会话则继续冻结。
    const bool u64_session_before_reset = has_u64_media();
    store_->reset();
    clock_.clear();
    clock_.reset_epoch();
    started_ = false;
    state_ = PlayoutState::Prebuffer;
    hold_frames_ = 0;
    // Resync 跟踪重置（resync_events_ 是累计计数，不随 reset 清）。
    resync_pending_.store(false, std::memory_order_relaxed);
    have_generation_ = false;
    last_generation_ = 0;
    current_slot_valid_ = false;
    current_slot_arrival_ns_ = 0;
    real_slot_history_pending_ = false;
    pending_reanchor_ = false;
    // 冷却按墙钟：0 = 从未重锚，第一枪总是允许。
    last_reanchor_ns_ = 0;
    {
        // 新会话的 target 重播种是**实际变更**（旧 T 不属于新流）：代次同样 +1，
        // 保证"gen 不变 ⇒ T 不变"这条 trace 不变量在 reset 边界也成立。reset 在
        // 控制线程且双方静止，不产生 RT 日志。
        const auto reseeded = startup_target_slots(u64_session_before_reset);
        const auto previous = current_target_slots_.load(std::memory_order_relaxed);
        current_target_slots_.store(reseeded, std::memory_order_relaxed);
        if (reseeded != previous) {
            target_generation_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // 硬动作现场属于会话：新会话清零（不是撤销历史；历史已在日志/快照里）。
    last_drop_target_slots_.store(0, std::memory_order_relaxed);
    last_drop_target_gen_.store(0, std::memory_order_relaxed);
    last_drop_lead_slots_.store(0, std::memory_order_relaxed);
    has_first_accepted_.store(false, std::memory_order_relaxed);
    first_accepted_.store(0, std::memory_order_relaxed);
    // "下限被忽略"的告警是**每会话**一次：不清的话，同一次 controller 生命周期内
    // 第二个 u16 会话永远不会再记录它（日志状态泄漏到下一会话）。
    floor_target_ignored_logged_.store(false, std::memory_order_relaxed);
    producer_highest_.store(0, std::memory_order_relaxed);
    consecutive_out_of_window_.store(0, std::memory_order_relaxed);
    consecutive_late_.store(0, std::memory_order_relaxed);
    rejected_late_.store(0, std::memory_order_relaxed);
    rejected_out_of_window_.store(0, std::memory_order_relaxed);
    reanchor_request_.store(0, std::memory_order_relaxed);
    reanchor_target_.store(0, std::memory_order_relaxed);
    dropped_reanchor_requests_.store(0, std::memory_order_relaxed);
    reanchor_suppressed_.store(0, std::memory_order_relaxed);
    reanchor_count_.store(0, std::memory_order_relaxed);
    last_reanchor_reason_.store(0, std::memory_order_relaxed);
    source_gap_until_seq_.store(0, std::memory_order_relaxed);
    source_gap_until_media_.store(0, std::memory_order_relaxed);
    source_silence_.store(false, std::memory_order_relaxed);
    late_deficit_ = 0;
    late_rate_reanchor_ns_ = 0;
    late_win_head_ = 0;
    late_win_count_ = 0;
    late_win_lates_ = 0;
    reanchor_deficit_posts_.store(0, std::memory_order_relaxed);
    reanchor_consecutive_posts_.store(0, std::memory_order_relaxed);
    reanchor_fraction_posts_.store(0, std::memory_order_relaxed);
    reanchor_suppressed_cooldown_.store(0, std::memory_order_relaxed);
    reanchor_suppressed_gate_.store(0, std::memory_order_relaxed);
    conceal_source_slots_.store(0, std::memory_order_relaxed);
    conceal_loss_slots_.store(0, std::memory_order_relaxed);
    // 高水位快照 / 前向重锚触发源与计数随会话重置（forward_reanchors 是会话内
    // 累计，与 drop_events 同生命周期；test 钩子不清——由测试显式 set 0 关闭）。
    bl_ewma_ms_.store(0.0, std::memory_order_relaxed);
    last_drop_reason_.store(0, std::memory_order_relaxed);
    forward_reanchor_count_.store(0, std::memory_order_relaxed);
    reset_conceal_state(true);
    continuity_pending_ = false;
    std::fill(last_samples_.begin(), last_samples_.end(), 0.0f);
    start_lead_frames_.store(0, std::memory_order_relaxed);
    start_skip_frames_.store(0, std::memory_order_relaxed);
    forward_jumps_.store(0, std::memory_order_relaxed);
    drop_events_.store(0, std::memory_order_relaxed);
    drop_frames_.store(0, std::memory_order_relaxed);
    high_water_beats_ = 0;
    fast_start_ = false;
    late_fraction_pct_.store(0, std::memory_order_relaxed);
    fill_growing_.store(false, std::memory_order_relaxed);
    lead_samples_.store(0, std::memory_order_relaxed);
    lead_over_double_target_.store(0, std::memory_order_relaxed);
    plc_slots_.store(0, std::memory_order_relaxed);
    plc_fail_slots_.store(0, std::memory_order_relaxed);
    for (auto& bucket : lead_hist_) {
        bucket.store(0, std::memory_order_relaxed);
    }
    published_play_sequence_.store(0, std::memory_order_relaxed);
    published_epoch_.store(0, std::memory_order_relaxed);
    published_seeded_.store(false, std::memory_order_relaxed);
    published_state_.store(0, std::memory_order_relaxed);
    // resync 与锁死 reset 覆盖增补。双方静止契约下
    // push-strand / pull 独占字段可安全清。
    // 最高优先：last_seen_extended_（A，含被拒包）不清则新流低 frame_index + 旧流
    // 巨大 A → 前向重锚判据恒真 → 首拍伪 ForwardReanchor 锚到旧 A−T → 新包全 Late/OOW
    // （越窗自激形态，旧流残留地雷）。
    last_seen_extended_.store(0, std::memory_order_relaxed);
    // 旧到达节奏 P99 回"未建立"：pull 高水位退回 max(10ms, ·) 的 10ms 下限。
    arrival_gap_p99_ms_.store(-1.0, std::memory_order_relaxed);
    // 漂移地板诊断原子 + 降档门控票：新流从未收敛档重新收敛，不带旧流相位。
    drift_floor_ms_.store(0.0, std::memory_order_relaxed);
    drift_floor_converged_ = false;
    drift_floor_clean_votes_ = 0;
    // 5s 评估门相位清零：新流首个 update_target 立即评估，不被旧相位推迟最多 5s。
    // 事件评估的限速相位同样清零：新会话的首个超阈值 stall 必须立即能评估。
    last_target_eval_ns_ = 0;
    last_event_eval_ns_ = 0;
    target_rise_votes_ = 0;
    target_fall_votes_ = 0;
    // 控制律：frames control state + independent reserve reset with the
    // session. frames=0 is the explicit "no frames state belongs to this session"
    // invariant: the first u64 eval (see update_target's re-seed branch) must
    // rebuild frames from the freshly re-seeded published slot view, never from
    // the previous stream's cushion. reserve base/votes/ms cleared
    // so a new stream never inherits the old attack-bought margin (no ratchet).
    current_target_frames_ = 0;
    target_reserve_base_frames_ = 0;
    target_reserve_clean_votes_ = 0;
    target_reserve_ms_.store(0.0, std::memory_order_relaxed);
    // loss 基线清零（与 estimator 复位策略配套）：estimator 属
    // ClientRuntime（按流复位）。在其复位落地前，延续的累计 loss 会让新流首
    // eval 判"有新丢包"→ 未收敛档（fail-safe 方向）；基线每 eval 重写，次轮即自愈。
    target_eval_loss_events_ = 0;
    // published lead 与其余 published_* 对齐（reset 直调方的 stale 窗口）；
    // last_pull_ns_ 清 0 防 resync 空档后首拍误判断流（stream_restart_reanchor）、
    // EWMA 不吃空档样本。
    published_lead_frames_.store(0, std::memory_order_relaxed);
    published_lead_slots_.store(0, std::memory_order_relaxed);
    last_pull_ns_ = 0;
    // 有意保留：target_floor_ms_（端点几何，control 写）、
    // render_gap_threshold_ns_、pull_interval_ewma_ms_（设备节奏）、累计诊断
    // （resync_events_/target_changes_/stream_restart_reanchor_/render_gap_events_）、
    // test_forced_target_slots_（test 钩子由测试显式 set 0 关闭）。
}

void PlayoutController::service_resync() noexcept
{
    // 控制线程在 push/pull 双方静止后调用（runtime 在控制线程编排，
    // PushGate Quiesced + recv strand drain 保证 push 静止，playback stop join
    // pull）。reset 清状态→Prebuffer；generation 跟踪重置（下次 pull 重新锚定
    // 新流）；resync_events_ 累计（reset 不清它）。
    reset();
    have_generation_ = false;
    resync_pending_.store(false, std::memory_order_release);
    resync_events_.fetch_add(1, std::memory_order_relaxed);
}

} // namespace aqua::audio
