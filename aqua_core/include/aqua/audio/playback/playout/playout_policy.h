#ifndef AQUA_AUDIO_PLAYBACK_PLAYOUT_POLICY_H
#define AQUA_AUDIO_PLAYBACK_PLAYOUT_POLICY_H

// 播放策略：起步预填充、目标水位公式、重锚与掩盖上限。
//
// 旧的 FILL/DROP 水位带与 TargetController 状态机已随 JitterBuffer 删除。现在
// 只有四个量：目标水位（慢变，5s 评估一次）、速率执行（±1%，吸收时钟漂移）、
// 掩盖上限（按毫秒）与越窗重锚（兜底）。三者互不替代：慢的交速率、缺的交掩盖、
// 迟到的交重锚。

#include "aqua/audio/playback/playout/playout_config.h"
#include "aqua/config/playout_default.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace aqua::audio {


// 一次 playback callback 的几何地板（槽）：callback 帧数 + 一个采集块，折成槽后
// 向上取整。target 低于它必然每拍抽空，所以它是策略层无条件的下限。采集块默认
// 10ms（sample_rate/100）；当前可由 capture_block_frames 传入实测到达节奏上界
// （0 = 沿用默认 10ms）。粗槽 codec（包时长 ≥ 9ms，典型 Opus）再多留一槽。
[[nodiscard]] constexpr std::uint32_t geometric_floor_slots(std::uint32_t pull_frames,
    std::uint32_t frame_count, std::uint32_t sample_rate,
    std::uint32_t capture_block_frames = 0) noexcept
{
    if (pull_frames == 0 || frame_count == 0) {
        return 0;
    }
    std::uint64_t block_frames = frame_count;
    if (capture_block_frames != 0) {
        block_frames = capture_block_frames;
    } else if (sample_rate != 0) {
        block_frames = static_cast<std::uint64_t>(sample_rate) / 100;
        if (block_frames == 0) {
            block_frames = 1;
        }
    }
    const std::uint64_t total_frames
        = static_cast<std::uint64_t>(pull_frames) + block_frames;
    const std::uint64_t total_slots = (total_frames + frame_count - 1) / frame_count;
    const bool coarse_slot = sample_rate != 0 && frame_count * 1000 >= sample_rate * 9;
    return static_cast<std::uint32_t>(total_slots + (coarse_slot ? 1u : 0u));
}

enum class PlayoutReanchorReason : std::uint8_t {
    None = 0,
    // 连续到达被 store 判为 OutOfWindow：时间线已经跳到窗口之外。
    OutOfWindowBurst,
    // 序列连续、但 RTP timestamp 的增量不等于 frame_count：服务端在两条包之间
    // 推进了媒体时间（如采集换设备 close_stream 重新锚定墙钟）。注意：源断档现在由
    // CaptureTimeline 做 seq+ts 同步虚拟跳变，seq 不连续，走 Missing 掩盖而非本路径。
    // 本路径覆盖残留的"seq 连续但 ts 跳"情形，避免把空洞两侧音频直接拼起来播（那声"咔"）。
    TimestampJump,
    // 连续到达被 store 判为 Late：发送端的媒体时钟落在本地播放头后面。
    // 源断档改虚拟跳变后，恢复包落在目标深度、不再 Late，本路径退化为**网络断流**的
    // 兜底（断流期间播放头按设备节奏前进，恢复包落在后面）。恢复动作是后退重锚：
    // 播放头回到"最新已见 - target"处，重新以目标深度对齐发送端时间线。
    LateBurst,
};

[[nodiscard]] constexpr const char* playout_reanchor_reason_name(
    PlayoutReanchorReason reason) noexcept
{
    switch (reason) {
    case PlayoutReanchorReason::None:
        return "none";
    case PlayoutReanchorReason::OutOfWindowBurst:
        return "out_of_window";
    case PlayoutReanchorReason::TimestampJump:
        return "timestamp_jump";
    case PlayoutReanchorReason::LateBurst:
        return "late_burst";
    }
    return "unknown";
}

