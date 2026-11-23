// Aqua Android JNI 桥：动态注册，映射 com.aquawius.aqua.native.AquaNative。
//
// 契约与 AquaNative.kt 文档一致：
// - diagnostics: LongArray(157)，字段顺序 = aqua_client_diagnostics_t 扁平化
//   （state, playback_running, playback_state, route_mode,
//   switch_outcome, switch_error 先，net/jb/playback/stream 分组随后，
//   每组内按结构体声明顺序）；uint64 -> Long（值直传，非位重解释）。
//   音频错误不在快照内：错误通道 = nativeGetLastAudioError +
//   nativeGetAudioErrorEpoch（epoch 变化检测 + 恢复清零语义）。
// - connectResult: IntArray(7) {sessionId, advertisedUdpPort, encoding, channels,
//   sampleRate, frameCount, learnedUdpPort}；未连接时返回 null；
// - nativeCreate 末两参数 playbackLowLatency / playbackPreferCurrent：
//   false = NONE + SHARED / FollowSystem，true = LOW_LATENCY + SHARED / PreferCurrent。
//   追加参数 initialDeviceId：起步目标播放设备（首流初始化前选定），
//   -1 = 未指定；否则编码 "android:N"，起步路由 = PreferredDevice（覆盖
//   playbackPreferCurrent），设备失效时首流回退系统默认。
// - nativeCreate 末尾追加 5 个 JB 调优参数（与 CLI 同名项对齐；语义一律沿用
//   C API 的 zero-init 惯例：**0 / 负值 = core 默认**，0 的"关闭该机制"极值只在
//   CLI 提供）：minTargetSlots(int) / stallPeakCap(double) /
//   stallPeakDecayMsPerSec(double) / stallThresholdPackets(double) /
//   underrunPenaltySlots(double)。（大版本重构注：jitterGain 已删除。）
//   advertisedUdpAddress / learnedUdpAddress 单独查询（String）。
// - nativeCreateV2：毫秒口径的创建入口（aqua_client_ms_config_t +
//   aqua_client_create_ex）。基础参数与 nativeCreate 逐字段同源（不含 v1 的
//   槽/包周期调优参数），末参为 DoubleArray 毫秒负载：
//   [version, present_mask, capacity_ms, startup_target_ms, fixed_target_ms,
//    floor_target_ms, stall_peak_cap_ms, stall_decay_ms_per_sec,
//    stall_threshold_ms]。布局/封装校验在 aqua_capi_jni_config.h（与 host 测试
//   共用同一份实现）；数值合法性仍由 Core 在 start() 前统一拒绝。
//   **旧 nativeCreate 保持冻结**：Kotlin 只在 nativeCreateV2 不存在（stale
//   libaqua.so → UnsatisfiedLinkError）时回退到它；v2 已存在但返回 0（配置被拒）
//   不回退，避免"毫秒参数被静默换成槽参数"。
// - 设备路由（doc/devices_and_switching.md §3.2）：
//   nativeSetPlaybackDevice(handle, int deviceId)：-1 = 跟随系统；否则编码为
//   "android:N"（Kotlin 无字符串拼接）；设备 id 字符串经
//   nativeGetPlaybackDeviceIds 查询（Array(2)：[requested, stream]，空串 = 无）。
// - 设备集合推送（doc/devices_and_switching.md §6.1）：
//   nativeNotifyDevicesChanged(handle, IntArray)：当前可选输出设备 id 全集，
//   JNI 编码 "android:N"；core 内部合并去抖 + 路由决策，Kotlin 只转发。
//
// 线程模型：与 C API 一致——create/start/stop/destroy 由控制线程串行；
// 查询可任意线程轮询（App 侧 500ms 轮询 + 500ms Service 循环；core 内部
// io_context 另有 500ms 监督 tick，见 RUNTIME_CONTROL_POLL_INTERVAL）。

#include <jni.h>

#include "aqua/c_api/aqua_capi.h"
#include "aqua/net/address/address_utils.h"

#include "../../aqua_capi_internal.h"
#include "../../aqua_capi_jni_config.h"

#include <android/log.h>

#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <string>
#include <vector>

namespace {

constexpr char kTagAqua[] = "aqua";

// v2 毫秒负载的装配（纯函数，定义在 aqua_capi_jni_config.h；与 host 测试共用）。
using aqua::capi::detail::kMsPayloadSize;
using aqua::capi::detail::ms_payload_check_name;
using aqua::capi::detail::MsPayloadCheck;
using aqua::capi::detail::parse_ms_payload;

// diagnostics LongArray 的字段数（真相源在 C 头，与结构体相邻——加字段忘改
// 计数会在那里被看到）。
// 锁是**编译期**的：DiagnosticsArray 是定长 std::array，多写即为constexpr
// 求值期的编译错误，少写则被下方 build_diagnostics 的 static_assert 挡住。
// 运行期不再有 mismatch 日志兜底（早期实现有，改为单次 SetLongArrayRegion
// 时随UB 面一起删除）；Kotlin 侧仍保留一次 size != AQUA_DIAGNOSTICS_FIELD_COUNT
// （AquaDiagnostics.EXPECTED_FIELD_COUNT，当前 166）的整块丢弃检查。
constexpr std::size_t kDiagnosticsCount = AQUA_DIAGNOSTICS_FIELD_COUNT;

// GetStringUTFChars / ReleaseStringUTFChars 的 RAII：任何退出路径都 Release。
// jstring 为 nullptr 时 chars_ 为 nullptr（与旧手工写法同语义）。
class UtfChars {
public:
    UtfChars(JNIEnv* env, jstring str) noexcept
        : env_(env)
        , str_(str)
        , chars_(str != nullptr ? env->GetStringUTFChars(str, nullptr) : nullptr)
    {
    }
    ~UtfChars()
    {
        if (chars_ != nullptr) {
            env_->ReleaseStringUTFChars(str_, chars_);
        }
    }
    UtfChars(const UtfChars&) = delete;
    UtfChars& operator=(const UtfChars&) = delete;

