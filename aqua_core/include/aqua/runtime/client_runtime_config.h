#ifndef AQUA_RUNTIME_CLIENT_RUNTIME_CONFIG_H
#define AQUA_RUNTIME_CLIENT_RUNTIME_CONFIG_H

// ClientRuntime 的配置聚合：CLI / GUI / C API 解析装配的产物，runtime 的输入。
// 从 client_runtime.h 抽出——"产出一份 config"是前端（尤其是 CLI）的职责终点，
// 不必为此解析整个 ClientRuntime 类声明。两条 validate_client_* 随本结构同迁：
// 它们只读配置字段、不触碰 runtime（定义仍在 src/runtime/client_runtime.cpp）。
// 容量单位（毫秒 vs 槽）与播放旋钮默认值来源约定见下方字段注释。

#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/playback/audio_playback_config.h"
#include "aqua/audio/playback/playout/playout_config.h"
#include "aqua/audio/playback/playout/rate_actuator.h"
#include "aqua/config/control_config.h"
#include "aqua/config/network_config.h"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

namespace aqua::runtime {

// 回放设备在 start() 时按 playback.device 起步解析；运行期切换经
// set_playback_device() 走 PlaybackManager 事务链（doc/devices_and_switching.md §5.4）。
struct ClientRuntimeConfig {
    // 容量/硬下限的**权威单位是毫秒**：槽不是无量纲的，同一个 3 槽在
    // PCM F=175 是 10.9ms、在 Opus F=480 是 30ms。
    // 下面的 *_slots 字段保留给 C API / 显式覆盖：非 0 时优先，0 = 由 ms 推导。
    double playout_capacity_ms = config::PLAYOUT_DEFAULT_CAPACITY_MS;
    std::uint32_t playout_capacity_slots = 0;
    std::chrono::milliseconds heartbeat_handshake_interval { aqua::config::HEARTBEAT_HANDSHAKE_INTERVAL };
    audio::AudioPlaybackConfig playback;
    // 固定 target（**毫秒是权威口径**）= `--fixed-target-ms`。
    // **0 = 自适应（生产默认，行为与基线逐位一致）**；>0 = 固定目标，单位毫秒：
    // 关闭自适应评估（周期 5s 网格、stall 事件触发、涨/跌票、reserve、漂移地板
    // 全部不参与），起步/prefill/reset target 固定为 slots_for_ms_ceil(fixed_ms) 槽。
    // 固定槽数只受**结构性容量**约束（capacity−1），不套自适应起步的 capacity×2/3
    // 比例。必须有限且**严格小于** T_max = capacity − 20ms headroom（解析/启动期按
    // 毫秒容量估算，连接期按会话实际几何再验一次；越界拒绝，不静默钳制）。
    // 与 playout_floor_target_ms 互斥：固定模式不评估 floor，静默忽略不可接受。
    // 连接属性（播放窗口构造时确定），运行期不可切换。
    double playout_fixed_target_ms = 0.0;
    // 旧自适应布尔（历史字段，**CLI 不再写**）：C API v3 无对应字段，装配时由
    // playout_fixed_target_ms 推导；GUI 仅在旧设置迁移兼容路径写入。
    // 语义已收窄为"历史固定 4 槽模式"：false 且 playout_fixed_target_ms <= 0 时，
    // 起步取 PLAYOUT_DEFAULT_INITIAL_TARGET_SLOTS（4 槽，不是毫秒映射，也不套 T_max
    // 的毫秒校验）。有效自适应 = playout_fixed_target_ms <= 0 && playout_adaptive_target；
    // 生产/CLI/C API v3 的权威开关是上面的毫秒字段。
    bool playout_adaptive_target = true;
    // ---- 现场调优旋钮（仅自适应 target 开时生效）----
    // 未暴露的：评估节奏与涨跌票数、几何地板算法、掩盖/重锚/速率常量——
    // 它们只有很窄的合理区间，要改直接改 playout_policy.h / playout_config.h
    // （候选清单见 doc/configuration.md §4）。
    // 起步 target 的抬升项（毫秒），只影响开播那一刻：起步 = max(本值, 几何地板 + 1)。
    // 毫秒→槽用向上取整（slots_for_ms_ceil）守住"不低于本值"；运行期下限由几何/
    // 漂移地板合成，本旋钮不参与，不是持续硬下限。
    double playout_startup_target_ms = config::PLAYOUT_DEFAULT_STARTUP_TARGET_MS;
    // 手工 target 硬下限（毫秒，**opt-in 高级旋钮**）= `--floor-target-ms`。
    // **0 = 关闭（生产默认，行为与基线逐位一致）**；>0 时**仅 u64 exact-media 生产
    // 路径**每次 target 评估取 effective_floor = max(几何地板, 漂移地板, 本值)，且该
    // 路径的起步/prefill/reset target 也抬到本值（开播不低于它）。u16 legacy 是冻结
    // 路径，完全忽略本项（确认 u16 后打一次 event=playout.floor_target_ignored）。
    // 它不是自动 profile、不是 startup target 的替代：持续抬高稳态延迟，但不改 drift
    // 估计/FF、速率执行器、评估节拍或掩盖/重锚。必须严格小于 T_max = capacity − 20ms
    // headroom；连接期按会话几何校验，越界直接拒绝启动（不静默钳制）。
    // **只服务自适应模式**：与 playout_fixed_target_ms > 0 互斥（固定模式根本不评估
    // floor，配置了也不会生效，所以直接拒绝而不是静默忽略）。
    double playout_floor_target_ms = 0.0;
    // ±1% 连续速率执行器（默认开；--disable-rate-control 关闭）。只修播放时钟
    // 与媒体时钟的缓慢漂移，不修缺口/丢包。
    bool playout_rate_control = true;
    // 速率环参数当前没有前端写入（CLI/GUI/C API 均未暴露），保留为后续对齐入口。
    audio::RateActuatorConfig playout_rate_actuator { };
    std::uint32_t playout_startup_target_slots = 0;
    // stall 峰值项的上限（毫秒）= `--stall-peak-cap-ms`。stall 是"已经发生的
    // 恢复风险信号"，不是新的稳态延迟要求；本值决定一次孤立大 stall 最多把 target
    // 推多高。毫秒口径与 ptime 解耦：12 在 2ms/5ms 包时长下都是 12ms。
    // >= 0 = 直接采用（**0 = 关闭 stall 峰值项**）；<0 = 用策略默认 44ms。
    double playout_stall_peak_cap_ms = -1.0;
    // 旧槽口径（Core 内部兼容字段）——CLI、GUI 与 C API v3 均不再暴露；
    // C API v3 装配时固定为 -1，只读上面的毫秒字段。
    // 仅当 `playout_stall_peak_cap_ms < 0` 时回退到这里：>0 = 槽覆盖（× packet_ms
    // 换算成 ms），0 = 关闭 stall 峰值项，<0 = 策略默认 44ms
    // （= 旧 12 槽 @3.65ms 的物理值）。该回退只服务直接装配 ClientRuntimeConfig 的
    // 内部/C++ 调用方，不构成 C API v3 字段。
    double playout_stall_peak_cap_slots = -1.0;
    // stall 峰值的衰减速度（ms/s）= `--stall-decay-ms-per-s`。"峰值记多久"：
    // **0 = 峰值永久保持**（把"近期最坏间隙"变成"历史最坏间隙"，极值实验）。
    // 取值理由见 config::ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC。
    double estimator_stall_peak_decay_ms_per_sec = config::ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC;
    // stall 门阈值（**毫秒口径，权威**）= `--stall-threshold-ms`。
    // `>= 0` 直接生效：**0 = 关检测**（每个到达间隔都进 J，回到裸 RFC 3550——
    // 验证"stall 剔除到底有没有用"的唯一 A/B 手段），`>0` = 精确物理门
    // （**不套 15ms 下限**，10ms 就是 10ms）。`< 0` = auto 哨兵：先回退下面的
    // 旧包周期字段（C ABI/GUI 显式配置时），否则 auto = max(5 × packet_ms, 15ms)。
    // 默认 -1；auto 与旧的"5 包周期 + 15ms 地板"逐位等价，默认行为不变。
    // 非有限值由 validate_client_playout_config 拒绝。
    double estimator_stall_threshold_ms = config::ESTIMATOR_STALL_THRESHOLD_AUTO_MS;
    // 旧包周期口径（Core 内部兼容字段）——CLI、GUI 与 C API v3 均不再暴露；
    // C API v3 装配时固定为默认 5.0，只读上面的毫秒字段。该字段仅服务直接装配
    // ClientRuntimeConfig 的内部/C++ 调用方。仅在 `estimator_stall_threshold_ms < 0`
    // 时参与解析：>0 且非默认 5.0 = 包周期门（× packet_ms，仍套 15ms 地板），0 = 关检测，
    // 其余（含默认 5.0 与负值）= auto。默认 5.0 与 auto 公式完全一致，所以
    // 未配置的内部/C++ 调用方行为不变。取值理由见
    // config::ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS。
    double estimator_stall_threshold_packets = config::ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS;
    // stall 事件触发评估（仅 u64 生产路径、仅自适应 target）：
    // `--stall-event-eval-threshold-ms`：一次 push 的 stall_peak_ms 超过它时立即
    // 评估 target（不等 5s 网格）。默认 30ms；**0 = 关闭事件触发**；负值无效。
    // 内部成员按"触发评估的 stall 峰值门"命名；CLI/诊断键名保持
    // `--stall-event-eval-threshold-ms` / `event_eval_threshold_ms` 不变。
    // `--stall-event-eval-interval-ms`：两次事件评估的最小真实间隔，默认 1000ms；
    // 阈值 >0 时必须 >0。评估体/25ms 涨帽/clean 门控/reserve 都不变，周期网格不重排。
    double event_eval_stall_peak_ms = config::PLAYOUT_EVENT_EVAL_STALL_PEAK_MS;
    double playout_event_eval_min_interval_ms = config::PLAYOUT_EVENT_EVAL_MIN_INTERVAL_MS;
    // 每个播放数值旋钮的来源（true = 命令行显式指定，false = 取默认值）。
    // 用于启动诊断；startup_target 还参与 fixed-target 下“启动 target 被忽略”的警告判定，
    // 其余来源标志不参与运行时决策。
    struct PlayoutOptionProvenance {
        bool capacity = false;
        bool startup_target = false;
        bool floor_target = false;
        bool fixed_target = false;
        bool stall_peak_cap = false;
        bool stall_decay = false;
        bool stall_threshold_ms = false;
        bool event_eval_threshold = false;
        bool event_eval_interval = false;
        bool splice = false;
    };
    PlayoutOptionProvenance playout_option_provenance;
    // 掩盖总开关（产品默认开，CLI `--disable-concealment`，C API v3 正向字段
    // `concealment`）。开 = 缺槽由 PCM 时间域渲染器或 Opus
    // 解码器 PLC 顶替；关 = **两种**掩盖都不执行，缺帧直接静音（v1 行为）。
    // 连接属性，运行期不可切换。
    bool playout_concealment = true;
    // 接缝 crossfade（产品默认开）：开 = 填补重播 / 掩盖进出 / 静音进出全部
    // 1.33ms 淡入淡出，只改输出样本、不动时间轴与控制；关 = 整包硬拼接
    // （`--disable-splice`）。连接属性，运行期不可切换。
    bool playout_splice_enabled = true;
    // 逐包 trace（`--packet-trace`，默认关）：push strand 上每收一个包打一行
    // `event=playout.pot seq= timestamp= arrival_ns= jitter_ms= tail_p99_ms= tail_samples=
    // stall_peak_ms= target_slots= lead_slots=`，
    // 用于离线复现现场（配合 --log-file 采集语料）。
    // **只有显式打开才有逐包日志**——这是 logger.h 顶部"热路径上不存在无门控逐包
    // 日志"这条不变量的前提，不要改成跟随 --log-level。
    // 音量：274 包/s（48k/175 帧）≈ 1.5MB/min ≈ 90MB/h，建议配合 --log-file。
    bool playout_packet_trace = false;