struct PlayoutPolicyConfig {
    // 起步门槛（毫秒）：攒够这么多音频才开始推进播放头。由 runtime 注入
    // （自适应 = max(startup_target, 几何地板 + 1) 槽 × packet_ms；旧固定模式 = 4 槽；
    // 固定毫秒模式由下面的 fixed_initial_target_slots 直接给出槽数）。
    // 默认 30 ms 只服务产品装配，测试必须显式给值。
    double initial_target_ms = config::PLAYOUT_DEFAULT_INITIAL_TARGET_MS;
    // 固定毫秒 target（--fixed-target-ms）解析出的**槽数**（0 = 由
    // initial_target_ms 折槽）。>0 时 initial_target_slots() 直接返回它：起步/prefill/reset
    // 与请求毫秒严格同槽，不受 ms→槽 ceil 的浮点往返影响。仅固定毫秒模式写入
    // （旧 4 槽/自适应保持 0，既有轨迹逐位不变）。
    std::uint32_t fixed_initial_target_slots = 0;
    // 连续多少个到达被判为越窗才判定"时间线跳了"。太小会被网络抖动误触发，
    // 太大会让播放器在错误的时间线上多播一段静音。
    std::uint32_t reanchor_after_rejects = config::PLAYOUT_DEFAULT_REANCHOR_AFTER_REJECTS;
    // 重锚冷却（按 pull 计）。跳变之后 arrival 流要过一段时间才在新时间线上稳定；
    // 这段时间里消费者可能又一次越过 floor，若不去抖就会连跳（实测出现过 epoch=3）。
    // 每次跳变都是一次可闻的时间线断裂，所以宁可压制、计数，也不要连跳。
    // 56 ms ≈ 8 个 336 帧 callback。**按墙钟差**计算：按"拍"计数在 100 ms
    // callback 的设备上 8 拍 = 800 ms，同一份配置语义会随设备变。
    double reanchor_cooldown_ms = config::PLAYOUT_DEFAULT_REANCHOR_COOLDOWN_MS;
    // 连续掩盖的**时长**上限（毫秒）。<= 0 = 关闭 PLC（缺口直接静音）。
    // 数据依据（60 s Opus，F=480，与无缺口参考比 SNR）：缺口 1 包 23.9 dB、
    // 2 包 15.4 dB、4 包 6.7 dB、8 包 2.4 dB（静音 = 0 dB）；拐点在 4 与 8 包
    // 之间，50ms 在 10ms ptime 下是 5 包、5ms 下是 10 包，与 ptime 解耦。
    // 50 ms 依据：Opus 缺口 SNR（1/2/4/8 个 10 ms 包 = 23.9/15.4/6.7/2.4 dB，静音 0 dB），
    // 拐点在 4 与 8 包之间；50 ms 在 10 ms ptime 下是 5 包、5 ms 下是 10 包，与 ptime 解耦。
    double max_plc_ms = config::PLAYOUT_DEFAULT_MAX_PLC_MS;
    // 全局掩盖开关（CLI `--disable-concealment`，C API `jb_disable_concealment` 反向）。
    // true（默认）= 缺槽按下面的 PCM 渲染器 / Opus 解码器 PLC 顶替；false = **两种**
    // 掩盖都不执行，缺口直接静音（v1 行为）。这是唯一开关，PCM 与 Opus 不叠加。
    // 连接属性，运行期不可切换。
    bool concealment = true;
    // PCM 缺槽掩盖的**真实时间上限**（毫秒，<= 0 = 关闭 PCM 渲染器；与全局开关独立）。
    // 不是布尔：换算成帧后精确截止（cap 处包络为 0），不再借用 max_plc_slots。
    // 合成方式见 playout_controller.cpp 的 PcmConcealer：真实历史重复 + 时间包络。
    double pcm_fill_ms = config::PLAYOUT_DEFAULT_PCM_FILL_MS;
    // 弥合长度（毫秒）：槽缝与恢复点的淡化长度。1.33 ms ≈ 48 kHz 下 64 帧，
    // 与旧 JB 的 splice_xf=64 同量级（听感已被验证过的量级）。
    double pcm_fade_ms = config::PLAYOUT_DEFAULT_PCM_FADE_MS;
    // 接缝淡化开关（--disable-splice）：false = 整包硬拼接，只改输出样本、不动时间轴
    // 与控制；用于 A/B "crossfade 是否涂抹瞬态"。PCM 掩盖的时间包络仍生效，但掩盖
    // 起点/历史环回/恢复点的 crossfade 随它关闭。
    bool splice = true;
    // 一批到达的粒度（毫秒）：一个采集块在 PCM 上切出 2-3 个包、Opus 上 1 个包。
    // 目标水位必须能扛过"一个块没有新包"，否则结构性欠载。
    //
    // 实测（60 s，本机 WASAPI 事件驱动采集）：
    //   audio{pkt=...} 在 50 个采样点里有 48 个是 336 帧 = 7.0 ms（稳态），
    //   另 2 个是启动后头两秒的 480 帧 = 10.0 ms（端点缓冲填满时），
    //   即观测到的**上界**是 10.0 ms。
    //
    // 取上界而不是众数：本字段的语义是"相邻两次推送之间最长空档"的上界。播放头前
    // 真正握着的音频是 target - packet = jitter + block；若取 7，干净链路（tail≈1 ms）
    // 只剩 8 ms 余量，而 10 ms 采集周期的设备一次空档就是 10 ms——贴边欠载。480 帧
    // 也不是噪声：设备切换/恢复时同样会出现，而那正是最需要余量的时刻。
    // 另外这个常数编译进 Windows 与 Android 的全局默认，336 是本机的低延迟周期；
    // 若要按设备取值，应由服务端把采集周期通告到控制面，而不是调低这个全局常数。
    double capture_block_ms = config::PLAYOUT_DEFAULT_CAPTURE_BLOCK_MS;
    // stall 项的上限（毫秒）。理由：stall_peak 是"恢复风险已经发生"的信号，
    // 不是稳态延迟要求——孤立的一次大停顿不该买下十几槽的长期延迟。
    // 44 ms = 旧 JB 的 12 槽 @3.65 ms 的物理值；按毫秒表达后与 ptime 解耦，
    // 也是 --stall-peak-cap-ms 未显式指定时的默认（<0 = 用本值）。
    double stall_cap_ms = config::PLAYOUT_DEFAULT_STALL_CAP_MS;
    // 流中断判定：相邻两次 pull 间隔超过这个值就认为流停过（设备切换/重启）。
    // 100 ms 远大于正常 callback 周期（5-20 ms），又短于用户可感知的断音。
    std::uint32_t restart_gap_ms = config::PLAYOUT_DEFAULT_RESTART_GAP_MS;
    // 恢复时 lead 超过 target 这么多**毫秒**才动手——小超出交给速率执行器。
    // 15 ms ≈ 旧实现 4 个 3.65 ms 槽；按毫秒表达后与 codec 的 ptime 解耦。
    double restart_lead_ms = config::PLAYOUT_DEFAULT_RESTART_LEAD_MS;
    // 连续 Late 持续多久才判"播放头结构性地领先于发送端"并后退重锚。
    // 必须按毫秒：它是"多久没有一包能追上播放头"的时间尺度，不能随 ptime 变。
    // 100 ms 远大于任何网络抖动批次（抖动批次里的 Late 是瞬时的），又短于用户
    // 能忍受的"恢复后还在静音"的时间。<= 0 = 关闭（测试/诊断用）。
    double late_reanchor_ms = config::PLAYOUT_DEFAULT_LATE_REANCHOR_MS;
    // 动态 target 下界的**初始种子**（毫秒）。**0 = 公式下限 block_ms + packet_ms**：
    // target 的意义是"覆盖实测抖动 + 一个到达块 + 一个包的相位余量"，不是
    // "永远不低于开播时那个值"。非 0 时按给定值兜底（几何地板 × packet_ms）。
    // 运行期地板由 PlayoutController 以原子持有（control 线程几何校正会改写），
    // 本字段只在构造时播种，公式 target_ms_for 经 floor_ms 参数读运行期值。
    double target_floor_ms = 0.0;
    // 手工 target 硬下限（毫秒，**opt-in**；0 = 关闭，默认）。CLI
    // `--floor-target-ms` 写入；不来自任何自动估计。
    // **仅 u64 exact-media 路径**：>0 时每次 target 评估的合成地板 =
    // max(geometric_floor, drift_floor, 本值)，并且 u64 起步/prefill target 也抬到本值
    // （不允许开播低于它）。u16 legacy 冻结路径完全不读本字段。它与上面的
    // target_floor_ms 是两回事：那个是几何地板的初始种子/诊断值，本字段是运行期
    // 第三项硬下限。**不**参与 drift 估计/FF、**不**新增评估节拍、**不**改涨跌
    // 控制律；>0 必须严格小于 T_max（连接期校验，越界拒绝而不是钳制）。
    double target_floor_min_ms = 0.0;
    // T_max = cap − headroom（**仅 u64**；u16 冻结保留 cap−2）。
    // 前向余量是**时间量**（毫秒）：20ms = 采集突发 + 抖动 + 阶跃余量，与 ptime 解耦
    // （同 stall_cap_ms/max_plc_ms 风格）。槽数由 controller 按 ceil(ms/packet_ms) 派生：
    // 2ms→10 槽、10ms→2 槽、20ms→1 槽，各 ptime 的余量恒 ≈20ms。T_max=cap−headroom
    // 是安全帽，不是产品常数（乱序回填窗修正后 100ms jitter 需 ~56 槽 > cap → 容量扩展）。
    double target_headroom_ms = config::PLAYOUT_DEFAULT_TARGET_HEADROOM_MS;
    // ---- T 地板漂移项（controller 侧合成 floor_ms，target_ms_for 纯函数不变）----
    // 闭环瞬态窗 TC_floor = max(time_constant_ms, 2/Kp)。Kp=1/time_constant_ms=2e-4 →
    // 2/Kp=10s ≥ 5s，故取 10s。临界阻尼对阶跃 drift 的响应 x(t)=drift·t·e^(−Kp·t/2)，
    // 峰值 x_peak≈0.368×drift×TC_floor；drift_used×TC_floor 是保守上界（~2.7× 余量）。
    double drift_floor_tc_ms = config::PLAYOUT_DEFAULT_DRIFT_FLOOR_TC_MS;
    // FF 收敛档（drift_valid 且过 30s 干净窗）的漂移残差界：0.04%（400ppm）。
    // **不是点估计残差**——T 地板拿到的 drift 与 stage 喂的 drift_ff 是同一个 source_drift()
    // 估计，|drift−drift_ff| 恒 0 会让地板项归零、T 在 PI/FF 真正消误差前过早压低。
    // 用误差界（设计假设的 FF 精度目标）而非同值相减。×TC_floor=4ms。
    double drift_ff_error_bound = config::PLAYOUT_DEFAULT_DRIFT_FF_ERROR_BOUND;
    // 冷启/未收敛档（!drift_floor_converged_，含 !drift_valid 与 valid 未收敛）的保守漂移界：
    // 0.04%（400ppm）。400ppm 已覆盖真实晶振 worst-case（典型 ±100ppm、极端 ±200ppm）留 2–4×
    // 余量；2000ppm 是 20× 过保守、给从不出现的 worst-case 白留 20ms 地板。**raw drift_ppm
    // 任何情况下都不进地板**：drift_valid 只表示"窗长/样本够了"，不等于网络干净；随机延迟/
    // 乱序会沿 arrival 估计出数千至数万 ppm 的污染值，曾经把地板顶到 T_max。30s 干净收敛前
    // 地板恒用本界，真实漂移由 rate 环的 FF/PI 吸收；收敛后才切到 drift_ff_error_bound。
    // ×TC_floor=4ms。与 drift_ff_error_bound 当前同值但语义不同（本界="无收敛兜底"，
    // 彼="FF 收敛残差界"），保留独立字段；两档切换由 controller 的 drift_floor_converged()
    // 诊断/测试观测。
    double drift_cold_bound = config::PLAYOUT_DEFAULT_DRIFT_COLD_BOUND;
    // 地板余量（ms）：drift_floor = drift_used×TC_floor + packet + capture_block + margin。
    double drift_floor_margin_ms = config::PLAYOUT_DEFAULT_DRIFT_FLOOR_MARGIN_MS;
    // ---- 控制律（时间层策略常量）----
    // Time-layer policy constants (ms / ms-per-s), ptime-decoupled. The u64 control
    // state accumulates in FRAMES exactly; these ms values are converted to a
    // per-eval frame step (rate ms * sample_rate / 1000) and never stored as float
    // control state. u16 frozen path ignores all three (pure P, +1 slot / votes).
    // Fast attack rate: 5 ms/s -> per 5s eval step cap = 25ms. A 50ms gap
    // closes in ceil(50/25)=2 evals = 10s, ptime-independent (frames-exact).
    double max_rise_rate_ms_per_s = config::PLAYOUT_DEFAULT_MAX_RISE_RATE_MS_PER_S;
    // Fast fall per-eval step cap (time not slots): 20ms. Theoretical rate
    // 10ms/s (50ms/5s) but the 20ms cap binds -> effective 4ms/s headline. Anti-
    // sawtooth: 2ms ptime would otherwise drop 25 slots in one beat (audible).
    double max_fall_step_ms = config::PLAYOUT_DEFAULT_MAX_FALL_STEP_MS;
    // Independent reserve decay window: the cushion bought
    // by fast attack decays to 0 over 30s of CLEAN window (6 consecutive 5s evals),
    // linearly. Independent decay votes (NOT drift_floor_clean_votes_); shares the
    // clean predicate only. No permanent ratchet: sustained 30s clean -> reserve 0.
    // Milliseconds (30s = 30000ms); the controller derives the decay vote count as
    // round(target_reserve_decay_ms / 5000ms eval period) = 6.
    double target_reserve_decay_ms = config::PLAYOUT_DEFAULT_TARGET_RESERVE_DECAY_MS;
    // ---- stall 事件触发评估（仅 u64 生产路径；见 playout_config.h 的推导）----
    // 一次 push 的 stall_peak_ms 超过本阈值时立即评估，而不等 5s 网格；评估体、
    // 25ms/eval 涨帽、clean 门控与 reserve 全部复用，不新增控制律。0 = 关闭。
    // 与周期评估同拍时合并为一次评估，且**不**重排 5s 网格相位。
    double event_eval_stall_threshold_ms = config::PLAYOUT_EVENT_EVAL_STALL_PEAK_MS;
    // 两次事件评估之间的最小真实时间（ms）。<=0 = 关闭事件触发；>0 且阈值 >0 时，
    // 反复超过阈值的 push 最多按此节奏各评估一次。
    double event_eval_min_interval_ms = config::PLAYOUT_EVENT_EVAL_MIN_INTERVAL_MS;
    // 实际生效的重锚冷却：去抖的目的是"让到达流在新时间线上稳定下来"，而稳定需要
    // 几个 **callback 周期**，不是几个固定毫秒。100 ms callback 的设备上一次 pull 就
    // 跨过 56 ms，固定值等于没有冷却。EWMA 未建立（第一拍）时退回固定下限。
    [[nodiscard]] double effective_cooldown_ms(double pull_interval_ewma_ms) const noexcept
    {
        if (pull_interval_ewma_ms <= 0.0) {
            return reanchor_cooldown_ms;
        }
        return std::max(reanchor_cooldown_ms, 2.0 * pull_interval_ewma_ms);
    }
    [[nodiscard]] std::uint32_t initial_target_slots(double packet_ms) const noexcept
    {
        if (packet_ms <= 0.0) {
            return 1u;
        }
        // 固定毫秒 target：runtime 已在几何边界解析成槽数，直接用（不再折扣）。
        if (fixed_initial_target_slots != 0) {
            return fixed_initial_target_slots;
        }
        // 0 表示"不预填充"（测试与"立即开播"的配置需要它）；正数才钳到至少 1 槽。
        if (initial_target_ms <= 0.0) {
            return 0u;
        }
        const auto slots = static_cast<std::uint32_t>(std::ceil(initial_target_ms / packet_ms));
        return std::max(1u, slots);
    }
    // target 的毫秒公式（单一真相：controller 也调它）。
    //   jitter = max(tail, min(stall, stall_cap))   ← 两项取 max，相加会重复计
    //   target = jitter + block + packet，钳在 [floor, max_target_ms]
    // floor_ms 由调用方传入（controller 持有运行期原子地板）：本结构体是不可变
    // 配置快照，公式不读任何会被并发改写的成员，纯函数无竞争。
    // 第 5 参从 capacity_ms 改为 max_target_ms（调用方按 u64/u16
    // 路径派生：u64 = (cap−headroom)×packet_ms，u16 = capacity_ms−2×packet_ms）。
    [[nodiscard]] double target_ms_for(double tail_p99_ms, double stall_peak_ms,
        double block_ms, double packet_ms, double max_target_ms, double floor_ms) const noexcept
    {
        if (packet_ms <= 0.0) {
            return 0.0;
        }
        const auto stall_ms = std::min(stall_peak_ms, stall_cap_ms);
        const auto jitter_ms = std::max(tail_p99_ms, stall_ms);
        const auto lo_ms = floor_ms > 0.0 ? floor_ms : block_ms + packet_ms;
        // 上限只该防"设定值顶到窗口边缘"，不参与"该缓冲多深"的判断。u64 留
        // headroom 槽前向余量（T 顶满旧 cap−2 会冻结 H、挤掉迟到包引发 OOW
        // 越窗自激）；u16 冻结路径由调用方传 capacity−2 槽保持逐位不变。
        // stall_cap_ms 仍是绝对 44（两者语义不同）。
        const auto hi_ms = std::max(lo_ms, max_target_ms);
        return std::clamp(jitter_ms + block_ms + packet_ms, lo_ms, hi_ms);
    }
    // 允许的连续 PLC 槽数。<= 0 = 关闭（不是"允许 1 槽"）。
    [[nodiscard]] std::uint32_t max_plc_slots(double packet_ms) const noexcept
    {
        if (packet_ms <= 0.0 || max_plc_ms <= 0.0) {
            return 0u;
        }
        return std::max(1u,
            static_cast<std::uint32_t>(std::floor(max_plc_ms / packet_ms)));
    }
};

