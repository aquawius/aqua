#ifndef AQUA_AUDIO_BUFFER_JITTER_BUFFER_H
#define AQUA_AUDIO_BUFFER_JITTER_BUFFER_H

// JitterBuffer：客户端接收/回放路径上唯一的缓冲。
//
// 模型（详见 doc/buffer_design.md）：
//   - 环形固定容量 N 个 slot，每个 slot 存一个完整 AudioFrame（定长 F 个 sample frame）；
//   - 以 AudioFrame::sequence 排序/定位；播放节奏由本地回放时钟驱动；
//   - producer = 网络线程（push），consumer = 回放实时线程（pull），SPSC 无锁；
//   - 水位 W = lead_slots / N，lead_slots = highest_seq - play_seq + 1；
//   - 低水位 Fill（warning 区重复当前 READY slot 以减慢播放），高水位 Drop（跳过整槽），缺帧补 F 帧静音；
//   - 启动 pre-roll：lead 达到 startup_level（默认 50%）即建立 anchor 开始播放——锚定即通知
//     音频线程消费，为涌入中的帧留 headroom（等 target 会把低容量 JB 打满）；
//
// pull 路径禁止锁 / 堆分配 / 系统调用；所有预分配在构造（控制线程）完成。

#include "aqua/audio/audio_error.h"
#include "aqua/audio/audio_format.h"
#include "aqua/audio/audio_frame.h"
#include "aqua/audio/buffer/buffer_config.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <span>
#include <vector>

namespace aqua::audio {

// ---- 可调策略常量 ----
// 全部集中在 aqua/audio/buffer/buffer_config.h（namespace aqua::config，前缀 JB_）：
// 容量上下限、水位带比例、warning 步长曲线、reanchor 跨度 / 最小缺口 / Hold 兜底、
// concealment 上限。每个常量都写了取值理由与改动后果，调参改那里，不动本头文件。

// warning 递增步长参数与可插拔步长函数（步长单位：slot）。
struct WarningStepParams {
    std::uint32_t min_step = config::JB_WARNING_STEP_MIN_SLOTS; // 起始步长（槽）
    std::uint32_t max_step = 0; // 0 = 自动：见 config::JB_WARNING_STEP_AUTO_*
    double growth = config::JB_WARNING_STEP_GROWTH; // 每连续评估一次的倍率
};

// 返回本次调整步长（槽数）。k = 连续处于 warning 的评估次数（≥1）。
// 默认曲线为每 4 次连续评估才按 growth 增长一级，并始终受 max_step 限制。
// pull() / decide() 属于实时路径：步长函数必须是无状态、无分配、noexcept 的函数指针。
// 若未来需要带状态策略，应把状态作为 JitterBuffer 的预分配成员，而不是捕获对象。
using WarningStepFn = std::uint32_t (*)(const WarningStepParams&, std::uint32_t) noexcept;

// 默认实现：调用方已将 max_step=0 规范化为具体上限后，计算
// step = min(cap, base × growth^floor((k−1)/4))。
std::uint32_t default_warning_step(const WarningStepParams&, std::uint32_t k) noexcept;

// Phase 2 PCM concealment：缺帧时用"重复上一个有效包 + 短淡出"
// 代替硬静音，超过连续上限后转静音。
//
// 只改输出内容，不改 sequence/timestamp，不参与 target/estimator 的统计语义。
// 只做 PCM 能合理做到的事：整包重复 + 增益表淡出 + 只衰减的能量匹配 + 静音
// 封顶，不做 pitch 估计、不做波形拼接等复杂 DSP（复音音乐上 pitch 估计不可靠，
// 且 RT 线程要零分配 O(1)）。
struct ConcealmentConfig {
    // 组件默认关：JitterBuffer 作为可复用组件保持 v1 静音行为，产品默认由
    // ClientRuntime（ClientRuntimeConfig::pcm_concealment）决定。
    bool enabled = false;
    // 连续掩盖上限（包）。第 i 个被掩盖的包增益查构造期预填的 Q15 淡出表
    // （曲线见 config::JB_CONCEAL_FADE_CURVE），第 max+1 个起转静音。
    // 0 视为关闭。取值理由见 config::JB_CONCEALMENT_DEFAULT_MAX_SLOTS。
    std::uint32_t max_slots = config::JB_CONCEALMENT_DEFAULT_MAX_SLOTS;
};

// 修正拼接点的 crossfade（听感只修拼接，不动时间轴）。
// 组件默认关（v1 硬拼接行为不变），产品由 ClientRuntime 开启。
struct SpliceConfig {
    bool enabled = false;
    // crossfade 长度（采样帧）：拼接待续段的前 N 帧从最后一个已播采样线性淡出。
    // 构造期钳制到 [2, frame_count]。
    std::uint32_t xfade_frames = config::JB_SPLICE_DEFAULT_XFADE_FRAMES;
};

struct JitterBufferConfig {
    // N：环形槽数。三层同义：本字段 = ClientRuntimeConfig::jb_capacity_slots
    // = C API jb_capacity_slots（CLI --jb-capacity）。内层不带 jb_ 前缀是
    // 有意的——JitterBuffer 是可复用组件，不该感知客户端配置层的命名。
    // 容量：优先用 capacity_ms（毫秒口径，跨 codec 一致）；为 0 时才用下面的槽值。
    // 换算在构造期完成（需要 format.sample_rate 与 frame_count），存储仍按槽。
    double capacity_ms = 0.0;
    // 连续速率控制（RateActuator）在生效时，水位带只保留"兜底"职责：
    // normal_high 不再触发 DROP，只有 lead 越过 warning_high（deadline-high）才跳槽。
    // 小/中偏差交给速率执行器平滑修正——跳一整个槽永远听得见。
    bool rate_control_active = false;
    // 水位带的双侧绝对余量（毫秒）。0 = 不启用（比例带原样，单测与显式配置用）；
    // >0 时由 Runtime 在自适应会话里设成 JB_BAND_MARGIN_MS。
    double band_margin_ms = 0.0;
    // 把"跳一槽 / 重复一槽"降级为**决策**：不立刻推进播放头，而是把"要多消耗/少消耗
    // 多少源帧"记成预算，由调用方以速率形式在若干拍内平滑执行（S5）。
    // 对 Opus（pull 只占 0.7 槽）这是必须的：一槽 10ms 的瞬时跳变大于一次 pull。
    bool defer_step_corrections = false;
    std::uint32_t capacity_slots = config::JB_DEFAULT_CAPACITY_SLOTS;
    AudioFormat format; // 权威格式（必填）
    std::uint32_t frame_count = 0; // F：每 AudioFrame 的 sample frame 数（必填，来自 server）

