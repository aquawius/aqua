#include "aqua/audio/buffer/jitter_buffer.h"
#include "aqua/audio/buffer/buffer_config.h"

#include "aqua/logger/logger.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <numbers>

// Phase 2 concealment 增益用 Q15 定点：32768 = 1.0。RT 路径里避免对每个样本
// 做 double 乘法（淡出表构造期预填；能量系数每个掩盖 episode 只换算一次，
// 最终增益 = 表值 × 能量系数，仍是一次整数乘加）。
constexpr std::uint32_t kGainOneQ15 = 32768;
// JitterBuffer 实时路径调试统计开关：默认关闭。
// 这些 log_warn/log_debug 位于 pull()/decide() 实时线程内，spdlog 内部有锁，
// 开启会破坏实时契约；仅在离线排查水位/reanchor 行为时临时置 1。
#ifndef AQUA_CLIENT_RT_DEBUG_LOG
#define AQUA_CLIENT_RT_DEBUG_LOG 0
#endif
// JitterBuffer 控制面（producer / push strand）判定日志开关：默认关闭。
// push() 运行在网络 strand 上，不是 RT；这里的日志回答"为什么 reanchor /
// 为什么没 reanchor"。RT 侧日志（pull/decide/reanchor 应用）归上面那个宏。
// 点位全表见 aqua_core/doc/modules/observability.md。
#ifndef AQUA_CLIENT_JB_TARGET_CONTROL_DEBUG_LOG
#define AQUA_CLIENT_JB_TARGET_CONTROL_DEBUG_LOG 0
#endif

namespace aqua::audio {

namespace {

    // play_seq 的"未启动"哨兵；oldest_seq 的"尚无帧"哨兵。
    constexpr std::uint64_t kNoPlaySeq = std::numeric_limits<std::uint64_t>::max();
    constexpr std::uint64_t kNoOldestSeq = std::numeric_limits<std::uint64_t>::max();
    constexpr std::uint64_t kNoReanchorRequest = std::numeric_limits<std::uint64_t>::max();

    enum class SlotState : std::uint32_t {
        Empty = 0,
        Writing = 1,
        Ready = 2,
    };

    [[nodiscard]] std::uint32_t round_pct(double pct, std::uint32_t n) noexcept
    {
        const double v = pct * static_cast<double>(n);
        if (v >= static_cast<double>(n)) {
            return n;
        }
        if (v <= 0.0) {
            return 0;
        }
        return static_cast<std::uint32_t>(std::lround(v));
    }

} // namespace

// 槽头：state（原子发布）+ sequence（普通字段，可见性由 state 的 acquire/release 建立）。
struct JitterBuffer::SlotHeader {
    std::atomic<SlotState> state { SlotState::Empty };
    std::uint64_t sequence { 0 };
    // 到达时刻（单调时钟 ns）。producer 在 state 发布（release）之前写入，
    // consumer 在 acquire 之后读——与 payload 同一套顺序保证。
    std::uint64_t arrival_ns { 0 };
};

std::uint32_t default_warning_step(const WarningStepParams& p, std::uint32_t k) noexcept
{
    const std::uint32_t base = p.min_step == 0 ? 1u : p.min_step;
    const std::uint32_t cap = p.max_step == 0 ? base : p.max_step;

    // growth == 1 时步长永不增长：直接返回 base（避免下方的 O(k) 空转循环；
    // k 随 warning episode 单调增长，长期 warning 下每次 pull() 都要白跑 k/4 次乘法）。
    // 只精确匹配 1.0：growth < 1 虽被配置校验拒绝，但作为公开函数仍保留原逐次相乘语义。
    if (p.growth == 1.0) {
        return base < cap ? base : cap;
    }

    // Warning 区保持温和：连续 config::JB_WARNING_GROWTH_INTERVAL 次 warning
    // 评估才允许步长按 growth 增长一级。默认参数因此得到：1,1,1,1,2,2,2,2,3...
    // （30-slot 时上限通常为 3）。
    const std::uint32_t growth_levels = k == 0 ? 0u
                                               : (k - 1u) / config::JB_WARNING_GROWTH_INTERVAL;

    double step = static_cast<double>(base);
    for (std::uint32_t i = 0; i < growth_levels && step < static_cast<double>(cap); ++i) {
        step *= p.growth;
    }
    if (step >= static_cast<double>(cap)) {
        return cap;
    }
    const auto v = static_cast<std::uint32_t>(step);
    return v == 0 ? 1u : v;
}

namespace {

// 单次 correction 的 target 相对上限。
//
// 为什么需要：step_params_.max_step 以 **capacity** 为分母算出来（构造期一次），
// 但它真正要约束的量是"lead 到 target 的距离"，而那个量以 **target** 为单位。
// 自适应模式下 target 的范围是 ceil(cap/3)..floor(2cap/3)，局域网上它坐在地板
// （cap=30 时 target=3），于是 max(2, round(0.10×30)) = 3 = target 的 100%
// ——一次 DROP 就能把整条水位抽干，而落地时只有 64 帧（1.33ms）的 splice 淡化，
// 也就是十几毫秒的不连续里绝大部分是裸跳（可闻）。
//
// 这里给 correction 加一层"最多吃掉一半 target"的相对封顶：高 target 区间
// （固定模式 / 大缓冲）max_step 仍然先绑定，行为逐值不变；只有低 target 区间
// ——也就是 max_step 相对 target 失控的那个区间——才真正起作用。
// 容量解析：capacity_ms > 0 时按毫秒换算（跨 codec 一致），否则用槽值。
// 换算结果夹到 [JB_MIN_CAPACITY_SLOTS, JB_MAX_CAPACITY_SLOTS]。
[[nodiscard]] std::uint32_t resolve_capacity_slots(const JitterBufferConfig& config) noexcept
{
    if (config.capacity_ms <= 0.0) {
        return config.capacity_slots;
    }
    const auto converted = config::slots_for_ms(config.capacity_ms, config.frame_count,
        config.format.sample_rate);
    if (converted == 0) {
        return config.capacity_slots; // 采样率未知：退回槽口径
    }
    return std::clamp(converted, config::JB_MIN_CAPACITY_SLOTS, config::JB_MAX_CAPACITY_SLOTS);
}

std::uint32_t cap_step_by_target(std::uint32_t step, std::uint32_t target) noexcept
{
    const std::uint32_t relative_cap = std::max<std::uint32_t>(1u, target / 2u);
    return step > relative_cap ? relative_cap : step;
}

} // namespace

namespace {