    [[nodiscard]] const char* get() const noexcept { return chars_; }
    [[nodiscard]] explicit operator bool() const noexcept { return chars_ != nullptr; }

private:
    JNIEnv* env_;
    jstring str_;
    const char* chars_;
};

// jlong 来自 Java，可被伪造或引用已 destroy 的实例：统一经 magic 浅校验
// （语义与局限见 aqua_capi_internal.h）。
aqua_client_t* as_client(jlong handle) noexcept
{
    auto* client = reinterpret_cast<aqua_client_t*>(handle);
    return aqua_client_handle_valid(client) ? client : nullptr;
}

// ---- 诊断字段写入（纯 C++ 侧填充，noexcept）----
// 旧实现逐个 SetLongArrayRegion 共 111 次 JNI 调用且无 ExceptionCheck——
// 第 k 次写入抛出 pending 异常后继续调 JNI 是 UB。现在先在 C++ 侧填满
// 整个数组，最后一次 SetLongArrayRegion 提交：UB 面消失，JNI 调用 111 → 1。
using DiagnosticsArray = std::array<jlong, kDiagnosticsCount>;

constexpr void writeLong(DiagnosticsArray& out, std::size_t& index, jlong value) noexcept
{
    out[index++] = value;
}

constexpr void writeU64(DiagnosticsArray& out, std::size_t& index, std::uint64_t value) noexcept
{
    // uint64 计数器 ≤ 2^63-1 的量级（时间×速率远不可达），值直传。
    writeLong(out, index, static_cast<jlong>(value));
}

constexpr void writeI64(DiagnosticsArray& out, std::size_t& index, std::int64_t value) noexcept
{
    writeLong(out, index, static_cast<jlong>(value));
}

constexpr void writeI32(DiagnosticsArray& out, std::size_t& index, std::int32_t value) noexcept
{
    writeLong(out, index, static_cast<jlong>(value));
}

// uint32 计数器 / 帧数 / 槽数（第二轮诊断扩充引入；语义同 writeU64 的值直传）。
constexpr void writeU32(DiagnosticsArray& out, std::size_t& index, std::uint32_t value) noexcept
{
    writeLong(out, index, static_cast<jlong>(value));
}

constexpr void writeF64(DiagnosticsArray& out, std::size_t& index, double value) noexcept
{
    // double → jlong 位重解释（bit_cast 替代 memcpy；尺寸不同则编译失败）。
    writeLong(out, index, std::bit_cast<jlong>(value));
}

// ---- 动态注册表 ----

jlong nativeCreate(JNIEnv* env, jobject, jstring rpc_ip, jint rpc_port,
    jstring client_name, jint jb_capacity, jint heartbeat_handshake_interval_ms,
    jint playback_frames, jint udp_force_port, jint log_level,
    jboolean playback_low_latency, jboolean playback_prefer_current,
    jint initial_device_id, jint min_target_slots,
    jdouble stall_peak_cap, jdouble stall_peak_decay_ms_per_sec,
    jdouble stall_threshold_packets, jdouble underrun_penalty_slots)
{
    if (rpc_ip == nullptr) {
        return 0;
    }
    const UtfChars rpc_ip_utf(env, rpc_ip);
    if (!rpc_ip_utf) {
        return 0; // OOM 已抛出
    }
    // client_name 可为 nullptr：UtfChars 对空 jstring 产出空指针，与旧写法同语义。
    const UtfChars client_name_utf(env, client_name);
    if (client_name != nullptr && !client_name_utf) {
        return 0; // OOM 已抛出
    }

    aqua_client_config_t config { };
    config.rpc_ip = rpc_ip_utf.get();
    // JNI jint 可为负（Kotlin 之外直调）：钳制到"0 = 默认/通告语义"，与 C API 头契约对齐；
    // 负握手间隔会变成巨大 interval 导致保活停摆，负端口会回绕到 65535。
    config.rpc_port = (rpc_port > 0 && rpc_port <= 65535) ? static_cast<std::uint16_t>(rpc_port) : 0;
    config.client_name = client_name_utf.get();
    config.jb_capacity_slots = jb_capacity > 0 ? static_cast<std::uint32_t>(jb_capacity) : 0;
    config.heartbeat_handshake_interval_ms = heartbeat_handshake_interval_ms > 0 ? static_cast<std::uint32_t>(heartbeat_handshake_interval_ms) : 0;
    config.playback_frames_per_buffer = playback_frames > 0 ? static_cast<std::uint32_t>(playback_frames) : 0;
    config.udp_force_port = (udp_force_port > 0 && udp_force_port <= 65535)
        ? static_cast<std::uint16_t>(udp_force_port)
        : 0;
    config.log_level = log_level; // -1 = 保持进程当前级别
    config.playback_low_latency = playback_low_latency == JNI_TRUE ? 1 : 0;
    config.playback_prefer_current = playback_prefer_current == JNI_TRUE ? 1 : 0;
    // 起步目标播放设备（初始化首流前选定）：<0 = 未指定；否则编码
    // "android:N"（与 nativeSetPlaybackDevice 同一词汇，Kotlin 不做字符串拼接）。
    char initial_device[32];
    if (initial_device_id >= 0) {
        std::snprintf(initial_device, sizeof(initial_device), "android:%d",
            static_cast<int>(initial_device_id));
        config.playback_device_id = initial_device;
    }

    // JB 调优（CLI 同名项）：直传即可——C API 侧统一按 "0 / 负 / 非有限 =
    // core 默认" 归一，Kotlin 只需保证"默认"用 0 表示。min_target_slots 是
    // uint32，先把负 jint 挡成 0（否则会回绕成 40 亿，被 core 判为非法容量）。
    config.jb_min_target_slots
        = min_target_slots > 0 ? static_cast<std::uint32_t>(min_target_slots) : 0;
    config.jb_stall_peak_cap_slots = stall_peak_cap;
    config.jb_stall_peak_decay_ms_per_sec = stall_peak_decay_ms_per_sec;
    config.jb_stall_threshold_packets = stall_threshold_packets;
    config.jb_underrun_penalty_slots = underrun_penalty_slots;

    aqua_client_t* client = aqua_client_create(&config);
    return reinterpret_cast<jlong>(client);
}

// 毫秒口径创建（v2）。基础参数与 nativeCreate 逐字段同源；v1 的 jb_capacity 与
// 5 个 JB 调优参数由 DoubleArray 负载取代（布局见 aqua_capi_jni_config.h）。
//
// 失败语义（Kotlin 侧据此决定是否回退）：
// - 负载缺失/长度或封装非法 → 返回 0 并打一条 error 日志（**配置错误，不回退**）；
// - 数值非法（capacity<=0、fixed>=T_max 等）→ create_ex 接受、start() 前由
//   Core 拒绝（同样不回退：回退会把毫秒参数静默换成槽参数）；
// - 方法不存在（Kotlin 侧 UnsatisfiedLinkError，旧 .so）→ 由 Kotlin 回退到
//   nativeCreate，JNI 侧不参与。
jlong nativeCreateV2(JNIEnv* env, jobject, jstring rpc_ip, jint rpc_port,
    jstring client_name, jint heartbeat_handshake_interval_ms,
    jint playback_frames, jint udp_force_port, jint log_level,
    jboolean playback_low_latency, jboolean playback_prefer_current,
    jint initial_device_id, jdoubleArray ms_payload)
{
    if (rpc_ip == nullptr) {
        return 0;
    }
    const UtfChars rpc_ip_utf(env, rpc_ip);
    if (!rpc_ip_utf) {
        return 0; // OOM 已抛出
    }
    const UtfChars client_name_utf(env, client_name);
    if (client_name != nullptr && !client_name_utf) {
        return 0; // OOM 已抛出
    }

    // 负载长度先挡：GetArrayLength 对非 null 数组安全；null 在 Kotlin 侧不会出现，
    // 但 JNI 可被直接伪造调用，不能解引用。
    const jsize ms_payload_len = ms_payload != nullptr ? env->GetArrayLength(ms_payload) : 0;
    if (ms_payload == nullptr || ms_payload_len != static_cast<jsize>(kMsPayloadSize)) {
        __android_log_print(ANDROID_LOG_ERROR, kTagAqua,
            "event=jni.create_v2_rejected reason=ms_payload_length actual=%d expected=%zu",
            static_cast<int>(ms_payload_len), kMsPayloadSize);
        return 0;
    }
    jdouble payload[kMsPayloadSize] { };
    env->GetDoubleArrayRegion(ms_payload, 0, static_cast<jsize>(kMsPayloadSize), payload);
    // pending 异常（数组越界/非法参数）下继续调用任何 JNI 都是 UB；直接返回，
    // Kotlin 侧看到 0 + 已抛出的 Java 异常。
    if (env->ExceptionCheck()) {
        return 0;
    }

    aqua_client_ms_config_t ms { };
    const auto check = parse_ms_payload(payload, kMsPayloadSize, ms);
    if (check != MsPayloadCheck::Ok) {
        __android_log_print(ANDROID_LOG_ERROR, kTagAqua,
            "event=jni.create_v2_rejected reason=%s version=%g present=%g",
            ms_payload_check_name(check), payload[0], payload[1]);
        return 0;
    }

    // 基础连接参数：与 nativeCreate 同一映射（v1 的 5 个 JB 调优字段在 v2 上
    // 不写：毫秒负载的 present 位图决定覆盖哪些轴，未置位轴走 legacy 默认）。
    aqua_client_config_t config { };
    config.rpc_ip = rpc_ip_utf.get();
    config.rpc_port = (rpc_port > 0 && rpc_port <= 65535) ? static_cast<std::uint16_t>(rpc_port) : 0;
    config.client_name = client_name_utf.get();
    config.heartbeat_handshake_interval_ms = heartbeat_handshake_interval_ms > 0
        ? static_cast<std::uint32_t>(heartbeat_handshake_interval_ms)
        : 0;
    config.playback_frames_per_buffer = playback_frames > 0
        ? static_cast<std::uint32_t>(playback_frames)
        : 0;
    config.udp_force_port = (udp_force_port > 0 && udp_force_port <= 65535)
        ? static_cast<std::uint16_t>(udp_force_port)
        : 0;
    config.log_level = log_level; // -1 = 保持进程当前级别
    config.playback_low_latency = playback_low_latency == JNI_TRUE ? 1 : 0;
    config.playback_prefer_current = playback_prefer_current == JNI_TRUE ? 1 : 0;
    char initial_device[32];
    if (initial_device_id >= 0) {
        std::snprintf(initial_device, sizeof(initial_device), "android:%d",
            static_cast<int>(initial_device_id));
        config.playback_device_id = initial_device;
    }

    aqua_client_t* client = aqua_client_create_ex(&config, &ms);
    return reinterpret_cast<jlong>(client);
}

jint nativeStart(JNIEnv*, jobject, jlong handle)
{
    return aqua_client_start(as_client(handle));
}

jint nativeStop(JNIEnv*, jobject, jlong handle)
{
    return aqua_client_stop(as_client(handle));
}

void nativeDestroy(JNIEnv*, jobject, jlong handle)
{
    aqua_client_destroy(as_client(handle));
}

jint nativeGetState(JNIEnv*, jobject, jlong handle)
{
    return aqua_client_get_state(as_client(handle));
}

jint nativeGetLastAudioError(JNIEnv*, jobject, jlong handle)
{
    return aqua_client_get_last_audio_error(
        as_client(handle));
}

jlong nativeGetAudioErrorEpoch(JNIEnv*, jobject, jlong handle)
{
    return static_cast<jlong>(aqua_client_get_audio_error_epoch(
        as_client(handle)));
}

jstring nativeGetLastErrorName(JNIEnv* env, jobject, jlong handle)
{
    const int error = aqua_client_get_last_audio_error(
        as_client(handle));
    return env->NewStringUTF(aqua_audio_error_name(error));
}