class PlayoutPolicy final {
public:
    explicit PlayoutPolicy(PlayoutPolicyConfig config = { }) noexcept
        : config_(config)
    {
    }

    [[nodiscard]] const PlayoutPolicyConfig& config() const noexcept { return config_; }

    // 起步判定：**只约束开始，不约束继续**。
    //
    // started=true 之后必须无条件返回 true。"highest < playhead"（播放头跑到了
    // 最高已接受序号之前）不是停止条件——那意味着此刻没有新包，应该继续输出静音
    // 并推进时间线，而不是把播放头冻住。冻住会让会话永久静音且时间线不再前进
    // （双线程测试实测：6000 次调用里 5923 次 holding）。
    [[nodiscard]] bool ready_to_play(bool seeded, bool started,
        std::uint64_t buffered_slots, std::uint64_t target_slots) const noexcept
    {
        if (!seeded) {
            return false;
        }
        if (started) {
            return true;
        }
        return buffered_slots >= target_slots;
    }

    // 连续越窗是否已经构成"时间线跳变"。只认连续计数，单次抖动不触发。
    [[nodiscard]] PlayoutReanchorReason reanchor_reason(
        std::uint32_t consecutive_out_of_window) const noexcept
    {
        if (consecutive_out_of_window >= config_.reanchor_after_rejects) {
            return PlayoutReanchorReason::OutOfWindowBurst;
        }
        return PlayoutReanchorReason::None;
    }

    // 连续 Late 是否已经说明"播放头结构性地领先于发送端"（而不是偶发乱序）。
    [[nodiscard]] std::uint32_t late_reanchor_slots(double packet_ms) const noexcept
    {
        if (packet_ms <= 0.0 || config_.late_reanchor_ms <= 0.0) {
            return 0;
        }
        return std::max(1u,
            static_cast<std::uint32_t>(std::ceil(config_.late_reanchor_ms / packet_ms)));
    }

    [[nodiscard]] PlayoutReanchorReason late_reanchor_reason(std::uint32_t consecutive_late,
        double packet_ms) const noexcept
    {
        const auto threshold = late_reanchor_slots(packet_ms);
        if (threshold != 0 && consecutive_late >= threshold) {
            return PlayoutReanchorReason::LateBurst;
        }
        return PlayoutReanchorReason::None;
    }

private:
    PlayoutPolicyConfig config_;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_PLAYBACK_PLAYOUT_POLICY_H
