#ifndef AQUA_C_API_AQUA_CAPI_H
#define AQUA_C_API_AQUA_CAPI_H

// Aqua client C API：Android 专用的稳定 C 边界（JNI 经它驱动 ClientRuntime），
// 产出独立共享库（aqua_capi 目标，产物名 aqua：libaqua.so / aqua.dll）。
// Android 交叉编译后拷贝进 app 工程的 jniLibs 即可使用。
//
// 作用域（冻结）：本 API 只服务 Android。桌面端（CLI / GUI）直接链接
// aqua_client_core，用 C++ 头调用 ClientRuntime，不经过这里；
// 非 C++ 的未来接入者若要走 C 边界，需另行补充设备枚举、server 侧与事件推送
// 等整套 C API（本 API 只有 client 播放侧），不得把本头当通用接入层。
//
// 设计约束（见 doc/android.md §4）：
//   - 只暴露 opaque handle 与纯 C 类型，不泄漏 C++ STL 类型；
//   - 业务全部由 aqua::runtime::ClientRuntime 实现，本 API 是薄 wrapper，
//     不是第二个 runtime；
//   - 监督逻辑（CLI control jthread 的等价物：Degraded → stop；
//     UDP 路径死亡与控制面死亡都致命，经 handler 置 Degraded）
// 由内部专用控制线程执行（不在网络 IO 线程上），与 aqua_client_cli 语义一致。
//
// 生命周期（一次性，与 ClientRuntime 相同）：
//   aqua_client_create -> (Created)
//   aqua_client_start  -> (Starting -> Running/Degraded)   [阻塞，至控制面连接超时]
//   aqua_client_stop   -> (Stopping -> Stopped)
//   aqua_client_destroy
//
// 线程约定：
//   - create/start/stop/destroy 必须由同一个控制线程按序调用（同 ClientRuntime）；
//   - 查询类 API（get_state/get_diagnostics/get_audio_format/version）线程安全，
//     可被任意线程轮询（Android 侧 500ms 轮询模型；core 内部专用控制线程的
//     监督 tick 同为 500ms，见 RUNTIME_CONTROL_POLL_INTERVAL）；
//   - start() 内部会拉起 IO 线程与监督控制线程；stop()/destroy() 会停止并 join 它们。

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- 版本 ----

// 返回 core 版本字符串（AQUA_CORE_VERSION，静态存储，勿释放）。
const char* aqua_version(void);

// C API 的 ABI/结构体契约版本（编译期常量 AQUA_CAPI_ABI_VERSION）。
//   2 = 新增 aqua_client_ms_config_t + aqua_client_create_ex()（本版本）。
// 调用方在构造 v2 结构体前应比较本值：不相等时只使用 v1 的
// aqua_client_config_t / aqua_client_create()，不要把新结构体按旧布局解释。
// 旧结构体/旧 create 的布局与语义不受本版本影响。
uint32_t aqua_client_abi_version(void);

// ---- 错误码（C API 自身的调用结果）----

enum {
    AQUA_OK = 0,
    AQUA_ERR_INVALID_ARGUMENT = 1, // handle/config/输出指针非法
    AQUA_ERR_START_FAILED = 2, // ClientRuntime::start() 失败（细节见日志）
    AQUA_ERR_NOT_CONNECTED = 3, // 尚未成功连接（音频格式等不可用）
    AQUA_ERR_SWITCH_FAILED = 4, // 播放切换事务被拒绝（链耗尽 Fatal 等终态；
                                // 可重试的失败不存在：能走的链事务内已走完，细节见诊断 switch_outcome /
                                // switch_error）。末尾追加，ABI 安全。
    AQUA_ERR_INTERNAL = 5, // 内部异常（快照分配失败等）：C ABI 不得让 C++ 异常
                           // 越过边界，一律降级为此码，细节见日志。
};

// ---- 枚举镜像（数值与 aqua core C++ 枚举的声明顺序一一对应，禁止改动）----

// aqua::runtime::RuntimeState
enum aqua_runtime_state {
    AQUA_STATE_CREATED = 0,
    AQUA_STATE_STARTING = 1,
    AQUA_STATE_RUNNING = 2,
    AQUA_STATE_DEGRADED = 3,
    AQUA_STATE_STOPPING = 4,
    AQUA_STATE_STOPPED = 5,
};

// aqua::audio::PlaybackState（本地播放生命的平行状态维度，
// 见 doc/devices_and_switching.md §5.5；Fatal = restart fallback 链耗尽终态）
enum aqua_playback_state {
    AQUA_PLAYBACK_INACTIVE = 0,
    AQUA_PLAYBACK_STARTING = 1,
    AQUA_PLAYBACK_RUNNING = 2,
    AQUA_PLAYBACK_SWITCHING = 3,
    AQUA_PLAYBACK_FATAL = 4,
};

// aqua::audio::RouteIntentOwner（doc/devices_and_switching.md §3.2）。
// 底层取值与该 C++ 枚举按构造一致，由 aqua_capi.cpp 的
// AQUA_CAPI_ASSERT_ENUM_MIRROR static assert 锁定。
enum aqua_route_mode {
    AQUA_ROUTE_FOLLOW_SYSTEM = 0,
    AQUA_ROUTE_PREFER_CURRENT = 1,
    AQUA_ROUTE_PREFERRED_DEVICE = 2,
};

// aqua::audio::SwitchOutcome（doc/devices_and_switching.md §5.2）
enum aqua_switch_outcome {
    AQUA_SWITCH_NONE = 0, // 尚未发生切换事务
    AQUA_SWITCH_SWITCHED = 1, // 目标一次成功
    AQUA_SWITCH_ROLLED_BACK = 2, // 目标失败，回滚旧设备成功
    AQUA_SWITCH_FELL_BACK_TO_SYSTEM = 3, // 目标与回滚均失败，落系统默认
    AQUA_SWITCH_FATAL = 4, // 候选链耗尽
};

// aqua::audio::AudioError
enum aqua_audio_error {
    AQUA_AUDIO_NONE = 0,
    AQUA_AUDIO_DEVICE_NOT_FOUND = 1,
    AQUA_AUDIO_DEVICE_UNAVAILABLE = 2,
    AQUA_AUDIO_DEVICE_DISCONNECTED = 3,
    AQUA_AUDIO_FORMAT_UNSUPPORTED = 4,
    AQUA_AUDIO_NOT_SUPPORTED = 5,
    AQUA_AUDIO_PERMISSION_DENIED = 6,
    AQUA_AUDIO_ALREADY_RUNNING = 7,
    AQUA_AUDIO_NOT_RUNNING = 8,
    AQUA_AUDIO_INVALID_ARGUMENT = 9,
    AQUA_AUDIO_BACKEND_FAILED = 10,
};

// 日志级别：aqua::LogLevel
enum aqua_log_level {
    AQUA_LOG_TRACE = 0,
    AQUA_LOG_DEBUG = 1,
    AQUA_LOG_INFO = 2,
    AQUA_LOG_WARN = 3,
    AQUA_LOG_ERROR = 4,
    AQUA_LOG_FATAL = 5,
};

// 枚举名查询（静态存储，勿释放）；数值非法时返回 "unknown"。
const char* aqua_runtime_state_name(int state);
const char* aqua_audio_error_name(int error);

// ---- 配置 ----

// v2 结构体/入口的契约版本。与 aqua_client_abi_version() 返回值一致。
#define AQUA_CAPI_ABI_VERSION 2u