    // ---- diagnostics: LongArray(157) ----
    // 顺序契约（与 aqua_client_diagnostics_t 声明顺序一一对应，Kotlin 侧
    // AquaDiagnostics.fromArray 按同一顺序解码并校验 size == 116）：
    // [0..6]     头部 7 项：state, playback_running, playback_state,
    //            route_mode, switch_outcome, switch_error, switch_duration_ms
    // [7..30]    net 分组 24 项（transport 10（含 rx_unreachable）+ heartbeat 5
    //            + 分类 9：含音频序列缺口）
    // [31..60]   jitter_buffer 分组 30 项（22 累计 + 8 gauge：lead_slots,
    //            play_sequence, highest_received_sequence,
    //            consecutive_silence_frames, max_silence_run_frames,
    //            episode_state, reanchor_pending, reanchor_target_sequence）
    // [61..63]   playback 分组 3 项
    // [64..72]   stream 分组 9 项（6 参数 + 3 运行期统计：callback_count,
    //            current_padding_frames, xrun_count）
    // [73..78] 网络观测 6 项（estimator jitter/base/transit/reord/dup/late）
    // [79..80] 自适应 target 2 项（target_slots, target_ms）
    // [81..89] 欠载预算 + concealment 9 项（underrun_events/frames/
    //            max_consecutive_slots, concealed/saturated slots, late_useful,
    //            underrun_ratio, fill_duty, drop_duty）
    // [90]       lead_ms（lead 与 target/jitter 同快照）
    // [91..114]  Buffer 决策层观测 24 项（jitter_control 组，与 aqua_capi.h 的
    //            aqua_jitter_control_stats_t 声明顺序一致）：
    //              决策层 11：adaptive, desired_slots, min_slots, max_slots,
    //                margin_source, path, floor_bound, cap_bound,
    //                underrun_penalty, dwell_remaining_ms, fall_room_slots
    //              观测层尾部 7：stall_events, stall_peak_ms, last_stall_gap_ms,
    //                arrival_interval_ms, tail_p99_ms, tail_samples, tail_margin_slots
    //              执行层 6：band_warning_low, band_normal_low, band_normal_high,
    //                band_warning_high, conceal_run_slots, underrun_run_slots
    // [115]      switch_seq（播放设备切换事务序号，每笔事务递增）
    //
    // 上面的区间是**文档**（后续追加字段易漏改），权威是下方 static_assert 对总条数的锁定。
    // 增删 C++ 诊断字段时必须同步三处：本文件（下方 build_diagnostics 的写入序列）、
    // C 头常量 AQUA_DIAGNOSTICS_FIELD_COUNT、Kotlin 的 AquaDiagnostics.fromArray。
    // 前两者由下方 static_assert 在 **编译期** 锁定（不一致 = 编译失败）；Kotlin 侧
    // size 校验不一致会让 fromArray 返回 null（UI 停在"正在收集数据…"），仍需真机确认。
    // （大版本重构注：margin_source 取值已变 0=tail_p99 1=stall_peak；
    // nativeCreate 的 jitter_gain 参数已删除，签名同步缩短。）
//
// ---- 诊断字段构造（constexpr：写入条数由编译期锁定）----
// 纯 C++（无 JNI 调用）：运行期构造数组，编译期核对条数。旧实现逐个
// SetLongArrayRegion 共 111 次调用且无 ExceptionCheck（pending 异常下继续调 JNI 是
// UB）；现在一次提交，并把"加字段忘了同步 AQUA_DIAGNOSTICS_FIELD_COUNT"变成
// **编译错误**，而不是运行期对栈数组越界写。
struct DiagnosticsBuild {
    DiagnosticsArray values { };
    std::size_t count = 0;
};

constexpr DiagnosticsBuild build_diagnostics(const aqua_client_diagnostics_t& diag) noexcept
{
    DiagnosticsBuild out;
    auto& values = out.values;
    std::size_t i = 0;
    writeI32(values, i, diag.state);
    writeI32(values, i, diag.playback_running);
    writeI32(values, i, diag.playback_state);
    writeI32(values, i, diag.route_mode);
    writeI32(values, i, diag.switch_outcome);
    writeI32(values, i, diag.switch_error);
    writeI32(values, i, static_cast<std::int32_t>(diag.switch_duration_ms));

    // net 分组（声明顺序）
    writeU64(values, i, diag.net.rx_packets);
    writeU64(values, i, diag.net.rx_bytes);
    writeU64(values, i, diag.net.rx_errors);
    writeU64(values, i, diag.net.rx_unreachable);
    writeU64(values, i, diag.net.tx_packets);
    writeU64(values, i, diag.net.tx_bytes);
    writeU64(values, i, diag.net.tx_errors);
    writeU64(values, i, diag.net.tx_dropped);
    writeU64(values, i, diag.net.tx_enqueue_failures);
    writeU64(values, i, diag.net.tx_queue_depth);
    writeU64(values, i, diag.net.heartbeat_ack_count);
    writeI32(values, i, static_cast<std::int32_t>(diag.net.heartbeat_ack_misses));
    writeI64(values, i, diag.net.heartbeat_ack_age_ms);
    writeU64(values, i, diag.net.heartbeat_handshake_send_attempts);
    writeU64(values, i, diag.net.heartbeat_ack_miss_events);
    writeU64(values, i, diag.net.audio_frames_accepted);
    writeU64(values, i, diag.net.rx_audio_sequence_gap_events);
    writeU64(values, i, diag.net.rx_audio_sequence_missing_frames);
    writeU64(values, i, diag.net.malformed_datagrams);
    writeU64(values, i, diag.net.unexpected_sender_datagrams);
    writeU64(values, i, diag.net.wrong_session_acks);
    writeU64(values, i, diag.net.audio_payload_mismatches);
    writeU64(values, i, diag.net.non_audio_datagrams);
    writeI32(values, i, diag.net.heartbeat_failed);

    // jitter_buffer 分组（声明顺序）
    writeF64(values, i, diag.jitter_buffer.water_level);
    writeI32(values, i, diag.jitter_buffer.used_slots);
    writeI32(values, i, diag.jitter_buffer.capacity_slots);
    writeU64(values, i, diag.jitter_buffer.reanchor_count);
    writeU64(values, i, diag.jitter_buffer.reanchor_requests);
    writeU64(values, i, diag.jitter_buffer.reanchor_cancels);
    writeU64(values, i, diag.jitter_buffer.reanchor_sanity_rejections);
    writeU64(values, i, diag.jitter_buffer.last_reanchor_sequence);
    writeU64(values, i, diag.jitter_buffer.push_accepted);
    writeU64(values, i, diag.jitter_buffer.push_rejected);
    writeU64(values, i, diag.jitter_buffer.push_rejected_late);
    writeU64(values, i, diag.jitter_buffer.push_rejected_slot_busy);
    writeU64(values, i, diag.jitter_buffer.push_rejected_invalid);
    writeU64(values, i, diag.jitter_buffer.push_rejected_sanity);
    writeU64(values, i, diag.jitter_buffer.pull_calls);
    writeU64(values, i, diag.jitter_buffer.pull_frames);
    writeU64(values, i, diag.jitter_buffer.pull_silence_frames);
    writeU64(values, i, diag.jitter_buffer.fill_episodes);
    writeU64(values, i, diag.jitter_buffer.fill_corrected_slots);
    writeU64(values, i, diag.jitter_buffer.drop_episodes);
    writeU64(values, i, diag.jitter_buffer.drop_skipped_slots);
    writeU64(values, i, diag.jitter_buffer.splice_events);

    // jitter_buffer gauge（当前态，与累计 counter 互补）
    writeI32(values, i, static_cast<std::int32_t>(diag.jitter_buffer.lead_slots));
    writeU64(values, i, diag.jitter_buffer.play_sequence);
    writeU64(values, i, diag.jitter_buffer.highest_received_sequence);
    writeU64(values, i, diag.jitter_buffer.consecutive_silence_frames);
    writeU64(values, i, diag.jitter_buffer.max_silence_run_frames);
    writeI32(values, i, diag.jitter_buffer.episode_state);
    writeI32(values, i, diag.jitter_buffer.reanchor_pending ? 1 : 0);
    writeU64(values, i, diag.jitter_buffer.reanchor_target_sequence);

    // playback 分组（声明顺序）
    writeU64(values, i, diag.playback.pull_calls);
    writeU64(values, i, diag.playback.pull_frames);
    writeU64(values, i, diag.playback.pull_silence_frames);

    // stream 分组（声明顺序；输出流实际运行参数）
    writeI32(values, i, static_cast<std::int32_t>(diag.stream.backend));
    writeI32(values, i, static_cast<std::int32_t>(diag.stream.sample_rate));
    writeI32(values, i, static_cast<std::int32_t>(diag.stream.channels));
    writeI32(values, i, diag.stream.performance_mode);
    writeI32(values, i, static_cast<std::int32_t>(diag.stream.frames_per_burst));
    writeI32(values, i, static_cast<std::int32_t>(diag.stream.buffer_capacity_frames));
    // stream 运行期统计（Gauge）
    writeU64(values, i, diag.stream.callback_count);
    writeI32(values, i, static_cast<std::int32_t>(diag.stream.current_padding_frames));
    writeU64(values, i, diag.stream.xrun_count);

    // 网络观测（0.3.0 末尾追加，与 C 结构体顺序一致；double 位模式）。
    writeF64(values, i, diag.estimator_jitter_ms);
    writeF64(values, i, diag.estimator_base_delay_ms);
    writeF64(values, i, diag.estimator_transit_ms);
    writeU64(values, i, diag.estimator_reordered_packets);
    writeU64(values, i, diag.estimator_duplicate_packets);
    writeU64(values, i, diag.estimator_late_packets);

    // 自适应 target（末尾追加，与 C 结构体顺序一致）。
    writeI32(values, i, static_cast<std::int32_t>(diag.target_slots));
    writeF64(values, i, diag.target_ms);

    // 欠载预算 + PCM concealment（末尾追加）。
    writeU64(values, i, diag.underrun_events);
    writeU64(values, i, diag.underrun_frames);
    writeU64(values, i, diag.max_consecutive_underrun_slots);
    writeU64(values, i, diag.concealed_slots);
    writeU64(values, i, diag.concealed_saturated_slots);
    writeU64(values, i, diag.late_useful_packets);
    writeF64(values, i, diag.underrun_ratio);
    writeF64(values, i, diag.fill_duty);
    writeF64(values, i, diag.drop_duty);
    // lead_ms 与 target/jitter 同快照（末尾追加）。
    writeF64(values, i, diag.lead_ms);

    // Buffer 决策层观测（末尾追加，与 aqua_jitter_control_stats_t 声明顺序一致）。
    // 决策层 11 项
    writeI32(values, i, diag.jitter_control.adaptive);
    writeI32(values, i, static_cast<std::int32_t>(diag.jitter_control.desired_slots));
    writeI32(values, i, static_cast<std::int32_t>(diag.jitter_control.min_slots));
    writeI32(values, i, static_cast<std::int32_t>(diag.jitter_control.max_slots));
    writeI32(values, i, diag.jitter_control.margin_source);
    writeI32(values, i, diag.jitter_control.path);
    writeI32(values, i, diag.jitter_control.floor_bound);
    writeI32(values, i, diag.jitter_control.cap_bound);
    writeF64(values, i, diag.jitter_control.underrun_penalty);
    writeF64(values, i, diag.jitter_control.dwell_remaining_ms);
    writeF64(values, i, diag.jitter_control.fall_room_slots);
    // 观测层尾部 7 项
    writeU64(values, i, diag.jitter_control.stall_events);
    writeF64(values, i, diag.jitter_control.stall_peak_ms);
    writeF64(values, i, diag.jitter_control.last_stall_gap_ms);
    writeF64(values, i, diag.jitter_control.arrival_interval_ms);
    writeF64(values, i, diag.jitter_control.tail_p99_ms);
    writeU64(values, i, diag.jitter_control.tail_samples);
    writeF64(values, i, diag.jitter_control.tail_margin_slots);
    // 执行层 6 项
    writeI32(values, i, static_cast<std::int32_t>(diag.jitter_control.band_warning_low));
    writeI32(values, i, static_cast<std::int32_t>(diag.jitter_control.band_normal_low));
    writeI32(values, i, static_cast<std::int32_t>(diag.jitter_control.band_normal_high));
    writeI32(values, i, static_cast<std::int32_t>(diag.jitter_control.band_warning_high));
    writeI32(values, i, static_cast<std::int32_t>(diag.jitter_control.conceal_run_slots));
    writeI32(values, i, static_cast<std::int32_t>(diag.jitter_control.underrun_run_slots));

    // 切换事务序号（末尾追加）：UI 判定"又切了一次"的可靠判据（见 aqua_capi.h）。
    writeI32(values, i, static_cast<std::int32_t>(diag.switch_seq));

    // ---- 末尾追加区（2026-10-19）----
    // 由 AQUA_DIAGNOSTICS_TAIL_FIELDS 清单生成：与 C 结构体声明、capi 搬运同源。
    // 注意这里读的是**扁平**的 C 字段（diag.<name>）——C 结构体里就是扁平的，
    // 嵌套形态只存在于 C++ 快照内部（那是 capi 搬运那一侧的事）。
#define AQUA_JNI_TAIL_U32(name, src) writeU32(values, i, diag.name);
#define AQUA_JNI_TAIL_I32(name, src) \
    writeI32(values, i, static_cast<std::int32_t>(diag.name));
#define AQUA_JNI_TAIL_U64(name, src) writeU64(values, i, diag.name);
#define AQUA_JNI_TAIL_F64(name, src) writeF64(values, i, diag.name);
    AQUA_DIAGNOSTICS_TAIL_FIELDS(
        AQUA_JNI_TAIL_U32, AQUA_JNI_TAIL_I32,
        AQUA_JNI_TAIL_U64, AQUA_JNI_TAIL_F64)
#undef AQUA_JNI_TAIL_U32
#undef AQUA_JNI_TAIL_I32
#undef AQUA_JNI_TAIL_U64
#undef AQUA_JNI_TAIL_F64

    out.count = i;
    return out;
}

// 写入条数必须与 C 头常量一致：写入过多 → 常量求值越界 → 编译失败；
// 过少 → 本断言失败（此前只有运行期日志兜底，会静默降级 UI）。
static_assert(build_diagnostics(aqua_client_diagnostics_t { }).count == kDiagnosticsCount,
    "JNI 诊断写入条数与 AQUA_DIAGNOSTICS_FIELD_COUNT 不一致：改字段后需同步 C 头常量与本文件");



// 存店播放分组（store）：契约同 ledger，[0] = field_count。
jlongArray nativeGetStoreDiag(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_client_store_diag_t store { };
    if (aqua_client_get_store_diag(client, &store) != AQUA_OK) {
        return nullptr;
    }
    static_assert(AQUA_STORE_DIAG_FIELD_COUNT == 40,
        "加字段后需同步本函数、Kotlin AquaStoreDiag 的解码与 AQUA_STORE_DIAG_FIELD_COUNT");
    constexpr jsize kSize = static_cast<jsize>(AQUA_STORE_DIAG_FIELD_COUNT);
    const auto us = [](double v) { return static_cast<jlong>(v * 1000.0); };
    // 比值/相对量 → ×1e6（积分项 ~1e-4，×1000 会截成 0）；drift_ppm 用 ×1000（毫 ppm）。
    const auto micro = [](double v) { return static_cast<jlong>(v * 1000000.0); };
    const jlong values[AQUA_STORE_DIAG_FIELD_COUNT] = {
        static_cast<jlong>(AQUA_STORE_DIAG_FIELD_COUNT), // [0] 头部
        static_cast<jlong>(store.enabled),
        static_cast<jlong>(store.silence_frames),
        static_cast<jlong>(store.missing_slots),
        static_cast<jlong>(store.marker_slots),
        static_cast<jlong>(store.reanchors),
        static_cast<jlong>(store.late),
        static_cast<jlong>(store.out_of_window),
        static_cast<jlong>(store.epoch),
        static_cast<jlong>(store.play_sequence),
        us(store.start_lead_ms),
        us(store.start_skip_ms),
        us(store.lead_p50_ms),
        us(store.lead_p99_ms),
        static_cast<jlong>(store.lead_over_double),
        static_cast<jlong>(store.forward_jumps),
        static_cast<jlong>(store.plc_slots),
        static_cast<jlong>(store.fill_slots),
        static_cast<jlong>(store.plc_fail_slots),
        static_cast<jlong>(store.decode_fail_slots),
        static_cast<jlong>(store.decode_p99_us),
        us(store.init_target_ms),
        us(store.target_now_ms),
        static_cast<jlong>(store.target_changes),
        static_cast<jlong>(store.drop_events),   // [24] 状态机恢复计数
        static_cast<jlong>(store.drop_frames),   // [25]
        static_cast<jlong>(store.resync_events), // [26]
        us(store.drift_ppm),                     // [27] drift_ppm（毫 ppm，Kotlin /1000）
        static_cast<jlong>(store.drift_valid),   // [28] 0/1
        us(store.bl_ewma_ms),                    // [29] ms→µs
        micro(store.rate_integral),              // [30] 相对量→×1e6（Kotlin /1e6）
        us(store.drift_floor_ms),                // [31] ms→µs
        // slot/u32/i64/u64 原样（不走 ms×1000 规则）。
        static_cast<jlong>(store.playout_state),         // [32] PlayoutState 0–6
        static_cast<jlong>(store.play_floor_slot),       // [33] 落地 play floor 槽
        static_cast<jlong>(store.arrival_ahead_slots),   // [34] A−H_slot 槽（i64；稳态 −1，>0=到达领先；仅 u64 有效，u16=0 哨兵）
        static_cast<jlong>(store.consecutive_oow),       // [35]
        static_cast<jlong>(store.max_target_slots),      // [36] T_max 槽
        static_cast<jlong>(store.target_headroom_slots), // [37] headroom 槽
        static_cast<jlong>(store.forward_reanchors),     // [38] 前向重锚计数
        static_cast<jlong>(store.last_drop_reason),      // [39] DropReason 0–5
    };
    jlongArray array = env->NewLongArray(kSize);
    if (array == nullptr) {
        return nullptr;
    }
    env->SetLongArrayRegion(array, 0, kSize, values);
    return array;
}

// 抖动缓冲决策层（jc）：契约同 ledger，[0] = field_count。
jlongArray nativeGetJcDiag(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_client_jc_diag_t jc { };
    if (aqua_client_get_jc_diag(client, &jc) != AQUA_OK) {
        return nullptr;
    }
    static_assert(AQUA_JC_DIAG_FIELD_COUNT == 31,
        "加字段后需同步本函数、Kotlin AquaJcDiag 的解码与 AQUA_JC_DIAG_FIELD_COUNT");
    constexpr jsize kSize = static_cast<jsize>(AQUA_JC_DIAG_FIELD_COUNT);
    const auto us = [](double v) { return static_cast<jlong>(v * 1000.0); }; // ms/slot → ×1000
    const jlong values[AQUA_JC_DIAG_FIELD_COUNT] = {
        static_cast<jlong>(AQUA_JC_DIAG_FIELD_COUNT), // [0] 头部
        static_cast<jlong>(jc.adaptive),
        static_cast<jlong>(jc.desired_slots),
        static_cast<jlong>(jc.min_slots),
        static_cast<jlong>(jc.max_slots),
        static_cast<jlong>(jc.margin_source),
        static_cast<jlong>(jc.path),
        static_cast<jlong>(jc.floor_bound),
        static_cast<jlong>(jc.cap_bound),
        us(jc.underrun_penalty),
        us(jc.dwell_remaining_ms),
        us(jc.fall_room_slots),
        static_cast<jlong>(jc.geometric_floor_slots),
        us(jc.tail_p99_ms),
        static_cast<jlong>(jc.tail_samples),
        us(jc.tail_margin_slots),
        static_cast<jlong>(jc.stall_events),
        us(jc.stall_peak_ms),
        us(jc.last_stall_gap_ms),
        us(jc.arrival_interval_ms),
        static_cast<jlong>(jc.band_warning_low),
        static_cast<jlong>(jc.band_normal_low),
        static_cast<jlong>(jc.band_normal_high),
        static_cast<jlong>(jc.band_warning_high),
        static_cast<jlong>(jc.conceal_run_slots),
        static_cast<jlong>(jc.underrun_run_slots),
    };
    jlongArray array = env->NewLongArray(kSize);
    if (array == nullptr) {
        return nullptr;
    }
    env->SetLongArrayRegion(array, 0, kSize, values);
    return array;
}

// 播放执行分组（playback）：契约同 ledger，[0] = field_count。
jlongArray nativeGetPlaybackDiag(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_client_playback_diag_t pb { };
    if (aqua_client_get_playback_diag(client, &pb) != AQUA_OK) {
        return nullptr;
    }
    static_assert(AQUA_PLAYBACK_DIAG_FIELD_COUNT == 14,
        "加字段后需同步本函数、Kotlin AquaPlaybackDiag 的解码与 AQUA_PLAYBACK_DIAG_FIELD_COUNT");
    constexpr jsize kSize = static_cast<jsize>(AQUA_PLAYBACK_DIAG_FIELD_COUNT);
    const jlong values[AQUA_PLAYBACK_DIAG_FIELD_COUNT] = {
        static_cast<jlong>(AQUA_PLAYBACK_DIAG_FIELD_COUNT), // [0] 头部
        static_cast<jlong>(pb.pull_calls),
        static_cast<jlong>(pb.pull_frames),
        static_cast<jlong>(pb.pull_silence_frames),
        static_cast<jlong>(pb.format_stage_overflows),
        static_cast<jlong>(pb.stale_events_dropped),
        static_cast<jlong>(pb.empty_event_skips),
        static_cast<jlong>(pb.catchup_frames),
        static_cast<jlong>(pb.catchup_frames_max),
        static_cast<jlong>(pb.callback_frames),
        static_cast<jlong>(pb.sample_rate_adjusted),
        static_cast<jlong>(pb.callback_cost_ns),
        static_cast<jlong>(pb.callback_cost_max_ns),
        static_cast<jlong>(pb.callback_overruns),
    };
    jlongArray array = env->NewLongArray(kSize);
    if (array == nullptr) {
        return nullptr;
    }
    env->SetLongArrayRegion(array, 0, kSize, values);
    return array;
}

// 抖动缓冲分组（jb）：契约同 ledger，[0] = field_count。
jlongArray nativeGetJbDiag(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_client_jb_diag_t jb { };
    if (aqua_client_get_jb_diag(client, &jb) != AQUA_OK) {
        return nullptr;
    }
    static_assert(AQUA_JB_DIAG_FIELD_COUNT == 62,
        "加字段后需同步本函数、Kotlin AquaJbDiag 的解码与 AQUA_JB_DIAG_FIELD_COUNT");
    constexpr jsize kSize = static_cast<jsize>(AQUA_JB_DIAG_FIELD_COUNT);
    const auto us = [](double ms) { return static_cast<jlong>(ms * 1000.0); };      // ms → µs
    const auto uq = [](double v) { return static_cast<jlong>(v * 1000000.0); };     // 比值 → 1e6
    const jlong values[AQUA_JB_DIAG_FIELD_COUNT] = {
        static_cast<jlong>(AQUA_JB_DIAG_FIELD_COUNT), // [0] 头部
        static_cast<jlong>(jb.anchored),
        uq(jb.water_level),
        static_cast<jlong>(jb.lead_slots),
        us(jb.lead_ms),
        static_cast<jlong>(jb.target_slots),
        us(jb.target_ms),
        static_cast<jlong>(jb.capacity_slots),
        us(jb.packet_ms),
        static_cast<jlong>(jb.used_slots),
        us(jb.playout_age_ms),
        us(jb.playout_age_p99_ms),
        us(jb.e2e_ms),
        uq(jb.rate_ratio),
        static_cast<jlong>(jb.decode_mean_us),
        static_cast<jlong>(jb.decode_p99_us),
        static_cast<jlong>(jb.play_sequence),
        static_cast<jlong>(jb.highest_received_sequence),
        static_cast<jlong>(jb.underrun_events),
        static_cast<jlong>(jb.underrun_frames),
        static_cast<jlong>(jb.max_consecutive_underrun_slots),
        static_cast<jlong>(jb.concealed_slots),
        static_cast<jlong>(jb.concealed_saturated_slots),
        uq(jb.underrun_ratio),
        uq(jb.fill_duty),
        uq(jb.drop_duty),
        static_cast<jlong>(jb.push_accepted),
        static_cast<jlong>(jb.push_rejected),
        static_cast<jlong>(jb.push_rejected_late),
        static_cast<jlong>(jb.pull_calls),
        static_cast<jlong>(jb.pull_frames),
        static_cast<jlong>(jb.pull_silence_frames),
        static_cast<jlong>(jb.fill_episodes),
        static_cast<jlong>(jb.fill_corrected_slots),
        static_cast<jlong>(jb.drop_episodes),
        static_cast<jlong>(jb.drop_skipped_slots),
        static_cast<jlong>(jb.splice_events),
        static_cast<jlong>(jb.reanchor_count),
        static_cast<jlong>(jb.episode_state),
        static_cast<jlong>(jb.consecutive_silence_frames),
        static_cast<jlong>(jb.max_silence_run_frames),
        static_cast<jlong>(jb.conceal_enabled),
        static_cast<jlong>(jb.conceal_max_slots),
        static_cast<jlong>(jb.startup_slots),
        static_cast<jlong>(jb.initial_target_slots),
        static_cast<jlong>(jb.oldest_received_sequence),
        static_cast<jlong>(jb.reanchor_dropped_slots),
        static_cast<jlong>(jb.reanchor_dropped_last),
        static_cast<jlong>(jb.reanchor_reason),
        static_cast<jlong>(jb.splice_enabled),
        static_cast<jlong>(jb.splice_xfade_frames),
        static_cast<jlong>(jb.reanchor_requests),
        static_cast<jlong>(jb.reanchor_cancels),
        static_cast<jlong>(jb.reanchor_sanity_rejections),
        static_cast<jlong>(jb.last_reanchor_sequence),
        static_cast<jlong>(jb.reanchor_pending),
        // [56..60] 此前漏扁平化（Kotlin 恒读 0）；已补齐。
        static_cast<jlong>(jb.push_rejected_slot_busy),
        static_cast<jlong>(jb.push_rejected_invalid),
        static_cast<jlong>(jb.push_rejected_sanity),
        static_cast<jlong>(jb.late_useful_packets),
        static_cast<jlong>(jb.reanchor_target_sequence),
        static_cast<jlong>(jb.media_frontier), // [61] exact media 前沿
    };
    jlongArray array = env->NewLongArray(kSize);
    if (array == nullptr) {
        return nullptr;
    }
    env->SetLongArrayRegion(array, 0, kSize, values);
    return array;
}

// 网络数据面分组（net）：契约同 ledger，[0] = field_count。
jlongArray nativeGetNetDiag(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_client_net_diag_t net { };
    if (aqua_client_get_net_diag(client, &net) != AQUA_OK) {
        return nullptr;
    }
    static_assert(AQUA_NET_DIAG_FIELD_COUNT == 43,
        "加字段后需同步本函数、Kotlin AquaNetDiag 的解码与 AQUA_NET_DIAG_FIELD_COUNT");
    constexpr jsize kSize = static_cast<jsize>(AQUA_NET_DIAG_FIELD_COUNT);
    const auto us = [](double ms) { return static_cast<jlong>(ms * 1000.0); };
    const jlong values[AQUA_NET_DIAG_FIELD_COUNT] = {
        static_cast<jlong>(AQUA_NET_DIAG_FIELD_COUNT), // [0] 头部
        static_cast<jlong>(net.rx_packets),
        static_cast<jlong>(net.rx_bytes),
        static_cast<jlong>(net.rx_errors),
        static_cast<jlong>(net.rx_unreachable),
        static_cast<jlong>(net.tx_packets),
        static_cast<jlong>(net.tx_bytes),
        static_cast<jlong>(net.tx_errors),
        static_cast<jlong>(net.tx_dropped),
        static_cast<jlong>(net.tx_queue_depth),
        static_cast<jlong>(net.audio_frames_accepted),
        static_cast<jlong>(net.rx_audio_gap_events),
        static_cast<jlong>(net.rx_audio_missing_frames),
        static_cast<jlong>(net.malformed_datagrams),
        static_cast<jlong>(net.unexpected_sender_datagrams),
        static_cast<jlong>(net.audio_payload_mismatches),
        static_cast<jlong>(net.non_audio_datagrams),
        static_cast<jlong>(net.heartbeat_ack_count),
        static_cast<jlong>(net.heartbeat_ack_misses),
        static_cast<jlong>(net.heartbeat_ack_age_ms),
        static_cast<jlong>(net.heartbeat_failed),
        us(net.estimator_jitter_ms), // 微秒
        us(net.estimator_base_delay_ms),
        us(net.estimator_transit_ms),
        static_cast<jlong>(net.estimator_base_set),
        static_cast<jlong>(net.estimator_packets),
        static_cast<jlong>(net.estimator_missing_packets),
        static_cast<jlong>(net.estimator_reordered_packets),
        static_cast<jlong>(net.estimator_duplicate_packets),
        static_cast<jlong>(net.estimator_late_packets),
        static_cast<jlong>(net.rx_consecutive_errors),
        static_cast<jlong>(net.udp_family),
        us(net.estimator_transit_level_ms),
        static_cast<jlong>(net.estimator_transit_step_events),
        us(net.estimator_last_transit_step_ms),
        static_cast<jlong>(net.estimator_gap_events),
        static_cast<jlong>(net.udp_address_from_sentinel),
        static_cast<jlong>(net.injected_audio_drops),
        static_cast<jlong>(net.wrong_session_acks),
        static_cast<jlong>(net.heartbeat_handshake_send_attempts),
        static_cast<jlong>(net.heartbeat_ack_miss_events),
        static_cast<jlong>(net.tx_enqueue_failures),
    };
    jlongArray array = env->NewLongArray(kSize);
    if (array == nullptr) {
        return nullptr;
    }
    env->SetLongArrayRegion(array, 0, kSize, values);
    return array;
}

// 输出流几何分组（stream）：契约同 ledger，[0] = field_count。
jlongArray nativeGetStreamDiag(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_client_stream_diag_t stream { };
    if (aqua_client_get_stream_diag(client, &stream) != AQUA_OK) {
        return nullptr;
    }
    static_assert(AQUA_STREAM_DIAG_FIELD_COUNT == 28,
        "加字段后需同步本函数、Kotlin AquaStreamDiag 的解码与 AQUA_STREAM_DIAG_FIELD_COUNT");
    constexpr jsize kSize = static_cast<jsize>(AQUA_STREAM_DIAG_FIELD_COUNT);
    const jlong values[AQUA_STREAM_DIAG_FIELD_COUNT] = {
        static_cast<jlong>(AQUA_STREAM_DIAG_FIELD_COUNT), // [0] 头部
        static_cast<jlong>(stream.backend),
        static_cast<jlong>(stream.sample_rate),
        static_cast<jlong>(stream.channels),
        static_cast<jlong>(stream.performance_mode),
        static_cast<jlong>(stream.frames_per_burst),
        static_cast<jlong>(stream.buffer_capacity_frames),
        static_cast<jlong>(stream.buffer_size_frames),
        static_cast<jlong>(stream.output_buffering_frames),
        static_cast<jlong>(stream.current_padding_frames),
        static_cast<jlong>(stream.endpoint_latency_ms * 1000.0), // 微秒
        static_cast<jlong>(stream.engine_period_frames),
        static_cast<jlong>(stream.engine_period_min_frames),
        static_cast<jlong>(stream.engine_period_max_frames),
        static_cast<jlong>(stream.engine_period_default_frames),
        static_cast<jlong>(stream.engine_period_fundamental_frames),
        static_cast<jlong>(stream.engine_resampling),
        static_cast<jlong>(stream.mix_sample_rate),
        static_cast<jlong>(stream.mix_channels),
        static_cast<jlong>(stream.callback_count),
        static_cast<jlong>(stream.xrun_count),
        static_cast<jlong>(stream.remote_sample_rate),
        static_cast<jlong>(stream.remote_channels),
        static_cast<jlong>(stream.remote_encoding),
        static_cast<jlong>(stream.remote_bitrate_kbps),
        static_cast<jlong>(stream.remote_frame_count),
        static_cast<jlong>(stream.clock_position_ticks),
        static_cast<jlong>(stream.clock_frequency_hz),
    };
    jlongArray array = env->NewLongArray(kSize);
    if (array == nullptr) {
        return nullptr;
    }
    env->SetLongArrayRegion(array, 0, kSize, values);
    return array;
}

// 运行状态分组（state）：契约同 ledger，[0] = field_count。
jlongArray nativeGetStateDiag(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_client_state_t state { };
    if (aqua_client_get_state_diag(client, &state) != AQUA_OK) {
        return nullptr;
    }
    static_assert(AQUA_STATE_FIELD_COUNT == 9,
        "加字段后需同步本函数、Kotlin AquaStateDiag 的解码与 AQUA_STATE_FIELD_COUNT");
    constexpr jsize kSize = static_cast<jsize>(AQUA_STATE_FIELD_COUNT);
    const jlong values[AQUA_STATE_FIELD_COUNT] = {
        static_cast<jlong>(AQUA_STATE_FIELD_COUNT), // [0] 头部
        static_cast<jlong>(state.state),
        static_cast<jlong>(state.playback_running),
        static_cast<jlong>(state.playback_state),
        static_cast<jlong>(state.route_mode),
        static_cast<jlong>(state.switch_outcome),
        static_cast<jlong>(state.switch_error),
        static_cast<jlong>(state.switch_duration_ms),
        static_cast<jlong>(state.switch_seq),
    };
    jlongArray array = env->NewLongArray(kSize);
    if (array == nullptr) {
        return nullptr;
    }
    env->SetLongArrayRegion(array, 0, kSize, values);
    return array;
}

// 延迟账本：**模块化诊断的分组模板**。
//
// 返回 LongArray(field_count + 1)：[0] = field_count，其后按 C 结构体声明顺序。
// Kotlin 用 [0] 校验并按已读部分截断——旧 UI 遇到新 core 不会崩，只是看不到新字段。
// 分组的意义：加字段只影响本函数与本组 Kotlin 解码，不会移动扁平数组里其它模块的下标。
jlongArray nativeGetLedger(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_client_ledger_t ledger { };
    if (aqua_client_get_ledger(client, &ledger) != AQUA_OK) {
        return nullptr;
    }
    // 布局：[0] = field_count，其后是**除 field_count 之外**的字段，按声明顺序。
    // 所以数组长度 = field_count 本身（1 个头部 + 6 个 double）。
    static_assert(AQUA_LEDGER_FIELD_COUNT == 7,
        "加字段后需同步本函数、Kotlin AquaLedger 的解码与 AQUA_LEDGER_FIELD_COUNT");
    constexpr jsize kSize = static_cast<jsize>(AQUA_LEDGER_FIELD_COUNT);
    // 时间量按**微秒**上线：整毫秒会把 0.87 ms 截成 0，账本里最关键的"零头"就没了。
    // Kotlin 侧除回 1000（AquaLedger.LONG_SCALE）。
    const auto us = [](double ms) { return static_cast<jlong>(ms * 1000.0); };
    const jlong values[AQUA_LEDGER_FIELD_COUNT] = {
        static_cast<jlong>(AQUA_LEDGER_FIELD_COUNT), // [0] 头部
        us(ledger.total_ms),
        us(ledger.sum_ms),
        us(ledger.unaccounted_ms),
        us(ledger.decode_ms),
        us(ledger.store_ms),
        us(ledger.endpoint_ms),
    };
    jlongArray array = env->NewLongArray(kSize);
    if (array == nullptr) {
        return nullptr; // OOM 已抛出
    }
    env->SetLongArrayRegion(array, 0, kSize, values);
    return array;
}

jintArray nativeGetConnectResult(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }

    aqua_connect_result_t result { };
    if (aqua_client_get_connect_result(client, &result) != AQUA_OK) {
        return nullptr; // 未连接
    }

    constexpr jsize kConnectResultCount = 7;
    const jint values[kConnectResultCount] = {
        static_cast<jint>(result.session_id),
        static_cast<jint>(result.advertised_udp_port),
        result.audio_encoding,
        static_cast<jint>(result.channels),
        static_cast<jint>(result.sample_rate),
        static_cast<jint>(result.frame_count),
        static_cast<jint>(result.learned_udp_port),
    };
    jintArray array = env->NewIntArray(kConnectResultCount);
    if (array == nullptr) {
        return nullptr;
    }
    env->SetIntArrayRegion(array, 0, kConnectResultCount, values);
    return array;
}

jstring nativeGetAdvertisedUdpAddress(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_connect_result_t result { };
    if (aqua_client_get_connect_result(client, &result) != AQUA_OK) {
        return nullptr;
    }
    return env->NewStringUTF(result.advertised_udp_address);
}

jstring nativeGetLearnedUdpAddress(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_connect_result_t result { };
    if (aqua_client_get_connect_result(client, &result) != AQUA_OK) {
        return nullptr;
    }
    if (result.learned_udp_address[0] == '\0') {
        return nullptr; // 尚未学到
    }
    return env->NewStringUTF(result.learned_udp_address);
}