    [[nodiscard]] bool config_is_valid(const JitterBufferConfig& c) noexcept
    {
        if (c.capacity_slots < config::JB_MIN_CAPACITY_SLOTS || c.frame_count == 0) {
            return false;
        }
        if (!c.format.is_valid()) {
            return false;
        }
        const std::size_t frame_bytes = c.format.frame_bytes();
        if (frame_bytes == 0) {
            return false;
        }
        const std::size_t slot_bytes = static_cast<std::size_t>(c.frame_count) * frame_bytes;
        if (slot_bytes == 0 || slot_bytes > std::numeric_limits<std::size_t>::max() / c.capacity_slots) {
            return false;
        }
        // 最小容量为 4 个 slot，避免整数水位量化后 warning 区间塌缩为 0 slot。
        // 阈值严格有序且落在 (0,1]。startup_level 独立于稳态阈值序，仅要求
        // 落在 (0,1]（pre-roll 水位可自由调节，不受稳态区间约束）。
        if (!(c.warning_low > 0.0
                && c.warning_low < c.normal_low
                && c.normal_low < c.target
                && c.target < c.normal_high
                && c.normal_high < c.warning_high
                && c.warning_high <= 1.0)) {
            return false;
        }
        if (!(c.startup_level > 0.0 && c.startup_level <= 1.0)) {
            return false;
        }
        // 步长参数：min_step 必须 > 0；growth 必须 >= 1.0（<1 会让步长越调越小、不递增）。
        // 若显式指定 max_step，则必须覆盖 min_step，否则配置语义自相矛盾。
        return c.step.min_step > 0 && c.step.growth >= 1.0
            && (c.step.max_step == 0 || c.step.max_step >= c.step.min_step);
    }

} // namespace

void apply_adaptive_bands(JitterBufferConfig& cfg, std::uint32_t capacity_slots,
    std::uint32_t target_slots) noexcept
{
    constexpr double kLegacyTarget = config::JB_TARGET_RATIO;
    const double capacity = static_cast<double>(capacity_slots);
    // capacity == 0 在 JB create 处就被拒（本函数只在 create 之前用），
    // 这里仍防一手除零：退化成固定模式的口径。
    const double target_ratio = capacity > 0.0
        ? std::min(static_cast<double>(target_slots) / capacity, kLegacyTarget)
        : kLegacyTarget;
    const double scale = target_ratio / kLegacyTarget; // (0,1]：warning_high 恒 <= 0.9
    cfg.target = target_ratio;
    cfg.warning_low = config::JB_WARNING_LOW_RATIO * scale;
    cfg.normal_low = config::JB_NORMAL_LOW_RATIO * scale;
    cfg.normal_high = config::JB_NORMAL_HIGH_RATIO * scale;
    cfg.warning_high = config::JB_WARNING_HIGH_RATIO * scale;
    // 启动水位：max(硬下限, 起步 target) slots，但不高于 target。低于 target 的
    // 启动水位会让锚定后的 lead 立刻落进 normal 区以下触发 FILL（静音等待），
    // 等于把启动延迟换成静音——不如直接按 target 起步。
    const std::uint32_t startup_slots = std::max<std::uint32_t>(
        config::JB_ADAPTIVE_STARTUP_MIN_SLOTS, target_slots);
    cfg.startup_level = capacity > 0.0
        ? std::min(static_cast<double>(startup_slots) / capacity, target_ratio)
        : target_ratio;
}

JitterBuffer::JitterBuffer(const JitterBufferConfig& config)
    : capacity_(resolve_capacity_slots(config))
    , frame_count_(config.frame_count)
    , frame_bytes_(config.format.frame_bytes())
    , silence_byte_(config.format.silence_byte())
    , slot_bytes_(static_cast<std::size_t>(config.frame_count) * config.format.frame_bytes())
    , capacity_bytes_(static_cast<std::size_t>(capacity_) * slot_bytes_)
    , slots_(std::make_unique<SlotHeader[]>(capacity_))
    , storage_(capacity_bytes_)
    , play_seq_(kNoPlaySeq)
    , highest_seq_(0)
    , oldest_seq_(kNoOldestSeq)
    , used_slots_(0)
    , reanchor_request_seq_(kNoReanchorRequest)
    , reanchor_count_(0)
    , reanchor_sanity_rejections_(0)
    , last_reanchor_sequence_(kNoReanchorRequest)
    , step_params_(config.step)
    , step_fn_(config.step_fn ? config.step_fn : &default_warning_step)
    , rate_control_active_(config.rate_control_active)
    , defer_step_corrections_(config.defer_step_corrections)
{
    if (step_params_.max_step == 0) {
        const auto auto_max = std::max<std::uint32_t>(
            config::JB_WARNING_STEP_AUTO_MIN_SLOTS,
            round_pct(config::JB_WARNING_STEP_AUTO_FRACTION, capacity_));
        step_params_.max_step = auto_max;
    }
    startup_slots_ = std::max<std::uint32_t>(1, round_pct(config.startup_level, capacity_));
    // Phase 2 concealment 几何（构造期定形；pull 内不再分配、不再读 config）。
    // max_slots 即使关闭也保留：late 包 "本可用" 的测量窗口就是它。
    format_ = config.format;
    bytes_per_sample_ = config.format.bytes_per_sample();
    conceal_max_slots_ = config.concealment.max_slots;
    conceal_enabled_ = config.concealment.enabled && conceal_max_slots_ > 0;
    if (conceal_enabled_) {
        // 消费侧私有的"上一个真实 slot"副本。必须拷贝而非持 ring slot 指针：
        // advance_slot() 会把槽 CAS 回 Empty，producer 随后可覆写，持指针就
        // 变成依赖另一个 RT producer 的共享可变状态（违反 RT 契约）。
        // 分配失败由 create() 的 bad_alloc 捕获转 BackendFailed。
        last_pcm_.resize(slot_bytes_);
        // 淡出增益表（构造期一次，此后只读）：曲线由 config::JB_CONCEAL_FADE_CURVE
        // 选择。表[0] 必须精确等于 1.0（首包逐字重复快路径与精确断言都依赖）。
        conceal_gain_table_.resize(conceal_max_slots_);
        for (std::uint32_t i = 0; i < conceal_max_slots_; ++i) {
            double g = 1.0;
            if constexpr (config::JB_CONCEAL_FADE_CURVE == 0) {
                // 半功率指数：每槽 -3dB（2^(-i/2)）。注意只有偶数索引落回 2 的
                // 幂（i=2 → 0.5、i=4 → 0.25），奇数索引不是——表值不再全是
                // 2 的幂，所以依赖"精确相等"的断言要用容差（见 concealment 测试）。
                // 注意必须用 exp2 而不是 ldexp：后者的第二参是 **int**，
                // 传 -0.5*i 会被静默截断（i=1 变 0 ⇒ 不衰减，只有偶数索引
                // 碰巧正确）。指数是分数，只有 exp2/pow 接受 double。
                g = std::exp2(-0.5 * static_cast<double>(i));
            } else {
                // 等功率余弦：cos(π/2 · i/max)，窗口末端趋 0。
                g = std::cos(std::numbers::pi / 2.0 * static_cast<double>(i)
                    / static_cast<double>(conceal_max_slots_));
            }
            conceal_gain_table_[i] = std::min<std::uint32_t>(kGainOneQ15,
                static_cast<std::uint32_t>(std::lround(g * static_cast<double>(kGainOneQ15))));
        }
        // 能量匹配：EMA 步长（每帧）与近静音阈值（-60dBFS）构造期定形。
        ema_alpha_per_frame_ = 1.0 / (static_cast<double>(config::JB_CONCEAL_ENERGY_EMA_SLOTS)
            * static_cast<double>(frame_count_));
        double full_scale = 1.0; // PCM_F32LE
        switch (config.format.encoding) {
        case AudioEncoding::PCM_S16LE: full_scale = 32768.0; break;
        case AudioEncoding::PCM_S32LE: full_scale = 2147483648.0; break;
        case AudioEncoding::PCM_S24LE: full_scale = 8388608.0; break;
        case AudioEncoding::PCM_U8: full_scale = 128.0; break;
        case AudioEncoding::PCM_F32LE:
        case AudioEncoding::INVALID: break;
        }
        energy_silence_msq_ = full_scale * full_scale * config::JB_CONCEAL_SILENCE_MS_RATIO;
    }
    // splice crossfade（构造期定形；pull 内不再分配、不再读 config）。
    splice_enabled_ = config.splice.enabled;
    if (splice_enabled_) {
        // xfade 钳制到 [2, frame_count_]：1 帧无意义（单点无斜率），超一包无必要。
        splice_xfade_ = std::clamp(config.splice.xfade_frames, 2u, frame_count_);
        // 一采样帧的基准缓冲 ×2（分配失败由 create() 转 BackendFailed）；
        // prev 初始化为静音：流首个 arm 若发生在真实音频之前，混合基准是静音
        // （淡入），而不是未初始化内存。
        blend_prev_.resize(frame_bytes_);
        prev_sample_.resize(frame_bytes_);
        std::ranges::fill(blend_prev_, silence_byte_);
        std::ranges::fill(prev_sample_, silence_byte_);
    }
    target_slots_ = std::max<std::uint32_t>(1, round_pct(config.target, capacity_));
    initial_target_slots_ = target_slots_.load(std::memory_order_relaxed);
    // band 相对 target 的倍率（create 时按初始 target 快照；此后恒定，固定
    // 模式下恒等于下面四个初始值）。
    // 关键：分子必须用浮点直算，禁止 round_pct 量化——round(比例×N)/T0 在小
    // 基数下舍入误差可达半槽以上，且误差随 startup target 不同而不同：同样
    // 运行 target=7，startup 4 的 normal_low 斜率是 0.50（band=4），startup 6
    // 的是 0.667（band=5），实测后者 FILL 多 5 倍（lead 波谷 3~4 正好卡在
    // 这 1 格两边）。去量化后倍率恒等于 ratio/0.6（固定模式的 band/target
    // 倍率），只与当前 target 有关，与启动历史、容量无关。
    const double target_base = static_cast<double>(target_slots_.load(std::memory_order_relaxed));
    // 水位带余量：配置给毫秒值（Runtime 在自适应会话里设），换算成槽；
    // 0 = 不启用双侧余量（保持比例带原样，单测用显式带值）。
    band_margin_active_ = config.band_margin_ms > 0.0;
    if (band_margin_active_) {
        const auto margin = config.frame_count != 0 && config.format.sample_rate != 0
            ? config::slots_for_ms(config.band_margin_ms, config.frame_count,
                  config.format.sample_rate)
            : 0u;
        band_min_high_margin_slots_ = margin != 0 ? margin : 2u;
    } else {
        band_min_high_margin_slots_ = 2u; // 旧的高侧行为
    }
    const double cap = static_cast<double>(capacity_);
    band_wl_per_target_ = (config.warning_low * cap) / target_base;
    band_nl_per_target_ = (config.normal_low * cap) / target_base;
    band_nh_per_target_ = (config.normal_high * cap) / target_base;
    band_wh_per_target_ = (config.warning_high * cap) / target_base;
    // 预计算整张带表（target 0..capacity_），此后只读：RT 侧一次查表即拿到与
    // 本拍 target 同源的四个带值，pull 路径既无浮点也无第二次原子读。
    band_table_.resize(static_cast<std::size_t>(capacity_ + 1) * BandCount);
    for (std::uint32_t t = 0; t <= capacity_; ++t) {
        const double n = static_cast<double>(t);
        // 低侧与高侧对称：比例带之外再给"target - 绝对余量"一个下界，避免带窄于到达抖动。
        const auto warning_low_prop = static_cast<std::uint32_t>(std::lround(n * band_wl_per_target_));
        const auto normal_low_prop = static_cast<std::uint32_t>(std::lround(n * band_nl_per_target_));
        // 低侧下限 = clamp(max(2 槽, target - 余量), 0, target-1)：
        //   · 2 槽是"一次 pull 的最小安全水位"（Opus 的 pull 只占 0.7 槽，lead=1 时
        //     下一次 pull 必然赶上到达间隙而饿死——实测 314 次欠载）；
        //   · 但下限必须**严格低于 target**，否则水位带序被破坏，FILL 会永远不收敛
        //     （实测：一个不变量用例死循环）。
        constexpr std::uint32_t kMinSafeLowSlots = 2;
        const auto low_floor = [&](std::uint32_t extra) -> std::uint32_t {
            const auto step = band_min_high_margin_slots_ + extra;
            auto value = t > step ? t - step : 0u;
            value = std::max(value, kMinSafeLowSlots);
            const auto cap = t > 1 ? t - 1 : 0u;
            return std::min(value, cap);
        };
        auto normal_low_slot = band_margin_active_
            ? std::min(normal_low_prop, low_floor(0))
            : normal_low_prop;
        auto warning_low_slot = band_margin_active_
            ? std::min(warning_low_prop, low_floor(1))
            : warning_low_prop;
        if (warning_low_slot >= normal_low_slot) {
            warning_low_slot = normal_low_slot > 0 ? normal_low_slot - 1 : 0u;
        }
        band_table_[static_cast<std::size_t>(t) * BandCount + BandWarningLow] = warning_low_slot;
        band_table_[static_cast<std::size_t>(t) * BandCount + BandNormalLow] = normal_low_slot;
        // 高侧：比例带与"target + 绝对余量"取大。低 target 时后者生效（否则
        // 1 槽的余量会让每一次 capture block 突发都触发 DROP）；高 target 时
        // 比例带更宽，max() 不改变行为。
        const auto normal_high_prop = static_cast<std::uint32_t>(std::lround(n * band_nh_per_target_));
        const auto warning_high_prop = static_cast<std::uint32_t>(std::lround(n * band_wh_per_target_));
        // 绝对余量只在容量装得下时生效：{normal_high, warning_high} 上面还要留
        // 至少 1 槽，否则小容量（N=4）会把 warning 带压到 normal 上、改变原有
        // 行为。容量足够时（N>=8 的常见场景）余量才真正放开。
        const auto margin_nh = (band_margin_active_ && t + band_min_high_margin_slots_ + 1 <= capacity_)
            ? t + band_min_high_margin_slots_
            : normal_high_prop;
        const auto margin_wh = (band_margin_active_ && t + band_min_high_margin_slots_ + 2 <= capacity_)
            ? t + band_min_high_margin_slots_ + 1
            : warning_high_prop;
        band_table_[static_cast<std::size_t>(t) * BandCount + BandNormalHigh]
            = std::max(normal_high_prop, margin_nh);
        band_table_[static_cast<std::size_t>(t) * BandCount + BandWarningHigh]
            = std::max(warning_high_prop, margin_wh);
    }
}

JitterBuffer::~JitterBuffer() = default;

std::expected<std::unique_ptr<JitterBuffer>, AudioError>
JitterBuffer::create(const JitterBufferConfig& config)
{
    if (!config_is_valid(config)) {
        log_debug_fmt(
            "JitterBuffer rejected config: slots={} frame_count={} target={:.3f} normal=[{:.3f},{:.3f}] warning=[{:.3f},{:.3f}] startup={:.3f} step=[{},{}] growth={:.3f}",
            config.capacity_slots, config.frame_count, config.target,
            config.normal_low, config.normal_high, config.warning_low, config.warning_high,
            config.startup_level,
            config.step.min_step, config.step.max_step, config.step.growth);
        return std::unexpected(AudioError::InvalidArgument);
    }
    try {
        auto result = std::unique_ptr<JitterBuffer>(new JitterBuffer(config));
        log_debug_fmt("JitterBuffer created: slots={} frame_count={} frame_bytes={} slot_bytes={} startup_slots={} target_slots={} warning=[{},{}] normal=[{},{}] step=[{},{}]",
            result->capacity_, result->frame_count_, result->frame_bytes_, result->slot_bytes_,
            result->startup_slots_,
            result->target_slots(), result->warning_low_slots(), result->warning_high_slots(),
            result->normal_low_slots(), result->normal_high_slots(),
            result->step_params_.min_step, result->step_params_.max_step);
        return result;
    } catch (const std::bad_alloc&) {
        return std::unexpected(AudioError::BackendFailed);
    }
}

std::span<std::byte> JitterBuffer::slot_data(std::uint32_t idx) noexcept
{
    return { storage_.data() + static_cast<std::size_t>(idx) * slot_bytes_, slot_bytes_ };
}

bool JitterBuffer::started() const noexcept
{
    return play_seq_.load(std::memory_order_acquire) != kNoPlaySeq;
}

std::uint32_t JitterBuffer::used_slots() const noexcept
{
    return used_slots_.load(std::memory_order_relaxed);
}

std::size_t JitterBuffer::used_bytes() const noexcept
{
    return static_cast<std::size_t>(used_slots()) * slot_bytes_;
}

double JitterBuffer::water_level() const noexcept
{
    const auto lead = lead_slots();
    // lead 可能超过 capacity（reanchor 请求待应用时，超窗的帧会被受理并抬高
    // highest）。水位是诊断量，裁剪到 [0,1] 便于上层按百分比解释。
    const auto level = static_cast<double>(lead) / static_cast<double>(capacity_);
    return std::min(level, 1.0);
}

std::uint32_t JitterBuffer::lead_slots() const noexcept
{
    const std::uint64_t play = play_seq_.load(std::memory_order_acquire);
    const std::uint64_t highest = highest_seq_.load(std::memory_order_acquire);
    std::uint64_t lead = 0;
    if (play == kNoPlaySeq) {
        const std::uint64_t oldest = oldest_seq_.load(std::memory_order_acquire);
        lead = (oldest <= highest) ? (highest - oldest + 1) : 0;
    } else {
        lead = (play <= highest) ? (highest - play + 1) : 0;
    }
    // 与 water_level 的历史口径一致：裁剪到容量，避免超窗时给出 > capacity
    // 的"伪 lead"（reanchor 待应用期间 highest 会被抬高）。
    return static_cast<std::uint32_t>(std::min(lead, static_cast<std::uint64_t>(capacity_)));
}

std::uint64_t JitterBuffer::play_sequence() const noexcept
{
    const auto play = play_seq_.load(std::memory_order_acquire);
    // 未锚定对外表示为 0（kNoPlaySeq 是内部哨兵，暴露会污染诊断显示）。
    return play == kNoPlaySeq ? 0 : play;
}

std::uint64_t JitterBuffer::highest_received_sequence() const noexcept
{
    return highest_seq_.load(std::memory_order_acquire);
}

void JitterBuffer::set_target_slots(std::uint32_t slots) noexcept
{
    if (slots < 1) {
        slots = 1;
    }
    if (slots > capacity_) {
        slots = capacity_;
    }
    // 只写 target 一个原子。四个带值由构造期预计算的 band_table_ 按 target
    // 现算（RT 侧一次查表），因此不存在「新 target + 旧 band」的撕裂窗口：
    // 旧实现把 target 与四个带分五次 store，decide() 分五次读，可能在一拍内
    // 用错配的阈值判成 Fill/Drop。
    target_slots_.store(slots, std::memory_order_relaxed);
}

JitterBuffer::Bands JitterBuffer::bands() const noexcept
{
    return bands_from(target_slots());
}

bool JitterBuffer::reanchor_pending() const noexcept
{
    return reanchor_request_seq_.load(std::memory_order_acquire) != kNoReanchorRequest
        || deferred_reanchor_seq_.load(std::memory_order_acquire) != kNoReanchorRequest;
}

std::uint64_t JitterBuffer::reanchor_target_sequence() const noexcept
{
    const auto request = reanchor_request_seq_.load(std::memory_order_acquire);
    const auto deferred = deferred_reanchor_seq_.load(std::memory_order_acquire);
    std::uint64_t target = 0;
    if (request != kNoReanchorRequest) {
        target = request;
    }
    if (deferred != kNoReanchorRequest && deferred > target) {
        target = deferred;
    }
    return target;
}

void JitterBuffer::record_silence_run(std::uint32_t silence_frames) noexcept
{
    // 每 pull 一次的 gauge 发布点：record_silence_run() 是 pull() 全部路径
    // （pre-roll / Hold / Skip / 主循环）的唯一汇聚点，因此在这里把 consumer
    // 私有的 conceal/underrun run 镜像给诊断线程——跨线程读只读镜像，RT 侧
    // 的计数器保持普通成员，热路径零改动。
    conceal_run_slots_out_.store(conceal_run_slots_, std::memory_order_relaxed);
    underrun_run_slots_out_.store(underrun_run_slots_, std::memory_order_relaxed);
    if (silence_frames == 0) {
        // 出现真实数据：当前连续断流 run 结束。
        consecutive_silence_frames_.store(0, std::memory_order_relaxed);
        return;
    }
    const auto run = consecutive_silence_frames_.fetch_add(
                         silence_frames, std::memory_order_relaxed)
        + silence_frames;
    auto observed = max_silence_run_frames_.load(std::memory_order_relaxed);
    while (run > observed
        && !max_silence_run_frames_.compare_exchange_weak(observed, run,
            std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
}

// ---- Phase 2 concealment（全部在 consumer RT 线程内执行）----

void JitterBuffer::scale_frames(std::span<std::byte> dst, std::uint32_t frames, std::uint32_t gain_q15) const noexcept
{
    // 1.0 是首个掩盖包的常态：整包直接重复，免掉逐样本缩放。
    if (gain_q15 >= kGainOneQ15 || frames == 0) {
        return;
    }
    const auto gain = static_cast<std::int64_t>(gain_q15);
    const std::uint32_t count = frames * format_.channels;
    assert(dst.size() >= static_cast<std::size_t>(count) * bytes_per_sample_);
    std::byte* p = dst.data();
    // 编码分派在循环外：循环内无 switch、无函数调用、无分配。
    switch (format_.encoding) {
    case AudioEncoding::PCM_F32LE: {
        const auto g = static_cast<float>(gain_q15) / static_cast<float>(kGainOneQ15);
        for (std::uint32_t i = 0; i < count; ++i, p += bytes_per_sample_) {
            float v = 0.0f;
            std::memcpy(&v, p, sizeof v); // 输出缓冲不对齐假设：统一走 memcpy
            v *= g;
            std::memcpy(p, &v, sizeof v);
        }
        break;
    }
    case AudioEncoding::PCM_S16LE: {
        for (std::uint32_t i = 0; i < count; ++i, p += bytes_per_sample_) {
            std::int16_t v = 0;
            std::memcpy(&v, p, sizeof v);
            const auto scaled = (static_cast<std::int64_t>(v) * gain + (kGainOneQ15 / 2)) >> 15;
            const auto out = static_cast<std::int16_t>(
                std::clamp<std::int64_t>(scaled, -32768, 32767));
            std::memcpy(p, &out, sizeof out);
        }
        break;
    }
    case AudioEncoding::PCM_S32LE: {
        for (std::uint32_t i = 0; i < count; ++i, p += bytes_per_sample_) {
            std::int32_t v = 0;
            std::memcpy(&v, p, sizeof v);
            const auto scaled = (static_cast<std::int64_t>(v) * gain + (kGainOneQ15 / 2)) >> 15;
            const auto out = static_cast<std::int32_t>(
                std::clamp<std::int64_t>(scaled, INT32_MIN, INT32_MAX));
            std::memcpy(p, &out, sizeof out);
        }
        break;
    }
    case AudioEncoding::PCM_S24LE: {
        for (std::uint32_t i = 0; i < count; ++i, p += bytes_per_sample_) {
            const auto b0 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[0]));
            const auto b1 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[1]));
            const auto b2 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[2]));
            std::uint32_t raw = b0 | (b1 << 8) | (b2 << 16);
            const std::int32_t v = (raw & 0x800000u) != 0
                ? static_cast<std::int32_t>(raw) - 0x1000000
                : static_cast<std::int32_t>(raw);
            const auto scaled = (static_cast<std::int64_t>(v) * gain + (kGainOneQ15 / 2)) >> 15;
            const auto out = static_cast<std::int32_t>(
                std::clamp<std::int64_t>(scaled, -8388608, 8388607));
            const auto u = static_cast<std::uint32_t>(out);
            p[0] = static_cast<std::byte>(u & 0xFFu);
            p[1] = static_cast<std::byte>((u >> 8) & 0xFFu);
            p[2] = static_cast<std::byte>((u >> 16) & 0xFFu);
        }
        break;
    }
    case AudioEncoding::PCM_U8: {
        // U8 静音是 0x80，缩放要绕偏置做（silence_byte_ 即偏置本身）。
        const auto bias = std::to_integer<std::int32_t>(silence_byte_);
        for (std::uint32_t i = 0; i < count; ++i, p += bytes_per_sample_) {
            const auto centered = std::to_integer<std::int32_t>(p[0]) - bias;
            const auto scaled = (static_cast<std::int64_t>(centered) * gain + (kGainOneQ15 / 2)) >> 15;
            const auto out = std::clamp<std::int64_t>(scaled, -bias, 255 - bias);
            p[0] = static_cast<std::byte>(static_cast<std::uint8_t>(out + bias));
        }
        break;
    }
    case AudioEncoding::INVALID:
        break;
    }
}