// 连接配置（v1，字段布局/大小已冻结）。
//
// ⚠️ **禁止再向本结构体追加字段**：C 结构体按值传入时，调用方按自己编译期的
// sizeof 分配/初始化；新库读取旧调用方结构体末尾之外的新字段就是越界读。
// 反过来，旧库也读不到新调用方的尾部。也就是说"末尾追加"只保证**源码兼容**，
// 从来不是二进制安全。新增毫秒口径旋钮必须走 aqua_client_ms_config_t +
// aqua_client_create_ex()（见下），老 create 的字段与语义保持不变。
typedef struct {
    // 目标 server（IP 字面量，IPv4/IPv6；不支持 DNS 主机名）。必填。
    const char* rpc_ip;
    // TCP 控制面端口（默认 50051）。
    uint16_t rpc_port;
    // client 显示名（默认 "aqua-client"）。可空指针。
    const char* client_name;
    // 播放窗口容量（slot 数；0 = 用毫秒默认 110ms）。
    uint32_t jb_capacity_slots;
    // 握手期节奏 ms（默认 1000；必须 > 0）。association 建立后
    // 同一包型自动转 HEARTBEAT_INTERVAL 续命节奏（不经此字段）。
    uint32_t heartbeat_handshake_interval_ms;
    // playback 每回调请求帧数（0 = backend 自行决定，WASAPI/AAudio 语义）。
    uint32_t playback_frames_per_buffer;
    // 覆盖 server 通告的 UDP 端口；0 = 采用 server 通告值。
    uint16_t udp_force_port;
    // 日志级别（AQUA_LOG_*）；-1 = 保持进程当前级别不调整。
    int32_t log_level;
    // Android/AAudio 播放低延迟模式：0 = NONE + SHARED，非 0 = LOW_LATENCY + SHARED。
    // 不启用 Exclusive。其它平台忽略。
    int32_t playback_low_latency;
    // 播放路由起步（doc/devices_and_switching.md §3.3）：0 = FollowSystem
    // （0 = 跟随系统默认），非 0 = PreferCurrent（钉住首流
    // 实际设备，不跟随新的系统默认）。路由是连接属性，不持久化。
    int32_t playback_prefer_current;
    // 起步目标播放设备（初始化首流前选定）：NULL/空 = 未指定（按
    // playback_prefer_current 起步）；有值时首流直接在该设备上打开
    // （如 Android "android:N"），起步路由 = PreferredDevice，覆盖
    // playback_prefer_current。设备失效/格式不兼容时首流回退系统默认
    // （连接不因此失败），降级结果经诊断 route_mode 观察。
    const char* playback_device_id;
    // 自适应 target（末尾追加）：0 = 自适应开（默认，快启小水位 +
    // 按到达抖动动态调 target）；非 0 = 关闭自适应，采用历史固定 4 槽起步。
    // **语义冻结为历史"固定 4 槽"**（不是毫秒值映射）：v1 不暴露毫秒固定
    // target；v2 用 aqua_client_ms_config_t 的 AQUA_MS_FIXED_TARGET（覆盖本字段）。
    // 连接属性（JB 构造时确定），运行期不可切换。
    int32_t jb_fixed_target;
    // 掩盖总开关（末尾追加）：0 = 开启（默认；PCM 时间域渲染器与 Opus PLC 都工作）；
    // 非 0 = 全局关闭，缺帧直接静音（v1 行为），两条掩盖路径都不执行。
    // 连接属性（JB 构造时确定），运行期不可切换。
    int32_t jb_disable_concealment;
    // 播放窗口自适应微调（末尾追加，与 CLI --startup-target-ms 对齐；
    // 仅 jb_fixed_target=0 自适应开时生效）：
    // target 起步抬升项（slot 数）。0 = 由毫秒默认 PLAYOUT_DEFAULT_STARTUP_TARGET_MS 推导；
    // 只抬高**起步** target，运行期地板由几何/漂移地板合成，不是持续硬下限。
    // 显式值经几何地板托底；高于 capacity 时被钳到容量。
    uint32_t jb_min_target_slots;
    // ---- JB 现场调优旋钮（历史尾部字段，布局随 v1 冻结；**不是**新增字段的
    // 模板——见结构体开头的越界警告）。与 CLI --stall-peak-cap-ms /
    // --stall-decay-ms-per-s 对齐；stall 门在 CLI 已是毫秒口径
    // --stall-threshold-ms，本结构体的 jb_stall_threshold_packets 仍是
    // C ABI 冻结的包周期口径，core 只在毫秒字段为 auto 哨兵时回退到这里；
    // stall 上限本字段仍是槽口径，CLI 的毫秒字段只在自身 <0 时回退到这里；
    // 仅 jb_fixed_target == 0 自适应开时生效）----
    //
    // zero-init 惯例（与本结构体其它数值旋钮一致）：**0 / 负值 / 非有限 =
    // 采用 core 默认值**（stall 上限 44ms / 衰减 20.0 ms/s / 门限 5.0 包周期）。
    // Kotlin 侧不填这些字段即可保持既有行为，无需特判。
    //
    // 注意 0 本身的**极值语义**（关闭 stall 峰值项 / 峰值永久保持 / 关闭 stall
    // 检测）在 v1 上不提供：那是实验入口，产品路径不该因为"字段没填"而静默关掉
    // 一层保护机制。需要这些极值时用 CLI 或 v2 的毫秒字段（AQUA_MS_*），语义详见
    // doc/configuration.md §8。
    double jb_stall_peak_cap_slots;
    double jb_stall_peak_decay_ms_per_sec;
    double jb_stall_threshold_packets;
    // 已无实现：播放策略没有"欠载反馈项"（doc/client_playback.md §7 不引入第三套控制律）。
    // v1 布局已冻结；字段保留仅为 ABI 兼容，core 永不读取。不要删除或改语义——
    // 新旋钮只能走 v2（aqua_client_ms_config_t），v1 结构体不追加字段。
    double jb_underrun_penalty_slots;
} aqua_client_config_t;

// ---- 毫秒口径播放旋钮（v2 增量配置，配 aqua_client_create_ex 使用）----
//
// 只用**一个**带版本/尺寸/位图的输入结构体扩展 C ABI，不碰上面的 v1 结构体：
//   struct_size  = sizeof(aqua_client_ms_config_t)（调用方编译期值，必填）
//   abi_version  = AQUA_CAPI_ABI_VERSION
//   reserved     = 0
//   present      = AQUA_MS_* 位图，**只有置位的字段会被读取**
//
// 未置位的值字段可以是任意内容（零/未初始化/NaN 都不会被读）。present 里出现
// 未知位、struct_size 小于本库结构体、abi_version 不匹配或 reserved 非 0 时，
// aqua_client_create_ex 直接返回 NULL（不会构造 runtime）。struct_size 更大表示
// 调用方来自更新的头：允许，本库只读自己认识的字段。
//
// 语义：
//   - 置位的毫秒字段**胜出**对应的旧 jb_* 字段；显式 0 会压掉该轴的 legacy 值
//     （例如 fixed=0 让旧 jb_fixed_target 的"历史固定 4 槽"失效并回到自适应；
//     stall cap=0 关闭峰值项而不是回退 jb_stall_peak_cap_slots）。
//   - capacity 置位时必须 >0（0 不是"默认"哨兵，是非法值）。
//   - 数值的 finite/range 校验由 Core 在 start()/connect 前统一完成（与 CLI/GUI
//     同一条 validate_client_playout_config）：capacity >0、startup >=0、
//     fixed/floor >=0 且 < T_max、fixed 与 floor 不能同时 >0、stall 相关字段有限。
//     本结构体只做 v2 封装合法性，不复制第二套数值规则。
//   - 这些是**连接属性**：播放窗口构造时确定，运行期不可切换；改完要重连。
//
// 结构只作为调用方 → 库的输入，库不会写回；不要把它当作可读出的 effective config。
enum {
    AQUA_MS_CAPACITY = 1u << 0, // playout_capacity_ms
    AQUA_MS_STARTUP_TARGET = 1u << 1, // playout_startup_target_ms
    AQUA_MS_FIXED_TARGET = 1u << 2, // playout_fixed_target_ms
    AQUA_MS_FLOOR_TARGET = 1u << 3, // playout_floor_target_ms
    AQUA_MS_STALL_PEAK_CAP = 1u << 4, // playout_stall_peak_cap_ms
    AQUA_MS_STALL_DECAY = 1u << 5, // estimator_stall_peak_decay_ms_per_sec
    AQUA_MS_STALL_THRESHOLD = 1u << 6, // estimator_stall_threshold_ms
    AQUA_MS_ALL = (1u << 7) - 1,
};