jstring nativeGetVersion(JNIEnv* env, jobject)
{
    return env->NewStringUTF(aqua_version());
}

// 设备切换（doc/devices_and_switching.md §5.4）：deviceId == -1 = 跟随系统；
// 否则编码为 "android:N"（AAudio setDeviceId 的 native 词汇）。
jint nativeSetPlaybackDevice(JNIEnv*, jobject, jlong handle, jint device_id)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return AQUA_ERR_INVALID_ARGUMENT;
    }
    if (device_id < 0) {
        return aqua_client_set_playback_device(client, nullptr);
    }
    char encoded[32];
    std::snprintf(encoded, sizeof(encoded), "android:%d", static_cast<int>(device_id));
    return aqua_client_set_playback_device(client, encoded);
}

// 设备集合变化推送（doc/devices_and_switching.md §6.1）：当前可选输出
// 设备 id 全集（AudioDeviceInfo.id），JNI 编码 "android:N"（与
// nativeSetPlaybackDevice 同一词汇，Kotlin 不做字符串拼接）。core 内部
// 1s 合并去抖后完成全部路由决策；Kotlin 只转发快照。
void nativeNotifyDevicesChanged(JNIEnv* env, jobject, jlong handle, jintArray ids)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return;
    }
    // JNI 边界内禁止抛 C++ 异常穿越（直接 terminate）：reserve/emplace 可抛 bad_alloc。
    try {
        const jsize count = ids != nullptr ? env->GetArrayLength(ids) : 0;
        if (ids != nullptr && env->ExceptionCheck()) {
            return;
        }
        std::vector<std::string> encoded;
        std::vector<const char*> ptrs;
        if (count > 0) {
            encoded.reserve(static_cast<std::size_t>(count));
            ptrs.reserve(static_cast<std::size_t>(count));
            std::vector<jint> values(static_cast<std::size_t>(count));
            env->GetIntArrayRegion(ids, 0, count, values.data());
            // pending 异常（数组越界/非法参数）下继续读 values 是 UB，直接返回。
            if (env->ExceptionCheck()) {
                return;
            }
            for (const jint id : values) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "android:%d", static_cast<int>(id));
                encoded.emplace_back(buf);
            }
            for (const auto& s : encoded) {
                ptrs.push_back(s.c_str());
            }
        }
        aqua_client_notify_devices_changed(client, ptrs.data(),
            static_cast<std::int32_t>(ptrs.size()));
    } catch (...) {
        // 异常已在边界内吸收：Kotlin 侧本次设备快照丢失，下一次 1s 去抖快照会补上。
    }
}