void JitterBuffer::arm_splice(
    std::span<const std::byte> output_prefix, bool is_discontinuity) noexcept
{
    if (!splice_enabled_ || splice_xfade_ == 0) {
        return;
    }
    // 诊断计数：只统计**真正构成不连续点**的 arm（未启用/零长度不计）。relaxed 原子
    // 自增在 RT 路径上无锁无分配（与同组其它计数器一致）。
    //
    // 为什么需要 is_discontinuity 参数：混音本身必须**每次**都重新 arm（把基准刷成
    // 最新尾样，连续的静音段之间也要保证状态自洽），但"静音→静音"的 arm 混音是恒等
    // 的、不是不连续点。若无条件计数，一次持续低水位 Hold 期间每个 pull 都会 +
    // 1（实测 93.75 pull/s），把 splice_events 报成 ~94 次/s，而真实的不连续点只有
    // 1 个——而这个计数器的存在意义正是"让 crossfade 频率可见"。传入 false 只跳过
    // 计数，混音状态照旧刷新，因此音频逐位不变。
    if (is_discontinuity) {
        splice_events_.fetch_add(1, std::memory_order_relaxed);
    }
    // 混合基准 = 最后一个已播采样：本次已写前缀非空取其尾帧，否则沿用上次
    // pull 的尾帧。起点精确连续是消咔哒的全部关键（斜率连续是二阶效应，
    // 1ms 尺度可忽略）。
    if (!output_prefix.empty()) {
        std::copy_n(output_prefix.data() + (output_prefix.size() - frame_bytes_),
            frame_bytes_, blend_prev_.data());
    } else {
        std::copy_n(prev_sample_.data(), frame_bytes_, blend_prev_.data());
    }
    blend_remaining_ = splice_xfade_;
    blend_consumed_ = 0;
}

void JitterBuffer::apply_blend(std::span<std::byte> chunk) noexcept
{
    if (!splice_enabled_ || blend_remaining_ == 0 || chunk.empty()) {
        return;
    }
    const std::size_t frames_in_chunk = chunk.size() / frame_bytes_;
    if (frames_in_chunk == 0) {
        return;
    }
    const std::uint32_t m = std::min<std::uint32_t>(
        blend_remaining_, static_cast<std::uint32_t>(frames_in_chunk));
    blend_frames(chunk.first(static_cast<std::size_t>(m) * frame_bytes_),
        m, blend_consumed_, splice_xfade_);
    blend_consumed_ += m;
    blend_remaining_ -= m;
}

void JitterBuffer::track_prev_tail(std::span<const std::byte> output_prefix) noexcept
{
    if (!splice_enabled_ || splice_xfade_ == 0 || output_prefix.empty()) {
        return;
    }
    // 跨 pull 结转：只记最后一帧，arm 时它就是"最后一个已播采样"。
    std::copy_n(output_prefix.data() + (output_prefix.size() - frame_bytes_),
        frame_bytes_, prev_sample_.data());
}

void JitterBuffer::blend_frames(std::span<std::byte> dst, std::uint32_t frames,
    std::uint32_t start, std::uint32_t total) const noexcept
{
    if (frames == 0 || total <= 1 || start >= total) {
        return;
    }
    // 线性淡出：out[j] = prev + (cur[j] - prev) * (start + j) / (total - 1)，
    // 权重按采样帧推进（多声道同帧同权重）。
    // j=0（w=0）→ 纯 prev，与已播值精确连续；w=total-1 → 纯 cur；
    // 相同值混合恒等（静音混静音仍是静音）。分母 total-1 ≥ 1。
    const std::int64_t denom = static_cast<std::int64_t>(total - 1);
    std::byte* p = dst.data();
    const std::byte* const q0 = blend_prev_.data();
    // q0 恒指单帧基准开头：每帧的每个声道都从 q0 + c*bps 重载（基准只有一帧，
    // 指针绝不推进，只推进输出指针 p）。
    // 编码分派在循环外：循环内无 switch、无函数调用、无分配（结构同 scale_frames）。
    switch (format_.encoding) {
    case AudioEncoding::PCM_F32LE: {
        for (std::uint32_t s = 0; s < frames; ++s) {
            const float t = static_cast<float>(start + s) / static_cast<float>(denom);
            for (std::uint32_t c = 0; c < format_.channels; ++c) {
                float a = 0.0f, b = 0.0f;
                std::memcpy(&a, q0 + static_cast<std::size_t>(c) * sizeof(float), sizeof a);
                std::memcpy(&b, p, sizeof b);
                const float out = a + (b - a) * t;
                std::memcpy(p, &out, sizeof out);
                p += sizeof(float);
            }
        }
        break;
    }
    case AudioEncoding::PCM_S16LE: {
        for (std::uint32_t s = 0; s < frames; ++s) {
            const std::int64_t w = static_cast<std::int64_t>(start + s);
            for (std::uint32_t c = 0; c < format_.channels; ++c, p += bytes_per_sample_) {
                std::int16_t a = 0, b = 0;
                std::memcpy(&a, q0 + static_cast<std::size_t>(c) * bytes_per_sample_, sizeof a);
                std::memcpy(&b, p, sizeof b);
                const auto out = static_cast<std::int16_t>(std::clamp<std::int64_t>(
                    static_cast<std::int64_t>(a) + (static_cast<std::int64_t>(b - a) * w + denom / 2) / denom,
                    -32768, 32767));
                std::memcpy(p, &out, sizeof out);
            }
        }
        break;
    }
    case AudioEncoding::PCM_S32LE: {
        for (std::uint32_t s = 0; s < frames; ++s) {
            const std::int64_t w = static_cast<std::int64_t>(start + s);
            for (std::uint32_t c = 0; c < format_.channels; ++c, p += bytes_per_sample_) {
                std::int32_t a = 0, b = 0;
                std::memcpy(&a, q0 + static_cast<std::size_t>(c) * bytes_per_sample_, sizeof a);
                std::memcpy(&b, p, sizeof b);
                // 差值必须在 64 位做：b、a 均可取满 int32 全范围，int32 内
                // 相减上溢是 UB（满幅反极性拼接正好撞上）。S16/S24/U8 差值域
                // 落在 int32 内，无此问题。
                const auto out = static_cast<std::int32_t>(std::clamp<std::int64_t>(
                    static_cast<std::int64_t>(a) + ((static_cast<std::int64_t>(b) - a) * w + denom / 2) / denom,
                    INT32_MIN, INT32_MAX));
                std::memcpy(p, &out, sizeof out);
            }
        }
        break;
    }
    case AudioEncoding::PCM_S24LE: {
        for (std::uint32_t s = 0; s < frames; ++s) {
            const std::int64_t w = static_cast<std::int64_t>(start + s);
            for (std::uint32_t c = 0; c < format_.channels; ++c, p += bytes_per_sample_) {
                const auto load24 = [](const std::byte* x) {
                    const auto b0 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(x[0]));
                    const auto b1 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(x[1]));
                    const auto b2 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(x[2]));
                    const std::uint32_t raw = b0 | (b1 << 8) | (b2 << 16);
                    return (raw & 0x800000u) != 0 ? static_cast<std::int32_t>(raw) - 0x1000000
                                                  : static_cast<std::int32_t>(raw);
                };
                const std::byte* const qs = q0 + static_cast<std::size_t>(c) * bytes_per_sample_;
                const auto out = static_cast<std::int32_t>(std::clamp<std::int64_t>(
                    static_cast<std::int64_t>(load24(qs)) + (static_cast<std::int64_t>(load24(p) - load24(qs)) * w + denom / 2) / denom,
                    -8388608, 8388607));
                const auto u = static_cast<std::uint32_t>(out);
                p[0] = static_cast<std::byte>(u & 0xFFu);
                p[1] = static_cast<std::byte>((u >> 8) & 0xFFu);
                p[2] = static_cast<std::byte>((u >> 16) & 0xFFu);
            }
        }
        break;
    }
    case AudioEncoding::PCM_U8: {
        // U8 绕偏置做（同 scale_frames）：混合中心化值，最后加回偏置。
        const auto bias = std::to_integer<std::int32_t>(silence_byte_);
        for (std::uint32_t s = 0; s < frames; ++s) {
            const std::int64_t w = static_cast<std::int64_t>(start + s);
            for (std::uint32_t c = 0; c < format_.channels; ++c, p += bytes_per_sample_) {
                const auto qs = q0 + static_cast<std::size_t>(c) * bytes_per_sample_;
                const auto a = static_cast<std::int64_t>(std::to_integer<std::int32_t>(qs[0]) - bias);
                const auto b = static_cast<std::int64_t>(std::to_integer<std::int32_t>(p[0]) - bias);
                const auto out = std::clamp<std::int64_t>(
                    a + ((b - a) * w + denom / 2) / denom, -bias, 255 - bias);
                p[0] = static_cast<std::byte>(static_cast<std::uint8_t>(out + bias));
            }
        }
        break;
    }
    case AudioEncoding::INVALID:
        break;
    }
}