typedef struct {
    // 必填：sizeof(aqua_client_ms_config_t)。小于本库结构体 = 拒绝。
    uint32_t struct_size;
    // 必填：AQUA_CAPI_ABI_VERSION（不匹配 = 拒绝）。
    uint32_t abi_version;
    // AQUA_MS_* 位图：只有置位字段被读取。未知位 = 拒绝。
    uint32_t present;
    // 必须为 0，留给未来无位图变化的标志；非 0 = 拒绝。
    uint32_t reserved;
    // 播放窗口容量（毫秒）。置位时必须 > 0；Core 在 start() 前拒绝 0/非有限值。
    double playout_capacity_ms;
    // 起步 target 抬升项（毫秒，>= 0；0 = 只用几何地板）。
    double playout_startup_target_ms;
    // 固定 target（毫秒）：>0 = 关闭自适应评估（adaptive=false）；0 = 自适应
    // （adaptive=true，并压掉旧 jb_fixed_target）。必须 < T_max；与 floor 互斥。
    double playout_fixed_target_ms;
    // 手工 target 硬下限（毫秒，>= 0；0 = off）。必须 < T_max；与 fixed 互斥。
    double playout_floor_target_ms;
    // stall 峰值项上限（毫秒，>= 0；0 = 关闭峰值项；<0 = 策略默认 44ms）。
    double playout_stall_peak_cap_ms;
    // stall 峰值衰减（ms/s；0 = 峰值永久保持；负值 = 默认 20ms/s）。
    double estimator_stall_peak_decay_ms_per_sec;
    // stall 门（毫秒，>= 0 权威：0 = 关检测，>0 = 精确门；负值 = auto）。
    // 置位时同时压掉旧包周期字段 jb_stall_threshold_packets 的回退。
    double estimator_stall_threshold_ms;
} aqua_client_ms_config_t;

// ---- 诊断快照（字段与 aqua::diagnostics::ClientDiagnosticsSnapshot 一一对应）----
// 仅供监控/显示：各字段为原子近似读值，多线程并发下不保证一致。
// 字段分组与顺序是 Kotlin 侧解码的固定契约（见 AquaNative 文档）。

typedef struct {
    uint64_t rx_packets; // 成功收到的 datagram 数
    uint64_t rx_bytes;
    uint64_t rx_errors;
    uint64_t rx_unreachable; // 对端不可达噪声（ICMP port/net unreachable），不计入 rx_errors
    uint64_t tx_packets;
    uint64_t tx_bytes;
    uint64_t tx_errors;
    uint64_t tx_dropped; // 发送队列超限丢弃
    uint64_t tx_enqueue_failures;
    uint64_t tx_queue_depth;
    uint64_t heartbeat_ack_count; // 收到的 HeartbeatAck 总数（建连确认 + 稳态每包回执）
    uint32_t heartbeat_ack_misses; // 当前连续未收到 ACK 的 heartbeat 数（握手期/稳态通用）
    int64_t heartbeat_ack_age_ms; // 距最近一次 ACK 的毫秒数；<0 表示尚未收到 ACK
    uint64_t heartbeat_handshake_send_attempts;
    uint64_t heartbeat_ack_miss_events; // miss tick 累计数（每周期无 ACK +1；字段名历史契约）
    uint64_t audio_frames_accepted; // UDP 侧接受的完整 AudioFrame 数
    uint64_t rx_audio_sequence_gap_events; // 音频接收序列缺口事件数（"收到流缺口"≠"丢包"）
    uint64_t rx_audio_sequence_missing_frames; // 缺口累计缺失帧数
    uint64_t malformed_datagrams;
    uint64_t unexpected_sender_datagrams;
    uint64_t wrong_session_acks;
    uint64_t audio_payload_mismatches;
    uint64_t non_audio_datagrams;
    int32_t heartbeat_failed; // liveness 失败锁存（握手期/稳态任一超限即置 1，只置一次；字段名历史契约）
} aqua_net_stats_t;

typedef struct {
    double water_level; // W = lead_slots / N
    uint32_t used_slots;
    uint32_t capacity_slots;
    uint64_t reanchor_count;
    uint64_t reanchor_requests;
    uint64_t reanchor_cancels;
    uint64_t reanchor_sanity_rejections;
    uint64_t last_reanchor_sequence;
    uint64_t push_accepted;
    uint64_t push_rejected;
    uint64_t push_rejected_late;
    uint64_t push_rejected_slot_busy;
    uint64_t push_rejected_invalid;
    uint64_t push_rejected_sanity;
    uint64_t pull_calls;
    uint64_t pull_frames;
    uint64_t pull_silence_frames;
    uint64_t fill_episodes;
    uint64_t fill_corrected_slots;
    uint64_t drop_episodes;
    uint64_t drop_skipped_slots;
    uint64_t splice_events; // crossfade arm 次数
    // ---- Gauge / 当前态（与累计 counter 互补）----
    uint32_t lead_slots; // lead = highest - play + 1（绝对值）
    uint64_t play_sequence; // 播放头序列（未锚定 = 0）
    uint64_t highest_received_sequence; // 已收到的最高序列
    uint64_t consecutive_silence_frames; // 当前连续静音 run
    uint64_t max_silence_run_frames; // 本次运行最长静音 run
    int32_t episode_state; // 0=None 1=Filling 2=Dropping
    int32_t reanchor_pending; // 0/1：有待应用的 reanchor 请求
    uint64_t reanchor_target_sequence; // 待应用目标序列（无 = 0）
} aqua_jitter_buffer_stats_t;

typedef struct {
    uint64_t pull_calls;
    uint64_t pull_frames;
    uint64_t pull_silence_frames;
} aqua_playback_stats_t;

// playback 输出流实际运行参数（后端 open 后回读；backend=0 表示未运行/未知）。
// 取值语义见 aqua::audio::AudioStreamInfo（audio_playback.h）：
//   backend: 0=none 1=AAudio 2=WASAPI；
//   performance_mode: 10=none 11=power_saving 12=low_latency
//     （AAudio 为 AAUDIO_PERFORMANCE_MODE_* 原值；WASAPI 12=IAudioClient3, 10=legacy）；
//   buffer_capacity_frames: 缓冲容量（帧），**不等于**实际 buffer size：
//     WASAPI 端点缓冲策略 = 永远填满，容量即占用上限；AAudio 上报的是容量
//     （setBufferCapacityInFrames 的天花板），实际 size 由 AAudio 决定、只进启动日志
//     （AAudio 不承诺 size == 容量）；
//   不采集 sharing_mode（仅 SHARED）与 callback_frames（AAudio 未设
//     setFramesPerCallback 时回读恒为 unspecified）。
typedef struct {
    uint32_t backend;
    uint32_t sample_rate;
    uint32_t channels;
    int32_t performance_mode;
    uint32_t frames_per_burst;
    uint32_t buffer_capacity_frames;
    // 本次流运行期统计（Gauge：音频线程写、后端缓存读）。
    uint64_t callback_count; // 后端实际回调次数（WASAPI 渲染趟 / AAudio data callback）
    uint32_t current_padding_frames; // 端点缓冲当前填充（WASAPI；AAudio 未知 = 0）
    uint64_t xrun_count; // 欠载/超限（AAudio xRun；WASAPI 暂不统计 = 0）
} aqua_stream_info_t;

// 设备 id 字符串容量：覆盖 Android "android:N"（短）与 WASAPI endpoint id
// （典型 ~78 字符）；超出部分截断（诊断显示用途）。
#define AQUA_DEVICE_ID_BYTES 80