// 设备 id 字符串查询：Array(2) = [requested, stream]；空串 = 无 / 未知。
jobjectArray nativeGetPlaybackDeviceIds(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_client_diagnostics_t diag { };
    if (aqua_client_get_diagnostics(client, &diag) != AQUA_OK) {
        return nullptr;
    }
    const jclass string_cls = env->FindClass("java/lang/String");
    if (string_cls == nullptr) {
        return nullptr;
    }
    jobjectArray array = env->NewObjectArray(2, string_cls, nullptr);
    if (array == nullptr) {
        return nullptr; // OOM 已抛出
    }
    // NewStringUTF 失败返回 nullptr 且挂起异常：pending 下再调任何 JNI 即 UB，
    // 必须逐个检查，未就绪的槽位保持 null（Kotlin 侧按空串处理）。
    jstring requested = env->NewStringUTF(diag.requested_device_id);
    if (env->ExceptionCheck()) {
        return array;
    }
    env->SetObjectArrayElement(array, 0, requested);
    // SetObjectArrayElement 也能抛（索引越界 / 数组为 null）——pending 异常下再调
    // 任何 JNI 都是 UB，必须检查。
    if (env->ExceptionCheck()) {
        return array;
    }
    jstring stream = env->NewStringUTF(diag.stream_device_id);
    if (env->ExceptionCheck()) {
        return array;
    }
    env->SetObjectArrayElement(array, 1, stream);
    if (env->ExceptionCheck()) {
        return array;
    }
    return array;
}