double JitterBuffer::mean_square(std::span<const std::byte> src, std::uint32_t frames) const noexcept
{
    const std::uint32_t count = frames * format_.channels;
    if (count == 0) {
        return 0.0;
    }
    double acc = 0.0;
    const std::byte* p = src.data();
    // 编码分派在循环外（结构同 scale_frames）：循环内无 switch、无分配。
    switch (format_.encoding) {
    case AudioEncoding::PCM_F32LE: {
        for (std::uint32_t i = 0; i < count; ++i, p += bytes_per_sample_) {
            float v = 0.0f;
            std::memcpy(&v, p, sizeof v);
            acc += static_cast<double>(v) * static_cast<double>(v);
        }
        break;
    }
    case AudioEncoding::PCM_S16LE: {
        for (std::uint32_t i = 0; i < count; ++i, p += bytes_per_sample_) {
            std::int16_t v = 0;
            std::memcpy(&v, p, sizeof v);
            acc += static_cast<double>(v) * static_cast<double>(v);
        }
        break;
    }
    case AudioEncoding::PCM_S32LE: {
        for (std::uint32_t i = 0; i < count; ++i, p += bytes_per_sample_) {
            std::int32_t v = 0;
            std::memcpy(&v, p, sizeof v);
            acc += static_cast<double>(v) * static_cast<double>(v);
        }
        break;
    }
    case AudioEncoding::PCM_S24LE: {
        // 3 字节小端有符号（解码同 scale_frames）：符号位在 b2 最高位。
        for (std::uint32_t i = 0; i < count; ++i, p += bytes_per_sample_) {
            const auto b0 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[0]));
            const auto b1 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[1]));
            const auto b2 = static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(p[2]));
            const std::uint32_t raw = b0 | (b1 << 8) | (b2 << 16);
            const auto v = static_cast<double>((raw & 0x800000u) != 0
                    ? static_cast<std::int32_t>(raw) - 0x1000000
                    : static_cast<std::int32_t>(raw));
            acc += v * v;
        }
        break;
    }
    case AudioEncoding::PCM_U8: {
        const auto bias = std::to_integer<std::int32_t>(silence_byte_);
        for (std::uint32_t i = 0; i < count; ++i, p += bytes_per_sample_) {
            const auto v = static_cast<double>(std::to_integer<std::int32_t>(p[0]) - bias);
            acc += v * v;
        }
        break;
    }
    case AudioEncoding::INVALID:
        return 0.0;
    }
    return acc / static_cast<double>(count);
}

void JitterBuffer::note_real_audio(std::span<const std::byte> src, std::uint32_t frames) noexcept
{
    if (!conceal_enabled_ || frames == 0) {
        return;
    }
    const double ms = mean_square(src, frames);
    // 非有限防御（与 jitter_estimator.cpp 同口径的 `!(x >= 0.0)` 写法，能同时挡 NaN）。
    // 没有它，一个 NaN/Inf 样本会让 real_msq_ema_ **永久**变成 NaN：EMA 的递推是
    // `ema += alpha*(ms - ema)`，NaN 一旦进去就再也出不来（后续每包都是
    // `NaN + alpha*(x - NaN)`），只有 reset() 能清。也就是说一个坏样本会把能量匹配
    // 在**整个会话**内废掉，而不只是那一段。
    if (!(ms >= 0.0)) {
        return;
    }
    if (!have_real_msq_ema_) {
        // 引导：0 起步的 EMA 会让开局十余槽的 context 系统性偏低，
        // 早期掩盖被过度衰减。首个真实 chunk 直接取值。
        real_msq_ema_ = ms;
        have_real_msq_ema_ = true;
        return;
    }
    const double alpha = static_cast<double>(frames) * ema_alpha_per_frame_;
    real_msq_ema_ += alpha * (ms - real_msq_ema_);
    if (!(real_msq_ema_ >= 0.0)) {
        // 理论上到不了这里（上面已挡掉非有限的 ms），但 real_msq_ema_ 是跨包持久
        // 状态：宁可在这里把它复位成"未引导"，也不要留一个非有限值给
        // update_conceal_energy 去喂 std::lround。
        have_real_msq_ema_ = false;
        real_msq_ema_ = 0.0;
    }
}

void JitterBuffer::update_conceal_energy() noexcept
{
    conceal_energy_q15_ = kGainOneQ15;
    // 四道守卫全部写成 `!(x >= y)` 形式，这样 NaN 与"越界"走同一条路。
    // 原来的 `<=` / `<` / `>=` 对 NaN 全部返回 false，于是 NaN 会一路穿到
    // std::lround —— 那是 UB（domain error，返回值未指定），随后把未指定值
    // 转成 uint32_t 又是 UB（越界的浮点→整型转换）。
    //
    // 精确边界：这个写法挡的是 **NaN**，不是 ±Inf。`!(Inf >= 0.0)` 为假，所以 +Inf
    // 能通过前两道；但它随后被**死区**比较拦住（ratio2 = Inf/last = Inf，
    // `!(Inf < 0.81)` 为真 ⇒ 提前返回，系数 1.0），而 Inf 把 EMA 污染后
    // note_real_audio 的收尾检查会在下一块把它复位。所以 +Inf 的净效果是"某次掩盖
    // episode 按满增益播"，一槽内自愈——不需要额外守卫，但别把上面的注释当成
    // "非有限一律被挡"。
    if (!have_real_msq_ema_ || !(real_msq_ema_ > 0.0)) {
        return; // 还没有任何真实音频统计：系数 1.0
    }
    const double last_msq = mean_square(last_pcm_, frame_count_);
    if (!(last_msq >= energy_silence_msq_)) {
        return; // 重复内容本身近静音（或非有限）：无需匹配
    }
    const double ratio2 = real_msq_ema_ / last_msq;
    if (!(ratio2 >= 0.0) || !(ratio2 < config::JB_CONCEAL_ENERGY_MATCH_DEADBAND)) {
        return; // 非有限，或落在死区（稳态/渐强内容保持逐字重复，也保住首包增益 1.0 快路径）
    }
    // 只衰减：ratio2 < 死区 < 1，sqrt 恒 < 1，天然不会出现放大。
    const double scale = std::sqrt(ratio2);
    conceal_energy_q15_ = std::min<std::uint32_t>(kGainOneQ15,
        static_cast<std::uint32_t>(std::lround(scale * static_cast<double>(kGainOneQ15))));
}

std::uint32_t JitterBuffer::conceal_gain_for(std::uint32_t run_index) const noexcept
{
    if (run_index >= conceal_max_slots_) {
        return 0;
    }
    // 增益 = 淡出表[run_index] × 能量系数（Q15 折叠，一次 64 位乘加；
    // 32768×32768 = 2^30，必须 64 位中间值）。能量系数 1.0 时恒等回表值。
    const std::uint32_t fade = conceal_gain_table_[run_index];
    return static_cast<std::uint32_t>(
        (static_cast<std::uint64_t>(fade) * conceal_energy_q15_ + kGainOneQ15 / 2) >> 15);
}

void JitterBuffer::mark_underrun() noexcept
{
    if (!underrun_active_) {
        underrun_active_ = true;
        underrun_events_.fetch_add(1, std::memory_order_relaxed);
        // for debug jitter buffer stat（RT 侧埋点：进入"无真实 PCM"的那个瞬间）。
        // 之前只有计数器，事后无从判断这次欠载发生在什么水位/target/掩盖状态下。
#if AQUA_CLIENT_RT_DEBUG_LOG
        const auto play = play_seq_.load(std::memory_order_relaxed);
        const auto highest = highest_seq_.load(std::memory_order_relaxed);
        log_warn_fmt(
            "JitterBuffer underrun enter (no real PCM): play_seq={} highest={} lead={} target={} used_slots={} capacity={} conceal_enabled={} conceal_run_slots={} underrun_run_slots={} events={}",
            play, highest, lead_slots(), target_slots(),
            used_slots_.load(std::memory_order_relaxed), capacity_,
            conceal_enabled_ ? 1 : 0, conceal_run_slots_, underrun_run_slots_,
            underrun_events_.load(std::memory_order_relaxed));
#endif
    }
}

void JitterBuffer::on_slot_boundary(bool ready) noexcept
{
    if (ready) {
        // for debug jitter buffer stat（RT 侧埋点：掩盖/欠载 episode 结束）。
        // 边沿触发：underrun_run_slots_ 马上归零，故整个 episode 只打一行。
#if AQUA_CLIENT_RT_DEBUG_LOG
        if (underrun_run_slots_ != 0) {
            log_warn_fmt(
                "JitterBuffer conceal exit (real PCM back): play_seq={} run_slots={} concealed_slots={} saturated_slots={} underrun_events={} max_underrun_run={}",
                play_seq_.load(std::memory_order_relaxed), underrun_run_slots_,
                concealed_slots_.load(std::memory_order_relaxed),
                concealed_saturated_slots_.load(std::memory_order_relaxed),
                underrun_events_.load(std::memory_order_relaxed),
                max_consecutive_underrun_slots_.load(std::memory_order_relaxed));
        }
#endif
        // 真实数据：连续缺帧 / 连续掩盖 run 都结束。
        conceal_run_slots_ = 0;
        underrun_run_slots_ = 0;
        underrun_active_ = false;
        conceal_active_ = false;
        return;
    }
    // 缺帧 slot：掩盖与否都算 underrun（"播放头推进到没有真实 PCM 的 slot"）。
    mark_underrun();
    ++underrun_run_slots_;
    if (underrun_run_slots_ > max_consecutive_underrun_slots_.load(std::memory_order_relaxed)) {
        max_consecutive_underrun_slots_.store(underrun_run_slots_, std::memory_order_relaxed);
    }
    if (!conceal_enabled_ || !have_last_pcm_) {
        // 关闭、或还没有任何真实 PCM 可重复（首个 slot 就缺）→ 静音。
        conceal_active_ = false;
        return;
    }
    if (conceal_run_slots_ >= conceal_max_slots_) {
        // for debug jitter buffer stat（RT 侧埋点：饱和转静音的跃迁，一行一次）。
        // 条件用 conceal_active_ 做边沿：置 false 之后本分支不再重复打印。
#if AQUA_CLIENT_RT_DEBUG_LOG
        if (conceal_active_) {
            log_warn_fmt(
                "JitterBuffer conceal saturated -> silence: play_seq={} run_slots={} max_slots={} saturated_slots={} underrun_run_slots={}",
                play_seq_.load(std::memory_order_relaxed), conceal_run_slots_,
                conceal_max_slots_,
                concealed_saturated_slots_.load(std::memory_order_relaxed),
                underrun_run_slots_);
        }
#endif
        // 封顶：超过最大连续掩盖长度后进入静音。
        concealed_saturated_slots_.fetch_add(1, std::memory_order_relaxed);
        conceal_active_ = false;
        return;
    }
    if (conceal_run_slots_ == 0) {
        // 进入掩盖：能量系数在此刻定值并冻结整个 episode（不与淡出 double-count）。
        update_conceal_energy();
    }
    conceal_gain_q15_ = conceal_gain_for(conceal_run_slots_);
    ++conceal_run_slots_;
    concealed_slots_.fetch_add(1, std::memory_order_relaxed);
    conceal_active_ = true;
    // for debug jitter buffer stat（RT 侧埋点：进入掩盖，带"第几包"）。
#if AQUA_CLIENT_RT_DEBUG_LOG
    if (conceal_run_slots_ == 1) {
        log_warn_fmt(
            "JitterBuffer conceal enter (repeat last PCM): play_seq={} gain_q15={} max_slots={}",
            play_seq_.load(std::memory_order_relaxed), conceal_gain_q15_, conceal_max_slots_);
    }
#endif
}