// ---- Buffer 决策层观测（末尾追加）----
// 与 aqua::diagnostics::ClientDiagnosticsSnapshot::jitter_control 是**子集**关系：内部还有
// 1 项只供 CLI / 离线诊断（geometric_floor_slots），不进 C 边界。字段顺序是 Kotlin 侧解码的固定契约。
// 上面的 jitter_buffer 组给"结果与累计计数"，本组给"决策与阈值"：回答**为什么**
// target / 水位 / 掩盖是现在这样。组内字段顺序是 Kotlin 侧解码的固定契约。
//
// **来源边界**：TargetController 已删除，本组只有 adaptive / stall_events /
// stall_peak_ms / last_stall_gap_ms / arrival_interval_ms / tail_p99_ms /
// tail_samples 有真实来源；desired/min/max、margin_source/path/bounds、
// underrun_penalty、dwell/fall、水位带、conceal/underrun run 均无来源恒 0。
// 不要把这些 0 当真实观测（Android 主页已移除对应显示项）。
//
// 注：大版本重构允许重排（tail 三字段插在 arrival_interval_ms 之后，按语义成组；
// margin_source 取值同步变（0=tail_p99 1=stall_peak）。Kotlin 侧按新顺序解码。）
// ⚠️ 本结构体**已不再是** aqua_client_diagnostics_t 的最后一个成员——其后又追加了
// switch_seq，所以"组内继续追加字段"不再免费：那会挪动 switch_seq 的偏移，同时改变
// JNI 扁平数组的下标。要加字段请排在 switch_seq 之后，或同步改 aqua_jni.cpp 的写入序
// 与 Kotlin 的解码序。
typedef struct {
    // ---- 决策层（legacy 字段名，值来自 playout_decision；adaptive=0 时全 0）----
    int32_t adaptive; // 0 = 固定模式（--fixed-target-ms > 0 或 jb_fixed_target != 0），target 不由 controller 输出
    uint32_t desired_slots; // 未限速期望值；与 target_slots 不等 = 被限速/dwell/风暴冻结按住
    uint32_t min_slots; // 生效下限 = max(jb_min_target_slots, 几何地板 + 1)
    uint32_t max_slots; // 旧决策组字段（当前无来源，恒 0）；语义上的运行期上限 = T_max
                        // = capacity − ceil(20ms / packet_ms)，不再是 capacity×2/3
    int32_t margin_source; // margin 胜出方：0=tail_p99 1=stall_peak
    int32_t path; // 本拍收敛路径：0=steady 1=rise 2=fall 3=dwell_lock 4=deadband
                           // 5=no_time_base 6=storm_hold
                           // （4=deadband 已废弃：死区恒 0；枚举值保留给跨语言契约，永不可达）
    int32_t floor_bound; // 0/1：desired 被下限抬起（margin 失算，安全网托住）
    int32_t cap_bound; // 0/1：desired 被结构上限夹住（正在兜底）
    double underrun_penalty; // 欠载反馈抬升量（slot）；>0 = 闭环在工作（预期，非故障）
    double dwell_remaining_ms; // 涨后锁跌剩余（ms）；>0 = 正在锁跌（峰值保持）
    double fall_room_slots; // 本拍跌侧限速额度（slot）；解释"这一拍为什么只降一格"

    // ---- 观测层尾部：JitterEstimator 的 stall 侧与到达节奏 ----
    uint64_t stall_events; // 被 stall 门剔除的断流次数（不进 J）
    double stall_peak_ms; // 近期最坏到达间隙的衰减最大值（margin 峰值项的输入）
    double last_stall_gap_ms; // 最近一次 stall 的到达间隔
    double arrival_interval_ms; // 最近一个按序包的到达间隔
    // ---- 尾部诊断：抖动项 P99 的深度读数（与 stall 组同源：尾部在哪/成熟了吗/给了几槽）----
    double tail_p99_ms; // 尾部直方图 P99（ms，单包绝对偏差）；<0 = 窗口未满
    uint64_t tail_samples; // 窗内有效样本数（满窗 = 2048；<128 时 P99 无效）
    double tail_margin_slots; // 抖动项 = P99/包周期 + 相位余量（槽，取 max 之前）

    // ---- 执行层：水位带（同快照的一组）与当前缺帧/掩盖 run ----
    uint32_t band_warning_low; // 水位带：target 落在带外才 Fill/Drop，故看动作先看带
    uint32_t band_normal_low;
    uint32_t band_normal_high;
    uint32_t band_warning_high;
    uint32_t conceal_run_slots; // 当前连续掩盖 slot 数（0 = 未在掩盖）
    uint32_t underrun_run_slots; // 当前连续缺帧 slot 数（0 = 正常）
} aqua_jitter_control_stats_t;

// =====================================================================
// 诊断字段清单（末尾追加区）——**单一事实来源**
//
// 为什么要有这张清单：诊断字段要同时出现在三处（C 结构体声明、capi 的搬运、
// JNI 的扁平写入序），手写三遍必然漂移。这里出过事故：结构体
// 加了 38 个字段，capi 的搬运忘了加 ⇒ Android 侧读到的全是 0（静默、无报错、
// 连"字段是新的"这件事都看不出来）。所以这里把清单作为唯一定义源：
//
//   · 结构体声明   —— 由清单生成（见 aqua_client_diagnostics_t 尾部）
//   · capi 搬运    —— 由清单生成（aqua_capi.cpp，搬运 C++ 快照的对应成员）
//   · JNI 写入序   —— 由清单生成（aqua_jni.cpp，扁平化到 jlong 数组）
//   · 字段总数     —— 由清单派生（AQUA_DIAGNOSTICS_FIELD_COUNT）
//
// 三者同源 ⇒ 漂移在编译期就不可能发生。
//
// 每一项：X_TYPE(c_field_name, cpp_source_expression)
//   X_TYPE ∈ {U32, I32, U64, F64}；c_field_name 是 C 结构体里的扁平字段名；
//   cpp_source_expression 是 C++ 快照（aqua::diagnostics::ClientDiagnosticsSnapshot）
//   里的成员表达式——capi 搬运时用它取值。
//
// 加字段的完整步骤（漏任何一步都会在编译期或运行期响亮失败）：
//   1. 在 client_diagnostics_snapshot.h 里加成员（排在 switch_seq 之后）；
//   2. 在下面这张清单里加一行；
//   3. 模块化分组各自的 C 头 / capi 搬运 / JNI 写入 / Kotlin 解码四处同步。
//      扁平数组只由本清单派生（C 结构体 + capi 搬运 + JNI 写入同源），当前
//      App 不再按扁平绝对下标解码；字段总数以 AQUA_DIAGNOSTICS_FIELD_COUNT 为准。
//
// 单位规则：内部计量一律 frames / slots / ns；ms 只在快照边界按 F/sample_rate
// 派生（音频格式会变，ms↔帧换算随之变化，拿 ms 做内部量会在换格式时静默失真）。
// =====================================================================
#define AQUA_DIAGNOSTICS_TAIL_FIELDS(X_U32, X_I32, X_U64, X_F64) \
    /* ---- 输出流：引擎周期与格式协商 ---- */ \
    X_U32(engine_period_frames, stream_ex.engine_period_frames) \
    X_U32(engine_period_min_frames, stream_ex.engine_period_min_frames) \
    X_U32(engine_period_max_frames, stream_ex.engine_period_max_frames) \
    X_U32(engine_period_default_frames, stream_ex.engine_period_default_frames) \
    X_U32(engine_period_fundamental_frames, stream_ex.engine_period_fundamental_frames) \
    X_I32(engine_resampling, stream_ex.engine_resampling) \
    X_U32(mix_sample_rate, stream_ex.mix_sample_rate) \
    X_U32(mix_channels, stream_ex.mix_channels) \
    X_U32(buffer_size_frames, stream_ex.buffer_size_frames) \
    X_U32(output_buffering_frames, stream_ex.output_buffering_frames) \
    /* ---- IAudioClock（WASAPI）：端点自报时钟（2026-10-20）---- */ \
    X_U64(endpoint_latency_ns, stream_ex.endpoint_latency_ns) \
    X_U64(clock_position_ticks, stream_ex.clock_position_ticks) \
    X_U64(clock_frequency_hz, stream_ex.clock_frequency_hz) \
    /* ---- playback 消费侧补充 ---- */ \
    X_U64(stale_events_dropped, playback_ex.stale_events_dropped) \
    X_U64(empty_event_skips, playback_ex.empty_event_skips) \
    X_U32(catchup_frames, playback_ex.catchup_frames) \
    X_U32(catchup_frames_max, playback_ex.catchup_frames_max) \
    X_U32(callback_frames, playback_ex.callback_frames) \
    X_I32(sample_rate_adjusted, playback_ex.sample_rate_adjusted) \
    /* ---- 回调开销：ns 口径，cost 与周期的比值才是判据（2026-10-20）---- */ \
    X_U64(callback_cost_ns, playback_ex.callback_cost_ns) \
    X_U64(callback_cost_max_ns, playback_ex.callback_cost_max_ns) \
    X_U64(callback_overruns, playback_ex.callback_overruns) \
    /* ---- 网络：退避 / 错误分类 / 观测分母 / 对端身份 ---- */ \
    X_U32(rx_consecutive_errors, net_ex.rx_consecutive_errors) \
    X_I32(rx_last_error_code, net_ex.rx_last_error_code) \
    X_U64(estimator_packets, net_ex.estimator_packets) \
    X_U64(estimator_gap_events, net_ex.estimator_gap_events) \
    X_U64(estimator_missing_packets, net_ex.estimator_missing_packets) \
    X_I32(estimator_base_set, net_ex.estimator_base_set) \
    X_I32(udp_address_from_sentinel, net_ex.udp_address_from_sentinel) \
    X_I32(udp_family, net_ex.udp_family) \
    /* ---- 远端协商格式 ---- */ \
    X_U32(remote_sample_rate, remote.sample_rate) \
    X_U32(remote_channels, remote.channels) \
    X_I32(remote_encoding, remote.encoding) \
    X_U32(remote_bitrate_kbps, remote.bitrate_kbps) \
    X_U32(remote_frame_count, remote.frame_count)