    // 握手时表达的流偏好。0 = 不指定：跟随服务端当前配置（旧行为）。
    // 只想换 codec 时只填 request_codec，几何由服务端补齐。
    // optional：PCM 的枚举值是 0，用 0 表示"不指定"会和"我要 PCM"混为一谈。
    std::optional<audio::MediaCodecKind> request_codec;
    // 打包时长偏好，**毫秒口径**（--request-packet-ms 原样落入；0 = 不表态）。
    // 微秒只存在于 control wire：ControlClient 在发 Connect 前用
    // audio::duration_us_from_ms 投影成 WireStreamKey.packet_us，Core 不存 µs。
    double request_packet_ms = 0.0;
    std::uint32_t request_opus_bitrate_kbps = 0;
    // TEST ONLY：按序号确定性哈希丢弃收到的音频包（0 = 关闭，零开销）。
    // 注入点在 push_received_frame 开头——**在 arrival_observer_ 之后**，
    // 所以 estimator 仍然看见这些包，自适应 target 不会因此抬高。
    double drop_audio_percent = 0.0;
    // TEST ONLY（`--test-force-target-slots`，默认 0=off）：强制 T 设定值
    // （钳到旧几何 cap−2=53），绕过 5s 评估与涨跌投票。删快攻后控制律自身顶不到 cap，
    // e2e 复现锁死几何需要它。只改 T 设定值；播放头/窗/掩盖不变。
    std::uint32_t playout_test_force_target_slots = 0;
    // 播放路由起步（doc/devices_and_switching.md §3.3）：true = PreferCurrent
    // （首流成功后钉住实际设备），false = FollowSystem
    // （跟随系统默认）。路由是连接属性，不持久化，每次连接按设置起步。
    bool playback_prefer_current = false;
    // 控制面目标：具体 IP 字面量（不解析 DNS）。数据面地址由控制连接的
    // remote_endpoint 推导，因此 udp_force_port 只保留给调试用。
    // 字段名为 server_ip/server_port，与 CLI/C API 的 --server-ip/--server-port 对齐；
    // 不再使用旧命名。
    std::string server_ip = config::DEFAULT_SERVER_IP;
    std::uint16_t server_port = config::DEFAULT_TCP_PORT;
    std::optional<std::uint16_t> udp_force_port;
    std::string client_name = config::DEFAULT_CLIENT_NAME;
};

// 校验客户端端点配置（server_ip / server_port）是否自洽：返回 nullopt = 合法，
// 否则返回可直接写日志的原因。
//
// 为什么这条校验必须由 Core 承担，而不能只放在 CLI parser / 调用方：
//   `server_ip` 同时是两个东西 —— 控制面连接目标，**以及服务端下发通配 sentinel 时
//   数据面的拨号目标**。通配值（0.0.0.0 / ::）在客户端没有自洽含义：它会让 UDP 包
//   发向一个未指定地址（成败取决于栈的实现，属静默错误）；v4-mapped 字面量则会开出
//   AF_INET6 socket（文本 v6、语义 v4）。C API / JNI 是公共入口，不能依赖"CLI 是否
//   拦过"（AGENT.md §4「C API 只服务 Android/JNI」；doc/network.md §7.2）。
[[nodiscard]] std::optional<std::string> validate_client_endpoint(const ClientRuntimeConfig& config);

// 校验客户端身份字段（client_name）：返回 nullopt = 合法，否则返回原因。
//
// 为什么不变量必须由 Core 承担：client_name 不是自由文本，它是**协议约束** ——
// 服务端 Connect 会硬拒空值与 >CONTROL_MAX_CLIENT_NAME_BYTES 的名字
// （control_server.cpp）。只在 CLI parser 校验意味着 C API / JNI 入口绕过它，调用方
// 拿到的只是一个无信息量的"控制面连接失败"。同 validate_client_endpoint 的理由
// （校验归 Core，CLI 只做消息转译）。
[[nodiscard]] std::optional<std::string> validate_client_identity(const ClientRuntimeConfig& config);

// 校验当前暴露的 playout 数值字段与握手 ptime 偏好（request_packet_ms）是否可安全
// 使用：返回 nullopt = 合法，否则返回可直接写日志的原因。
//
// 为什么必须由 Core 承担：CLI parser 只覆盖命令行入口；C API / JNI / GUI / 未来
// embedder 都直接装配 ClientRuntimeConfig。NaN/±Inf 此前在部分字段上会静默落成
// "未生效"（slots_for_ms(NaN) 变成 1 槽、stall 旋钮变成默认值、drop 百分比
// 落进未定义转换），让用户以为配置生效。start() 必须在碰设备/网络之前显式拒绝。
//
// 只收紧非有限值与**已经由 CLI 拒绝**的非法区间（capacity > 0、startup >= 0、
// floor/fixed 的有限/>=0/<T_max、fixed 与 floor 互斥、drop 0..100、event threshold
// >= 0、event interval 与 threshold 的配对关系）；不新增字段、不改合法哨兵语义：
// capacity/startup/floor/fixed 的 0、stall cap 的 <0、decay 的 0 与负值、stall 门的
// 0/负值/auto 哨兵、event threshold 0 都保持原义。
[[nodiscard]] std::optional<std::string> validate_client_playout_config(const ClientRuntimeConfig& config);

// 解析播放策略的 stall 峰值项上限（毫秒），单一来源：`playout_stall_peak_cap_ms`
// >= 0（含 0 = 关闭）时直接采用；< 0 时回退旧槽口径 `playout_stall_peak_cap_slots`
// （只由 C ABI / GUI 写入），按会话 packet_ms 换算，保持旧前端行为不变。
[[nodiscard]] double resolve_playout_stall_cap_ms(const ClientRuntimeConfig& config, double packet_ms) noexcept;

// stall 门的最终解析结果（Core 唯一实现；CLI / C API / GUI / embedder 共用）。
struct EstimatorStallGate {
    double threshold_ms = 0.0; // 最终物理门（ms）；0 = 关检测
    aqua::audio::EstimatorStallGateSource source = aqua::audio::EstimatorStallGateSource::Auto;
    // `0 < threshold_ms < ESTIMATOR_STALL_FLOOR_MS`：只有"显式毫秒门"会出现这种
    // 组合（auto 与旧包周期口径自身带 15ms 地板）。正常采集块（约 7~11ms）内
    // 多包成串到达，低于地板会把稳态发送误判成 stall；启动期打一次 warn，
    // 但**不拒绝**（显式就是显式，A/B 需要 10ms 这类精确门）。
    bool below_floor = false;
};

// 解析 stall 门（毫秒），单一来源。优先级：
//   1. `estimator_stall_threshold_ms >= 0` 权威胜出：0 = 关，>0 = 精确毫秒
//      （**不套 15ms 下限**）；
//   2. 否则（auto 哨兵 `< 0`）回退旧包周期字段：>0 且非默认 = max(packets ×
//      packet_ms, 15ms)，== 0 = 关，其余 = auto；
//   3. 最后 auto = max(5 × packet_ms, 15ms)。
// 旧字段默认 5.0 与 auto 公式完全一致，所以未配置的 C ABI/GUI 行为不变。
// packet_ms 由会话几何（F / sample_rate）给出；非正时乘出 0，最终仍落到 15ms 地板。
[[nodiscard]] EstimatorStallGate resolve_estimator_stall_gate(
    const ClientRuntimeConfig& config, double packet_ms) noexcept;

// 只要最终毫秒门的便捷入口（同一实现）。0 = 关检测。
[[nodiscard]] double resolve_estimator_stall_threshold_ms(
    const ClientRuntimeConfig& config, double packet_ms) noexcept;

// 门来源（不依赖 packet_ms 的纯诊断投影）。用于启动期日志；最终阈值仍以
// resolve_estimator_stall_gate 为准。
[[nodiscard]] aqua::audio::EstimatorStallGateSource resolve_estimator_stall_gate_source(
    const ClientRuntimeConfig& config) noexcept;

// 校验手工 target 硬下限（`playout_floor_target_ms` / --floor-target-ms）：
// 有限、>= 0，且**严格小于** T_max。`capacity_slots` / `packet_ms` 为 0 时按配置的
// 毫秒容量与策略 headroom 检查（CLI/start 期，尚无会话几何）；连接期传入换算后的
// 实际槽数与包时长做精确检查（槽取整会让容量略偏离毫秒值）。
//
// T_max 与 PlayoutController::max_target_slots() 同一口径（u64 生产路径）：
//   T_max = (capacity_slots − ceil(headroom_ms / packet_ms)) × packet_ms
// 返回 nullopt = 合法；否则返回可直接写日志/转译的原因。0 = 关闭永远合法。
[[nodiscard]] std::optional<std::string> validate_playout_floor_target(
    const ClientRuntimeConfig& config, std::uint32_t capacity_slots = 0,
    double packet_ms = 0.0);

// 校验固定 target（`playout_fixed_target_ms` / --fixed-target-ms）：
// 有限、>= 0（0 = 自适应/关闭），且 >0 时**严格小于** T_max。几何口径与
// validate_playout_floor_target 完全相同（CLI/start 期按毫秒容量估算，连接期按
// 会话实际槽数/包时长精确校验；越界拒绝，绝不静默钳制）。
[[nodiscard]] std::optional<std::string> validate_playout_fixed_target(
    const ClientRuntimeConfig& config, std::uint32_t capacity_slots = 0,
    double packet_ms = 0.0);

// 播放 target 模式（Core 单一实现：runtime / 诊断 / 前端共用）。
//   - playout_fixed_target_ms > 0        → 固定毫秒 target（fixed=true, fixed_ms>0）
//   - 否则 playout_adaptive_target=false → 历史固定 4 槽（legacy_four_slots=true，
//     C ABI `jb_fixed_target` / GUI 的兼容路径，**不是**毫秒映射）
//   - 其余                               → 自适应（默认）
// 固定**毫秒**模式下 startup_target_ms 与 test-only 强制槽钩子都不会被使用；两个
// 布尔只用于启动期各打一次 warn（显式配置不能静默失效），不参与任何播放决策。旧布尔
// 4 槽兼容路径保持既有静默语义（不新增 C ABI/GUI 日志噪声）。
struct PlayoutTargetMode {
    bool fixed = false;
    bool legacy_four_slots = false;
    double fixed_ms = 0.0;
    bool startup_target_ignored = false;
    bool test_force_hook_inert = false;
};

[[nodiscard]] PlayoutTargetMode resolve_playout_target_mode(
    const ClientRuntimeConfig& config) noexcept;

// 有效自适应 = !resolve_playout_target_mode(config).fixed。
[[nodiscard]] bool playout_target_is_adaptive(const ClientRuntimeConfig& config) noexcept;

// 固定 target 在**会话几何边界**的解析（唯一的 fixed_ms → 槽换算点）。
// 仅 fixed_ms > 0 时有结果：slots = slots_for_ms_ceil(fixed_ms, F, sample_rate)，
// 再按**结构性容量**（capacity−1，target 必须留在窗口内）夹一次；不套自适应起步的
// capacity×2/3 比例，也不借用 2/3 的 floor 目标。legacy 4 槽模式返回 slots=0
// （由旧的起步逻辑处理，保持 C ABI/GUI 逐位行为）。
// below_geometric_floor = 固定槽数低于会话几何地板：只是连接期 warn 一次的依据，
// **不拒绝、也不抬升**（固定就是固定）。
struct PlayoutFixedTargetGeometry {
    std::uint32_t slots = 0;
    bool below_geometric_floor = false;
};

[[nodiscard]] PlayoutFixedTargetGeometry resolve_playout_fixed_target_geometry(
    const ClientRuntimeConfig& config, std::uint32_t frame_count, std::uint32_t sample_rate,
    std::uint32_t geometric_floor_slots, std::uint32_t capacity_slots) noexcept;

} // namespace aqua::runtime

#endif // AQUA_RUNTIME_CLIENT_RUNTIME_CONFIG_H
