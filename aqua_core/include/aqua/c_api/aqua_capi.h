#ifndef AQUA_C_API_AQUA_CAPI_H
#define AQUA_C_API_AQUA_CAPI_H

// Aqua client C API：Android/JNI 专用的 C 边界（JNI 经它驱动 ClientRuntime），
// 产出独立共享库（aqua_capi 目标，产物名 aqua：libaqua.so / aqua.dll）。
//
// 作用域（冻结）：本 API 只服务 Android。桌面端（CLI / GUI）直接链接
// aqua_client_core，用 C++ 头调用 ClientRuntime，不经过这里。
//
// 设计约束（见 doc/android.md §4）：
//   - 只暴露 opaque handle 与纯 C 类型，不泄漏 C++ STL 类型；
//   - 业务全部由 aqua::runtime::ClientRuntime 实现，本 API 是薄 wrapper；
//   - 监督逻辑（Degraded/Fatal → stop）由内部专用控制线程执行；
//   - **单一代际**：一个 aqua_client_config_t + 一个 aqua_client_create()。
//     libaqua.so 始终与 APK 一起重建，没有跨版本调用方，因此不保留旧结构体、
//     present 位图或兼容入口（doc/decisions.md §14）。
//
// 生命周期（一次性，与 ClientRuntime 相同）：
//   aqua_client_create -> Created
//   aqua_client_start  -> Starting -> Running/Degraded   [阻塞，至控制面连接完成/超时]
//   aqua_client_stop   -> Stopping -> Stopped
//   aqua_client_destroy
//
// 线程约定：
//   - create/start/stop/destroy 必须由同一个控制线程按序调用；
//   - 除 last_error 外的查询类 API（state / snapshot / connect result /
//     last_audio_error / audio_error_epoch）线程安全，可任意线程轮询；
//   - last_error 仅由该控制线程轮询读取（start 失败原因或运行期终止原因），
//     不承诺其它线程并发读取安全；
//   - start() 内部拉起 IO 线程与监督控制线程；stop()/destroy() 停止并 join 它们。
//
// 单位与默认值：
//   - 配置与快照中的时间量一律是**毫秒**（double）；配置不再使用槽/包周期口径。
//   - 配置字段与 aqua::runtime::ClientRuntimeConfig 同义；数值合法性由 Core 的
//     validate_client_* 在 start() 前统一校验，失败原因经
//     aqua_client_get_last_error() 取出（不是第二套规则）。
//   - “策略默认值”只在少数可选旋钮上用负值哨兵表达（见各字段注释），与 CLI 一致。

#include <stdint.h>

#ifdef __cplusplus
#define AQUA_C_API_NOEXCEPT noexcept
#else
#define AQUA_C_API_NOEXCEPT
#endif