typedef struct {
    int32_t state; // AQUA_STATE_*
    // 注：音频错误不在快照内（快照 = 组件状态，不承担错误传递）；错误经
    // aqua_client_get_last_audio_error / aqua_client_get_audio_error_epoch
    // 独立通道上报（epoch 变化检测 + 恢复清零语义）。
    int32_t playback_running;
    int32_t playback_state; // AQUA_PLAYBACK_*
    // 播放路由与切换事务（doc/devices_and_switching.md §5.4）
    int32_t route_mode; // AQUA_ROUTE_*
    int32_t switch_outcome; // AQUA_SWITCH_*
    int32_t switch_error; // AQUA_AUDIO_*（切换链上最后失败原因）
    uint32_t switch_duration_ms; // 最近一次切换事务耗时（ms）
    char requested_device_id[AQUA_DEVICE_ID_BYTES]; // User 归属（指定设备）时的请求设备；空串 = 无
    char stream_device_id[AQUA_DEVICE_ID_BYTES]; // 实际输出设备回读；空串 = 未知
    aqua_net_stats_t net;
    aqua_jitter_buffer_stats_t jitter_buffer;
    aqua_playback_stats_t playback;
    aqua_stream_info_t stream;
    // 网络观测（JitterEstimator 纯观察；末尾追加，老字段位置不动）。
    // double 以位模式过 JNI（writeF64），与 water_level 同机制。
    double estimator_jitter_ms; // RFC 3550 interarrival jitter（观测量 ≠ target）
    double estimator_base_delay_ms; // 路径底噪
    double estimator_transit_ms; // 当前相对 transit
    uint64_t estimator_reordered_packets; // 乱序到达
    uint64_t estimator_duplicate_packets; // 重复到达
    uint64_t estimator_late_packets; // 落后观测窗之外
    // 自适应 target（末尾追加）：与实际 lead、estimator jitter
    // 同一快照可读，可解释 target 为什么变化、JB 为什么没达到 target。
    uint32_t target_slots; // 当前 target（固定模式 = 构造值；自适应 = controller 输出）
    double target_ms; // target 换算毫秒
    // 欠载预算 + PCM concealment（末尾追加）。underrun = 播放头推进到
    // 没有真实 PCM 可用的 slot（conceal 掩盖帧也算），不含 pre-roll/Hold 静音。
    uint64_t underrun_events; // 缺帧 run 次数
    uint64_t underrun_frames; // 掩盖帧 + 缺帧静音帧
    uint64_t max_consecutive_underrun_slots; // 单次最长缺帧 slot 数
    uint64_t concealed_slots; // repeat-last 掩盖的 slot 数
    uint64_t concealed_saturated_slots; // 超上限退回静音的 slot 数
    uint64_t late_useful_packets; // 迟到但落在 conceal 窗口内（本可用）的包数
    double underrun_ratio; // underrun_frames / pull_frames
    double fill_duty; // Fill 慢放多播帧占比
    double drop_duty; // Drop 跳过 slot 帧占比
    // lead_slots + lead_ms + target + jitter 同快照可读（末尾追加）。
    double lead_ms; // 实际 lead 换算毫秒（与 target_ms 同口径）
    // Buffer 决策层观测（末尾追加）。**注意本成员之后还有 switch_seq**，所以"组内继续
    // 追加字段"并不 ABI 安全：那会挪动 switch_seq 的偏移并改变 JNI 扁平数组下标——要加
    // 就排在 switch_seq 之后，或同步改 aqua_jni.cpp 的写入序与 Kotlin 的解码序。
    aqua_jitter_control_stats_t jitter_control;
    // 播放设备切换事务序号（末尾追加）：每笔切换事务递增一次（成功 / 回滚 /
    // 兜底 / 链耗尽都算）。outcome + error 只能表达"最近一次结果"，两笔不同的
    // 事务可能完全相同（典型的"pin 蓝牙"与"蓝牙断开后回落扬声器"都是
    // Switched + None），UI 需要序号才能判定"又切了一次"——否则提示会被吞掉。
    uint32_t switch_seq;
    // =====================================================================
    // 末尾追加区（**只保证 bundled-lib 方向**，不是通用二进制 ABI 承诺）：
    // `aqua_client_get_diagnostics` 按本库 `sizeof` 写满调用方提供的 `out`，
    // 所以"新库 + 旧调用方结构体"仍会越界写；这里的追加只保证与本库一起打包的
    // JNI/Kotlin（同一次构建）按同一布局解码。字段**不手工声明**，由下面的
    // AQUA_DIAGNOSTICS_TAIL_FIELDS 清单生成。未来若要跨版本安全，需要给诊断
    // 读出入口增加 `struct_size` / `field_count` 参数（当前没有）。
    // =====================================================================
#define AQUA_TAIL_U32(name, src) uint32_t name;
#define AQUA_TAIL_I32(name, src) int32_t name;
#define AQUA_TAIL_U64(name, src) uint64_t name;
#define AQUA_TAIL_F64(name, src) double name;
    AQUA_DIAGNOSTICS_TAIL_FIELDS(
        AQUA_TAIL_U32, AQUA_TAIL_I32, AQUA_TAIL_U64, AQUA_TAIL_F64)
#undef AQUA_TAIL_U32
#undef AQUA_TAIL_I32
#undef AQUA_TAIL_U64
#undef AQUA_TAIL_F64
} aqua_client_diagnostics_t;

// diagnostics 扁平化字段数（JNI 批量写入与 Kotlin 解码的共同契约）。
// = 基础字段数（switch_seq 及之前，已冻结）+ 末尾追加区的字段数（由清单派生）。
// 基础段不再变化，故手写；追加区由清单派生，故**不可能**与实际字段数脱节。
#define AQUA_DIAGNOSTICS_BASE_FIELD_COUNT 116
// 计数：清单每项贡献 +1（类型标记不同但计数与类型无关，故四个回调相同）。
#define AQUA_DIAGNOSTICS_TAIL_COUNT_1(name, src) +1
#define AQUA_DIAGNOSTICS_TAIL_FIELD_COUNT \
    (0 AQUA_DIAGNOSTICS_TAIL_FIELDS(AQUA_DIAGNOSTICS_TAIL_COUNT_1, \
        AQUA_DIAGNOSTICS_TAIL_COUNT_1, AQUA_DIAGNOSTICS_TAIL_COUNT_1, \
        AQUA_DIAGNOSTICS_TAIL_COUNT_1))
#define AQUA_DIAGNOSTICS_FIELD_COUNT \
    (AQUA_DIAGNOSTICS_BASE_FIELD_COUNT + AQUA_DIAGNOSTICS_TAIL_FIELD_COUNT)

// =====================================================================
// 模块化诊断：延迟账本（**新分组的模板**，加字段请照此格式）
//
// 为什么不再往上面那条扁平数组里塞：那条数组由 Kotlin 按**绝对下标**解码，
// 加一个字段会移动其后所有下标；C 头 / JNI 写入序 / Kotlin 解码三处不同步时，
// 表现是"整块静默丢弃"或"读到错位数据"（同类事故这里也出过）。
//
// 新分组的契约（每个模块一份，互不影响）：
//   1. 结构体**第一个字段**是 field_count，等于 AQUA_<MODULE>_FIELD_COUNT；
//   2. JNI 返回 LongArray(field_count + 1)：[0] = field_count，其后按声明顺序；
//   3. Kotlin 侧用 [0] 校验，字段数不足时按已读部分截断（新 core + 旧 UI 不崩）；
//   4. 加字段只改本组四处：C 头、capi 搬运、JNI 写入、Kotlin 本组解码。
//
// 延迟账本的语义见 doc/diagnostics.md §5：各段之和 + 未归因 = 总延迟。
// ---------------------------------------------------------------------
#define AQUA_LEDGER_FIELD_COUNT 7

typedef struct {
    uint32_t field_count; // = AQUA_LEDGER_FIELD_COUNT（Kotlin 用它校验）
    double total_ms; // 独立测量的总延迟；服务端无独立测量时等于 sum
    double sum_ms; // 各段之和（只含参与求和的段）
    double unaccounted_ms; // total - sum，应接近 0；偏大 = 有环节没埋点
    double decode_ms; // 参考值（包在 store 段内部，不参与求和）
    double store_ms; // 存店等待（客户端）/ 采集块龄（服务端）
    double endpoint_ms; // 端点缓冲；服务端为环积压或队列等待
} aqua_client_ledger_t;