    ConcealmentConfig concealment; // Phase 2 PCM concealment（默认关 = v1 静音）

    SpliceConfig splice; // 修正拼接 crossfade（默认关 = v1 硬拼接）

    // 固定模式下的 capacity 分数（取值理由见 buffer_config.h 同名常量）。
    // 自适应模式下整条带随 target 等比缩放，保持同一组倍率。
    double target = config::JB_TARGET_RATIO; // 恢复目标 / 稳态中心
    double normal_low = config::JB_NORMAL_LOW_RATIO; // normal 下界
    double normal_high = config::JB_NORMAL_HIGH_RATIO; // normal 上界
    double warning_low = config::JB_WARNING_LOW_RATIO; // warning/deadline 下分界
    double warning_high = config::JB_WARNING_HIGH_RATIO; // warning/deadline 上分界

    // 启动 pre-roll 水位：lead 达到该水位即锚定并通知音频线程开始消费。
    // 独立于稳态阈值序，可调（0,1]。默认 50%：早于 target 锚定给涌入
    // 中的帧留 headroom（等 target 会在通知间隙被网络推入打满低容量
    // JB → deadline-high Drop 抽搐），又高于 normal_low 提供足够的
    // 抗抖动垫层；锚定后 lead 位于 normal 区，稳态自然向 target 漂移。
    double startup_level = config::JB_STARTUP_LEVEL_RATIO;

    WarningStepParams step;
    WarningStepFn step_fn = &default_warning_step;
};

// 自适应模式的整条水位带 + 启动水位：把 band 与 startup_level
// 随 target 等比缩放地写进 cfg。**直接只改 cfg.target 是错的**——config 校验
// 强制 warning_low < normal_low < target < normal_high < warning_high
// （见 jitter_buffer.cpp 的 validate_config），把 target 折到 normal_low 之下会被
// 拒绝，自适应模式直接起不来（create 返回 InvalidArgument）。
// 缩放基准是固定模式的稳态中心 JB_TARGET_RATIO(0.6)：因此 band/target 倍率
// 恒为 0.20/0.35/0.80/0.90 ÷ 0.6 = 0.333/0.583/1.333/1.5，与 target 大小无关。
// 启动水位 = min(max(JB_ADAPTIVE_STARTUP_MIN_SLOTS, target), target 比例)。
// 供 ClientRuntime 与离线回放 harness 共用：两处若各写一份，仿真里的带几何
// 会与实际悄悄分叉（这正是 control_design 里记录过的历史事故）。
void apply_adaptive_bands(JitterBufferConfig& cfg, std::uint32_t capacity_slots,
    std::uint32_t target_slots) noexcept;

struct JitterBufferPullResult {
    std::uint32_t frames_filled = 0; // 本次实际填充帧数（== 请求帧数）
    std::uint32_t silence_frames = 0; // 其中静音帧数（缺帧 + 低水位强制静音 Hold）
    std::uint32_t skipped_slots = 0; // 本次跳过的槽数（Drop）
    // 本次开始播放的那个槽"从到达到开播"等了多久（ns）。0 = 未提供 now_ns
    // 或该槽没有到达时间戳。端到端延迟的客户端侧分量，见 doc §7.11。
    std::uint64_t playout_age_ns = 0;
};

// 当前时间轴修正方向（诊断 Gauge）。与内部 EpisodeDir 一一对应，但可跨线程读
// （原子镜像），用于回答"此刻 JB 是否正在主动修正时间轴"。
enum class JitterBufferEpisodeState : std::uint8_t {
    None = 0, // 稳态（normal 区）
    Filling = 1, // 低水位：重复/静音停住以减慢播放
    Dropping = 2, // 高水位：跳过整槽以追上
};

[[nodiscard]] constexpr const char* jitter_buffer_episode_state_name(
    JitterBufferEpisodeState state) noexcept
{
    switch (state) {
    case JitterBufferEpisodeState::None:
        return "none";
    case JitterBufferEpisodeState::Filling:
        return "filling";
    case JitterBufferEpisodeState::Dropping:
        return "dropping";
    }
    return "unknown";
}

class JitterBuffer {
public:
    // 校验 config（capacity/format/frame_count/阈值序）并构造；非法 → InvalidArgument，
    // 分配失败 → BackendFailed。
    static std::expected<std::unique_ptr<JitterBuffer>, AudioError>
    create(const JitterBufferConfig& config);

    JitterBuffer(const JitterBuffer&) = delete;
    JitterBuffer& operator=(const JitterBuffer&) = delete;
    ~JitterBuffer();