void JitterBuffer::note_late_packet(std::uint64_t lateness_slots) noexcept
{
    // late 包本阶段继续 drop，只记录"本可用"潜力——落后播放头
    // 不超过 conceal 窗口，说明它到达时对应 slot 还在被掩盖/静音，插入即用。
    if (conceal_max_slots_ == 0 || lateness_slots > conceal_max_slots_) {
        return;
    }
    late_useful_packets_.fetch_add(1, std::memory_order_relaxed);
}

bool JitterBuffer::push(const AudioFrame& frame, std::uint64_t arrival_ns) noexcept
{
    const std::uint64_t s = frame.sequence;

    // kNoPlaySeq 保留为「未启动」哨兵，因此 uint64 的最大序列值
    // 在本协议中不是合法的 AudioFrame 序列号。
    if (s == kNoPlaySeq) {
        push_rejected_.fetch_add(1, std::memory_order_relaxed);
        push_rejected_invalid_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    if (frame.frame_count != frame_count_ || frame.data.size() != slot_bytes_) {
        push_rejected_.fetch_add(1, std::memory_order_relaxed);
        push_rejected_invalid_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    const std::uint64_t play = play_seq_.load(std::memory_order_acquire);
    const bool started = (play != kNoPlaySeq);
    std::uint64_t highest = highest_seq_.load(std::memory_order_acquire);

    if (started) {
        if (s < play) {
            note_late_packet(play - s);
            push_rejected_.fetch_add(1, std::memory_order_relaxed);
            push_rejected_late_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        const std::uint64_t distance = s - play;
        if (distance >= capacity_) {
            // 远超前检测有意与「是否接受」分离：producer 上报可能的时间线不连续，
            // 由 consumer 决定何时应用它。缺口必须达到 config::JB_REANCHOR_MIN_GAP_SLOTS
            // 才视为断裂；否则只是 ring 满后的顺序溢出（highest 冻结、s 逐包递增），
            // 交给 consumer 的 deadline-high DROP 兜底，避免误触发 reanchor 风暴。
            const bool gap_reaches_break = s > highest
                && (s - highest) >= config::JB_REANCHOR_MIN_GAP_SLOTS;
            // 控制面日志（#8，见本文件顶部说明）：把"为什么 reanchor / 为什么
            // 没 reanchor"打全——缺口、MIN_GAP 比较、容量三者缺一不可解释。
            // 断裂成立（罕见）每次都打；不成立（环形满溢，会按包频率命中）节流。
#if AQUA_CLIENT_JB_TARGET_CONTROL_DEBUG_LOG
            if (gap_reaches_break
                || (reanchor_probe_log_throttle_++ % config::JB_CONTROL_LOG_REANCHOR_PROBE_EVERY) == 0u) {
                log_debug_fmt(
                    "JitterBuffer reanchor probe: play_seq={} seq={} highest={} distance={} gap_from_highest={} min_gap={} capacity={} -> {}",
                    play, s, highest, distance,
                    s > highest ? (s - highest) : 0,
                    config::JB_REANCHOR_MIN_GAP_SLOTS, capacity_,
                    gap_reaches_break ? "request_reanchor"
                                      : "no-gap: ring overflow, deferred to deadline-high DROP");
            }
#endif
            if (gap_reaches_break) {
                // JB_MAX_REANCHOR_JUMP_FRAMES 的单位是**采样帧**，而 distance 是槽
                // （1 槽 = frame_count_ 采样帧）。必须先换算成槽再比较，否则护栏
                // 会放宽 frame_count_ 倍（180 帧/槽时达 180 倍）。用除法而非
                // distance × frame_count_，避免 uint64 乘法溢出。
                const std::uint64_t max_jump_slots
                    = config::JB_MAX_REANCHOR_JUMP_FRAMES / frame_count_;
                if (distance > max_jump_slots) {
                    // 控制面日志（#8）：sanity 拒绝必须给出具体跨度，否则只能
                    // 看到计数器涨、看不到"荒谬到什么程度"。
#if AQUA_CLIENT_JB_TARGET_CONTROL_DEBUG_LOG
                    log_warn_fmt(
                        "JitterBuffer reanchor sanity reject: seq={} play_seq={} span_slots={} max_span_slots={} max_span_frames={} frame_count={} gap_from_highest={} -> rejected (absurd jump)",
                        s, play, distance, max_jump_slots,
                        config::JB_MAX_REANCHOR_JUMP_FRAMES, frame_count_, s - highest);
#endif
                    reanchor_sanity_rejections_.fetch_add(1, std::memory_order_relaxed);
                    reanchor_sanity_pending_.fetch_add(1, std::memory_order_relaxed);
                    push_rejected_.fetch_add(1, std::memory_order_relaxed);
                    push_rejected_sanity_.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
                request_reanchor(s, ReanchorReason::GapBreak);
            }
            // 继续走正常的占用路径；在耗尽场景下，触发帧通常仍落在 EMPTY 槽，
            // 可以无损保留（reanchor 应用时只保留新窗口内 READY 槽，其余清掉）。
            // 已知残留边缘：顺序溢出（未达断裂缺口）且别名槽恰为空时，远端帧会暂占
            // 近端序列的槽；pull 在别名处按缺帧静音处理并回收该槽，最高水位的
            // deadline-high DROP 随后把时间线拉回 target，自愈为一帧静音 blip。
            // 不在此处直接拒绝——触发帧保留是 reanchor 快路径的前提（测试锁定）。
        }
    } else {
        const std::uint64_t oldest = oldest_seq_.load(std::memory_order_acquire);
        if (oldest != kNoOldestSeq) {
            if (s >= oldest && s - oldest >= capacity_ && s > highest
                && (s - highest) >= config::JB_REANCHOR_MIN_GAP_SLOTS) {
                // 控制面日志（#8）：启动前的远超前数据建立新的候选锚点。
#if AQUA_CLIENT_JB_TARGET_CONTROL_DEBUG_LOG
                log_debug_fmt(
                    "JitterBuffer reanchor probe (pre-start): seq={} oldest={} highest={} span_from_oldest={} gap_from_highest={} min_gap={} capacity={} -> request_reanchor + rebase oldest",
                    s, oldest, highest, s - oldest, s - highest,
                    config::JB_REANCHOR_MIN_GAP_SLOTS, capacity_);
#endif
                const std::uint64_t max_jump_slots
                    = config::JB_MAX_REANCHOR_JUMP_FRAMES / frame_count_;
                if (s - oldest > max_jump_slots) {
                    // 控制面日志（#8）：见上面对 sanity 拒绝的说明。
#if AQUA_CLIENT_JB_TARGET_CONTROL_DEBUG_LOG
                    log_warn_fmt(
                        "JitterBuffer reanchor sanity reject (pre-start): seq={} oldest={} span_slots={} max_span_slots={} max_span_frames={} frame_count={} -> rejected (absurd jump)",
                        s, oldest, s - oldest, max_jump_slots,
                        config::JB_MAX_REANCHOR_JUMP_FRAMES, frame_count_);
#endif
                    reanchor_sanity_rejections_.fetch_add(1, std::memory_order_relaxed);
                    reanchor_sanity_pending_.fetch_add(1, std::memory_order_relaxed);
                    push_rejected_.fetch_add(1, std::memory_order_relaxed);
                    push_rejected_sanity_.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
                // 启动前的远超前数据建立新的候选锚点。这里不清槽；
                // 由 consumer 侧 reanchor 路径在使用新时间线前原子地清掉陈旧 READY 槽，
                // 避免启动期 producer/consumer 的所有权反转。
                oldest_seq_.store(s, std::memory_order_release);
                request_reanchor(s, ReanchorReason::PrestartAhead);
            } else if (highest >= s && highest - s >= capacity_) {
                push_rejected_.fetch_add(1, std::memory_order_relaxed);
                push_rejected_late_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }
    }

    const auto idx = static_cast<std::uint32_t>(s % capacity_);
    auto& [state, sequence, arrival] = slots_[idx];

    SlotState expected = SlotState::Empty;
    if (!state.compare_exchange_strong(expected, SlotState::Writing,
            std::memory_order_acquire, std::memory_order_relaxed)) {
        push_rejected_.fetch_add(1, std::memory_order_relaxed);
        push_rejected_slot_busy_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    sequence = s;
    std::ranges::copy(frame.data, slot_data(idx).begin());

    // 迟到复查必须在发布 Ready 之前完成：一旦 store(Ready, release)，
    // consumer 的 snapshot_current() 就可能读到该槽并拷贝 slot_data，
    // 此时再回收会与拷贝竞争。Writing 态只有本 producer 可见，
    // 在此撤销不影响任何读者。
    const std::uint64_t play2 = play_seq_.load(std::memory_order_acquire);
    if (play2 != kNoPlaySeq && s < play2) {
        note_late_packet(play2 - s);
        // Writing 态是 producer 私有的（consumer 只动 Ready 槽），CAS 必成功；
        // 用 CAS 而非直接 store 是为与其它状态迁移对称，便于推理。
        SlotState expected_writing = SlotState::Writing;
        (void)state.compare_exchange_strong(expected_writing, SlotState::Empty,
            std::memory_order_acq_rel, std::memory_order_acquire);
        push_rejected_.fetch_add(1, std::memory_order_relaxed);
        push_rejected_late_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    used_slots_.fetch_add(1, std::memory_order_relaxed);
    // 到达时刻必须写在 release 发布之前：consumer 读到 Ready 时它已经可见。
    arrival = arrival_ns;
    state.store(SlotState::Ready, std::memory_order_release);

    std::uint64_t cur = highest_seq_.load(std::memory_order_relaxed);
    if (s > cur) {
        highest_seq_.store(s, std::memory_order_release);
    }
    cur = oldest_seq_.load(std::memory_order_relaxed);
    if (cur == kNoOldestSeq || s < cur) {
        oldest_seq_.store(s, std::memory_order_release);
    }
#if AQUA_CLIENT_JB_TARGET_CONTROL_DEBUG_LOG
    // 生产者侧稳态节拍（约 274Hz，控制面门内）：入槽后的水位/领先量/目标。
    // 与消费侧 JBP、到达侧 JBT 三条线对齐，看“进 / 出”是否平衡：
    // used 持续爬升而 JBP 的 filled 不变 = 消费侧卡住，不是网络问题。
    {
        const auto p_end = play_seq_.load(std::memory_order_relaxed);
        const auto h_end = highest_seq_.load(std::memory_order_relaxed);
        log_trace_fmt(
            "JBQ seq={} used={} play={} highest={} lead={} target={} cap={}",
            s, used_slots_.load(std::memory_order_relaxed), p_end, h_end,
            (p_end != kNoPlaySeq && h_end >= p_end) ? (h_end - p_end + 1) : 0,
            target_slots(), capacity_);
    }
#endif
    push_accepted_.fetch_add(1, std::memory_order_relaxed);
    source_frames_pushed_.fetch_add(frame_count_, std::memory_order_relaxed);
    return true;
}

void JitterBuffer::request_reanchor(std::uint64_t sequence, ReanchorReason reason) noexcept
{
    reanchor_requests_.fetch_add(1, std::memory_order_relaxed);
    pending_reanchor_reason_.store(static_cast<std::int32_t>(reason), std::memory_order_relaxed);
    auto current = reanchor_request_seq_.load(std::memory_order_relaxed);
    while (current == kNoReanchorRequest || sequence > current) {
        if (reanchor_request_seq_.compare_exchange_weak(current, sequence,
                std::memory_order_release, std::memory_order_relaxed)) {
            return;
        }
    }
}

void JitterBuffer::apply_reanchor(std::uint64_t sequence) noexcept
{
    // for debug jitter buffer stat.
#if AQUA_CLIENT_RT_DEBUG_LOG
    const auto old_play = play_seq_.load(std::memory_order_relaxed);
    const auto old_highest = highest_seq_.load(std::memory_order_relaxed);
    const auto old_used = used_slots_.load(std::memory_order_relaxed);
#endif
    // 丢弃量**无条件**统计（2026-10-20）：它是"这次 reanchor 吃掉了我多少个
    // 已就绪包"的唯一直接答案，Release 也一样要能看见。
    std::uint32_t removed_ready = 0;

    // 防越界：远超前触发帧通常无法落盘（其 ring 槽与未播放帧冲突被 busy 拒绝），
    // sequence 可能高于 highest。若直接把 play 跳到 sequence，会得到
    // play > highest 的静音洞，并触发 hold_until_target 的静音自持循环。
    // 这里把目标 clamp 到已落盘的活边 highest：既消除静音洞，又不越过实际
    // 收到的数据。last_reanchor_sequence_ 仍记录原始触发 sequence 供诊断。
    const auto highest_snapshot = highest_seq_.load(std::memory_order_acquire);
    const auto effective = sequence < highest_snapshot ? sequence : highest_snapshot;

    // 保留已落在新接收窗口内的 READY 帧，丢弃陈旧帧。
    // WRITING 槽不处理；若其 sequence 已落后于新播放时间线，
    // producer 侧的迟到复查会回收它们。
    for (std::uint32_t i = 0; i < capacity_; ++i) {
        auto& slot = slots_[i];
        if (slot.state.load(std::memory_order_acquire) != SlotState::Ready) {
            continue;
        }
        const auto q = slot.sequence;
        const bool in_window = q >= effective && (q - effective) < capacity_;
        if (!in_window) {
            SlotState expected = SlotState::Ready;
            if (slot.state.compare_exchange_strong(expected, SlotState::Empty,
                    std::memory_order_acq_rel, std::memory_order_acquire)) {
                used_slots_.fetch_sub(1, std::memory_order_relaxed);

                ++removed_ready;
            }
        }
    }

    play_seq_.store(effective, std::memory_order_release);
    read_offset_ = 0;
    current_slot_ready_ = false;
    end_episode();
    episode_dir_ = EpisodeDir::Filling;
    publish_episode_state(episode_dir_);
    fill_episodes_.fetch_add(1, std::memory_order_relaxed);
    hold_until_target_ = true;
    last_hold_lead_ = 0;
    hold_stuck_pulls_ = 0;

    // ---- 代价与原因（2026-10-20）：累计 + 最近一次 ----
    reanchor_dropped_last_.store(removed_ready, std::memory_order_relaxed);
    if (removed_ready != 0) {
        reanchor_dropped_slots_.fetch_add(removed_ready, std::memory_order_relaxed);
    }
    last_reanchor_reason_.store(pending_reanchor_reason_.exchange(0, std::memory_order_relaxed),
        std::memory_order_relaxed);
    // Phase 2：时间线被重置 → 旧 PCM 副本作废（不得跨不连续点重复），
    // 连续缺帧/掩盖 run 一并复位（新时间线重新开始计）。
    have_last_pcm_ = false;
    conceal_active_ = false;
    conceal_run_slots_ = 0;
    underrun_run_slots_ = 0;
    // 先存 sequence 再加 count：诊断 reader 按 count>0 取 last，顺序反了会读到哨兵 MAX。
    last_reanchor_sequence_.store(sequence, std::memory_order_release);
    reanchor_count_.fetch_add(1, std::memory_order_relaxed);
    snapshot_current();

    // for debug jitter buffer stat.
#if AQUA_CLIENT_RT_DEBUG_LOG
    const auto new_highest = highest_seq_.load(std::memory_order_relaxed);
    const auto new_used = used_slots_.load(std::memory_order_relaxed);
    log_warn_fmt(
        "JitterBuffer water adjustment: REANCHOR play {}->{} highest {}->{} used {}->{} removed_ready={} hold_until_target=1",
        old_play == kNoPlaySeq ? 0 : old_play, effective,
        old_highest, new_highest, old_used, new_used, removed_ready);
#endif
}

void JitterBuffer::snapshot_current() noexcept
{
    const std::uint64_t p = play_seq_.load(std::memory_order_relaxed);
    const std::uint32_t idx = static_cast<std::uint32_t>(p % capacity_);
    auto& slot = slots_[idx];
    current_slot_ready_ = (slot.state.load(std::memory_order_acquire) == SlotState::Ready)
        && (slot.sequence == p);
}

void JitterBuffer::advance_slot() noexcept
{
    const std::uint64_t cur = play_seq_.load(std::memory_order_relaxed);
    // 先推进 play_seq 再回收槽：若先回收，producer 可在"回收完成→play_seq 未推进"
    // 的窗口里把重复 sequence 写回刚清空的槽，而迟到复查 s<play_seq 因 play_seq
    // 尚未推进而漏判，留下陈旧 READY。先推进后，迟到复查能立即拦住这类写入。
    play_seq_.store(cur + 1, std::memory_order_release);
    source_frames_consumed_.fetch_add(frame_count_, std::memory_order_relaxed);
    const std::uint32_t idx = static_cast<std::uint32_t>(cur % capacity_);
    auto& slot = slots_[idx];
    SlotState expected_ready = SlotState::Ready;
    if (slot.state.compare_exchange_strong(expected_ready, SlotState::Empty,
            std::memory_order_acq_rel, std::memory_order_acquire)) {
        used_slots_.fetch_sub(1, std::memory_order_relaxed);
    }
    read_offset_ = 0;
    snapshot_current();
}

void JitterBuffer::end_episode() noexcept
{
    episode_dir_ = EpisodeDir::None;
    publish_episode_state(episode_dir_);
    consecutive_warning_ = 0;
    fill_repeat_slots_remaining_ = 0;
    fill_replaying_current_slot_ = false;
    hold_until_target_ = false;
}

// 步长防御：clamp 到 [1, capacity]，避免自定义 step_fn 返回 0 或超大值。
std::uint32_t JitterBuffer::clamp_step(std::uint32_t raw) const noexcept
{
    return std::clamp(raw, 1u, capacity_);
}

std::int64_t JitterBuffer::take_pending_correction_frames() noexcept
{
    return pending_correction_frames_.exchange(0, std::memory_order_relaxed);
}

JitterBuffer::Action JitterBuffer::decide(std::uint64_t lead, std::uint32_t& skip_step) noexcept
{
    // 本拍只取一次 target 快照，并由它现算四个水位带：target 由 producer
    // 每个包都可能改写，分次读会让下面的判定用到不同时刻的阈值。
    const std::uint32_t target = target_slots();
    const Bands band = bands_from(target);
    // 延迟修正：把"跳/重一槽"换成源帧预算，由调用方以速率分摊执行（S5）。
    // 只在预算还不到一槽时排入，保证最多领先执行一步。
    const auto defer = [&](std::uint32_t slots, bool consume_more) {
        if (defer_cooldown_pulls_ > 0) {
            --defer_cooldown_pulls_;
            return Action::None;
        }
        const auto budget = pending_correction_frames_.load(std::memory_order_relaxed);
        if (std::abs(budget) < static_cast<std::int64_t>(frame_count_)) {
            const auto delta = static_cast<std::int64_t>(slots) * frame_count_;
            pending_correction_frames_.fetch_add(consume_more ? delta : -delta,
                std::memory_order_relaxed);
        }
        // 冷却 ≈ 一步预算被排空所需的拍数（执行器每拍至多取 k/4）。
        defer_cooldown_pulls_ = 64;
        end_episode();
        return Action::None;
    };

    if (episode_dir_ == EpisodeDir::Filling) {
        if (lead >= target) {
            // for debug jitter buffer stat.
#if AQUA_CLIENT_RT_DEBUG_LOG
            log_warn_fmt(
                "JitterBuffer water adjustment: FILL complete lead={}/{} target={} episode_steps={}",
                lead, capacity_, target, consecutive_warning_);
#endif
            end_episode();
            return Action::None;
        }
        if (hold_until_target_) {
            return Action::Hold;
        }
        if (fill_repeat_slots_remaining_ == 0 && !fill_replaying_current_slot_) {
            consecutive_warning_ += 1;
            const auto step = clamp_step(step_fn_(step_params_, consecutive_warning_));
            fill_repeat_slots_remaining_ = step;
            // for debug jitter buffer stat.
#if AQUA_CLIENT_RT_DEBUG_LOG
            log_warn_fmt(
                "JitterBuffer water adjustment: FILL continue lead={}/{} target={} step={} repeat_slots={} episode_step={}",
                lead, capacity_, target, step, fill_repeat_slots_remaining_, consecutive_warning_);
#endif
        }
        return Action::Hold;
    }

    if (episode_dir_ == EpisodeDir::Dropping) {
        if (lead <= target) {
            // for debug jitter buffer stat.
#if AQUA_CLIENT_RT_DEBUG_LOG
            log_warn_fmt(
                "JitterBuffer water adjustment: DROP complete lead={}/{} target={} episode_steps={}",
                lead, capacity_, target, consecutive_warning_);
#endif
            end_episode();
            return Action::None;
        }
        consecutive_warning_ += 1;
        skip_step = cap_step_by_target(clamp_step(step_fn_(step_params_, consecutive_warning_)), target);
        // for debug jitter buffer stat.
#if AQUA_CLIENT_RT_DEBUG_LOG
        log_warn_fmt(
            "JitterBuffer water adjustment: DROP lead={}/{} target={} step={} warning={}",
            lead, capacity_, target, skip_step, consecutive_warning_);
#endif
        if (defer_step_corrections_) {
            return defer(skip_step, true);
        }
        return Action::Skip;
    }

    // 稳态
    if (lead < band.warning_low) {
        // 低侧**不走延迟执行**：饿死（缺帧）比"重复一槽"更糟，也更容易被听出来。
        // 实测 Opus 在 lead=0-1 时每 40ms 饿死一次——延迟执行只能让修复变慢。
        // 高侧（DROP）仍然延迟执行：跳过音频只能平滑掉。
        episode_dir_ = EpisodeDir::Filling;
        publish_episode_state(episode_dir_);
        fill_episodes_.fetch_add(1, std::memory_order_relaxed);
        consecutive_warning_ = 0;
        hold_until_target_ = true;
        // for debug jitter buffer stat.
#if AQUA_CLIENT_RT_DEBUG_LOG
        log_warn_fmt(
            "JitterBuffer water adjustment: FILL enter lead={}/{} warning_low={} target={} mode=hold_until_target",
            lead, capacity_, band.warning_low, target);
#endif
        return Action::Hold;
    }
    if (lead < band.normal_low) {
        // 低侧**不走延迟执行**：饿死（缺帧）比"重复一槽"更糟，也更容易被听出来。
        // 实测 Opus 在 lead=0-1 时每 40ms 饿死一次——延迟执行只能让修复变慢。
        // 高侧（DROP）仍然延迟执行：跳过音频只能平滑掉。
        episode_dir_ = EpisodeDir::Filling;
        publish_episode_state(episode_dir_);
        fill_episodes_.fetch_add(1, std::memory_order_relaxed);
        consecutive_warning_ = 1;
        fill_repeat_slots_remaining_ = clamp_step(step_fn_(step_params_, 1));
        // for debug jitter buffer stat.
#if AQUA_CLIENT_RT_DEBUG_LOG
        log_warn_fmt(
            "JitterBuffer water adjustment: FILL enter lead={}/{} normal_low={} target={} step={} repeat_slots={}",
            lead, capacity_, band.normal_low, target, consecutive_warning_, fill_repeat_slots_remaining_);
#endif
        return Action::Hold;
    }
    if (lead <= band.normal_high) {
        consecutive_warning_ = 0;
        return Action::None;
    }
    if (lead <= band.warning_high) {
        episode_dir_ = EpisodeDir::Dropping;
        drop_episodes_.fetch_add(1, std::memory_order_relaxed);
        consecutive_warning_ = 1;
        skip_step = cap_step_by_target(clamp_step(step_fn_(step_params_, 1)), target);
        // for debug jitter buffer stat.
#if AQUA_CLIENT_RT_DEBUG_LOG
        log_warn_fmt(
            "JitterBuffer water adjustment: DROP enter lead={}/{} normal_high={} warning_high={} target={} step={}",
            lead, capacity_, band.normal_high, band.warning_high, target, skip_step);
#endif
        if (defer_step_corrections_) {
            return defer(skip_step, true);
        }
        return Action::Skip;
    }
    // deadline 高：一步跳到 60%（步长封顶 N，防御异常跨度）。
    episode_dir_ = EpisodeDir::Dropping;
    drop_episodes_.fetch_add(1, std::memory_order_relaxed);
    consecutive_warning_ = 0;
    skip_step = static_cast<std::uint32_t>(std::min<std::uint64_t>(lead - target, capacity_));
    // for debug jitter buffer stat.
#if AQUA_CLIENT_RT_DEBUG_LOG
    log_warn_fmt(
        "JitterBuffer water adjustment: DROP deadline-high lead={}/{} target={} step={}",
        lead, capacity_, target, skip_step);
#endif
    if (defer_step_corrections_) {
        return defer(skip_step, true);
    }
    return Action::Skip;
}

JitterBufferPullResult JitterBuffer::pull(std::span<std::byte> output, std::uint64_t now_ns) noexcept
{
    JitterBufferPullResult result { };
    pull_calls_.fetch_add(1, std::memory_order_relaxed);
    if (output.empty() || frame_bytes_ == 0 || (output.size() % frame_bytes_) != 0) {
        return result;
    }
    const std::uint32_t k = static_cast<std::uint32_t>(output.size() / frame_bytes_);
    if (k == 0) {
        return result;
    }
    // 端到端延迟的客户端侧分量：本次要播放的槽从"到达客户端"到"现在"等了多久。
    // 只用到达时间戳，不参与任何决策——纯测量（doc §7.11）。
    if (now_ns != 0) {
        const std::uint64_t play_now = play_seq_.load(std::memory_order_acquire);
        if (play_now != kNoPlaySeq) {
            const SlotHeader& head = slots_[static_cast<std::uint32_t>(play_now % capacity_)];
            const std::uint64_t arrived = head.arrival_ns;
            if (arrived != 0 && now_ns > arrived) {
                result.playout_age_ns = now_ns - arrived;
            }
        }
    }
    // 整包静音输出的统一收尾（pre-roll / Hold 三处提前 return 共用）：
    // 填静音 → 与此前输出尾巴混合（进静音有个淡出沿，不咔哒）→ 更新尾巴 → 统计。
    // 未启用 splice 时 arm/apply/track 全是空操作，行为与原来逐字一致。
    // 整包静音 ⇒ prev_silence_ 置位：下次真实音频是淡入点。
    const auto emit_silence_pull = [&](std::span<std::byte> out) {
        // 计数口径：只有"从真实音频进入静音"的那一次是真不连续点。若上一次输出已经
        // 是静音（持续 Hold 的第2、3…次 pull），本次 arm 的混音是恒等的，不该计数。
        // 混音本身照旧 arm（状态必须刷新），所以音频行为与改动前逐位一致。
        arm_splice(std::span<const std::byte> { }, !prev_silence_);
        std::fill(out.begin(), out.end(), silence_byte_);
        apply_blend(out);
        track_prev_tail(out);
        prev_silence_ = true;
        result.frames_filled = k;
        result.silence_frames = k;
        pull_frames_.fetch_add(k, std::memory_order_relaxed);
        pull_silence_frames_.fetch_add(k, std::memory_order_relaxed);
        record_silence_run(k);
    };
    // 每次 pull 最多消费一个最新的 reanchor 请求。延迟的请求保存在 consumer 侧私有状态，
    // 直到应用它既安全又有意义。
    const auto request = reanchor_request_seq_.exchange(kNoReanchorRequest,
        std::memory_order_acq_rel);
    if (request != kNoReanchorRequest) {
        // for debug jitter buffer stat.
#if AQUA_CLIENT_RT_DEBUG_LOG
        const auto previous_deferred = deferred_reanchor_seq_.load(std::memory_order_relaxed);
#endif

        // deferred_reanchor_seq_ 是 consumer 私有状态（原子仅为让诊断线程可读），
        // 写入用显式 store：首次请求直接落盘，后续取两者更大（reanchor 目标单调取远）。
        const auto deferred_now = deferred_reanchor_seq_.load(std::memory_order_relaxed);
        if (deferred_now == kNoReanchorRequest || request > deferred_now) {
            deferred_reanchor_seq_.store(request, std::memory_order_relaxed);
        }
        // for debug jitter buffer stat.
#if AQUA_CLIENT_RT_DEBUG_LOG
        log_warn_fmt(
            "JitterBuffer water adjustment: reanchor request received={} deferred={} previous_deferred={}",
            request, deferred_reanchor_seq_.load(std::memory_order_relaxed),
            previous_deferred == kNoReanchorRequest ? 0 : previous_deferred);
#endif
        last_hold_lead_ = 0;
        hold_stuck_pulls_ = 0;
    }

    auto highest = highest_seq_.load(std::memory_order_acquire);
    auto play = play_seq_.load(std::memory_order_acquire);

    if (deferred_reanchor_seq_ != kNoReanchorRequest) {
        // 一旦播放已越过其锚点，请求即作废。
        // 否则，当当前时间线已耗尽、或已跨越至少一个完整接收窗口时立即应用。
        // 后者是「远超前帧被保留在 JB 中」的重要快路径：发布后 highest_seq_ 已指向
        // 那个远端，若还等 play_seq >= highest_seq_ 就会被迫做 O(gap/N) 次人为跳过。
        if (play != kNoPlaySeq && play >= deferred_reanchor_seq_) {
            deferred_reanchor_seq_ = kNoReanchorRequest;
            reanchor_cancels_.fetch_add(1, std::memory_order_relaxed);
            last_hold_lead_ = 0;
            hold_stuck_pulls_ = 0;
        } else if (play != kNoPlaySeq) {
            const auto lead_now = (play <= highest) ? (highest - play + 1) : 0;
            if (play >= highest || lead_now >= capacity_) {
                const auto r = deferred_reanchor_seq_.exchange(kNoReanchorRequest,
                    std::memory_order_acq_rel);
                apply_reanchor(r);
                highest = highest_seq_.load(std::memory_order_acquire);
                play = play_seq_.load(std::memory_order_acquire);
            }
        }
    }

    // 启动与恢复使用相同的「填到 target」策略，只是此时还没有播放锚点。
    // 启动快照会二次校验，避免并发的启动前 rebase 静默锚定到已过期的窗口。
    if (play_seq_.load(std::memory_order_acquire) == kNoPlaySeq
        && deferred_reanchor_seq_ != kNoReanchorRequest) {
        const auto r = deferred_reanchor_seq_.exchange(kNoReanchorRequest,
            std::memory_order_acq_rel);
        apply_reanchor(r);
        highest = highest_seq_.load(std::memory_order_acquire);
        play = play_seq_.load(std::memory_order_acquire);
    }

    if (play_seq_.load(std::memory_order_relaxed) == kNoPlaySeq) {
        const std::uint64_t oldest1 = oldest_seq_.load(std::memory_order_acquire);
        const std::uint64_t highest1 = highest_seq_.load(std::memory_order_acquire);
        const std::uint64_t lead1 = (oldest1 <= highest1) ? (highest1 - oldest1 + 1) : 0;
        // 启动 pre-roll 水位 = startup_level（默认 50%，可调）：锚定即通知
        // 音频线程开始消费，为锚定后仍在涌入的帧留出 headroom——若等到
        // target，通知音频线程的间隙里网络推入可把低容量 JB 打满
        // （deadline-high Drop 抽搐）。锚定后 lead 位于 normal 区，
        // 稳态自然向 target 漂移，无需 FILL 干预。
        if (lead1 < startup_slots_) {
            emit_silence_pull(output);
            return result;
        }

        const std::uint64_t oldest2 = oldest_seq_.load(std::memory_order_acquire);
        const std::uint64_t highest2 = highest_seq_.load(std::memory_order_acquire);
        if (oldest1 != oldest2 || highest1 != highest2) {
            emit_silence_pull(output);
            return result;
        }

        play_seq_.store(oldest2, std::memory_order_release);
        read_offset_ = 0;
        snapshot_current();
        // for debug jitter buffer stat.
#if AQUA_CLIENT_RT_DEBUG_LOG
        log_debug_fmt(
            "JitterBuffer timeline anchor established: play_seq={} lead={}/{} startup_level(startup)={} used_slots={}",
            oldest2, lead1, capacity_, startup_slots_, used_slots_.load(std::memory_order_relaxed));
#endif
        play = oldest2;
        highest = highest2;
    }

    highest = highest_seq_.load(std::memory_order_acquire);
    play = play_seq_.load(std::memory_order_acquire);
    const std::uint64_t lead = (play <= highest) ? (highest - play + 1) : 0;

    std::uint32_t skip_step = 0;
    Action action = decide(lead, skip_step);

    if (deferred_reanchor_seq_ != kNoReanchorRequest && action == Action::Hold) {
        if (hold_stuck_pulls_ == 0) {
            last_hold_lead_ = lead;
            hold_stuck_pulls_ = 1;
        } else if (lead <= last_hold_lead_) {
            ++hold_stuck_pulls_;
        } else {
            hold_stuck_pulls_ = 1;
        }
        last_hold_lead_ = lead;

        if (hold_stuck_pulls_ >= config::JB_REANCHOR_HOLD_STUCK_PULLS) {
            // for debug jitter buffer stat（RT 侧埋点：兜底路径此前完全静默，
            // 事后只能从 reanchor_count 的跳变猜测它是否触发过）。
#if AQUA_CLIENT_RT_DEBUG_LOG
            log_warn_fmt(
                "JitterBuffer reanchor hold-stuck fallback: pulls={} lead={} last_lead={} threshold={} target={} play_seq={} highest={}",
                hold_stuck_pulls_, lead, last_hold_lead_,
                config::JB_REANCHOR_HOLD_STUCK_PULLS, target_slots(),
                play_seq_.load(std::memory_order_relaxed),
                highest_seq_.load(std::memory_order_relaxed));
#endif
            const auto r = deferred_reanchor_seq_.exchange(kNoReanchorRequest,
                std::memory_order_acq_rel);
            // 原因改写为 HoldStuck：这是**实际触发**的那条路径，比请求时记的
            // "缺口断裂"更贴近这次丢弃的真实原因。
            pending_reanchor_reason_.store(
                static_cast<std::int32_t>(ReanchorReason::HoldStuck), std::memory_order_relaxed);
            apply_reanchor(r);
            highest = highest_seq_.load(std::memory_order_acquire);
            play = play_seq_.load(std::memory_order_acquire);
            const auto new_lead = (play <= highest) ? (highest - play + 1) : 0;
            skip_step = 0;
            action = decide(new_lead, skip_step);
        }
    } else {
        last_hold_lead_ = 0;
        hold_stuck_pulls_ = 0;
    }

    if (action == Action::Hold && hold_until_target_) {
        // deadline-low / reanchor recovery：必须保证输出可播放，因此继续以静音停住 play_seq。
        emit_silence_pull(output);
        return result;
    }

    if (action == Action::Skip) {
        // for debug jitter buffer stat.
#if AQUA_CLIENT_RT_DEBUG_LOG
        const auto before_skip = play_seq_.load(std::memory_order_relaxed);
#endif
        for (std::uint32_t i = 0; i < skip_step; ++i) {
            advance_slot();
        }
        result.skipped_slots = skip_step;
        drop_skipped_slots_.fetch_add(skip_step, std::memory_order_relaxed);
        // 跳槽着陆是不连续点：后续输出头与此前尾巴混合，跳变不咔哒。
        // skip 发生在填充循环之前（filled==0），此前输出 = 上次 pull 尾巴。
        arm_splice(std::span<const std::byte> { });
        // for debug jitter buffer stat.
#if AQUA_CLIENT_RT_DEBUG_LOG
        log_warn_fmt(
            "JitterBuffer water adjustment: DROP applied play_seq {}->{} skipped_slots={} used_slots={} lead_before={}",
            before_skip, play_seq_.load(std::memory_order_relaxed), skip_step,
            used_slots_.load(std::memory_order_relaxed), lead);
#endif
    }

    std::uint32_t filled = 0;
    std::uint32_t silence = 0;
    std::uint32_t concealed = 0; // Phase 2：本次 pull 中被 repeat-last 掩盖的帧数
    // 本次 pull 已写前缀是否全是静音：静音→真实的恢复沿是不连续点（淡入），
    // 写首个非静音 chunk 前先 arm。跨 pull 的恢复由 prev_silence_ 覆盖。
    bool silent_so_far = true;
    // 首个非静音 chunk 前的 arm 判定：本 pull 已有静音前缀（filled>0），或
    // 上次 pull 全静音。连续音频（两边都有声）永不触发。
    const auto arm_on_resume = [&] {
        if (silent_so_far && (filled > 0 || prev_silence_)) {
            arm_splice(output.first(static_cast<std::size_t>(filled) * frame_bytes_));
        }
    };
    while (filled < k) {
        const std::uint64_t p = play_seq_.load(std::memory_order_relaxed);
        if (p > highest) {
            // JB 排空：时间线已越过已收到的最高序列，没有数据可播。play_seq
            // 不推进（守卫语义不变：停住等数据，而不是追着空气跑）。
            // Phase 2 扩展：排空的每 frame_count_ 帧视为一个缺失 slot，与"洞"
            // 路径共用 conceal 决策（repeat-last + 增益表淡出 + 饱和封顶）与
            // underrun run 统计——排空的包同样是 missing packet，
            // 否则 burst 到达模式下 underrun 全部走此路径，concealment 永远
            // 没有机会生效（双机实测：underrun_events 持续增长但 conceal=0）。
            const std::uint32_t remain = k - filled;
            std::uint32_t done = 0;
            while (done < remain) {
                const std::uint32_t n_slot = std::min(frame_count_, remain - done);
                // 复用缺帧 slot 判定：记 underrun run（含 max 更新）、按连续
                // 长度决定本 slot 是掩盖还是静音/饱和。
                const bool was_conceal = conceal_active_;
                on_slot_boundary(false);
                // conceal 边沿是不连续点（此前是真实音频/静音，此后是重复包）：
                // 后续输出头与此前尾巴混合，掩盖起始不咔哒。
                // conceal→静音（饱和）同样是不连续点（淡出进静音），同臂处理。
                if (conceal_active_ != was_conceal) {
                    arm_splice(output.first(static_cast<std::size_t>(filled + done) * frame_bytes_));
                }
                const auto dst = output.subspan(
                    static_cast<std::size_t>(filled + done) * frame_bytes_,
                    static_cast<std::size_t>(n_slot) * frame_bytes_);
                if (conceal_active_) {
                    // 整包重复（尾块不足一包时取头部：即将饱和转静音或被新
                    // 数据接续，"包头循环"的听感优于硬静音）。
                    std::copy_n(last_pcm_.data(), dst.size(), dst.data());
                    scale_frames(dst, n_slot, conceal_gain_q15_);
                    concealed += n_slot;
                    arm_on_resume();
                    silent_so_far = false;
                } else {
                    std::ranges::fill(dst, silence_byte_);
                    silence += n_slot;
                }
                apply_blend(dst);
                done += n_slot;
            }
            filled = k;
            break;
        }

        const std::uint32_t idx = static_cast<std::uint32_t>(p % capacity_);
        const std::uint32_t n = std::min(frame_count_ - read_offset_, k - filled);
        if (read_offset_ == 0) {
            // 槽边界刷新就绪快照：上方 p > highest 的静音守卫路径（underrun
            // 排空后）不更新 current_slot_ready_，其残留 false 会把恰好落在
            // play_seq 的新 READY 槽误判为静音并 advance 跳过；若 producer 与
            // pull 形成 1:1 步进，每帧都被同样跳过 → 播放头在静音中前行、
            // 真实数据全部丢失（underrun 恢复静默饿死）。部分槽读取期间槽
            // 不会被回收（advance 才回收），故只需在槽边界刷新。
            snapshot_current();
            // Phase 2：槽边界一次性决定本 slot 是"掩盖"还是"静音"，并结算
            // underrun run（一个 slot 只判一次，跨 pull 的部分消费沿用决策）。
            const bool was_conceal = conceal_active_;
            on_slot_boundary(current_slot_ready_);
            // conceal 进出边沿都是不连续点：进（重复包起始）与出（真实回归，
            // 内容与掩盖物不同）各混合一次；conceal→静音则是淡出，同臂处理。
            if (conceal_active_ != was_conceal) {
                arm_splice(output.first(static_cast<std::size_t>(filled) * frame_bytes_));
            }
        }
        const auto out_chunk = output.subspan(static_cast<std::size_t>(filled) * frame_bytes_,
            static_cast<std::size_t>(n) * frame_bytes_);
        if (current_slot_ready_) {
            const auto src = slot_data(idx).subspan(
                static_cast<std::size_t>(read_offset_) * frame_bytes_,
                static_cast<std::size_t>(n) * frame_bytes_);
            arm_on_resume();
            std::ranges::copy(src, out_chunk.begin());
            silent_so_far = false;
            if (conceal_enabled_) {
                // 保存本 slot 的真实 PCM 副本（定长 memcpy，slot 边界内累积成
                // 完整一包）：掩盖只能重复"已经播过的最后一个真实包"。
                std::ranges::copy(src,
                    last_pcm_.data() + static_cast<std::size_t>(read_offset_) * frame_bytes_);
                have_last_pcm_ = true;
                // 能量匹配的 context：消费真实音频就喂 EMA（含 FILL 重播——
                // 重播内容相同，重复采样只让 EMA 更快收敛到同一值，无偏差）。
                note_real_audio(src, n);
            }
        } else if (conceal_active_) {
            // Phase 2 掩盖：重复上一包 + 短淡出（不修改 sequence/timestamp）。
            arm_on_resume();
            std::copy_n(last_pcm_.data() + static_cast<std::size_t>(read_offset_) * frame_bytes_,
                out_chunk.size(), out_chunk.data());
            scale_frames(out_chunk, n, conceal_gain_q15_);
            concealed += n;
            silent_so_far = false;
        } else {
            std::ranges::fill(out_chunk, silence_byte_);
            silence += n;
        }
        apply_blend(out_chunk);
        filled += n;
        read_offset_ += n;
        if (read_offset_ == frame_count_) {
            if (action == Action::Hold && current_slot_ready_) {
                if (fill_replaying_current_slot_) {
                    // We have just finished one replay of the current slot. Start another
                    // replay if the warning step still has budget; otherwise advance normally.
                    if (fill_repeat_slots_remaining_ > 0) {
                        --fill_repeat_slots_remaining_;
                        fill_corrected_slots_.fetch_add(1, std::memory_order_relaxed);
                        // 重播起点是不连续点（槽尾→槽头）：后续输出头混合此前尾巴。
                        arm_splice(output.first(static_cast<std::size_t>(filled) * frame_bytes_));
                        read_offset_ = 0;
                        snapshot_current();
                    } else {
                        fill_replaying_current_slot_ = false;
                        advance_slot();
                    }
                } else if (fill_repeat_slots_remaining_ > 0) {
                    // The original pass over this slot is complete. Consume one replay
                    // budget and replay the same READY slot once.
                    --fill_repeat_slots_remaining_;
                    fill_replaying_current_slot_ = true;
                    fill_corrected_slots_.fetch_add(1, std::memory_order_relaxed);
                    // 首次重播起点同样是不连续点（同上）。
                    arm_splice(output.first(static_cast<std::size_t>(filled) * frame_bytes_));
                    read_offset_ = 0;
                    snapshot_current();
                } else {
                    advance_slot();
                }
            } else {
                advance_slot();
            }
        }
    }

    result.frames_filled = filled;
    result.silence_frames = silence;
    pull_frames_.fetch_add(filled, std::memory_order_relaxed);
    pull_silence_frames_.fetch_add(silence, std::memory_order_relaxed);
    // underrun = 没有真实 PCM 可用的帧：掩盖帧 + 缺帧静音。不含 pre-roll /
    // 低水位 Hold（时间轴修正）与 Drop 跳过的帧——那两种在 pull 前半段已
    // 提前 return / 不产生输出。
    const std::uint32_t underrun = silence + concealed;
    if (underrun != 0) {
        underrun_frames_.fetch_add(underrun, std::memory_order_relaxed);
    }
    record_silence_run(silence);
    track_prev_tail(output.first(static_cast<std::size_t>(filled) * frame_bytes_));
    // 整包静音 ⇒ 下次真实音频是淡入点；有真实输出则清标记。
    if (filled > 0) {
        prev_silence_ = (silence == filled);
    }
#if AQUA_CLIENT_RT_DEBUG_LOG
    // 消费侧稳态节拍（约 100Hz，RT 门内）。到达侧 JBT 说“包到了”，
    // JBP 说“这一拍播走了什么”：真实/静音/掩盖各多少、水位与目标差多少。
    // 两条线并排看才能读出采集 10ms 与渲染 10.667ms 的拍频——启动期
    // DROP 风暴以前只能靠离线仿真猜，现在直接在日志里看两条线错位。
    {
        const char* act = action == Action::Hold ? "hold"
            : (action == Action::Skip ? "skip" : "none");
        // lead 必须重算：入口处算的那个在 apply_reanchor / Skip 之后已经过期，
        // 而恰恰是这些拍最需要看水位。
        const auto p_end = play_seq_.load(std::memory_order_relaxed);
        const auto h_end = highest_seq_.load(std::memory_order_relaxed);
        const auto lead_end = (p_end != kNoPlaySeq && h_end >= p_end) ? (h_end - p_end + 1) : 0;
        log_trace_fmt(
            "JBP act={} lead={} target={} used={} play={} highest={} filled={} sil={} conc={} skipped={}",
            act, lead_end, target_slots(), used_slots_.load(std::memory_order_relaxed),
            p_end, h_end, filled, silence, concealed, result.skipped_slots);
    }
#endif
    return result;
}

void JitterBuffer::reset() noexcept
{
    log_debug_fmt("JitterBuffer reset: capacity_slots={} frame_count={} frame_bytes={}",
        capacity_, frame_count_, frame_bytes_);
    for (std::uint32_t i = 0; i < capacity_; ++i) {
        slots_[i].state.store(SlotState::Empty, std::memory_order_relaxed);
        slots_[i].sequence = 0;
    }
    play_seq_.store(kNoPlaySeq, std::memory_order_relaxed);
    // target 也要复位：reset 的契约是"回到未启动态"，而未启动态的 target 是
    // 构造值（config.target × capacity）。只清计数不清target 会让复用的实例
    // 沿用上一会话自适应控制器留下的水位带 —— 四个 band 由 band_table_ 按
    // target 现算，target 停在旧值 ⇒ 带的绝对阈值全错，且不会有任何自愈。
    target_slots_.store(initial_target_slots_, std::memory_order_relaxed);
    highest_seq_.store(0, std::memory_order_relaxed);
    oldest_seq_.store(kNoOldestSeq, std::memory_order_relaxed);
    used_slots_.store(0, std::memory_order_relaxed);
    reanchor_request_seq_.store(kNoReanchorRequest, std::memory_order_relaxed);
    push_accepted_.store(0, std::memory_order_relaxed);
    push_rejected_.store(0, std::memory_order_relaxed);
    push_rejected_late_.store(0, std::memory_order_relaxed);
    push_rejected_slot_busy_.store(0, std::memory_order_relaxed);
    push_rejected_invalid_.store(0, std::memory_order_relaxed);
    push_rejected_sanity_.store(0, std::memory_order_relaxed);
    pull_calls_.store(0, std::memory_order_relaxed);
    pull_frames_.store(0, std::memory_order_relaxed);
    pull_silence_frames_.store(0, std::memory_order_relaxed);
    fill_episodes_.store(0, std::memory_order_relaxed);
    fill_corrected_slots_.store(0, std::memory_order_relaxed);
    drop_episodes_.store(0, std::memory_order_relaxed);
    drop_skipped_slots_.store(0, std::memory_order_relaxed);
    splice_events_.store(0, std::memory_order_relaxed);
    reanchor_requests_.store(0, std::memory_order_relaxed);
    reanchor_cancels_.store(0, std::memory_order_relaxed);
    reanchor_dropped_slots_.store(0, std::memory_order_relaxed);
    reanchor_dropped_last_.store(0, std::memory_order_relaxed);
    last_reanchor_reason_.store(0, std::memory_order_relaxed);
    pending_reanchor_reason_.store(0, std::memory_order_relaxed);
    reanchor_count_.store(0, std::memory_order_relaxed);
    reanchor_sanity_rejections_.store(0, std::memory_order_relaxed);
    reanchor_sanity_pending_.store(0, std::memory_order_relaxed);
    last_reanchor_sequence_.store(kNoReanchorRequest, std::memory_order_relaxed);
    consecutive_silence_frames_.store(0, std::memory_order_relaxed);
    max_silence_run_frames_.store(0, std::memory_order_relaxed);
    episode_state_.store(0, std::memory_order_relaxed);
    read_offset_ = 0;
    current_slot_ready_ = false;
    episode_dir_ = EpisodeDir::None;
    consecutive_warning_ = 0;
    fill_repeat_slots_remaining_ = 0;
    fill_replaying_current_slot_ = false;
    hold_until_target_ = false;
    deferred_reanchor_seq_ = kNoReanchorRequest;
    last_hold_lead_ = 0;
    hold_stuck_pulls_ = 0;
    // Phase 2 concealment / 欠载状态
    have_last_pcm_ = false;
    conceal_active_ = false;
    conceal_gain_q15_ = 0;
    conceal_run_slots_ = 0;
    underrun_run_slots_ = 0;
    // 能量匹配状态：新会话的响度统计从零开始（未引导 → 系数恒 1.0）。
    conceal_energy_q15_ = kGainOneQ15;
    real_msq_ema_ = 0.0;
    have_real_msq_ema_ = false;
    // underrun_active_ 是 mark_underrun() 的边沿标志：若不复位，上一会话在欠载
    // 中结束时残留的 true 会让新会话的**首次**欠载不成立边沿（!underrun_active_
    // 为假），underrun_events_ 静默少计一次——直接影响 underrun_ratio 验收指标。
    underrun_active_ = false;
    // 镜像一并归零：reset 由控制线程调用（producer/consumer 均已停止），
    // 不归零会让诊断在复位后仍显示上一次会话的 run 长度。
    conceal_run_slots_out_.store(0, std::memory_order_relaxed);
    underrun_run_slots_out_.store(0, std::memory_order_relaxed);
    // splice 状态复位：混合计数清零，尾巴回静音（新会话淡入基准干净），
    // 上次 pull 视为静音（首包真实音频即淡入）。
    blend_remaining_ = 0;
    blend_consumed_ = 0;
    prev_silence_ = true;
    if (splice_enabled_ && !prev_sample_.empty()) {
        std::ranges::fill(prev_sample_, silence_byte_);
    }
    if (splice_enabled_ && !blend_prev_.empty()) {
        std::ranges::fill(blend_prev_, silence_byte_);
    }
    underrun_events_.store(0, std::memory_order_relaxed);
    underrun_frames_.store(0, std::memory_order_relaxed);
    max_consecutive_underrun_slots_.store(0, std::memory_order_relaxed);
    concealed_slots_.store(0, std::memory_order_relaxed);
    concealed_saturated_slots_.store(0, std::memory_order_relaxed);
    late_useful_packets_.store(0, std::memory_order_relaxed);
}

} // namespace aqua::audio
