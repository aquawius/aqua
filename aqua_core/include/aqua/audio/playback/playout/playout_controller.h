#ifndef AQUA_AUDIO_PLAYBACK_PLAYOUT_CONTROLLER_H
#define AQUA_AUDIO_PLAYBACK_PLAYOUT_CONTROLLER_H

// PacketStore 的播放侧门面：PlayoutClock（播放头）+ PlayoutPolicy（策略 v0）
// + PacketStore（唯一持时窗口）。
//
// ============================ 线程与所有权 ============================
// 本类是**单生产者 / 单消费者**：push() 由收包线程调用，pull() 由音频回调线程
// 调用。字段按线程分工如下，越界写入即为数据竞争。
//
// 生产者可写（收包线程）：
//   store_（仅其 SPSC 生产者侧：push）
//   producer_highest_        已接受的最高扩展序号（原子，单调）
//   has_first_accepted_ / first_accepted_   首个被接受包的序号（原子，一次性）
//   consecutive_out_of_window_   连续越窗计数（原子，重锚判定的唯一输入）
//   rejected_late_ / rejected_out_of_window_   拒绝分类累计（原子，pull 读后清零）
//   reanchor_request_        重锚请求（原子，None/reason）
//   reanchor_target_         触发重锚的包序号（原子；只在 request==None 时写）
//   dropped_reanchor_requests_  请求被丢弃计数（原子）
//
// 消费者独占（音频线程）：
//   clock_、started_、current_slot_*、reanchor_count_、
//   last_reanchor_reason_、pending_reanchor_
//   以及给诊断线程读的 published_play_sequence_ / published_epoch_（发布用原子）
//   / last_drop_target_slots_ / last_drop_target_gen_ / last_drop_lead_slots_（发布用原子）
//
// 只读共享：frame_count_ / frame_bytes_ / slot_bytes_ / capacity_slots_ / silence_byte_ /
//   policy_ 配置（构造后不可变）。跨线程动态量走原子：target_floor_ms_（control 写、
//   push/audio 读）、pull_interval_ewma_ms_（audio 写、push/audio 读）、
//   bl_ewma_ms_（stage 写、audio 读）、test_forced_target_slots_（control 写、push strand 读）。
// 注意 update_target 跑在 push strand（收包线程，非音频线程）：它独占 target_rise_votes_ /
//   target_fall_votes_ / last_target_eval_ns_ / last_event_eval_ns_ / target_changes_ /
//   target_eval_seq_，只读上述原子与不可变配置。target_generation_ 由 update_target 与
//   reset 写（都是控制面，非音频线程）；last_drop_* 是消费者（音频线程）写、任意线程读的原子。
//
// 关键约束：**push() 不得写任何消费者独占状态**，也不得调用 store_->reset()
// （reset 要求双方静止）。时间线跳变由 pull() 在入口统一处理：先应用挂起的重锚，
// 再走正常取包。重锚只推进消费者自己的 floor（PacketStore::advance_play_floor_to），
// 不碰生产者状态，因此无需静止。
// =====================================================================

#include "aqua/audio/audio_error.h"
#include "aqua/audio/audio_format.h"
#include "aqua/audio/playback/playout/playout_clock.h"
#include "aqua/audio/playback/playout/playout_policy.h"
#include "aqua/config/audio_config.h"
#include "aqua/audio/playback/playout/playout_types.h"
#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/playback/playout/packet_store.h"

#include <atomic>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <vector>

namespace aqua::audio {

class SourceClockTracker; // pull 读其快照取 marker_media（set_source_clock 注入）
class PcmConcealer;      // 时间域 PCM 掩盖渲染器（controller.cpp 内部实现）

class PlayoutController final {
public:
    // 样本布局（从 AudioEncoding 推导；INVALID 时用 frame_bytes 兼容单声道测试）。
    enum class SampleFormat : std::uint8_t { Unknown,
        U8,
        S16,
        S24,
        S32,
        F32 };
    PlayoutController(const PlayoutController&) = delete;
    PlayoutController& operator=(const PlayoutController&) = delete;
    PlayoutController(PlayoutController&&) = delete;
    PlayoutController& operator=(PlayoutController&&) = delete;
    ~PlayoutController();

    // encoding 描述 frame_bytes 里每个样本的布局。多声道会话必须传它：
    // 仅凭 frame_bytes 无法区分 "s16 立体声"(4B/帧) 与 "f32 单声道"(4B/帧)，
    // 猜错会让掩饰/淡化的样本级运算把整块数据当成另一种布局。
    // 默认 INVALID = 按 frame_bytes 推断（2 → s16、4 → f32），只服务单声道测试；
    // 生产路径必须显式传入会话编码。
    [[nodiscard]] static std::expected<std::unique_ptr<PlayoutController>, AudioError>
    create(std::uint32_t capacity_slots, std::uint32_t frame_count,
        std::uint32_t frame_bytes, std::byte silence_byte,
        PlayoutPolicyConfig policy = { },
        AudioEncoding encoding = AudioEncoding::INVALID);

    // ---- 生产者（收包线程）----
    // 只做两件事：把包交给 store、发布原子状态。绝不写消费者独占字段。
    [[nodiscard]] net::PacketStorePushResult push(std::uint16_t raw_sequence,
        std::uint32_t timestamp, std::uint32_t ssrc, std::uint8_t payload_type,
        std::span<const std::byte> payload, std::uint64_t arrival_ns) noexcept;

    [[nodiscard]] net::PacketStorePushResult push(std::uint16_t raw_sequence,
        std::uint8_t payload_type, std::span<const std::byte> payload,
        std::uint64_t arrival_ns) noexcept;

    // u64 媒体序号 + exact relative media 直通（store 不走 extend_rtp_sequence）。
    // u16 重载保留给现有测试/生产（当前尚未切换）；本重载先只被新测试使用。
    [[nodiscard]] net::PacketStorePushResult push(std::uint64_t media_sequence,
        std::uint64_t media_frame, std::uint32_t timestamp, std::uint32_t ssrc,
        std::uint8_t payload_type, std::span<const std::byte> payload,
        std::uint64_t arrival_ns) noexcept;

    // ---- 消费者（音频线程）----
    // 入口先应用挂起的重锚，再取包。样本级续接，只输出请求的完整帧数。
    [[nodiscard]] PlayoutPullResult pull(std::span<std::byte> output,
        std::uint64_t now_ns = 0) noexcept;

    // 只读、不推进播放头（对账用）。消费者线程调用。
    // payload 直拷 out_payload（瘦结果 + 元数据，不再按值携带 8KB）。
    [[nodiscard]] net::PacketStorePullResult pull_sequence(std::uint64_t expected,
        std::span<std::byte> out_payload) noexcept
    {
        return store_->pull(expected, out_payload);
    }