// ---- 连接结果（start 成功后有效）----

typedef struct {
    uint32_t session_id;
    char advertised_udp_address[64]; // 服务端通告的数据面地址（点分 IPv4 / IPv6 字面量）
    uint16_t advertised_udp_port;
    int32_t audio_encoding; // aqua::audio::AudioEncoding 数值（1=PCM_S16LE .. 5=PCM_U8）
    uint32_t channels;
    uint32_t sample_rate;
    uint32_t frame_count; // 每 AudioFrame 的 sample frame 数 F
    // 动态值：当前学到的实际对端（HeartbeatAck 来源），建连时确定。
    // address 为空串表示尚未学到（握手前）。
    char learned_udp_address[64];
    uint16_t learned_udp_port;
} aqua_connect_result_t;

// ---- client handle ----

typedef struct aqua_client aqua_client_t;

// 创建 client（不连接）。config 为 NULL 时返回 NULL。
// 首次调用会初始化 core 日志（Android = logcat sink；其他平台 = stdout）。
// v1 入口，行为与字段语义冻结；等价于 aqua_client_create_ex(config, NULL)。
// 新增毫秒旋钮不要往 aqua_client_config_t 尾部加字段（不是二进制安全），
// 用下面的 aqua_client_create_ex。
aqua_client_t* aqua_client_create(const aqua_client_config_t* config);

// 创建 client（不连接），可叠加 v2 毫秒口径播放旋钮。
//   - ms == NULL：与 aqua_client_create(config) 逐位相同的 legacy 行为；
//   - ms != NULL：校验 struct_size / abi_version / reserved / present 位图，
//     通过后只读取 present 置位的字段，覆盖对应的旧 jb_* 映射（显式 0 也覆盖）；
//   - 结构非法（见 aqua_client_ms_config_t）返回 NULL，不构造 runtime；
//   - 数值非法（非有限/区间/fixed+floor 互斥）不在这里拒绝，由 Core 在
//     start()/connect 前统一拒绝（返回 AQUA_ERR_START_FAILED）。
// 成功/失败与 legacy 路径一样，异常不越过 C 边界。config 为 NULL 时返回 NULL。
aqua_client_t* aqua_client_create_ex(const aqua_client_config_t* config,
    const aqua_client_ms_config_t* ms);

// 启动（阻塞至控制面 Connect 完成，超时由 core 决定）。
// 成功返回 AQUA_OK 并拉起内部 IO/监督线程；
// 失败返回 AQUA_ERR_START_FAILED（handle 进入 Stopped 态，只能 destroy 重建）。
// 单飞：监督线程在跑时重复调用返回 AQUA_ERR_INVALID_ARGUMENT；
// 已停止的 handle 重调返回 AQUA_ERR_START_FAILED（runtime 一次性，不可复用）。
int aqua_client_start(aqua_client_t* client);

// 停止（幂等）：停止 runtime、关闭控制连接、join IO/监督控制线程。
int aqua_client_stop(aqua_client_t* client);

// 销毁并释放 handle（含隐式 stop）。传 NULL 安全。
void aqua_client_destroy(aqua_client_t* client);

// ---- 查询（线程安全，供轮询）----

// 返回 AQUA_STATE_*；handle 为 NULL 时返回 -1。
int aqua_client_get_state(const aqua_client_t* client);

// 返回当前 audio 错误（AQUA_AUDIO_*；错误通道，非诊断快照字段）：
// AQUA_AUDIO_NONE = 当前无未恢复错误（成功的恢复事务会清零，不再残留）。
// handle 为 NULL 时返回 -1。
int aqua_client_get_last_audio_error(const aqua_client_t* client);

// 返回 audio 错误事件纪元：错误每次变化（置位新值 / 恢复清零）递增。
// 轮询方以 epoch 变化检测错误事件——既能看到新错误，也能看到"已恢复"
// （epoch 变 + get_last_audio_error == NONE）。handle 为 NULL 时返回 0。
uint64_t aqua_client_get_audio_error_epoch(const aqua_client_t* client);

// 填充诊断快照。out 为 NULL 或 handle 非法返回 AQUA_ERR_INVALID_ARGUMENT。
// 调用方必须按**当前头文件**的 sizeof 分配 out：本入口没有 struct_size/field_count
// 参数，库按自身 sizeof 写满，新库 + 旧调用方缓冲区会越界（不是通用二进制 ABI 承诺；
// 见 aqua_client_diagnostics_t 末尾追加区与 doc/diagnostics.md §7.2）。
int aqua_client_get_diagnostics(const aqua_client_t* client,
    aqua_client_diagnostics_t* out);

// ---- 模块化诊断：存店播放（store）----
// 默认播放后端是 store（PacketStore 持时并播放，JB 空闲）；这一组是它的计数，
// 也是"爆音到底是重锚还是填充"的唯一判据：reanchors / fill_slots / missing_slots /
// forward_jumps 分别在跳播头、重复上一槽、缺槽、前向跳变时递增。
// 契约同前七组：首字段 field_count，JNI 返回 LongArray(field_count)。
#define AQUA_STORE_DIAG_FIELD_COUNT 40

typedef struct {
    uint32_t field_count; // = AQUA_STORE_DIAG_FIELD_COUNT
    uint32_t enabled;
    uint64_t silence_frames;
    uint64_t missing_slots;
    uint64_t marker_slots;
    uint64_t reanchors;
    uint64_t late;
    uint64_t out_of_window;
    uint64_t epoch;
    uint64_t play_sequence;
    double start_lead_ms;
    double start_skip_ms;
    double lead_p50_ms;
    double lead_p99_ms;
    uint64_t lead_over_double;
    uint64_t forward_jumps;
    uint64_t plc_slots;
    uint64_t fill_slots;
    uint64_t plc_fail_slots;
    uint64_t decode_fail_slots;
    double decode_p99_us;
    double init_target_ms;
    double target_now_ms;
    uint64_t target_changes;
    // 状态机恢复计数（u64 走 DropToTarget/Resync；reanchors 在 u64 下趋零）。
    uint64_t drop_events;
    uint64_t drop_frames;
    uint64_t resync_events;
    // 速率环 PI/FF + 漂移地板观测（u64；u16 rate_integral/drift_floor_ms 恒 0）。
    double drift_ppm;       // 源时钟漂移前馈估计（ppm）
    uint32_t drift_valid;   // 连续窗 ≥60s + 样本足够（0/1）
    double bl_ewma_ms;      // 速率环滤波后水位（ms）
    double rate_integral;   // PI 积分项（相对量）
    double drift_floor_ms;  // T 地板漂移项（ms）
    // 锁死归因观测（索引 32–39；slot/u32/i64/u64 原样，不走 ms×1000）。
    uint32_t playout_state;          // audio::PlayoutState 0–6
    uint64_t play_floor_slot;        // store 落地 play floor（未落地=0 哨兵）
    int64_t arrival_ahead_slots;     // A−H_slot=frontier−floor(media_frontier/F)−1（槽单位、向下取整，<1 槽量化误差；仅 u64 有效，u16=0 哨兵；稳态 −1，>0=到达领先，锁死最早期指标）
    uint32_t consecutive_oow;        // 连续越窗瞬时值
    uint32_t max_target_slots;       // T_max（u64 cap−headroom / u16 cap−2；2ms 下 45/53）
    uint32_t target_headroom_slots;  // headroom（u64 由 20ms 折槽 ceil(20/packet_ms)，2ms→10 / u16 恒 2）
    uint64_t forward_reanchors;      // 前向重锚计数
    uint32_t last_drop_reason;       // audio::DropReason 0–5
} aqua_client_store_diag_t;

int aqua_client_get_store_diag(const aqua_client_t* client, aqua_client_store_diag_t* out);