const JNINativeMethod kMethods[] = {
    { "nativeCreate",
        "(Ljava/lang/String;ILjava/lang/String;IIIIIZZIIDDDD)J",
        reinterpret_cast<void*>(&nativeCreate) },
    // v2：String, int, String, 4×int, 2×boolean, int, DoubleArray → jlong
    { "nativeCreateV2",
        "(Ljava/lang/String;ILjava/lang/String;IIIIZZI[D)J",
        reinterpret_cast<void*>(&nativeCreateV2) },
    { "nativeStart", "(J)I", reinterpret_cast<void*>(&nativeStart) },
    { "nativeStop", "(J)I", reinterpret_cast<void*>(&nativeStop) },
    { "nativeDestroy", "(J)V", reinterpret_cast<void*>(&nativeDestroy) },
    { "nativeGetState", "(J)I", reinterpret_cast<void*>(&nativeGetState) },
    { "nativeGetLastAudioError", "(J)I",
        reinterpret_cast<void*>(&nativeGetLastAudioError) },
    { "nativeGetAudioErrorEpoch", "(J)J",
        reinterpret_cast<void*>(&nativeGetAudioErrorEpoch) },
    { "nativeGetLastErrorName", "(J)Ljava/lang/String;",
        reinterpret_cast<void*>(&nativeGetLastErrorName) },
    { "nativeGetLedger", "(J)[J",
        reinterpret_cast<void*>(&nativeGetLedger) },
    { "nativeGetStateDiag", "(J)[J",
        reinterpret_cast<void*>(&nativeGetStateDiag) },
    { "nativeGetStreamDiag", "(J)[J",
        reinterpret_cast<void*>(&nativeGetStreamDiag) },
    { "nativeGetNetDiag", "(J)[J",
        reinterpret_cast<void*>(&nativeGetNetDiag) },
    { "nativeGetJbDiag", "(J)[J",
        reinterpret_cast<void*>(&nativeGetJbDiag) },
    { "nativeGetPlaybackDiag", "(J)[J",
        reinterpret_cast<void*>(&nativeGetPlaybackDiag) },
    { "nativeGetJcDiag", "(J)[J",
        reinterpret_cast<void*>(&nativeGetJcDiag) },
    { "nativeGetStoreDiag", "(J)[J",
        reinterpret_cast<void*>(&nativeGetStoreDiag) },
    { "nativeGetConnectResult", "(J)[I",
        reinterpret_cast<void*>(&nativeGetConnectResult) },
    { "nativeGetAdvertisedUdpAddress", "(J)Ljava/lang/String;",
        reinterpret_cast<void*>(&nativeGetAdvertisedUdpAddress) },
    { "nativeGetLearnedUdpAddress", "(J)Ljava/lang/String;",
        reinterpret_cast<void*>(&nativeGetLearnedUdpAddress) },
    { "nativeGetVersion", "()Ljava/lang/String;",
        reinterpret_cast<void*>(&nativeGetVersion) },
    { "nativeSetPlaybackDevice", "(JI)I",
        reinterpret_cast<void*>(&nativeSetPlaybackDevice) },
    { "nativeNotifyDevicesChanged", "(J[I)V",
        reinterpret_cast<void*>(&nativeNotifyDevicesChanged) },
    { "nativeGetPlaybackDeviceIds", "(J)[Ljava/lang/String;",
        reinterpret_cast<void*>(&nativeGetPlaybackDeviceIds) },
};

} // namespace

// System.loadLibrary("aqua") 触发的 JNI_OnLoad：动态注册全部方法。
jint JNI_OnLoad(JavaVM* vm, void* reserved)
{
    (void)reserved;
    JNIEnv* env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK
        || env == nullptr) {
        return JNI_ERR;
    }

    const jclass cls = env->FindClass("com/aquawius/aqua/native/AquaNative");
    if (cls == nullptr) {
        __android_log_print(ANDROID_LOG_ERROR, kTagAqua,
            "jni: AquaNative class not found");
        return JNI_ERR;
    }

    constexpr jint kMethodCount = static_cast<jint>(std::size(kMethods));
    if (env->RegisterNatives(cls, kMethods, kMethodCount) != JNI_OK) {
        __android_log_print(ANDROID_LOG_ERROR, kTagAqua,
            "jni: RegisterNatives failed");
        return JNI_ERR;
    }

    __android_log_print(ANDROID_LOG_INFO, kTagAqua,
        "jni: AquaNative registered (%d methods)", static_cast<int>(kMethodCount));
    return JNI_VERSION_1_6;
}