    // producer（网络线程）。true = 接受；false = 丢弃（大小不符/迟到/槽冲突/重复，
    // 或超过 reanchor 允许的荒谬跨度）。远超前帧（s >= play_seq + N）不再直接丢弃：
    // 接受并记录 reanchor request；由 consumer 在 pull() 中选择安全时机应用。
    // arrival_ns：该帧**到达客户端**的单调时钟时刻（ns）。只用于测量 playout 年龄，
    // 不参与任何控制律；0 = 不测（既有调用方零改动）。
    bool push(const AudioFrame& frame, std::uint64_t arrival_ns = 0) noexcept;

    // consumer（回放实时线程）。output 必须按 frame_bytes_ 对齐；未对齐请求直接返回 0，
    // 不阻塞、不加锁、不分配。正常路径始终填满 output（真实数据 + 静音）。
    // now_ns：调用方的单调时钟（ns），用于算出本次播放槽的等待时长。0 = 不测。
    JitterBufferPullResult pull(std::span<std::byte> output, std::uint64_t now_ns = 0) noexcept;

    // 诊断/测试接口（bytes 不参与水位控制）。统计仅描述当前 JB 实例生命周期；
    // sanity rejection 总数与 Runtime 的 pending 通知分开维护。
    [[nodiscard]] std::uint32_t capacity_slots() const noexcept { return capacity_; }
    [[nodiscard]] std::uint32_t used_slots() const noexcept;
    [[nodiscard]] std::size_t capacity_bytes() const noexcept { return capacity_bytes_; }
    [[nodiscard]] std::size_t used_bytes() const noexcept;
    [[nodiscard]] double water_level() const noexcept;
    [[nodiscard]] std::uint64_t reanchor_count() const noexcept { return reanchor_count_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t reanchor_sanity_rejections() const noexcept { return reanchor_sanity_rejections_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t last_reanchor_sequence() const noexcept { return last_reanchor_sequence_.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t take_reanchor_sanity_rejections() noexcept { return reanchor_sanity_pending_.exchange(0, std::memory_order_acq_rel); }
    // 源帧守恒（诊断）：推入 F 帧 = 一个槽；播放头每前进一步 = 一个槽。
    // 两者之差必须等于 lead（±1），否则水位记账就是错的。
    [[nodiscard]] std::uint64_t source_frames_pushed() const noexcept
    {
        return source_frames_pushed_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t source_frames_consumed() const noexcept
    {
        return source_frames_consumed_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint64_t push_accepted() const noexcept { return push_accepted_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t push_rejected() const noexcept { return push_rejected_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t push_rejected_late() const noexcept { return push_rejected_late_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t push_rejected_slot_busy() const noexcept { return push_rejected_slot_busy_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t push_rejected_invalid() const noexcept { return push_rejected_invalid_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t push_rejected_sanity() const noexcept { return push_rejected_sanity_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t pull_calls() const noexcept { return pull_calls_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t pull_frames() const noexcept { return pull_frames_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t pull_silence_frames() const noexcept { return pull_silence_frames_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t fill_episodes() const noexcept { return fill_episodes_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t fill_corrected_slots() const noexcept { return fill_corrected_slots_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t drop_episodes() const noexcept { return drop_episodes_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t drop_skipped_slots() const noexcept { return drop_skipped_slots_.load(std::memory_order_relaxed); }
    // splice（crossfade）被 arm 的次数：每处不连续点一次；稳态连续音频永不触发
    // （arm 只在 DROP 着陆 / FILL 重播 / conceal 进出 / 进出静音 / reanchor 后静音
    // 这些点上调用）。此前只能靠耳朵判断"现场 crossfade 多频繁、是否连发"，这是
    // 让它可见的最小口径——诊断侧用 rate() 直接给出每秒次数。
    [[nodiscard]] std::uint64_t splice_events() const noexcept { return splice_events_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t reanchor_requests() const noexcept { return reanchor_requests_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t reanchor_cancels() const noexcept { return reanchor_cancels_.load(std::memory_order_relaxed); }
    // ---- reanchor 的代价与原因（2026-10-20）----
    // 代价：一次 reanchor 把**已经就绪**的槽扔掉了多少个。这是"这次重锚吃掉了
    // 我 N×F 帧音频"的直接答案（丢弃量此前只在 AQUA_CLIENT_RT_DEBUG_LOG 下统计）。
    [[nodiscard]] std::uint64_t reanchor_dropped_slots() const noexcept
    {
        return reanchor_dropped_slots_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint32_t reanchor_dropped_last() const noexcept
    {
        return reanchor_dropped_last_.load(std::memory_order_relaxed);
    }
    // 最近一次 reanchor 的原因（ReanchorReason）：
    // 0=未知 1=缺口断裂（producer 远超前） 2=启动前远超前 3=Hold 卡死兜底
    [[nodiscard]] std::int32_t last_reanchor_reason() const noexcept
    {
        return last_reanchor_reason_.load(std::memory_order_relaxed);
    }

    // ---- Phase 2 欠载预算 ----
    // underrun = "播放头推进到没有真实 PCM 可用的 slot"，与静音不是一回事：
    // concealment 开启后这些帧被 repeat-last 掩盖（计入 underrun，不计入 silence）；
    // pre-roll 与低水位 Hold 的静音是时间轴修正，不计入 underrun。
    [[nodiscard]] std::uint64_t underrun_events() const noexcept { return underrun_events_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t underrun_frames() const noexcept { return underrun_frames_.load(std::memory_order_relaxed); }
    // 最长连续缺帧 slot run（单次 underrun 的包数），验收"单次≤5 包"用。
    // 口径 = config::JB_CONCEALMENT_DEFAULT_MAX_SLOTS：被完整掩盖的 run 同样计入
    // 欠载（见 underrun_frames），所以掩盖上限抬高时这条验收线必须跟着抬。
    [[nodiscard]] std::uint64_t max_consecutive_underrun_slots() const noexcept { return max_consecutive_underrun_slots_.load(std::memory_order_relaxed); }
    // ---- Phase 2 concealment 计数 ----
    [[nodiscard]] std::uint64_t concealed_slots() const noexcept { return concealed_slots_.load(std::memory_order_relaxed); }
    // 超过连续上限、退回静音的 slot 数（conceal 被封顶的次数）。
    [[nodiscard]] std::uint64_t concealed_saturated_slots() const noexcept { return concealed_saturated_slots_.load(std::memory_order_relaxed); }
    // 迟到包里"本可用"的数量：落后播放头不超过 conceal 窗口（max_slots），
    // 即它到达时对应的 slot 还在被掩盖——用于判断 late/reorder 值不值得接
    // （本阶段继续 drop，只记录 usefulness potential）。
    [[nodiscard]] std::uint64_t late_useful_packets() const noexcept { return late_useful_packets_.load(std::memory_order_relaxed); }
    // ---- 当前缺帧 / 掩盖 run（Gauge：回答"此刻听感在发生什么"）----
    // 上面两个是累计计数，这两个是**当前连续长度**：0 = 未在掩盖 / 未缺帧。
    // consumer RT 线程写、诊断线程 relaxed 读；由 record_silence_run()（pull()
    // 全部路径的唯一汇聚点）一次发布，故不需要把 RT 私有的计数器原子化。
    [[nodiscard]] std::uint32_t conceal_run_slots() const noexcept
    {
        return conceal_run_slots_out_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint32_t underrun_run_slots() const noexcept
    {
        return underrun_run_slots_out_.load(std::memory_order_relaxed);
    }

    // ---- 时间轴位置（Gauge：water_level 是归一化的，lead/sequence 才是绝对值）----
    // lead_slots = highest - play + 1（未锚定时以 oldest 代 play，与 water_level 同口径）。
    // water=0.48 且 lead=1 与 water=0.48 且 lead=40 是完全不同的两件事：
    // 前者说明大量 slot 分布在 playhead 后面的空洞里（sparse JB 尤其重要）。
    [[nodiscard]] std::uint32_t lead_slots() const noexcept;
    // 播放头序列（未锚定 = 0）。highest_received_sequence 为已收到的最高序列。
    [[nodiscard]] std::uint64_t play_sequence() const noexcept;
    // 播放头是否已锚定。未锚定（pre-roll / 还没达到 startup 水位）时所有
    // "年龄"类指标都不可解读——它们会读成 0。
    [[nodiscard]] bool started() const noexcept;
    [[nodiscard]] std::uint64_t highest_received_sequence() const noexcept;
    // 本场（或上次重锚）以来**见过的最旧序列**（单调跟踪，只减不增）。它**不是**
    // "当前仍在缓冲里的最旧槽"——ring 淘汰旧槽时不会回写它，所以
    // highest − oldest 是**会话跨度**而不是占用。要看洞里有多少，用
    // lead_slots − used_slots（区间空洞）。
    [[nodiscard]] std::uint64_t oldest_received_sequence() const noexcept
    {
        return oldest_seq_.load(std::memory_order_relaxed);
    }
    // ---- 开关与配置的可见性（诊断：0 = 没触发 还是 功能没开？）----
    [[nodiscard]] bool conceal_enabled() const noexcept { return conceal_enabled_; }
    [[nodiscard]] std::uint32_t conceal_max_slots() const noexcept { return conceal_max_slots_; }
    [[nodiscard]] bool splice_enabled() const noexcept { return splice_enabled_; }
    [[nodiscard]] std::uint32_t splice_xfade_frames() const noexcept { return splice_xfade_; }
    [[nodiscard]] std::uint32_t startup_slots() const noexcept { return startup_slots_; }
    [[nodiscard]] std::uint32_t initial_target_slots() const noexcept { return initial_target_slots_; }
    // 一次 target 快照下的一组水位带（槽）。四个值同源：诊断要解释「JB 为什么
    // 没达到 target」时应整体取用 bands()，不要连着读四个单值——target 可能在
    // 这期间被 producer 改写，四次读会来自不同快照。
    struct Bands {
        std::uint32_t warning_low = 0;
        std::uint32_t normal_low = 0;
        std::uint32_t normal_high = 0;
        std::uint32_t warning_high = 0;
    };
    // 当前 target 下的四个水位带（同一快照）。
    [[nodiscard]] Bands bands() const noexcept;

    // Phase 1 自适应 target 读（push strand 写 set_target_slots，RT/诊断读）。
    // 取走"待执行的修正预算"（正 = 多消耗，负 = 少消耗），单位：源帧。
    // 只在 defer_step_corrections 打开时有非零值。
    std::int64_t take_pending_correction_frames() noexcept;
    [[nodiscard]] std::int64_t pending_correction_frames() const noexcept
    {
        return pending_correction_frames_.load(std::memory_order_relaxed);
    }
    // 调用方执行不完时把余量还回来（预算守恒）。
    void refund_correction_frames(std::int64_t frames) noexcept
    {
        pending_correction_frames_.fetch_add(frames, std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint32_t target_slots() const noexcept
    {
        return target_slots_.load(std::memory_order_relaxed);
    }
    // Phase 1 自适应 target 写入（push strand 写，RT/诊断读；钳制 [1, capacity]）。
    // 只写 target 一个原子：四个带值由构造期预计算的带表按 target 现算，不存在
    // 「target 已更新、band 还是旧值」的中间态。
    void set_target_slots(std::uint32_t slots) noexcept;
    // 单个水位带（槽，只读）。只关心某一个带时用；要同时看多个带请用 bands()。
    [[nodiscard]] std::uint32_t warning_low_slots() const noexcept
    {
        return band_slots(target_slots(), BandWarningLow);
    }
    [[nodiscard]] std::uint32_t normal_low_slots() const noexcept
    {
        return band_slots(target_slots(), BandNormalLow);
    }
    [[nodiscard]] std::uint32_t normal_high_slots() const noexcept
    {
        return band_slots(target_slots(), BandNormalHigh);
    }
    [[nodiscard]] std::uint32_t warning_high_slots() const noexcept
    {
        return band_slots(target_slots(), BandWarningHigh);
    }

    // ---- 断流的"形状"（pull_silence_frames 只给累计值，分不出形状）----
    // silence_frames=500 既可能是 500 个独立的 1-frame gap（网络抖动，可接受），
    // 也可能是连续 500 帧 blackout（瞬断/设备切换/UDP burst loss，严重）。
    // consecutive = 当前连续静音 run（非静音归零）；max_run = 本次运行最长 run。
    [[nodiscard]] std::uint64_t consecutive_silence_frames() const noexcept
    {
        return consecutive_silence_frames_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t max_silence_run_frames() const noexcept
    {
        return max_silence_run_frames_.load(std::memory_order_relaxed);
    }

    // ---- 当前 episode 状态（Gauge）----
    // fill_episodes/drop_episodes 是历史计数；这两个回答"此刻是否正在修正"。
    [[nodiscard]] JitterBufferEpisodeState episode_state() const noexcept
    {
        return static_cast<JitterBufferEpisodeState>(
            episode_state_.load(std::memory_order_relaxed));
    }

    // ---- reanchor 的待处理状态 ----
    // reanchor_requests=20 但 reanchor_count=3 时，无法区分"20 次请求最终都取消了"
    // 与"还有请求在排队等 consumer 应用"。pending/target 补齐这一信息。
    [[nodiscard]] bool reanchor_pending() const noexcept;
    // 待应用的目标序列（无待处理 = 0）。
    [[nodiscard]] std::uint64_t reanchor_target_sequence() const noexcept;

    // 复位到未启动态。要求 producer / consumer 两侧均已停止（文档约定）。
    void reset() noexcept;

private:
    explicit JitterBuffer(const JitterBufferConfig& config);

    struct SlotHeader; // 定义见 .cpp

    // 固定配置
    std::uint32_t capacity_ = 0;
    // 水位带高侧的绝对余量（槽）：由 JB_BAND_MIN_HIGH_MARGIN_MS 在构造期换算，
    // 保证 PCM 与 Opus 得到相同的物理余量。
    std::uint32_t band_min_high_margin_slots_ = 1;
    bool rate_control_active_ = false;
    bool band_margin_active_ = false;
    bool defer_step_corrections_ = false;
    // 冷却：排入一步后至少等它被执行器排空（约 6-8 拍），否则每拍都排一步，
    // 预算永远满额 → 过度消费 → 缓冲被抽干（实测 Opus 15s 内 185 次）。
    std::uint32_t defer_cooldown_pulls_ = 0;
    std::atomic<std::int64_t> pending_correction_frames_ { 0 };
    std::atomic<std::uint64_t> source_frames_pushed_ { 0 };
    std::atomic<std::uint64_t> source_frames_consumed_ { 0 };
    std::uint32_t frame_count_ = 0;
    std::uint32_t frame_bytes_ = 0;
    std::byte silence_byte_ { 0 };
    std::size_t slot_bytes_ = 0;
    std::size_t capacity_bytes_ = 0;
    // Phase 2 concealment 需要按样本缩放（淡出），因此保留编码几何：
    // 只在构造期读取，pull 路径无分支开销之外的额外成本。
    AudioFormat format_;
    std::uint32_t bytes_per_sample_ = 0;
    // 存储：N 个槽头 + 一段连续 PCM 存储
    std::unique_ptr<SlotHeader[]> slots_;
    std::vector<std::byte> storage_;

    // producer/consumer 共享原子状态
    std::atomic<std::uint64_t> play_seq_;
    std::atomic<std::uint64_t> highest_seq_;
    std::atomic<std::uint64_t> oldest_seq_;
    std::atomic<std::uint32_t> used_slots_;

    // producer -> consumer 的单向控制 mailbox。非哨兵值表示请求
    // 重新锚定播放时间线；由 consumer 在 pull() 中应用。
    std::atomic<std::uint64_t> push_accepted_ { 0 };
    std::atomic<std::uint64_t> push_rejected_ { 0 };
    std::atomic<std::uint64_t> push_rejected_late_ { 0 };
    std::atomic<std::uint64_t> push_rejected_slot_busy_ { 0 };
    std::atomic<std::uint64_t> push_rejected_invalid_ { 0 };
    std::atomic<std::uint64_t> push_rejected_sanity_ { 0 };
    std::atomic<std::uint64_t> pull_calls_ { 0 };
    std::atomic<std::uint64_t> pull_frames_ { 0 };
    std::atomic<std::uint64_t> pull_silence_frames_ { 0 };
    std::atomic<std::uint64_t> fill_episodes_ { 0 };
    std::atomic<std::uint64_t> fill_corrected_slots_ { 0 };
    std::atomic<std::uint64_t> drop_episodes_ { 0 };
    std::atomic<std::uint64_t> drop_skipped_slots_ { 0 };
    std::atomic<std::uint64_t> splice_events_ { 0 }; // 见同组访问器注释
    std::atomic<std::uint64_t> reanchor_requests_ { 0 };
    std::atomic<std::uint64_t> reanchor_cancels_ { 0 };
    std::atomic<std::uint64_t> reanchor_dropped_slots_ { 0 }; // 累计丢弃的已就绪槽
    std::atomic<std::uint32_t> reanchor_dropped_last_ { 0 }; // 最近一次丢弃量
    std::atomic<std::int32_t> last_reanchor_reason_ { 0 }; // ReanchorReason
    std::atomic<std::int32_t> pending_reanchor_reason_ { 0 }; // 随请求带过去的原因
    // Phase 2 欠载预算 / concealment / late usefulness。
    // 写者单一（underrun_* 与 concealed_* 由 consumer RT 写，late_useful 由
    // producer 写），诊断线程 relaxed 读，故用原子而非普通字段。
    std::atomic<std::uint64_t> underrun_events_ { 0 };
    std::atomic<std::uint64_t> underrun_frames_ { 0 };
    std::atomic<std::uint64_t> max_consecutive_underrun_slots_ { 0 };
    std::atomic<std::uint64_t> concealed_slots_ { 0 };
    std::atomic<std::uint64_t> concealed_saturated_slots_ { 0 };
    // 迟到包里本可用的数量（producer 写，诊断线程 relaxed 读）：见上方 §14 说明。
    std::atomic<std::uint64_t> late_useful_packets_ { 0 };
    // 断流形状（consumer 写，诊断线程 relaxed 读）
    std::atomic<std::uint64_t> consecutive_silence_frames_ { 0 };
    std::atomic<std::uint64_t> max_silence_run_frames_ { 0 };
    // conceal/underrun run 的诊断发布镜像（consumer 写，诊断线程 relaxed 读）。
    // 真正的计数器 conceal_run_slots_ / underrun_run_slots_ 是 consumer 私有的
    // 普通成员（不进原子化，RT 热路径零改动）；这一对镜像在 record_silence_run()
    // 里一次同步发布，跨线程读只读镜像。
    std::atomic<std::uint32_t> conceal_run_slots_out_ { 0 };
    std::atomic<std::uint32_t> underrun_run_slots_out_ { 0 };
    // 当前 episode 方向的跨线程镜像（与 consumer 私有的 episode_dir_ 同步更新）
    std::atomic<std::uint8_t> episode_state_ { 0 };

    std::atomic<std::uint64_t> reanchor_request_seq_;
    std::atomic<std::uint64_t> reanchor_count_;
    std::atomic<std::uint64_t> reanchor_sanity_rejections_;
    std::atomic<std::uint64_t> reanchor_sanity_pending_ { 0 };
    std::atomic<std::uint64_t> last_reanchor_sequence_;

    // consumer 独占状态（实时线程内）
    std::uint32_t read_offset_ = 0;
    bool current_slot_ready_ = false;
    // 与公开的 JitterBufferEpisodeState 同义（None/Filling/Dropping），只是
    // consumer 私有的非原子版本（publish_episode_state 做原子镜像发布）。
    enum class EpisodeDir : std::uint8_t { None,
        Filling,
        Dropping };
    EpisodeDir episode_dir_ = EpisodeDir::None;
    std::uint32_t consecutive_warning_ = 0;
    std::uint32_t fill_repeat_slots_remaining_ = 0; // 尚未开始重播的 slot 数（warning 区）
    bool fill_replaying_current_slot_ = false; // 当前 slot 是否处于 warning FILL 重播阶段
    bool hold_until_target_ = false;
    // 延迟的 reanchor 目标（consumer 私有）。原子化只为让 reanchor_pending()
    // 能被诊断线程读取；读写都在 consumer 线程，故一律 relaxed。
    std::atomic<std::uint64_t> deferred_reanchor_seq_ {
        std::numeric_limits<std::uint64_t>::max()
    };
    std::uint64_t last_hold_lead_ = 0;
    std::uint32_t hold_stuck_pulls_ = 0;
    // reanchor 探测日志的节流计数（producer 侧；仅控制面日志开启时有意义）。
    // 见 config::JB_CONTROL_LOG_REANCHOR_PROBE_EVERY。
    // [[maybe_unused]]：只有 AQUA_CLIENT_JB_TARGET_CONTROL_DEBUG_LOG 打开时才会被读，而该宏仅对
    // core 目标 PRIVATE（测试与其它 TU 看不到）——这里**不能**用 #if 包住，否则各 TU 看到的
    // 类布局会不一致（私有尾字段偏移改变）。宏关闭时 clang 会报 -Wunused-private-field，
    // 用属性表达"按构建配置可能不用"。
    [[maybe_unused]] std::uint32_t reanchor_probe_log_throttle_ = 0;

    // ---- Phase 2 concealment 消费侧私有状态（全部只在 RT consumer 线程写）----
    bool conceal_enabled_ = false; // 归一化后的开关（config.enabled && max_slots > 0）
    std::uint32_t conceal_max_slots_ = 0; // 连续掩盖上限（包）
    std::vector<std::byte> last_pcm_; // 上一个真实 slot 的 PCM 副本（构造期预分配 slot_bytes_）
    bool have_last_pcm_ = false; // 从未播过真实 PCM / reanchor 后作废
    bool conceal_active_ = false; // 当前 slot 正在被 repeat-last 掩盖
    std::uint32_t conceal_gain_q15_ = 0; // 当前掩盖 slot 的增益（Q15，32768 = 1.0）
    std::uint32_t conceal_run_slots_ = 0; // 当前连续掩盖 slot 数（出现真实数据归零）
    std::uint32_t underrun_run_slots_ = 0; // 当前连续缺帧 slot 数（出现真实数据归零）
    bool underrun_active_ = false; // 当前是否处于"无真实 PCM"状态（event 边沿检测）
    // 淡出增益表：构造期按 config::JB_CONCEAL_FADE_CURVE 公式填充（长度 =
    // conceal_max_slots_），RT 侧 conceal_gain_for 只查表，无浮点无分配。
    std::vector<std::uint32_t> conceal_gain_table_;
    // 能量系数（Q15，32768 = 1.0）：进入掩盖（run_index==0）时由
    // update_conceal_energy() 算一次并冻结整个 episode，与淡出表乘法叠加。
    std::uint32_t conceal_energy_q15_ = 32768;
    // 能量匹配的 context：最近真实音频每样本均方（mean-square）的 EMA。
    // 首个真实 chunk 直接引导（否则 0 起步会让开局十余槽的 context 偏低、
    // 早期掩盖被过度衰减）；之后按 chunk 帧数比例更新（时间常数
    // config::JB_CONCEAL_ENERGY_EMA_SLOTS 槽）。reanchor 不重置（仍是近期
    // 真实响度），reset() 清零。
    double real_msq_ema_ = 0.0;
    bool have_real_msq_ema_ = false; // EMA 未引导：能量系数恒 1.0
    double ema_alpha_per_frame_ = 0.0; // = 1 / (EMA_SLOTS × frame_count_)，构造期算好
    // 注意：`msq` = **mean square**（均方能量），不是毫秒。这里曾经写成 `_ms`，
    // 与毫秒撞名，读代码时极易误判单位。
    double energy_silence_msq_ = 0.0; // 近静音阈值 = full_scale² × JB_CONCEAL_SILENCE_MS_RATIO

    // ---- splice crossfade（全部只在 RT consumer 线程读写）----
    // 开关与归一化参数（构造期定形）：xfade_ 已钳制到 [2, frame_count_]，
    // 未启用时为 0（零开销：arm/apply 全是单分支直接返回）。
    bool splice_enabled_ = false;
    std::uint32_t splice_xfade_ = 0; // crossfade 长度（采样帧）
    // blend_prev_：arm 时刻"最后一个已播采样"（一采样帧，含全部声道）；
    // prev_sample_：上次 pull 输出的最后一个采样（跨 pull 结转）。
    // crossfade = 从 blend_prev_ 淡出到新内容（out[j] 起点精确等于 blend_prev_，
    // 与耳朵刚听到的值连续）。两者构造期预分配（frame_bytes），prev 初始化为静音。
    std::vector<std::byte> blend_prev_;
    std::vector<std::byte> prev_sample_;
    std::uint32_t blend_remaining_ = 0; // 待混合的后续输出帧数（可跨 pull 结转）
    std::uint32_t blend_consumed_ = 0; // 已消费的混合权重步数
    // 上次 pull 是否全是静音（pre-roll / Hold / 排空）：下次真实音频到来是不
    // 连续点（淡入），输出前先 arm。构造/reset 置 true（流首包即淡入）。
    bool prev_silence_ = true;

    // 构造时预计算的整数阈值
    std::uint32_t startup_slots_ = 0;
    // Phase 1 自适应 target：push strand 经 set_target_slots 写，consumer RT
    // 与诊断线程读（一写多读，relaxed 原子）。warning/normal 带以 target 为
    // 基准按 create 时的比例跟随（存 multiplier，不存绝对值），保证 target
    // 降到个位数时带区间不脱钩；固定模式（从不调 set）下与旧行为逐值一致。
    std::atomic<std::uint32_t> target_slots_ { 1 };
    // 构造期的初始 target（= max(1, round_pct(config.target, capacity_))）。
    // reset() 用它把 target_slots_ 复位回构造语义——否则在一个已收敛（自适应
    // 已把 target 挪走）的实例上复用，水位带仍按上一会话的 target 算。
    std::uint32_t initial_target_slots_ = 1;
    double band_wl_per_target_ = 0.0;
    double band_nl_per_target_ = 0.0;
    double band_nh_per_target_ = 0.0;
    double band_wh_per_target_ = 0.0;
    // 水位带查找表：band_table_[target * BandCount + Band*]，target ∈ [0, capacity_]。
    // 构造期一次性预计算，此后只读。带值不再各自存成原子，而是由「本拍 target」
    // 查表现算——decide() 与诊断因此只能读到同一 target 下的一组带，从根上消除
    // 旧实现「target 与四个带分五次独立 store、RT 侧分五次读」的撕裂窗口。
    std::vector<std::uint32_t> band_table_;

    // 可插拔步长
    WarningStepParams step_params_;
    WarningStepFn step_fn_ = nullptr;

    // 带表列号（band_table_ 的第二维下标）。
    enum : std::uint32_t {
        BandWarningLow = 0,
        BandNormalLow,
        BandNormalHigh,
        BandWarningHigh,
        BandCount
    };
    // 查表：target（调用方保证已在 [0, capacity_]）→ 该带的槽数。无浮点、
    // 无分配、无锁，RT 安全。
    [[nodiscard]] std::uint32_t band_slots(std::uint32_t target, std::uint32_t which) const noexcept
    {
        const std::uint32_t t = target > capacity_ ? capacity_ : target;
        return band_table_[static_cast<std::size_t>(t) * BandCount + which];
    }
    // 给定 target 快照一次算出四个带（decide() 与 bands() 共用，保证同源）。
    [[nodiscard]] Bands bands_from(std::uint32_t target) const noexcept
    {
        Bands b;
        b.warning_low = band_slots(target, BandWarningLow);
        b.normal_low = band_slots(target, BandNormalLow);
        b.normal_high = band_slots(target, BandNormalHigh);
        b.warning_high = band_slots(target, BandWarningHigh);
        return b;
    }

    [[nodiscard]] std::span<std::byte> slot_data(std::uint32_t idx) noexcept;

    void snapshot_current() noexcept;
    void advance_slot() noexcept;
    void end_episode() noexcept;
    // episode_dir_ 的原子镜像同步（consumer 线程内调用，relaxed 写）。
    // 枚举与公开值一一对应（None=0/Filling=1/Dropping=2），直接 static_cast；
    // 对应关系由下面的 static_assert 钉死，重排任一枚举都会编译失败。
    void publish_episode_state(EpisodeDir dir) noexcept
    {
        episode_state_.store(
            static_cast<std::uint8_t>(static_cast<JitterBufferEpisodeState>(dir)),
            std::memory_order_relaxed);
    }
    static_assert(static_cast<std::uint8_t>(EpisodeDir::None) == 0
            && static_cast<std::uint8_t>(EpisodeDir::Filling) == 1
            && static_cast<std::uint8_t>(EpisodeDir::Dropping) == 2,
        "EpisodeDir 必须与 JitterBufferEpisodeState 同值（publish_episode_state 直接 cast）");
    // 静音 run 结算：连续静音累加并刷新 max，出现真实数据即归零。
    void record_silence_run(std::uint32_t silence_frames) noexcept;
    enum class ReanchorReason : std::int32_t {
        Unknown = 0,
        GapBreak = 1, // 缺口断裂：producer 侧"远超前"超过容量
        PrestartAhead = 2, // 启动前就远超前（首锚点重建）
        HoldStuck = 3, // 消费侧 Hold 卡死兜底
    };
    void request_reanchor(std::uint64_t sequence, ReanchorReason reason = ReanchorReason::Unknown) noexcept;
    void apply_reanchor(std::uint64_t sequence) noexcept;

    // ---- Phase 2 concealment（RT consumer 线程内调用）----
    // 槽边界判定：本 slot 有真实数据 → 复位连续计数；无数据 → 进入缺帧处理，
    // 决定"repeat-last 掩盖 / 静音"，并结算 underrun run 与 counters。
    void on_slot_boundary(bool ready) noexcept;
    // 进入"无真实 PCM"状态（边沿计数）：缺帧 slot 与"JB 排空"守卫路径都走这里。
    // 排空路径（play > highest）不推进 slot，故只记 event，不计 slot run。
    void mark_underrun() noexcept;
    // 当前掩盖 slot 的增益：淡出表[run_index] × 能量系数（Q15 乘法折叠，
    // 一次整数乘加）。run_index = 已连续掩盖的 slot 数；越界返回 0。
    [[nodiscard]] std::uint32_t conceal_gain_for(std::uint32_t run_index) const noexcept;
    // 进入掩盖（run_index==0）时算一次能量系数并冻结整个 episode：
    // scale = min(1, √(real_msq_ema_ / last_msq))——只许衰减（"鬼畜鼓点"防重播），
    // 不许放大（放大本底噪声不如原样重复）。EMA 未引导 / last 近静音 /
    // 比值落在死区内 → 1.0（稳态内容保持逐字重复）。每 episode 一次 sqrt，
    // 不在样本循环内。
    void update_conceal_energy() noexcept;
    // 消费真实 chunk 时更新能量 EMA（首个 chunk 直接引导）。conceal 关闭时
    // 单分支直接返回（零开销）。
    void note_real_audio(std::span<const std::byte> src, std::uint32_t frames) noexcept;
    // src 前 frames 帧的每样本均方（mean-square，各 PCM 编码逐样本处理，
    // 结构同 scale_frames）。能量估计不追求精确：S32 满幅求和超 double
    // 53 位尾数是允许的精度损失。
    [[nodiscard]] double mean_square(std::span<const std::byte> src, std::uint32_t frames) const noexcept;
    // 把 frames 个 sample frame 按 Q15 增益原地缩放（各 PCM 编码逐样本处理）。
    void scale_frames(std::span<std::byte> dst, std::uint32_t frames, std::uint32_t gain_q15) const noexcept;
    // 拼接点 arm：记录"最后一个已播采样"进 blend_prev_（output_prefix 非空取
    // 其尾帧，否则沿用上次 pull 的尾帧），后续输出的前 xfade_ 帧从它淡出。
    // output_prefix = 本次 pull 已写的前缀（可为空）。未启用时直接返回；
    // 只在不连续点调用，连续音频永不触发。
    // 重新 arm 一次 splice（crossfade）：把混音基准刷成"上一个已播采样"并重置淡化
    // 进度。is_discontinuity 只影响 splice_events_ 计数——混音状态两者一致刷新，
    // 因为"静音→静音"也要保持状态自洽，但它不是不连续点。详见实现处注释。
    void arm_splice(std::span<const std::byte> output_prefix,
        bool is_discontinuity = true) noexcept;
    // 对刚写好的 chunk 应用待混合（chunk 头部 min(剩余, chunk) 帧）。
    // 不改变 chunk 长度与时间轴，只改拼接处的样本值。
    void apply_blend(std::span<std::byte> chunk) noexcept;
    // 跨 pull 更新 prev_sample_（取 prefix 尾帧；空 prefix 不动）。
    void track_prev_tail(std::span<const std::byte> output_prefix) noexcept;
    // dst 前 frames 帧从 blend_prev_ 淡出（total = X，start = 已消费步数）：
    // out[j] = prev + (cur[j] - prev) * (start+j) / (total - 1)，起点精确等于
    // prev（与已播值连续），终点精确等于 cur；相同值混合恒等（静音混静音仍是
    // 静音）。各编码逐样本处理（结构同 scale_frames）。
    void blend_frames(std::span<std::byte> dst, std::uint32_t frames,
        std::uint32_t start, std::uint32_t total) const noexcept;
    // 迟到包（producer 侧调用）：lateness_slots = 落后播放头的 slot 数。
    void note_late_packet(std::uint64_t lateness_slots) noexcept;
    // Hold：warning 区表示慢放重播；hold_until_target_ 下表示低水位强制静音。
    enum class Action : std::uint8_t { None,
        Hold,
        Skip };
    [[nodiscard]] Action decide(std::uint64_t lead, std::uint32_t& skip_step) noexcept;
    [[nodiscard]] std::uint32_t clamp_step(std::uint32_t raw) const noexcept;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_BUFFER_JITTER_BUFFER_H