// ---- 模块化诊断：抖动缓冲决策层（jc）----
// **旧决策层**：TargetController 已删除，只有 adaptive / geometric_floor_slots /
// tail_p99_ms / tail_samples / stall_events / stall_peak_ms / last_stall_gap_ms /
// arrival_interval_ms 有来源；desired/min/max、margin/path/bounds、underrun_penalty、
// dwell/fall、水位带、conceal/underrun run、effective_min/in_storm/stall_peak_cap/
// fall_rate 均无来源恒 0。字段顺序与 `aqua_client_get_jc_diag` 的搬运是 Kotlin 侧
// 解码的固定契约。
// 契约同前五组：首字段 field_count，JNI 返回 LongArray(field_count)。
// 槽数用 ×1000（slot 可以是 0.5 这种分数）；毫秒量同样 ×1000；负的 P99 表示窗未满。
#define AQUA_JC_DIAG_FIELD_COUNT 31

typedef struct {
    uint32_t field_count; // = AQUA_JC_DIAG_FIELD_COUNT
    uint32_t adaptive;
    uint32_t desired_slots;
    uint32_t min_slots;
    uint32_t max_slots;
    int32_t margin_source;
    int32_t path;
    uint32_t floor_bound;
    uint32_t cap_bound;
    double underrun_penalty;
    double dwell_remaining_ms;
    double fall_room_slots;
    uint32_t geometric_floor_slots;
    double tail_p99_ms;
    uint64_t tail_samples;
    double tail_margin_slots;
    uint64_t stall_events;
    double stall_peak_ms;
    double last_stall_gap_ms;
    double arrival_interval_ms;
    uint32_t band_warning_low;
    uint32_t band_normal_low;
    uint32_t band_normal_high;
    uint32_t band_warning_high;
    uint32_t conceal_run_slots;
    uint32_t underrun_run_slots;
    uint32_t effective_min_slots; // 真正生效的起步下限（含几何地板与 --startup-target-ms）
    uint32_t in_storm; // 0/1：当前处于风暴保持态
    double last_stall_margin_slots; // 峰值项本轮给了几槽
    double stall_peak_cap_slots; // 峰值项上限（槽）
    double fall_rate_slots_per_sec; // 跌侧限速速率（解释"这一拍为什么只降一格"）
} aqua_client_jc_diag_t;

int aqua_client_get_jc_diag(const aqua_client_t* client, aqua_client_jc_diag_t* out);

// ---- 模块化诊断：播放执行（playback）----
// 契约同前四组：首字段 field_count，JNI 返回 LongArray(field_count)。
// 全部是计数与帧数（无时间量），所以不需要放大；callback_cost_ns 本就是 ns。
// 语义提醒：empty_event_skips ≠ 欠载（缓冲满 = 我们跑在设备前面）；
// 真正的欠载在 stream.xrun_count / jb.underrun_*。
#define AQUA_PLAYBACK_DIAG_FIELD_COUNT 14

typedef struct {
    uint32_t field_count; // = AQUA_PLAYBACK_DIAG_FIELD_COUNT
    uint64_t pull_calls;
    uint64_t pull_frames;
    uint64_t pull_silence_frames;
    uint64_t format_stage_overflows;
    uint64_t stale_events_dropped;
    uint64_t empty_event_skips;
    uint32_t catchup_frames;
    uint32_t catchup_frames_max;
    uint32_t callback_frames;
    uint32_t sample_rate_adjusted;
    uint64_t callback_cost_ns;
    uint64_t callback_cost_max_ns;
    uint64_t callback_overruns;
} aqua_client_playback_diag_t;

int aqua_client_get_playback_diag(const aqua_client_t* client, aqua_client_playback_diag_t* out);

// ---- 模块化诊断：抖动缓冲（jb）----
// 契约同 ledger/state/stream/net：首字段 field_count，JNI 返回 LongArray(field_count)。
// 时间量（ms）跨 JNI 用微秒；比值（water_level / ratio / duty / rate_ratio）放大 1e6
// 保精度——它们经常是 0.003 这种量级，整数化会归零。
#define AQUA_JB_DIAG_FIELD_COUNT 62

typedef struct {
    uint32_t field_count; // = AQUA_JB_DIAG_FIELD_COUNT
    uint32_t anchored;
    double water_level;
    uint32_t lead_slots;
    double lead_ms;
    uint32_t target_slots;
    double target_ms;
    uint32_t capacity_slots;
    double packet_ms;
    uint32_t used_slots;
    double playout_age_ms;
    double playout_age_p99_ms;
    double e2e_ms;
    double rate_ratio;
    double decode_mean_us;
    double decode_p99_us;
    uint64_t play_sequence;
    uint64_t highest_received_sequence;
    uint64_t underrun_events;
    uint64_t underrun_frames;
    uint64_t max_consecutive_underrun_slots;
    uint64_t concealed_slots;
    uint64_t concealed_saturated_slots;
    double underrun_ratio;
    double fill_duty;
    double drop_duty;
    uint64_t push_accepted;
    uint64_t push_rejected;
    uint64_t push_rejected_late;
    uint64_t pull_calls;
    uint64_t pull_frames;
    uint64_t pull_silence_frames;
    uint64_t fill_episodes;
    uint64_t fill_corrected_slots;
    uint64_t drop_episodes;
    uint64_t drop_skipped_slots;
    uint64_t splice_events;
    uint64_t reanchor_count;
    int32_t episode_state;
    uint64_t consecutive_silence_frames;
    uint64_t max_silence_run_frames;
    uint32_t conceal_enabled;
    uint32_t conceal_max_slots;
    uint32_t startup_slots;
    uint32_t initial_target_slots;
    // ---- 尾部：序列跟踪 / reanchor 的代价与原因 / splice 开关 ----
    uint64_t oldest_received_sequence; // 本场（或上次重锚）以来最旧已收序列（单调）
    uint64_t reanchor_dropped_slots; // 累计丢弃的**已就绪**槽
    uint32_t reanchor_dropped_last; // 最近一次丢弃量
    int32_t reanchor_reason; // 0=未知 1=缺口断裂 2=启动前远超前 3=Hold 卡死
    uint32_t splice_enabled; // 0/1：拼接 crossfade 是否开启
    uint32_t splice_xfade_frames; // crossfade 长度（采样帧）
    uint64_t reanchor_requests; // 收到的重锚请求数
    uint64_t reanchor_cancels; // 被取消的请求数
    uint64_t reanchor_sanity_rejections; // 合理性拒绝数
    uint64_t last_reanchor_sequence; // 最近一次重锚目标序列
    uint32_t reanchor_pending; // 0/1：有待 consumer 应用的请求
    uint64_t push_rejected_slot_busy; // 因槽被占用拒收
    uint64_t push_rejected_invalid; // 因载荷非法拒收
    uint64_t push_rejected_sanity; // 因合理性检查拒收
    uint64_t late_useful_packets; // 迟到但落在 conceal 窗口内（本可用）
    uint64_t reanchor_target_sequence; // 待应用重锚目标序列（无 = 0）
    // 已接受 u64 包的最大 media_frame（relative exact media）。
    // media_frontier/F 与 highest_received_sequence 对账；0 = 从未观测。
    uint64_t media_frontier;
} aqua_client_jb_diag_t;

int aqua_client_get_jb_diag(const aqua_client_t* client, aqua_client_jb_diag_t* out);

// ---- 模块化诊断：网络数据面（net）----
// 契约同 ledger/state/stream：首字段 field_count，JNI 返回 LongArray(field_count)。
// 时间量（estimator 的毫秒量）跨 JNI 用微秒；heartbeat_ack_age_ms 本身是整毫秒，原样传。
// 未纳入本组的 net 字段（estimator step/sentinel/注入丢弃）仍在扁平数组里，
// 需要时按同一模式加进本组即可——不会影响其它模块。
#define AQUA_NET_DIAG_FIELD_COUNT 43