    // 新会话：清空所有状态。调用方保证双方静止。
    void reset() noexcept;
    // Resync 编排入口（控制线程在 push/pull 双方静止后调用）：reset 清状态
    // →Prebuffer，清 resync_pending_，计 resync_events_。**不在 pull 线程调用**（reset 需
    // 双方静止；pull 只置 resync_pending_ 并输出静音等待）。
    void service_resync() noexcept;

    // ---- 诊断（任意线程，读发布用原子）----
    [[nodiscard]] std::uint64_t play_sequence() const noexcept
    {
        return published_play_sequence_.load(std::memory_order_relaxed);
    }
    // 播放头精确媒体位置 P（帧，消费者线程读）。亚槽下 ≠ play_sequence×F。
    [[nodiscard]] std::uint64_t playhead_media() const noexcept { return clock_.media_frames(); }
    [[nodiscard]] std::uint64_t epoch() const noexcept
    {
        return published_epoch_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] bool seeded() const noexcept
    {
        return published_seeded_.load(std::memory_order_relaxed);
    }
    // 最近一拍的 Recover 状态（消费者写、任意线程读）。
    [[nodiscard]] PlayoutState state() const noexcept
    {
        return static_cast<PlayoutState>(published_state_.load(std::memory_order_relaxed));
    }
    [[nodiscard]] std::uint32_t capacity_slots() const noexcept { return capacity_slots_; }
    [[nodiscard]] std::uint32_t frame_count() const noexcept { return frame_count_; }
    [[nodiscard]] std::uint32_t frame_bytes() const noexcept { return frame_bytes_; }
    [[nodiscard]] std::uint64_t start_lead_frames() const noexcept
    {
        return start_lead_frames_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint32_t start_lead_slots() const noexcept
    {
        return static_cast<std::uint32_t>(
            (start_lead_frames_.load(std::memory_order_relaxed) + frame_count_ - 1) / frame_count_);
    }
    [[nodiscard]] std::uint64_t start_skip_frames() const noexcept
    {
        return start_skip_frames_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint32_t start_skip_slots() const noexcept
    {
        return static_cast<std::uint32_t>(
            (start_skip_frames_.load(std::memory_order_relaxed) + frame_count_ - 1) / frame_count_);
    }
    // 稳态里"播放头被额外前推"的次数（正常应恒为 0）：一旦非 0，说明有
    // 未声明的裁剪/丢槽路径在跑。
    [[nodiscard]] std::uint64_t forward_jumps() const noexcept
    {
        return forward_jumps_.load(std::memory_order_relaxed);
    }
    // DropToTarget 事件数 / 累计跳过帧数（与网络缺口重锚分开计数）。
    [[nodiscard]] std::uint64_t drop_events() const noexcept
    {
        return drop_events_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t drop_frames() const noexcept
    {
        return drop_frames_.load(std::memory_order_relaxed);
    }
    // 前向重锚计数（drop 的子类，消费者写、任意线程读）与最近一次 drop
    // 触发源（每个 drop_beat 触发源都赋值，不只是前向重锚）。
    [[nodiscard]] std::uint64_t forward_reanchors() const noexcept
    {
        return forward_reanchor_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] DropReason last_drop_reason() const noexcept
    {
        return static_cast<DropReason>(last_drop_reason_.load(std::memory_order_relaxed));
    }
    // 锁死归因观测：连续越窗瞬时值（push strand 写、诊断读）。
    [[nodiscard]] std::uint32_t consecutive_out_of_window() const noexcept
    {
        return consecutive_out_of_window_.load(std::memory_order_relaxed);
    }
    // T_max/headroom 按 has_u64_media() 同一守卫派生（u64 cap−headroom；
    // u16 冻结 cap−2/headroom=2）。update_target 与 diag 共用，不硬编码 45/10。
    // u64 headroom 由时间量 target_headroom_ms 派生槽数
    // ceil(ms/packet_ms)——写死 10 槽仅 2ms ptime 成立，10/20ms 会把 T_max 压到 1 槽。
    [[nodiscard]] std::uint32_t target_headroom_slots() const noexcept
    {
        if (!has_u64_media()) {
            return 2u; // u16 冻结路径：恒 2 槽，逐位不变。
        }
        const auto ptime = packet_ms();
        if (ptime <= 0.0) {
            return 0u;
        }
        return static_cast<std::uint32_t>(
            std::ceil(policy_.config().target_headroom_ms / ptime));
    }
    [[nodiscard]] std::uint32_t max_target_slots() const noexcept
    {
        const auto headroom = target_headroom_slots();
        return capacity_slots_ > headroom ? capacity_slots_ - headroom : 1u;
    }
    // 落地 play floor 转发（store 只读快照；have=false 时 diag 取 0）。
    [[nodiscard]] std::uint64_t play_floor() const noexcept { return store_->play_floor(); }
    [[nodiscard]] bool have_play_floor() const noexcept { return store_->have_play_floor(); }
    // Resync（generation/SSRC 变化）待处理标志（pull 置位、控制线程编排
    // reset 后清）与累计 resync 事件数（与 drop/reanchor 分开计数）。
    [[nodiscard]] bool resync_pending() const noexcept
    {
        return resync_pending_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t resync_events() const noexcept
    {
        return resync_events_.load(std::memory_order_relaxed);
    }
    // 最近一次 pull 的 lead（槽，已含"当前槽"，与播放窗口同口径）。速率执行器要用。
    // 流重启后"跳回目标深度"的次数（与网络缺口重锚分开）。
    // 连续掩盖计数（测试/诊断用；消费者独占状态，只在音频线程读）。
    // 内部状态是**帧**（concealed_frames_，PCM/Opus 共用一个 episode 计数）；
    // 槽数只是派生显示，绝不参与增益/上限计算。0 帧 = 没有连续掩盖。
    [[nodiscard]] std::uint32_t consecutive_plc() const noexcept
    {
        if (concealed_frames_ == 0) {
            return 0;
        }
        return static_cast<std::uint32_t>((concealed_frames_ + frame_count_ - 1) / frame_count_);
    }
    // 当前掩盖 episode 的生成方式与已掩盖帧数/毫秒（消费者写，测试/诊断同线程读）。
    [[nodiscard]] ConcealMode conceal_mode() const noexcept { return conceal_mode_; }
    [[nodiscard]] std::uint64_t concealed_frames() const noexcept { return concealed_frames_; }
    [[nodiscard]] double conceal_elapsed_ms() const noexcept
    {
        return sample_rate_ != 0
            ? static_cast<double>(concealed_frames_) * 1000.0 / static_cast<double>(sample_rate_)
            : 0.0;
    }
    // 测试/诊断：本会话 PCM 渲染器的真实帧上限（pcm_fill_ms 换算；0 = 关闭）。
    [[nodiscard]] std::uint32_t pcm_conceal_cap_frames() const noexcept;
    // 测试/诊断：本会话 PCM 历史窗口帧数（40ms @ 当前采样率；0 = 关闭）。
    [[nodiscard]] std::uint32_t pcm_conceal_history_frames() const noexcept;
    // 测试/诊断：本会话 PCM 重播模板帧数（最近 10ms @ 当前采样率；0 = 关闭）。
    // 真实可用模板还受真实历史帧数限制（历史不足 10ms 时更短）。
    [[nodiscard]] std::uint32_t pcm_conceal_template_frames() const noexcept;
    [[nodiscard]] std::uint64_t stream_restart_reanchor_count() const noexcept
    {
        return stream_restart_reanchor_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t lead_frames() const noexcept
    {
        return published_lead_frames_.load(std::memory_order_relaxed);
    }
    // 无内容态：播放头前面没有缓冲音频（lead==0），或重锚后尚未重新开播（started_=false
    // 的 prefill 阶段，此时 published lead 仍是旧值）。速率环据此喂 neutral lead，
    // 避免静默期把 lead=0 当成"缓冲不足"驱动 ratio 漂移。不阻止播放头前进
    // （hold/ratchet 属于 Recover 状态机）；长静默的容量问题由重锚→prefill 兜底。
    [[nodiscard]] bool no_content() const noexcept
    {
        return published_lead_frames_.load(std::memory_order_relaxed) == 0 || !started_;
    }
    [[nodiscard]] std::uint32_t sample_rate() const noexcept { return sample_rate_; }
    // rate = 0 忽略：packet_ms() 要拿它做除数，0 会让整个毫秒口径失效。
    void set_sample_rate(std::uint32_t rate) noexcept;
    // 单一真相：包时长永远由 frame_count 与**当前** sample_rate 算出，不缓存。
    // 缓存会在 set_sample_rate 之后过期——这正是 44.1k 会话上 target 偏 9% 的原因。
    // 存储窗口的毫秒长度（capacity_slots 是存储容量，唯一允许的槽量）。
    [[nodiscard]] double capacity_ms() const noexcept
    {
        return static_cast<double>(capacity_slots_) * packet_ms();
    }
    [[nodiscard]] double packet_ms() const noexcept
    {
        return sample_rate_ != 0
            ? static_cast<double>(frame_count_) * 1000.0 / static_cast<double>(sample_rate_)
            : 0.0;
    }
    [[nodiscard]] std::uint32_t lead_slots() const noexcept
    {
        return published_lead_slots_.load(std::memory_order_relaxed);
    }
    // 可选解码钩子：非空时 Packet payload 交给它解成 PCM（PCM 会话保持空）。
    // 解码器必须比本对象活得久；decode() 不得在音频线程分配（由实现保证）。
    void set_decoder(MediaDecoder* decoder) noexcept { decoder_ = decoder; }
    // 源时钟观测器（pull 线程读快照取 marker_media 做 SourceSilence ratchet）。
    // tracker 必须比本对象活得久（audio 线程先于二者停止）；nullptr = 无观测器，
    // SourceSilence 不生效（退回 legacy）。只读，不反写 tracker。
    void set_source_clock(const SourceClockTracker* tracker) noexcept { source_clock_ = tracker; }
    // ---- 动态 target（设定值）----
    // 输入是实测抖动，不是播放头误差。每 T 秒评估一次、每次最多变 1 槽；
    // **只改设定值**：不触发 FILL/DROP、不改播放头，收敛交给速率执行器。
    struct TargetInput {
        double tail_p99_ms = 0.0;
        double stall_peak_ms = 0.0;
        // 网络丢包累计（直接接入 estimator loss_gap_events：回填窗关闭后已剔
        // 瞬态乱序的真丢包；不再接 gap_events 全量，否则乱序污染 clean 窗）。
        // 不再驱动 T 快攻（初始推动力已删）；只用于 clean_window
        // 判"无新丢包"（target_eval_loss_events_）。源断档永不进这里。
        std::uint64_t loss_events = 0;
        // 实测到达节奏 P99（ms，<0=未建立）：target 的 block 项用它替代写死 10ms。
        double arrival_gap_p99_ms = -1.0;
        // observe-only：播放侧反馈快照，只记录+诊断，**不是控制输入**
        // （target_ms_for/漂移地板/涨跌投票/clean_window 均不读；闭环后才接控制）。
        std::uint64_t lead_frames = 0;        // controller.lead_frames()（published_lead_frames_ atomic）
        std::int64_t late_deficit = 0;        // controller.late_deficit()（plain，push strand 同域）
        std::uint64_t rate_saturated = 0;     // controller.rate_saturated()（atomic，stage 发布）
        std::uint64_t conceal_loss_slots = 0; // controller.conceal_loss_slots()（atomic）
    };
    void update_target(const TargetInput& input, std::uint64_t now_ns) noexcept;
    // 高水位判据改用速率环的 bl_ewma（τ=75ms EWMA，滤掉采集突发
    // 与 T 阶跃的 PI 滞后）。StorePlaybackStage 每拍 actuator_.update 之后喂入（push/
    // audio 之外的 stage 所在线程写、pull 读，relaxed 原子；1 拍滞后由 2 拍判据覆盖）。
    void note_bl_ewma_ms(double bl_ewma_ms) noexcept
    {
        bl_ewma_ms_.store(bl_ewma_ms, std::memory_order_relaxed);
    }
    // 速率环饱和累计快照。stage 的 saturated_ 是音频线程 plain，push strand
    // 不能直读 → 经此原子发布（stage/audio 写、push strand 读，与 bl_ewma_ms_ 同一口径）。
    // 仅递增时发布，避免每拍原子写。observe-only，不进 T。
    void note_rate_saturated(std::uint64_t n) noexcept
    {
        rate_saturated_.store(n, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t rate_saturated() const noexcept
    {
        return rate_saturated_.load(std::memory_order_relaxed);
    }
    // 测试钩子（test-only，默认 0=off）：强制 T 设定值，钳到旧几何 cap−2
    // （复现锁死必需，不是 T_max 45），绕过 eval/涨跌。control 线程写、push strand 读。
    // 只影响 T 设定值；播放头/窗/掩盖不变。
    void set_test_forced_target_slots(std::uint32_t slots) noexcept
    {
        test_forced_target_slots_.store(slots, std::memory_order_relaxed);
    }
    // 引擎几何校正：target 设定值的下限（毫秒）。只改设定值，不动播放头。
    // 原子写：control 线程几何校正与 push strand / audio 线程的读并发安全。
    void set_target_floor_ms(double floor_ms) noexcept
    {
        if (floor_ms > 0.0) {
            target_floor_ms_.store(floor_ms, std::memory_order_relaxed);
        }
    }
    // 渲染断流阈值（ns）：由 runtime 按端点几何设定 = endpoint_buffer + callback +
    // slack。0 = 未设定，退回 policy 的 restart_gap_ms。比固定 100ms 更能抓住
    // 70–85ms 的设备切换空档。control 线程写、pull 线程读。
    void set_render_gap_threshold_ns(std::uint64_t threshold_ns) noexcept
    {
        render_gap_threshold_ns_.store(threshold_ns, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t render_gap_events() const noexcept
    {
        return render_gap_events_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint32_t target_slots() const noexcept
    {
        return current_target_slots_.load(std::memory_order_relaxed);
    }
    // 速率环目标水位（ms）= target_slots × packet_ms。
    // PI 控制律以 exact BL（lead_frames()=H−P，帧）为输入、此目标为设定值；
    // 本 accessor 只暴露设定值，**不改 T/rate 行为**（执行器仍是 StorePlaybackStage 的
    // RateActuator，纯比例；积分项尚未实现）。
    [[nodiscard]] double rate_target_ms() const noexcept
    {
        return static_cast<double>(current_target_slots_.load(std::memory_order_relaxed))
            * packet_ms();
    }
    [[nodiscard]] double target_floor_ms() const noexcept
    {
        return target_floor_ms_.load(std::memory_order_relaxed);
    }
    // 最近一次评估合成的漂移地板项（ms）= drift_used×TC_floor + packet +
    // capture_block + margin。u16（无 u64 media）恒 0。push strand 写、诊断/测试读。
    // 与几何地板 target_floor_ms() 取 max 后才是 target_ms_for 的实际下限。
    [[nodiscard]] double drift_floor_ms() const noexcept
    {
        return drift_floor_ms_.load(std::memory_order_relaxed);
    }
    // 漂移地板收敛档状态（诊断/测试读）：true = drift_valid 且连续 6 次干净评估
    // （30s）；只有收敛档允许用 drift_ff_error_bound，其余（含 valid 未收敛）用
    // drift_cold_bound。push strand 独占写，同 strand（update_target/测试）读。
    [[nodiscard]] bool drift_floor_converged() const noexcept
    {
        return drift_floor_converged_;
    }
    // 控制律：u64 control state single truth = frames. target_slots()
    // is the DERIVED slot view ceil(current_target_frames_/F) published to the audio
    // read path (signatures unchanged). u16 frozen path keeps current_target_frames_
    // unused (slot state stays the truth). Exposed for frames-exact characterization
    // tests (push-strand exclusive write; read here on the same strand / after run).
    [[nodiscard]] std::uint64_t target_frames() const noexcept { return current_target_frames_; }
    // 控制律：independent attack-bought reserve (ms), decays
    // to 0 over a 30s clean window (linear, independent decay votes). push strand
    // publishes the derived ms each eval; diag/test cross-read via relaxed atomic
    // (same pattern as drift_floor_ms_). u16 frozen path恒 0.
    [[nodiscard]] double target_reserve_ms() const noexcept
    {
        return target_reserve_ms_.load(std::memory_order_relaxed);
    }
    // observe-only 快照访问器（诊断/测试读，值不进任何控制决策）。
    // obs_lead_frames_ 是 push strand 封闭 plain（不单独发布到 po——po.lead_ms 已直读
    // lead_frames()），仅同 strand（update_target/测试）读；其余三个诊断线程跨读 →
    // atomic relaxed（plain 跨线程读是 data race）。
    [[nodiscard]] std::uint64_t obs_lead_frames() const noexcept { return obs_lead_frames_; }
    [[nodiscard]] std::int64_t obs_late_deficit() const noexcept
    {
        return obs_late_deficit_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t obs_rate_saturated() const noexcept
    {
        return obs_rate_saturated_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t obs_conceal_loss_slots() const noexcept
    {
        return obs_conceal_loss_slots_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t target_changes() const noexcept
    {
        return target_changes_.load(std::memory_order_relaxed);
    }
    // stall 事件触发评估的累计次数（诊断/测试读；u16 恒 0）。与 target_changes_ 相同，
    // reset 不清零：它回答"本次进程里事件触发做过多少次评估"，不是会话内计数。
    [[nodiscard]] std::uint64_t event_eval_count() const noexcept
    {
        return event_eval_count_.load(std::memory_order_relaxed);
    }
    // ---- target trace（诊断；只观察，不进任何控制决策）----
    // target_generation：每次**实际** T 变更 +1（u64 帧级 / u16 槽级 rise & fall、
    // 强制 T 测试钩子生效值变化、reset 重播种到不同值）。语义约定：
    // "gen 不变 ⇒ T 不变"，诊断/日志用同一张 gen 标签把 eval、变更、快照串起来。
    // 生命周期 = 控制器对象（reset 不清零、不重置），保证跨会话也可追。
    [[nodiscard]] std::uint64_t target_generation() const noexcept
    {
        return target_generation_.load(std::memory_order_relaxed);
    }
    // 最近一次 DropToTarget 的动作现场（消费者写、任意线程读）：
    // 触发时生效的 T 槽数 / 当时的 target generation / 动作前 lead（槽，向上取整）。
    // reason 复用 last_drop_reason()；这些字段在 reset 时清零（新会话，不是撤销）。
    [[nodiscard]] std::uint32_t last_drop_target_slots() const noexcept
    {
        return last_drop_target_slots_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t last_drop_target_gen() const noexcept
    {
        return last_drop_target_gen_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint32_t last_drop_lead_slots() const noexcept
    {
        return last_drop_lead_slots_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] MediaDecoder* decoder() const noexcept { return decoder_; }
    // lead_slots 的窗口分布（任意线程读，读后清零）。用于判断"是否需要 drop 路径"的依据。
    struct LeadStats {
        std::uint64_t samples = 0;
        double p50_ms = 0.0; // 1 ms 桶的桶号
        double p99_ms = 0.0;
        double p50_slots = 0.0; // 派生显示值：p50_ms / packet_ms
        double p99_slots = 0.0;
        std::uint64_t over_double_target = 0;
    };
    [[nodiscard]] LeadStats take_lead_stats() noexcept;
    // 外部请求重锚（例如：序列连续但 RTP timestamp 跳了——服务端把采集空洞
    // 补进了媒体时间）。协议与内部请求一致：target 只在 request == None 时写，
    // 之后 apply_pending_reanchor 统一处理冷却与计数。
    void request_reanchor(std::uint64_t target_sequence, PlayoutReanchorReason reason) noexcept;

    // 源断档注解（marker 观测，push strand 调用）：marker_ts 是源跳变后的媒体位置。
    // 播放头 traverses 到该位置之前的 Missing 槽按"源断档"掩盖（静音，不碰解码器
    // 状态），而非网络丢包 PLC。内容恢复（push Accepted 越过该位置）后清除。
    void note_source_gap(std::uint32_t marker_ts) noexcept;

    // 更新 late deficit 并在卡死（高 late 速率 + buffer 低于 target）时
    // 投递 backward reanchor。push strand 调用（Accepted/Late 分类后）。
    void update_late_deficit(bool accepted, std::uint64_t arrival_ns) noexcept;

    // 掩盖分类计数：源断档静音槽 / 网络丢包 PLC/fill 槽。任意线程读。
    [[nodiscard]] std::uint64_t conceal_source_slots() const noexcept
    {
        return conceal_source_slots_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t conceal_loss_slots() const noexcept
    {
        return conceal_loss_slots_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint32_t consecutive_late() const noexcept
    {
        return consecutive_late_.load(std::memory_order_relaxed);
    }
    // 观测：当前 late deficit（push strand 独占写；同 strand 的 arrival 观测读）。
    // 仅供 SourceClockSnapshot 聚合，不驱动播放决策。
    [[nodiscard]] std::int64_t late_deficit() const noexcept { return late_deficit_; }
    [[nodiscard]] std::uint64_t frontier() const noexcept
    {
        return last_seen_extended_.load(std::memory_order_relaxed);
    }
    // 诊断：已接受 u64 包的 exact media 前沿（store 观测量转发）。
    // media_frontier()/F 与 frontier() 对账；播放策略不消费（当前未用）。
    [[nodiscard]] std::uint64_t media_frontier() const noexcept
    {
        return store_->media_frontier();
    }
    // 是否已收到 u64 exact-media 包（store 动态标志，首包 u64 push 后置位）。
    // StorePlaybackStage 据此每拍门控速率环：u64 走 PI+前馈，u16 退回纯 P（冻结边界）。
    // 不能在 configure 时静态判定——标志在首个 u64 push 才置位。
    [[nodiscard]] bool has_u64_media() const noexcept
    {
        return store_->has_u64_media();
    }
    // 源时钟漂移前馈（比例；源快于设备为正）。读 tracker 快照，invalid/未播种 → 0
    // （PI 独自扛）。StorePlaybackStage 的 u64 分支喂之前再 clamp ±max_ratio；u16 不读。
    [[nodiscard]] double source_drift() const noexcept;

    [[nodiscard]] std::uint64_t reanchor_count() const noexcept
    {
        return reanchor_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] PlayoutReanchorReason last_reanchor_reason() const noexcept
    {
        return static_cast<PlayoutReanchorReason>(
            last_reanchor_reason_.load(std::memory_order_relaxed));
    }
    [[nodiscard]] std::uint64_t dropped_reanchor_requests() const noexcept
    {
        return dropped_reanchor_requests_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t reanchor_suppressed() const noexcept
    {
        return reanchor_suppressed_.load(std::memory_order_relaxed);
    }
    // 触发源 / 压制原因区分（诊断与 e2e 对账用）。
    [[nodiscard]] std::uint64_t reanchor_deficit_posts() const noexcept
    {
        return reanchor_deficit_posts_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t reanchor_consecutive_posts() const noexcept
    {
        return reanchor_consecutive_posts_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t reanchor_fraction_posts() const noexcept
    {
        return reanchor_fraction_posts_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t reanchor_suppressed_cooldown() const noexcept
    {
        return reanchor_suppressed_cooldown_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t reanchor_suppressed_gate() const noexcept
    {
        return reanchor_suppressed_gate_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] const PlayoutPolicy& policy() const noexcept { return policy_; }

private:
    // 当前槽的来源：决定静音时该记 missing 还是 marker。
    enum class SlotKind : std::uint8_t { Valid,
        Missing,
        WrongSize,
        Plc,
        Fill };

    PlayoutController(std::unique_ptr<net::PacketStore> store,
        std::uint32_t frame_count, std::uint32_t frame_bytes, std::byte silence_byte,
        PlayoutPolicyConfig policy, AudioEncoding encoding) noexcept;

    // 生产者共享主体：u16/u64 两个 push 重载构造好 PacketStoreInput 后都走这里。
    [[nodiscard]] net::PacketStorePushResult push_impl(const net::PacketStoreInput& input) noexcept;

    // 消费者侧：应用挂起的重锚（在 pull 入口调用）。
    bool apply_pending_reanchor(std::uint64_t now_ns) noexcept;
    struct RecoveryDecision {
        bool hold = false;
        bool source_silence = false;
        bool drop = false;
        DropReason drop_reason = DropReason::None;
    };
    [[nodiscard]] RecoveryDecision evaluate_recovery(std::uint64_t now_ns,
        std::uint32_t complete_frames, bool u64_media, std::uint64_t t_frames,
        std::uint64_t p_entry, bool frontier_empty, double high_water_ms) noexcept;
    void apply_drop_to_target(bool frontier_empty, std::uint64_t content_head,
        std::uint64_t p_entry, std::uint64_t t_frames, DropReason& drop_reason,
        std::uint64_t& dropped_frames, bool& fast_start) noexcept;
    // 消费者侧：取下一槽到 current_slot_；返回这一槽的类别。
    [[nodiscard]] std::uint64_t restart_threshold_ns() const noexcept;
    SlotKind load_next_slot() noexcept;
    void apply_slot_continuity(SlotKind kind) noexcept;
    [[nodiscard]] std::uint32_t fade_frames() const noexcept;
    // 把一个真实（未掩盖）槽的 PCM 推进 40ms 历史环。只在 SlotKind::Valid 调用，
    // 且必须在接缝淡化改写 current_slot_ 之前调用（历史必须是原始解码样本）。
    void push_real_slot_to_history() noexcept;
    // 结束当前掩盖 episode（concealed_frames_/mode 归零）；clear_history=true 时
    // 同时丢弃历史（时间线跳变/源断档/会话重置后不得重播旧时间线的音频）。
    void reset_conceal_state(bool clear_history) noexcept;
    // 用 PcmConcealer 渲染 frames 帧到 conceal_scratch_；返回实际渲染帧数。
    // 负责 concealed_frames_/mode 记账；不写 current_slot_/输出（调用方落盘）。
    std::uint32_t render_pcm_conceal(std::uint32_t frames) noexcept;
    // 把 conceal_scratch_ 的前 rendered 帧按会话编码写进 dst（frames−rendered 补静音）；
    // 返回 actual rendered（<= frames）。
    std::uint32_t write_pcm_conceal(std::span<std::byte> dst, std::uint32_t frames,
        std::uint32_t rendered) noexcept;
    // 接缝淡化：把 buf 的前 fade 帧从每个声道的 start[ch] 过渡到 buf 原值。按声道，
    // 不共用单声道末样本；splice 关闭时 no-op。
    void splice_head(std::span<std::byte> buf, const float* start,
        std::uint32_t max_frames) noexcept;
    // 亚槽洞恢复：把 current_slot_ 真实包的开头从掩盖末样本淡入（每声道）。
    void apply_hole_recovery_splice() noexcept;
    // 亚槽洞补到真实包精确起点 m 后结算：结束洞的掩盖 episode、把**洞前**取到的
    // 真实槽推进历史，再用洞的实际末样本（不是掩盖槽尾）做一次恢复 crossfade。
    // 顺序是契约：历史必须在恢复 splice 改写 current_slot_ 之前推进。
    void finalize_deferred_real_slot() noexcept;
    [[nodiscard]] bool pcm_conceal_configured() const noexcept
    {
        return policy_.config().concealment && policy_.config().pcm_fill_ms > 0.0;
    }
    // Opus PLC 的帧上限 = max_plc_slots × F（槽语义换算成帧；0 = 关闭）。
    [[nodiscard]] std::uint64_t opus_plc_cap_frames() const noexcept;
    // Starved hold 上限（帧）= min(capacity_ms−T_ms−F_ms, 200ms)。
    [[nodiscard]] std::uint64_t hold_cap_frames() const noexcept;
    // 样本访问层（i = **交错样本下标**，不是帧下标）：s16/s24/s32/f32/u8 全部
    // 归一化到 [-1,1]。所有样本级运算（淡化/衰减/末样本）都必须走这里。
    [[nodiscard]] float sample_at(std::span<const std::byte> buf, std::uint32_t i) const noexcept;
    void set_sample(std::span<std::byte> buf, std::uint32_t i, float v) noexcept;
    [[nodiscard]] std::uint32_t channels() const noexcept { return channels_; }
    std::uint32_t fill_silence(std::span<std::byte> output, std::uint32_t frames) const noexcept;

    // target trace：一次实际 T 变更的统一出口（push strand / reset 调用）。
    // 递增 target_generation_，并在 AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG 下打
    // 一行 TGT_CHG（稳定 key=value）。**不**改 target_changes_（各站点原有语义不动）。
    void note_target_change(std::uint32_t from_slots, std::uint32_t to_slots,
        std::uint64_t from_frames, std::uint64_t to_frames, const char* why,
        std::uint32_t desired, double reserve_ms, std::uint64_t now_ns) noexcept;

    // 起步/prefill/reset 的统一 target 槽数：策略 initial_target_ms 折槽；**仅当
    // 会话已确认是 u64 exact-media 时**，再抬到手工硬下限 target_floor_min_ms。
    // u16 legacy 是冻结路径：floor 对它必须逐位无影响，因此 u16 一律返回旧
    // configured/startup 值（由调用方传入 u64_session；无参版本读 has_u64_media()）。
    // 仅在构造/reset/开播落点这些**设定值播种**点使用；稳态 T 由 update_target 评估。
    [[nodiscard]] std::uint32_t startup_target_slots(bool u64_session) const noexcept;
    [[nodiscard]] std::uint32_t startup_target_slots() const noexcept;

    std::unique_ptr<net::PacketStore> store_;
    PlayoutPolicy policy_;
    const std::uint32_t capacity_slots_;
    const std::uint32_t frame_count_;
    const std::uint32_t frame_bytes_;
    const std::uint32_t slot_bytes_;
    const std::byte silence_byte_;
    // frame_bytes 拆解出的"每样本布局"：bytes_per_sample × channels_ = frame_bytes_。
    std::uint32_t bytes_per_sample_ = 0;
    std::uint32_t channels_ = 0;
    SampleFormat sample_format_ = SampleFormat::Unknown;

    // ---- 生产者可写 ----
    std::atomic<std::uint64_t> producer_highest_ { 0 };
    std::atomic<bool> has_first_accepted_ { false };
    std::atomic<std::uint64_t> first_accepted_ { 0 };
    std::atomic<std::uint32_t> consecutive_out_of_window_ { 0 };
    // 连续被 store 判为 Late 的包数（后退重锚的输入，见 PlayoutReanchorReason::LateBurst）。
    std::atomic<std::uint32_t> consecutive_late_ { 0 };
    // 拒绝分类累计（生产者写、pull 读出后清零）：诊断与"是否该重锚"的依据。
    std::atomic<std::uint32_t> rejected_late_ { 0 };
    std::atomic<std::uint32_t> rejected_out_of_window_ { 0 };
    // 卡死检测（push strand 独占）：late 累积、Accepted 渐衰（非清零）。
    // 持续高 late 速率 + buffer 低于 target → backward reanchor，取代被穿插
    // Accepted 清零的"连续 Late"脆弱触发。
    std::int64_t late_deficit_ = 0;
    std::uint64_t late_rate_reanchor_ns_ = 0;
    // late 分数滑动窗（push strand 独占，无分配，O(1) 摊销）。与 deficit 双信号：
    // 窗内 late/(late+accepted)>0.5 + lead<target + 窗内 loss 掩盖增长 → backward。
    // 治 3:1 锁相盲区（deficit 的 Accepted−3 在该比例下净零）。arrival_ns 单调，环形按时间淘汰。
    static constexpr std::size_t kLateWinCap = 256;
    static constexpr std::uint64_t kLateFractionWindowNs = 300'000'000ull; // 300ms
    static constexpr std::uint32_t kLateWinMinSamples = 50;
    std::array<std::uint64_t, kLateWinCap> late_win_ns_ { };
    std::array<bool, kLateWinCap> late_win_late_ { };
    // 每样本的 conceal_loss_slots_ 快照：fill_growing = 当前 − 窗内最老（真窗内增量）。
    // u64 与 conceal_loss_slots_ 对齐（避免窄化；+1KB）。
    std::array<std::uint64_t, kLateWinCap> late_win_conceal_ { };
    std::size_t late_win_head_ = 0;
    std::size_t late_win_count_ = 0;
    std::uint32_t late_win_lates_ = 0;
    // 把窗内 late 分数 / fill 增长发布给 pull 线程做卡死判据
    // （push strand 写、pull 读；复用口径，检测逻辑不变）。分数 0–100，样本不足=0。
    std::atomic<std::uint32_t> late_fraction_pct_ { 0 };
    std::atomic<bool> fill_growing_ { false };
    // 触发源区分（投递成功才计；钉死 deficit vs consecutive vs fraction）。
    std::atomic<std::uint64_t> reanchor_deficit_posts_ { 0 };
    std::atomic<std::uint64_t> reanchor_consecutive_posts_ { 0 };
    std::atomic<std::uint64_t> reanchor_fraction_posts_ { 0 };
    // 压制原因区分（reanchor_suppressed_ 是总和；pending 另见 dropped_）。
    std::atomic<std::uint64_t> reanchor_suppressed_cooldown_ { 0 };
    std::atomic<std::uint64_t> reanchor_suppressed_gate_ { 0 };
    std::atomic<std::uint8_t> reanchor_request_ { 0 }; // PlayoutReanchorReason
    std::atomic<std::uint64_t> reanchor_target_ { 0 };
    std::atomic<std::uint64_t> dropped_reanchor_requests_ { 0 };
    // 因冷却或"目标不在播放头之前方"而被压制的重锚请求（原子，只增）。
    std::atomic<std::uint64_t> reanchor_suppressed_ { 0 };

    // ---- 消费者独占 ----
    PlayoutClock clock_;
    bool started_ = false;
    // 前向重锚后的 re-prefill 使用当前自适应 target；首次开播仍使用 startup target。
    bool reprefill_pending_ = false;
    // Recover 状态机骨架（pull 线程独占）。
    PlayoutState state_ = PlayoutState::Prebuffer;
    // tracker generation 跟踪（pull 独占）；变化→Resync。SSRC 变化由
    // tracker 内部 generation++ 表达，故只跟 generation（ts 回退不单独判，避免误判）。
    std::uint64_t last_generation_ = 0;
    bool have_generation_ = false;
    // Starved hold 累计交付的静音帧；>= hold_cap_frames() 后退出 hold 走 legacy 自由
    // 前进（改用 DropToTarget）。有内容/源静默/prefill 时清零（新饥饿 episode）。
    std::uint64_t hold_frames_ = 0;
    // 高水位（BL>T+high_water）连续拍数（≥2 触发 DropToTarget）；
    // 最近一次 drop 是否因可用内容<T 落最早可用（fast_start）。
    std::uint32_t high_water_beats_ = 0;
    bool fast_start_ = false;
    std::vector<std::byte> current_slot_;
    bool current_slot_valid_ = false;
    SlotKind current_slot_kind_ = SlotKind::Missing;
    std::uint64_t current_slot_arrival_ns_ = 0;
    bool pending_reanchor_ = false;

    // ---- 诊断发布（消费者写，任意线程读）----
    std::atomic<std::uint64_t> published_play_sequence_ { 0 };
    std::atomic<std::uint64_t> published_epoch_ { 0 };
    std::atomic<bool> published_seeded_ { false };
    std::atomic<std::uint8_t> published_state_ { 0 }; // PlayoutState
    // 消费者独占：距上次重锚过了多少个 pull（冷却窗口的依据）。
    // 上一次重锚的墙钟时刻（0 = 从未）。冷却按 now_ns 差计算，不按拍。
    std::uint64_t last_reanchor_ns_ = 0;
    // 当前掩盖 episode：已掩盖帧数（唯一真值；consecutive_plc() 是派生槽数）与
    // 生成方式。遇到真实包、重锚、重启、drop、reset 都归零。
    std::uint64_t concealed_frames_ = 0;
    ConcealMode conceal_mode_ = ConcealMode::None;
    // 开播深度（消费者写，任意线程读）。
    std::atomic<std::uint64_t> start_lead_frames_ { 0 };
    std::atomic<std::uint64_t> start_skip_frames_ { 0 };
    std::atomic<std::uint64_t> forward_jumps_ { 0 };
    // DropToTarget 计数（消费者写、任意线程读）。
    std::atomic<std::uint64_t> drop_events_ { 0 };
    std::atomic<std::uint64_t> drop_frames_ { 0 };
    // 前向重锚计数与最近 drop 触发源（消费者写、任意线程读；reset 清零）。
    std::atomic<std::uint64_t> forward_reanchor_count_ { 0 };
    std::atomic<std::uint8_t> last_drop_reason_ { 0 }; // DropReason
    // Resync 标志（pull 写、控制线程读清）与累计事件数（service_resync 写）。
    std::atomic<bool> resync_pending_ { false };
    std::atomic<std::uint64_t> resync_events_ { 0 };
    std::atomic<std::uint32_t> fill_slots_ { 0 };
    // 时间域 PCM 掩盖：只吃 SlotKind::Valid 的真实 PCM（40ms 历史环），绝不把
    // 掩盖输出写回历史。create()/set_sample_rate() 预分配，pull 路径零分配。
    std::unique_ptr<PcmConcealer> concealer_;
    std::vector<float> real_frame_scratch_; // 每帧 channels 个样本（推历史用）
    std::vector<float> conceal_scratch_;    // F × channels（渲染落地用）
    std::uint32_t current_slot_conceal_frames_ = 0; // Fill 槽里真正被掩盖的帧数
    std::vector<float> hole_recovery_last_; // 亚槽洞最后一个输出样本/声道
    bool hole_recovery_pending_ = false;
    // Valid 包带亚槽洞 [P,m)：不能把该包推进历史/结束 episode，否则洞的重播模板
    // 会读到未来 PCM。推迟到 P 到达 m（finalize_deferred_real_slot）再结算。
    bool real_slot_history_pending_ = false;
    const char* deferred_real_mode_ = "pcm"; // 仅调试日志用
    // 下一个"真实音频槽"需要从静音/掩盖/PLC 淡入（中间发生过 Missing/PLC/Fill）。
    bool continuity_pending_ = false;
    // 每个声道的末样本（沿用上一槽结尾），跨槽淡入的起点。
    std::vector<float> last_samples_;
    std::atomic<std::uint32_t> plc_slots_ { 0 };
    std::atomic<std::uint32_t> plc_fail_slots_ { 0 };
    std::atomic<std::uint32_t> decode_fail_slots_ { 0 };
    std::atomic<std::uint32_t> published_lead_slots_ { 0 };
    std::atomic<std::uint32_t> current_target_slots_ { 0 };
    // 控制律：u64 control state single truth = frames (push-strand exclusive
    // write, plain). current_target_slots_ becomes the DERIVED published slot view
    // ceil(current_target_frames_/F) for the audio read path / diag (unchanged
    // signatures). u16 frozen path never reads/writes this (slot state stays truth).
    // 0 = unseeded; update_target re-seeds from the published slot view on first u64
    // eval and whenever the two diverge (forced-T hook release / reset self-heal).
    std::uint64_t current_target_frames_ = 0;
    // 运行期 target 地板（ms）：control 线程经 set_target_floor_ms 写，push strand
    // （update_target）与 audio 线程读。构造时从 policy 配置的 target_floor_ms 播种。
    std::atomic<double> target_floor_ms_ { 0.0 };
    // 最近一次评估合成的漂移地板项（ms，u16 恒 0）。push strand 写、诊断/测试读。
    std::atomic<double> drift_floor_ms_ { 0.0 };
    // 手工硬下限被 u16 冻结路径忽略时只打一次稳定诊断；push strand 写、跨线程读。
    // 已收到过接受包（has_first_accepted_）后才判定，避免 u64 会话的"首包
    // update_target 先于 push"被误报成 u16。
    std::atomic<bool> floor_target_ignored_logged_ { false };
    // 实测到达节奏 P99（ms，<0=未建立），update_target（push strand）写、
    // pull 读，做 DropToTarget 高水位判据 high_water=max(10ms, p99)。
    std::atomic<double> arrival_gap_p99_ms_ { -1.0 };
    // 速率环 bl_ewma（ms）快照。stage 喂（note_bl_ewma_ms）、pull 读，
    // 替代 raw BL 做高水位判据（τ=75ms 平滑，hold/ratchet 冻结、Reset 重播种为 T）。
    std::atomic<double> bl_ewma_ms_ { 0.0 };
    // 速率饱和累计快照（stage/audio 经 note_rate_saturated 写、push strand 读）。
    std::atomic<std::uint64_t> rate_saturated_ { 0 };
    // 强制 T 测试钩子（0=off；control 写、push strand 读）。
    std::atomic<std::uint32_t> test_forced_target_slots_ { 0 };
    // 渲染断流阈值（ns，0=未设定退回 restart_gap_ms）与断流恢复计数。
    std::atomic<std::uint64_t> render_gap_threshold_ns_ { 0 };
    std::atomic<std::uint64_t> render_gap_events_ { 0 };
    std::atomic<std::uint64_t> published_lead_frames_ { 0 };
    // 生产者见过的最大序号（含被拒的越窗包）：重启重锚需要它，因为
    // 越窗包不会推进 producer_highest_。
    std::atomic<std::uint64_t> last_seen_extended_ { 0 };
    std::atomic<std::uint64_t> stream_restart_reanchor_ { 0 };
    std::uint64_t last_pull_ns_ = 0;
    std::uint32_t sample_rate_ = config::DEFAULT_AUDIO_SAMPLE_RATE;
    // 构造期只能按默认 48k 播种；控制线程首次接入真实会话率时，允许在开播前
    // 且 target 尚未产生实际变更的前提下重算 startup target。仅控制线程访问。
    bool sample_rate_set_ = false;
    // 动态 target 状态（push strand 独占写；target_changes_ 另被诊断线程读，故原子）。
    std::uint64_t last_target_eval_ns_ = 0;
    // stall 事件触发评估的上一拍（push strand 独占 plain；reset 清零）。只用于最小间隔，
    // **不参与 5s 网格**——事件评估不得重排周期评估的相位。
    std::uint64_t last_event_eval_ns_ = 0;
    std::atomic<std::uint64_t> target_changes_ { 0 };
    // 事件触发评估的累计次数（诊断/测试读；与 target_changes_ 一样**不**随 reset 清零，
    // 跨会话日志仍可排序）。一次合并评估（周期+事件同拍）只计一次 event。
    std::atomic<std::uint64_t> event_eval_count_ { 0 };
    // target trace：实际 T 变更代次（push strand / reset 写，任意线程读）与本次
    // 会话的真实评估序号（push strand 独占 plain；只进 TGT_EVAL 行，不发布到快照）。
    // 两者都**不**随 reset 清零：gen 保证"不变⇒T 不变"，eval 让跨会话日志仍可排序。
    std::atomic<std::uint64_t> target_generation_ { 0 };
    std::uint64_t target_eval_seq_ = 0;
    // 最近一次 DropToTarget 的动作现场（消费者写、任意线程读；reset 清零）。
    std::atomic<std::uint32_t> last_drop_target_slots_ { 0 };
    std::atomic<std::uint64_t> last_drop_target_gen_ { 0 };
    std::atomic<std::uint32_t> last_drop_lead_slots_ { 0 };
    // 涨跌确认计数：抖动是突发的（快升）、恢复是渐进的（慢降）。
    std::uint32_t target_rise_votes_ = 0;
    std::uint32_t target_fall_votes_ = 0;
    // 漂移地板降档门控（push strand 独占）：冷启/未收敛档（含 valid 与 invalid →
    // drift_cold_bound）→ 收敛档（drift_valid + 连续 6 次干净评估 → drift_ff_error_bound）。
    // 一次切歌/源 gap/丢包/stall/Starved 即清零并弹回冷启档（快攻）。**raw drift_ppm 任何
    // 情况下都不进地板**；drift_valid 只表示"窗长/样本够了"，不是网络干净判据——随机延迟/
    // 乱序会污染 arrival-based 估计，只有 30s 干净收敛才授权 FF 误差界。
    std::uint32_t drift_floor_clean_votes_ = 0;
    bool drift_floor_converged_ = false;
    // 上次评估时的网络丢包累计（clean_window 判"无新丢包"用；此后 loss 不再快攻）。
    std::uint64_t target_eval_loss_events_ = 0;
    // 控制律：independent reserve state (push-strand exclusive).
    // base = cushion bought by the last fast attack above the then-floor (frames);
    // decays linearly to 0 over target_reserve_decay_ms of CLEAN window via an
    // INDEPENDENT vote counter (NOT drift_floor_clean_votes_ — shares the clean
    // predicate loss_clean && stall_clean && state_clean only). Non-clean resets the
    // votes (reserve held at base, no decay) -> no permanent ratchet: sustained 30s
    // clean drives reserve to 0 and T back to the floor. ms view published atomically.
    std::uint64_t target_reserve_base_frames_ = 0;
    std::uint32_t target_reserve_clean_votes_ = 0;
    std::atomic<double> target_reserve_ms_ { 0.0 };
    // observe-only 快照（update_target 写，止步于诊断，不进任何控制决策）。
    // obs_lead_frames_ push strand 封闭 plain（不发布到 po）；其余三个诊断线程跨读
    // → atomic relaxed。
    std::uint64_t obs_lead_frames_ = 0;
    std::atomic<std::int64_t> obs_late_deficit_ { 0 };
    std::atomic<std::uint64_t> obs_rate_saturated_ { 0 };
    std::atomic<std::uint64_t> obs_conceal_loss_slots_ { 0 };
    // pull 间隔的 EWMA（ms）：阈值 = max(restart_gap_ms, 3 x 典型间隔)，
    // 这样 100 ms callback 的慢设备不会把每一次正常 pull 都当成中断。
    // 原子：audio 线程（pull）唯一写者，push strand（update_target）与 audio 线程读。
    std::atomic<double> pull_interval_ewma_ms_ { 0.0 };
    MediaDecoder* decoder_ = nullptr;
    // 源时钟观测器（只读快照；消费者 pull 线程读，控制线程 set_source_clock 写）。
    const SourceClockTracker* source_clock_ = nullptr;
    // lead 分布：1 ms 一桶，末桶为 >=255ms；over_double_target 计"超过 2 倍 target"的拍数。
    static constexpr std::size_t kLeadBuckets = 256; // 1 ms 一桶，覆盖 256 ms
    mutable std::array<std::atomic<std::uint32_t>, kLeadBuckets> lead_hist_ { };
    mutable std::atomic<std::uint64_t> lead_samples_ { 0 };
    mutable std::atomic<std::uint64_t> lead_over_double_target_ { 0 };
    std::atomic<std::uint64_t> reanchor_count_ { 0 };
    std::atomic<std::uint8_t> last_reanchor_reason_ { 0 };
    // 源断档区间（扩展序号）：播放头 < 此值的 Missing 槽按源断档掩盖。0 = 无活跃
    // 源断档。push strand 经 note_source_gap 写、Accepted 内容越过时清；pull 读。
    std::atomic<std::uint64_t> source_gap_until_seq_ { 0 };
    // 恢复包精确媒体起点（含亚槽余数），供 P<m 亚槽洞源/网络分类（槽×F 会漏判）。
    std::atomic<std::uint64_t> source_gap_until_media_ { 0 };
    // 源静默状态：marker 持续置位（静默期）、Accepted 音频清除。与 source_gap_until_seq_
    // 取或判定源断档——长静默抽干（lead→0，播放头追上 gap_until）时仍靠它判源静默。
    std::atomic<bool> source_silence_ { false };
    std::atomic<std::uint64_t> conceal_source_slots_ { 0 };
    std::atomic<std::uint64_t> conceal_loss_slots_ { 0 };
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_PLAYBACK_PLAYOUT_CONTROLLER_H