#ifdef __cplusplus
extern "C" {
#endif

// ---- 版本 ----

// 返回 core 版本字符串（AQUA_CORE_VERSION，静态存储，勿释放）。
const char* aqua_version(void) AQUA_C_API_NOEXCEPT;

// 返回构建时的 Git commit hash（静态存储，勿释放）；无 Git 元数据时为 "unknown"。
const char* aqua_git_hash(void) AQUA_C_API_NOEXCEPT;

// C API 结构体契约版本（编译期常量 AQUA_CAPI_ABI_VERSION）。
uint32_t aqua_client_abi_version(void) AQUA_C_API_NOEXCEPT;

// ---- 错误码（C API 自身的调用结果）----

enum {
    AQUA_OK = 0,
    AQUA_ERR_INVALID_ARGUMENT = 1, // handle/config/输出指针非法
    AQUA_ERR_START_FAILED = 2, // ClientRuntime::start() 失败（原因见 last_error / 日志）
    AQUA_ERR_NOT_CONNECTED = 3, // 尚未成功连接（音频格式等不可用）
    AQUA_ERR_SWITCH_FAILED = 4, // 播放切换事务被拒绝（链耗尽 Fatal 等终态）
    AQUA_ERR_INTERNAL = 5, // 内部异常（快照分配失败等）；不泄漏 C++ 异常
    AQUA_ERR_SWITCH_PENDING = 6, // 回滚重试已挂起，事务尚未落定
};

// ---- 枚举镜像（数值与 core C++ 枚举声明顺序一一对应，禁止改动）----

// aqua::runtime::RuntimeState
enum aqua_runtime_state {
    AQUA_STATE_CREATED = 0,
    AQUA_STATE_STARTING = 1,
    AQUA_STATE_RUNNING = 2,
    AQUA_STATE_DEGRADED = 3,
    AQUA_STATE_STOPPING = 4,
    AQUA_STATE_STOPPED = 5,
};

// aqua::audio::PlaybackState（本地播放生命的平行状态维度）
enum aqua_playback_state {
    AQUA_PLAYBACK_INACTIVE = 0,
    AQUA_PLAYBACK_STARTING = 1,
    AQUA_PLAYBACK_RUNNING = 2,
    AQUA_PLAYBACK_SWITCHING = 3,
    AQUA_PLAYBACK_FATAL = 4,
};

// aqua::audio::RouteIntentOwner（doc/devices_and_switching.md §3.2）。
enum aqua_route_mode {
    AQUA_ROUTE_FOLLOW_SYSTEM = 0,
    AQUA_ROUTE_PREFER_CURRENT = 1,
    AQUA_ROUTE_PREFERRED_DEVICE = 2,
};

// aqua::audio::SwitchOutcome（doc/devices_and_switching.md §5.2）
enum aqua_switch_outcome {
    AQUA_SWITCH_NONE = 0,
    AQUA_SWITCH_SWITCHED = 1,
    AQUA_SWITCH_ROLLED_BACK = 2,
    AQUA_SWITCH_FELL_BACK_TO_SYSTEM = 3,
    AQUA_SWITCH_FATAL = 4,
    AQUA_SWITCH_RETRY_PENDING = 5,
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

// 握手时请求的 codec（0/1 与 aqua::audio::MediaCodecKind 一致；-1 = 不表态）。
enum aqua_codec {
    AQUA_CODEC_AUTO = -1,
    AQUA_CODEC_PCM = 0,
    AQUA_CODEC_OPUS = 1,
};

// 枚举名查询（静态存储，勿释放）；数值非法时返回 "unknown"。
const char* aqua_runtime_state_name(int state) AQUA_C_API_NOEXCEPT;
const char* aqua_audio_error_name(int error) AQUA_C_API_NOEXCEPT;

// 进程级日志级别，立即生效（与桌面 GUI 的每帧下发同一入口）。
// 级别不在 create 时冻结：设置页改一下就换。level 用 aqua_log_level，
// 越界时夹到 [AQUA_LOG_TRACE, AQUA_LOG_FATAL]。
void aqua_set_log_level(int level) AQUA_C_API_NOEXCEPT;

// ---- 配置 ----

// 结构体契约版本。与 aqua_client_abi_version() 返回值一致。
#define AQUA_CAPI_ABI_VERSION 1u

// 创建 client 的完整配置。所有字段显式给定，没有 zero-init 默认哨兵；
// “策略默认值”只用于少数可选旋钮，并以负值显式表达（见字段注释）。
// struct_size 必须等于 sizeof(aqua_client_config_t)（库与 APK 一起重建）。
typedef struct {
    // 必填：sizeof(aqua_client_config_t)。不匹配 = create 返回 NULL。
    uint32_t struct_size;

    // 目标 server（IP 字面量，IPv4/IPv6；不支持 DNS 主机名）。必填。
    const char* server_ip;
    // TCP 控制面端口；0 = 默认 50051。
    uint16_t server_port;
    // 覆盖 server 通告的 UDP 端口；0 = 采用通告值。
    uint16_t udp_port_override;
    // client 显示名（NULL/空 = 默认 "aqua-client"）。
    const char* client_name;
    // 日志级别（AQUA_LOG_*）；-1 = 保持进程当前级别，合法范围为 -1..AQUA_LOG_FATAL。
    int32_t log_level;

    // ---- 握手流偏好（实际生效值以服务端协商结果为准）----
    // AQUA_CODEC_AUTO = 不表态；PCM/OPUS = 请求该 codec（服务端可拒绝）。
    int32_t request_codec;
    // 请求的打包时长（ms）；0 = 不表态。PCM 接受 0.5..100ms（2ms 仅显式 PCM
    // 支持）；自动与 Opus 从 2.5ms 起，Opus 只接受 2.5/5/10/20ms。
    double request_packet_ms;
    // 请求的 Opus 码率（kbps）；0 = 不表态（服务端用默认值）。
    uint32_t request_opus_kbps;

    // ---- 播放窗口（全部毫秒；与 CLI --*-ms 同义）----
    // 环形缓冲容量。必须 > 0（Core 默认 110，见 config::PLAYOUT_DEFAULT_CAPACITY_MS；
    // C API 调用方须显式填写，运行期容量经 aqua_client_get_playout_snapshot 读取）。
    double capacity_ms;
    // 起步 target 抬升项（>= 0；0 = 只用几何地板）。只影响开播。
    double startup_target_ms;
    // 固定 target（>= 0；0 = 自适应）。必须 < T_max，与 floor_target_ms 互斥。
    double fixed_target_ms;
    // 手工 target 硬下限（>= 0；0 = off）。仅 u64 精确媒体路径生效。
    double floor_target_ms;
    // stall 峰值项上限（ms）：>= 0 直接采用（0 = 关闭峰值项）；< 0 = 策略默认 44。
    double stall_peak_cap_ms;
    // stall 峰值衰减（ms/s）：>= 0 直接采用（0 = 峰值永久保持）；< 0 = 默认 20。
    double stall_peak_decay_ms_per_sec;
    // stall 门（ms）：>= 0 权威（0 = 关检测，> 0 = 精确门）；< 0 = auto
    // = max(5 × 包时长, 15ms)。
    double stall_threshold_ms;
    // stall 事件触发 target 评估的峰值阈值（ms）：>= 0（0 = 关闭事件触发）。
    double stall_event_eval_threshold_ms;
    // 两次事件评估的最小真实间隔（ms）：阈值 > 0 时必须 > 0；默认 1000。
    double stall_event_eval_interval_ms;

    // ---- 输出设备 ----
    // 逐后端语义，不是统一的“每回调请求帧数”：0 = 后端自行决定；
    // AAudio 上非 0 是 setBufferCapacityInFrames 的容量上限，不固定回调帧数；
    // WASAPI IAudioClient3 共享模式上是引擎周期偏好，会按 fundamental period
    // 取整并受设备 min/max 约束；不可用时回退默认周期。
    uint32_t device_buffer_frames;
    // 起步目标播放设备（如 Android "android:N"）；NULL/空 = 跟随系统。
    // 设备失效时首流回退系统默认（连接不因此失败）。
    const char* device_id;
    // 起步路由：0 = 跟随系统，非 0 = PreferCurrent（钉住首流实际设备）。
    int32_t prefer_current;
    // AAudio 低延迟性能模式：0 = NONE + SHARED，非 0 = LOW_LATENCY + SHARED。
    int32_t low_latency;

    // ---- 播放开关（1 = 开启；默认均为开启）----
    // 掩盖总开关：关 = PCM 渲染器与 Opus PLC 都不执行，缺帧直接静音。
    int32_t concealment;
    // 接缝 crossfade：关 = 整包硬拼接。
    int32_t splice;
    // u64 ±300ppm / u16 ±1% 连续速率执行器：关 = 不修播放时钟与媒体时钟的缓慢漂移。
    int32_t rate_control;
} aqua_client_config_t;

// ---- client handle ----

typedef struct aqua_client aqua_client_t;

// 创建 client（不连接）。config 为 NULL、struct_size 不匹配、server_ip 为空、
// request_codec 越界、log_level 越界时返回 NULL。数值合法性由 Core 在 start() 前拒绝。
aqua_client_t* aqua_client_create(const aqua_client_config_t* config) AQUA_C_API_NOEXCEPT;

// 启动（阻塞至控制面 Connect 完成，超时由 core 决定）。
// 成功返回 AQUA_OK 并拉起内部 IO/监督线程；失败返回 AQUA_ERR_START_FAILED，
// 原因经 aqua_client_get_last_error() 读取。所有失败出口尽力 stop runtime、停止 io，
// 并请求 stop / join 已创建的 IO/监督线程；C++ 异常若未留下具体原因，使用固定兜底文本。
// 单飞：监督线程在跑时重复调用返回 AQUA_ERR_INVALID_ARGUMENT；
// 已停止的 handle 重调返回 AQUA_ERR_START_FAILED（runtime 一次性，不可复用）。
int aqua_client_start(aqua_client_t* client) AQUA_C_API_NOEXCEPT;

// 停止（幂等）：停止 runtime、关闭控制连接、join IO/监督控制线程。
int aqua_client_stop(aqua_client_t* client) AQUA_C_API_NOEXCEPT;

// 销毁并释放 handle（含隐式 stop）。传 NULL 安全。
void aqua_client_destroy(aqua_client_t* client) AQUA_C_API_NOEXCEPT;

// ---- 查询（除 last_error 外线程安全，供轮询）----

// 返回 AQUA_STATE_*；handle 为 NULL 时返回 -1。
int aqua_client_get_state(const aqua_client_t* client) AQUA_C_API_NOEXCEPT;

// 当前 audio 错误（AQUA_AUDIO_*）；AQUA_AUDIO_NONE = 当前无未恢复错误。
// handle 为 NULL 时返回 -1。
int aqua_client_get_last_audio_error(const aqua_client_t* client) AQUA_C_API_NOEXCEPT;

// audio 错误事件纪元：错误每次变化（置位新值 / 恢复清零）递增。
uint64_t aqua_client_get_audio_error_epoch(const aqua_client_t* client) AQUA_C_API_NOEXCEPT;

// 最近一次 start 失败，或运行期非用户终止（控制面断开/心跳失败/播放 Fatal）
// 的可读原因，拷贝到调用方提供的缓冲区。
// 返回写入 out 的字节数（不含 '\0'）；out_size 需 > 0。client 无效或 out 为 NULL
// 返回 -1。无错误时返回 0，并置 out[0] = '\0'。缓冲区不足时截断，并返回所需
// 大小（不含 '\0'），调用方可据此重新分配。
//
// 拷贝后调用方即拥有 out 内容，不受后续 aqua_client_start()/destroy() 影响，
// 彻底避免旧版返回 c_str() 裸指针可能被调用方缓存后悬空的问题。
// 仅供控制线程轮询读取。
int aqua_client_get_last_error(const aqua_client_t* client, char* out, int out_size) AQUA_C_API_NOEXCEPT;

// ---- 连接结果（start 成功后有效）----

typedef struct {
    uint32_t session_id;
    // 服务端通告的数据面地址（点分 IPv4 / IPv6 字面量）。
    char advertised_udp_address[64];
    uint16_t advertised_udp_port;
    // 会话格式（PCM 编码 / 声道 / 采样率 / 每包帧数 F）。
    int32_t audio_encoding; // aqua::audio::AudioEncoding 数值
    uint32_t channels;
    uint32_t sample_rate;
    uint32_t frame_count;
    // 本客户端实际落在的流：codec 与打包时长是**协商后**的值，不是请求值。
    int32_t codec; // AQUA_CODEC_PCM / AQUA_CODEC_OPUS
    uint32_t stream_id;
    uint32_t ssrc;
    double packet_ms; // 一包的毫秒数
    uint32_t opus_bitrate_kbps; // 实际编码码率；PCM = 0
    // 动态值：当前学到的实际对端（HeartbeatAck 来源）；空串 = 尚未学到。
    char learned_udp_address[64];
    uint16_t learned_udp_port;
} aqua_connect_result_t;

// 填充连接结果。start 成功前返回 AQUA_ERR_NOT_CONNECTED。
int aqua_client_get_connect_result(const aqua_client_t* client,
    aqua_connect_result_t* out) AQUA_C_API_NOEXCEPT;

// ---- 模块化诊断快照 ----
//
// 每个分组自带 field_count：结构体首字段 = AQUA_<GROUP>_FIELD_COUNT，JNI 返回
// LongArray(field_count)，[0] = field_count，其后按声明顺序。
// 加字段只影响本组的 C 头 / capi 搬运 / JNI 写入 / Kotlin 解码四处。
//
// 单位：
//   - 时间量（*_ms）一律毫秒；跨 JNI 用**微秒**（×1000）保小数，Kotlin 除回 1000。
//   - 比值（water_level / *_ratio / *_duty）跨 JNI ×1e6，Kotlin 除回 1e6。
//   - 计数（帧 / 槽 / 包 / 次）原值；槽数只在“计数”语义里出现，不再表示时间。
//   - 枚举值（route_mode / switch_* / playout_state / reanchor_reason 等）原值。

// 运行状态与路由（时间：ms）。
#define AQUA_STATE_FIELD_COUNT 11

typedef struct {
    uint32_t field_count; // = AQUA_STATE_FIELD_COUNT
    int32_t state; // AQUA_STATE_*
    int32_t playback_state; // AQUA_PLAYBACK_*
    int32_t route_mode; // AQUA_ROUTE_*
    int32_t switch_outcome; // AQUA_SWITCH_*
    int32_t switch_error; // AQUA_AUDIO_*（切换链上最后失败原因）
    uint32_t switch_duration_ms;
    uint32_t switch_seq; // 切换事务序号（UI 靠它判定“又切了一次”）
    // 本会话生效的播放开关：解释“为什么掩盖/拼接/速率修正是 0”。
    int32_t concealment; // 0/1
    int32_t splice; // 0/1
    int32_t rate_control; // 0/1
    // 设备 id（"android:N"；空串 = 无请求 / 未知）。不参与 field_count。
    char requested_device_id[80];
    char stream_device_id[80];
} aqua_state_snapshot_t;

int aqua_client_get_state_snapshot(const aqua_client_t* client, aqua_state_snapshot_t* out) AQUA_C_API_NOEXCEPT;

// 本地输出流（AAudio/WASAPI/PipeWire 回读；backend = 0 表示未运行）。
// 时间：endpoint_latency_ms / output_buffering_ms 为毫秒；帧数为采样帧。
#define AQUA_STREAM_FIELD_COUNT 24

typedef struct {
    uint32_t field_count; // = AQUA_STREAM_FIELD_COUNT
    uint32_t backend; // 0=none 1=AAudio 2=WASAPI 3=PipeWire
    uint32_t sample_rate; // 实际流采样率（AAudio 可能被系统 SRC）
    uint32_t channels;
    int32_t performance_mode; // 10=none 11=power_saving 12=low_latency
    uint32_t frames_per_burst; // 设备原生 burst
    uint32_t buffer_capacity_frames; // 缓冲容量（不是实际 size）
    uint32_t buffer_size_frames; // 实际 buffer size（AAudio = 决定输出延迟的那个）
    uint32_t output_buffering_frames; // 此刻压在设备缓冲里的帧数
    double output_buffering_ms; // 上面的帧数换算成毫秒（0 = 未上报）
    uint32_t current_padding_frames; // WASAPI GetCurrentPadding；AAudio 未知 = 0
    double endpoint_latency_ms; // 输出侧延迟（帧 / 采样率；0 = 未上报）
    uint64_t callback_count;
    uint64_t xrun_count; // AAudio 欠载；WASAPI 不统计
    int32_t sample_rate_adjusted; // 0/1：系统 SRC 改过采样率
    uint32_t callback_frames; // 最近一次回调请求的帧数
    uint64_t callback_cost_ns; // 最近一次回调耗时
    uint64_t callback_cost_max_ns;
    uint64_t callback_overruns; // cost > 引擎周期的次数
    uint64_t stale_events_dropped;
    uint64_t empty_event_skips; // 事件到达但端点缓冲已满（≠ 欠载）
    uint32_t catchup_frames; // 上次事件可写帧数（≈ 迟到多少帧）
    uint32_t catchup_frames_max;
    uint64_t format_stage_overflows;
} aqua_stream_snapshot_t;

int aqua_client_get_stream_snapshot(const aqua_client_t* client, aqua_stream_snapshot_t* out) AQUA_C_API_NOEXCEPT;

// UDP 数据面 + heartbeat + JitterEstimator（纯观测）。
#define AQUA_NET_FIELD_COUNT 36

typedef struct {
    uint32_t field_count; // = AQUA_NET_FIELD_COUNT
    // ---- transport ----
    uint64_t rx_packets;
    uint64_t rx_bytes;
    uint64_t rx_errors; // 真故障（stop 的 aborted 不计）
    uint64_t rx_unreachable; // 对端不可达噪声（不计入 rx_errors）
    uint64_t tx_packets;
    uint64_t tx_bytes;
    uint64_t tx_errors;
    uint64_t tx_dropped;
    uint64_t tx_enqueue_failures;
    uint64_t tx_queue_depth;
    // ---- datagram 分类 ----
    uint64_t audio_frames_accepted;
    uint64_t rx_audio_gap_events; // 收到流出现缺口（≠ 直接叫丢包）
    uint64_t rx_audio_missing_frames;
    uint64_t malformed_datagrams;
    uint64_t unexpected_sender_datagrams;
    uint64_t wrong_session_acks;
    uint64_t audio_payload_mismatches;
    uint64_t non_audio_datagrams;
    // ---- heartbeat ----
    uint64_t heartbeat_ack_count;
    uint32_t heartbeat_ack_misses; // 当前连续未收到 ACK 数
    int64_t heartbeat_ack_age_ms; // 距最近一次 ACK（ms）；< 0 = 尚未收到
    int32_t heartbeat_failed; // 0/1：liveness 失败锁存
    uint64_t heartbeat_handshake_send_attempts;
    // ---- JitterEstimator（纯观测，不驱动 target）----
    double estimator_jitter_ms; // RFC 3550 interarrival jitter
    double estimator_base_delay_ms; // 路径底噪
    double estimator_transit_ms; // 当前相对 transit
    int32_t estimator_base_set; // 0/1
    uint64_t estimator_packets; // 丢包率分母
    uint64_t estimator_missing_packets;
    uint64_t estimator_gap_events;
    uint64_t estimator_reordered_packets;
    uint64_t estimator_duplicate_packets;
    uint64_t estimator_late_packets;
    // ---- 接收路径健康 ----
    uint32_t rx_consecutive_errors; // >0 = 正在指数退避
    int32_t udp_family; // 0=未知 4=IPv4 6=IPv6
} aqua_net_snapshot_t;

int aqua_client_get_net_snapshot(const aqua_client_t* client, aqua_net_snapshot_t* out) AQUA_C_API_NOEXCEPT;

// 唯一持时窗口 + 播放质量（PacketStore + PlayoutController）。
// 时间量一律毫秒；槽计数（*_slots / drop_frames）是计数，不是时间。
#define AQUA_PLAYOUT_FIELD_COUNT 65

typedef struct {
    uint32_t field_count; // = AQUA_PLAYOUT_FIELD_COUNT
    // ---- 几何与目标（ms）----
    double capacity_ms;
    double packet_ms; // 一槽的毫秒数
    double target_ms; // 当前 target
    double fixed_target_ms; // >0 = 固定模式；0 = 自适应
    double init_target_ms; // 开播时的初始 target
    double max_target_ms; // T_max = capacity − 20ms headroom
    double headroom_ms;
    double geometric_floor_ms;
    double drift_floor_ms;
    // ---- lead 与水位 ----
    double lead_ms;
    double lead_p50_ms;
    double lead_p99_ms;
    double water_level; // lead / target（比值）
    double start_lead_ms; // 开播时的起始深度
    double start_skip_ms; // 开播时跳过的槽折算毫秒
    // ---- target 决策 ----
    uint64_t target_changes;
    uint64_t target_generation;
    int32_t adaptive; // 0 = 固定模式
    int32_t anchored; // 播放头已锚定
    uint64_t play_sequence;
    uint64_t frontier; // 到达前沿（扩展序号）
    uint64_t media_frontier; // 已接受 u64 包的最大 media_frame
    uint64_t epoch; // 每次重锚 +1
    // ---- 累计消费 ----
    uint64_t pull_calls;
    uint64_t pull_frames;
    uint64_t pull_silence_frames;
    // ---- 缺帧 / 掩盖（槽计数）----
    uint64_t missing_slots;
    uint64_t late;
    uint64_t out_of_window;
    uint64_t plc_slots;
    uint64_t fill_slots;
    uint64_t plc_fail_slots;
    uint64_t decode_fail_slots;
    double missing_ratio; // missing_frames / pull_frames
    double fill_duty; // Fill 慢放多播帧占比
    // ---- 恢复动作 ----
    uint64_t reanchor_count;
    uint64_t forward_reanchors;
    uint64_t stream_restart_reanchors;
    int32_t reanchor_reason; // 0=无 1=越窗突发 2=时间戳跳变 3=迟到突发
    uint64_t drop_events;
    uint64_t drop_frames;
    uint64_t resync_events;
    // ---- 掩盖归因（槽计数）----
    uint64_t conceal_source_slots; // 源断档静音槽
    uint64_t conceal_loss_slots; // 网络丢包 PLC/fill 槽
    // ---- 网络观测输入（ms）----
    uint64_t stall_events;
    double stall_peak_ms;
    double last_stall_gap_ms;
    double arrival_interval_ms;
    double tail_p99_ms; // < 0 = 窗口未满
    uint64_t tail_samples;
    uint64_t lead_over_double_target;
    // ---- 端到端 ----
    double playout_age_ms;
    double playout_age_p99_ms;
    double e2e_ms;
    double decode_mean_us;
    double decode_p99_us;
    // ---- 速率环 / 漂移 ----
    double rate_ratio;
    double bl_ewma_ms;
    double drift_ppm;
    int32_t drift_valid;
    // ---- 锁死归因 ----
    uint32_t playout_state; // audio::PlayoutState 0–6
    double arrival_ahead_ms; // A−H 的毫秒表示（稳态约 −packet_ms）
    uint32_t consecutive_oow;
    uint32_t last_drop_reason; // audio::DropReason
} aqua_playout_snapshot_t;

int aqua_client_get_playout_snapshot(const aqua_client_t* client,
    aqua_playout_snapshot_t* out) AQUA_C_API_NOEXCEPT;

// 延迟账本：各段之和 + 未归因（ms）。
#define AQUA_LEDGER_FIELD_COUNT 7

typedef struct {
    uint32_t field_count; // = AQUA_LEDGER_FIELD_COUNT
    double total_ms;
    double sum_ms;
    double unaccounted_ms;
    double decode_ms;
    double store_ms;
    double endpoint_ms;
} aqua_ledger_snapshot_t;

int aqua_client_get_ledger_snapshot(const aqua_client_t* client, aqua_ledger_snapshot_t* out) AQUA_C_API_NOEXCEPT;

// ---- 播放设备切换 ----

// 显式切换播放设备（用户选择）：device_id == NULL 表示跟随系统；否则为后端
// 格式 id（Android = "android:N"，由 JNI 编码）。同步执行完整候选链
// （target -> previous -> system_default），结果经 state 快照的 switch_* 观察。
// 返回：AQUA_OK = 事务完成（含降级成功）；AQUA_ERR_NOT_CONNECTED = 未连接；
// AQUA_ERR_INVALID_ARGUMENT = 参数非法；AQUA_ERR_SWITCH_FAILED = 链耗尽等拒绝；
// AQUA_ERR_SWITCH_PENDING = 回滚重试挂起（事务未落定，终态由 tick 收敛）。
int aqua_client_set_playback_device(aqua_client_t* client, const char* device_id) AQUA_C_API_NOEXCEPT;

// 播放设备集合变化推送：present_ids = 当前可选输出设备 id 全集（后端词汇；
// count 为元素数，0/NULL = 空集）。core 内部合并去抖并按路由模式完成全部决策；
// 调用方只转发事件。线程安全；未连接为 no-op；异常不越过 C 边界。
void aqua_client_notify_devices_changed(aqua_client_t* client,
    const char* const* present_ids, int32_t count) AQUA_C_API_NOEXCEPT;

#ifdef __cplusplus
} // extern "C"
#endif

#undef AQUA_C_API_NOEXCEPT

#endif // AQUA_C_API_AQUA_CAPI_H