typedef struct {
    uint32_t field_count; // = AQUA_NET_DIAG_FIELD_COUNT
    // ---- transport 计数 ----
    uint64_t rx_packets;
    uint64_t rx_bytes;
    uint64_t rx_errors; // 真故障（stop 的 aborted 不计）
    uint64_t rx_unreachable; // 对端不可达噪声（不计入 rx_errors）
    uint64_t tx_packets;
    uint64_t tx_bytes;
    uint64_t tx_errors;
    uint64_t tx_dropped;
    uint64_t tx_queue_depth; // 采集时刻的发送队列深度
    // ---- datagram 分类 ----
    uint64_t audio_frames_accepted;
    uint64_t rx_audio_gap_events; // 收到流出现缺口（非直接叫丢包）
    uint64_t rx_audio_missing_frames;
    uint64_t malformed_datagrams;
    uint64_t unexpected_sender_datagrams;
    uint64_t audio_payload_mismatches;
    uint64_t non_audio_datagrams;
    // ---- heartbeat 建连/续命 ----
    uint64_t heartbeat_ack_count;
    uint32_t heartbeat_ack_misses; // 当前连续未收到 ACK 数
    int64_t heartbeat_ack_age_ms; // 距最近一次 ACK（ms）
    uint32_t heartbeat_failed; // 0/1：liveness 失败锁存
    // ---- JitterEstimator（纯观测，不驱动 JB）----
    double estimator_jitter_ms; // RFC 3550 interarrival jitter
    double estimator_base_delay_ms; // 路径底噪
    double estimator_transit_ms; // 当前相对 transit
    uint32_t estimator_base_set; // 0/1：base_delay 是否已确立
    uint64_t estimator_packets; // 丢包率的分母
    uint64_t estimator_missing_packets;
    uint64_t estimator_reordered_packets;
    uint64_t estimator_duplicate_packets;
    uint64_t estimator_late_packets;
    // ---- 接收路径健康 ----
    uint32_t rx_consecutive_errors; // >0 = 正在指数退避（直接是延迟贡献项）
    int32_t udp_family; // 0=未知 4=IPv4 6=IPv6
    // ---- 尾部：观测层台阶 / 缺口 / 注入 / 地址自证 ----
    double estimator_transit_level_ms; // transit 慢跟随电平（EWMA）
    uint64_t estimator_transit_step_events; // 单包 |Δtransit| 超阈值次数
    double estimator_last_transit_step_ms; // 最近一次台阶的带符号幅度
    uint64_t estimator_gap_events; // estimator 的 seq 缺口事件数
    uint32_t udp_address_from_sentinel; // 0/1：通告 0.0.0.0 而复用控制面地址
    uint64_t injected_audio_drops; // 测试注入丢弃（0 = 未注入）
    uint64_t wrong_session_acks; // 会话号不匹配的 ACK
    uint64_t heartbeat_handshake_send_attempts; // 握手期发送数
    uint64_t heartbeat_ack_miss_events; // miss tick 累计
    uint64_t tx_enqueue_failures; // 应用层发送入队失败
    int32_t rx_last_error_code; // 最近一次收包错误的原始错误码
} aqua_client_net_diag_t;

int aqua_client_get_net_diag(const aqua_client_t* client, aqua_client_net_diag_t* out);

// ---- 模块化诊断：输出流几何（stream）----
// 回答三个问题：输出按什么几何在跑、谁在做重采样、服务端通告了什么。
// 契约同 ledger/state：首字段 field_count，JNI 返回 LongArray(field_count)。
// 时间量（endpoint_latency_ms）跨 JNI 用微秒，与 ledger 一致。
#define AQUA_STREAM_DIAG_FIELD_COUNT 28

typedef struct {
    uint32_t field_count; // = AQUA_STREAM_DIAG_FIELD_COUNT
    // ---- 后端与几何 ----
    uint32_t backend; // 0=none 1=AAudio 2=WASAPI
    uint32_t sample_rate;
    uint32_t channels;
    int32_t performance_mode; // 10=none 11=power_saving 12=low_latency
    uint32_t frames_per_burst;
    uint32_t buffer_capacity_frames;
    // ---- 输出侧延迟 ----
    uint32_t buffer_size_frames; // 实际缓冲帧数
    uint32_t output_buffering_frames; // 此刻压在设备缓冲里的帧数
    uint32_t current_padding_frames; // WASAPI GetCurrentPadding
    double endpoint_latency_ms; // 端点自报输出延迟（0 = 未上报）
    // ---- 引擎周期（"这一拍到底多大"）----
    uint32_t engine_period_frames;
    uint32_t engine_period_min_frames;
    uint32_t engine_period_max_frames;
    uint32_t engine_period_default_frames;
    uint32_t engine_period_fundamental_frames;
    // ---- 重采样证据（"谁在转"）----
    uint32_t engine_resampling; // 0/1：端点混音与请求格式的采样率/声道不同
    uint32_t mix_sample_rate;
    uint32_t mix_channels;
    // ---- 运行计数 ----
    uint64_t callback_count;
    uint64_t xrun_count; // AAudio 欠载；WASAPI 不统计
    // ---- 服务端通告的远端格式 ----
    uint32_t remote_sample_rate;
    uint32_t remote_channels;
    int32_t remote_encoding; // audio::AudioEncoding
    uint32_t remote_bitrate_kbps;
    uint32_t remote_frame_count; // 每包采样帧数 F
    // ---- 端点自报时钟（WASAPI IAudioClock；AAudio = 0）----
    uint64_t clock_position_ticks; // 设备播放位置
    uint64_t clock_frequency_hz; // 设备时钟频率（漂移的分母）
} aqua_client_stream_diag_t;

// 填充输出流几何分组。
int aqua_client_get_stream_diag(const aqua_client_t* client, aqua_client_stream_diag_t* out);

// ---- 模块化诊断：运行状态（state）----
// 契约同 ledger：首字段 field_count，JNI 返回 LongArray(field_count)。
// 与扁平数组里的同名字段暂时重复（迁移期并存）；Kotlin 迁到本组后，
// 扁平数组里的那 7 个字段就可以删掉。
#define AQUA_STATE_FIELD_COUNT 9

typedef struct {
    uint32_t field_count; // = AQUA_STATE_FIELD_COUNT
    int32_t state; // aqua_runtime_state_t
    int32_t playback_running; // 0/1
    int32_t playback_state; // aqua_playback_state_t
    int32_t route_mode; // aqua_route_mode_t
    int32_t switch_outcome; // 最近一次播放设备切换结果
    int32_t switch_error; // 该次切换的错误码
    uint32_t switch_duration_ms; // 该次切换耗时
    uint32_t switch_seq; // 切换事务序号（UI 靠它判定"又切了一次"）
} aqua_client_state_t;

// 填充运行状态分组。
int aqua_client_get_state_diag(const aqua_client_t* client, aqua_client_state_t* out);

// 填充延迟账本（模块化诊断的独立分组，与上面的扁平数组互不影响）。
// out 为 NULL 或 handle 非法返回 AQUA_ERR_INVALID_ARGUMENT。
int aqua_client_get_ledger(const aqua_client_t* client, aqua_client_ledger_t* out);

// ---- 播放设备切换（doc/devices_and_switching.md §5.4）----

// 显式切换播放设备（用户选择）。device_id == NULL 表示跟随系统
// （FollowSystem）；否则为后端格式 id（Android = "android:N"，由 JNI 编码，
// Kotlin 不做字符串拼接）。
// 同步执行完整候选链（target -> previous -> system_default），返回时事务已完成，
// 结果经诊断的 switch_outcome / switch_error 观察（驱动 UI 降级横幅）。
// 返回：AQUA_OK = 事务完成（含降级成功）；AQUA_ERR_NOT_CONNECTED = 未连接；
// AQUA_ERR_INVALID_ARGUMENT = 参数非法；AQUA_ERR_SWITCH_FAILED = 链耗尽等终态拒绝。
int aqua_client_set_playback_device(aqua_client_t* client, const char* device_id);

// 播放设备集合变化推送（doc/devices_and_switching.md §6.1，平台推送模型）：
// present_ids = 当前可选输出设备 id 全集（后端词汇：Android = "android:N"，
// 由 JNI 编码；WASAPI = endpoint id），count = 元素数（0 / NULL = 空集）。
// core 内部做 1s 合并去抖（最新快照胜出），随后按路由模式完成全部决策
// （FollowSystem 跟随新设备 / 活跃设备消失 eager 回退 / PreferredDevice
// 自动切回）；调用方只转发事件，不做任何路由决策。
// 设备发现留在平台层（Android = Kotlin AudioManager），core 不建设备注册表。
// 线程安全，可在任意线程调用；未连接 / 非运行时为 no-op（快照作基线）。
// 异常不越过 C 边界：非法 count 或分配失败时静默丢弃本批快照。
void aqua_client_notify_devices_changed(aqua_client_t* client,
    const char* const* present_ids, int32_t count) noexcept;

// 填充连接结果（音频契约）。start 成功前返回 AQUA_ERR_NOT_CONNECTED。
int aqua_client_get_connect_result(const aqua_client_t* client,
    aqua_connect_result_t* out);

#ifdef __cplusplus
} // extern "C"
#endif

#endif // AQUA_C_API_AQUA_CAPI_H
