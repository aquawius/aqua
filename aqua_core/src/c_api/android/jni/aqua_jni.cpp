// Aqua Android JNI 桥：动态注册，映射 com.aquawius.aqua.native.AquaNative。
//
// 契约与 AquaNative.kt 一致：
// - nativeCreate(server_ip, client_name, payload)：payload 是固定长度的数值负载
//   （布局见 aqua_capi_jni_config.h，与 host 测试共用同一份装配实现）；
//   device_id 由负载的整数项编码成 "android:N"（Kotlin 不做字符串拼接）。
// - 快照：每个分组一次调用，返回 LongArray(field_count)，[0] = field_count。
//   时间量（ms）跨 JNI 用微秒（×1000）；比值 ×1e6。
// - 音频错误不在快照内：错误通道 = nativeGetLastAudioError +
//   nativeGetAudioErrorEpoch（epoch 变化检测 + 恢复清零语义）；
//   start 失败原因 = nativeGetLastError。
//
// 线程模型：与 C API 一致——create/start/stop/destroy 由控制线程串行；
// 查询可任意线程轮询。

#include <jni.h>

#include "aqua/c_api/aqua_capi.h"

#include "../../aqua_capi_internal.h"
#include "../../aqua_capi_jni_config.h"
#include "../../aqua_capi_jni_number.h"
#include "aqua/util/utf8_utf16.h"

#include <android/log.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <string>
#include <vector>

namespace {

constexpr char kTagAqua[] = "aqua";

using aqua::capi::detail::config_payload_check_name;
using aqua::capi::detail::ConfigPayloadCheck;
using aqua::capi::detail::kConfigPayloadSize;
using aqua::capi::detail::parse_config_payload;
using aqua::capi::detail::ParsedConfig;

// GetStringChars / ReleaseStringChars 的 RAII：拿到 Java 的 UTF-16 码元，显式转
// 标准 UTF-8 后再交给 C API。任何退出路径都 Release。
class Utf16Chars {
public:
    Utf16Chars(JNIEnv* env, jstring str) noexcept
        : env_(env)
        , str_(str)
        , length_(str != nullptr ? env->GetStringLength(str) : 0)
        , chars_(str != nullptr ? env->GetStringChars(str, nullptr) : nullptr)
    {
    }
    ~Utf16Chars()
    {
        if (chars_ != nullptr) {
            env_->ReleaseStringChars(str_, chars_);
        }
    }
    Utf16Chars(const Utf16Chars&) = delete;
    Utf16Chars& operator=(const Utf16Chars&) = delete;

    [[nodiscard]] const jchar* get() const noexcept { return chars_; }
    [[nodiscard]] jsize length() const noexcept { return length_; }
    [[nodiscard]] explicit operator bool() const noexcept { return chars_ != nullptr; }

private:
    JNIEnv* env_;
    jstring str_;
    jsize length_;
    const jchar* chars_;
};

jstring new_string_utf8(JNIEnv* env, std::string_view text)
{
    try {
        const auto utf16 = aqua::util::utf8_to_utf16(text);
        std::vector<jchar> chars(utf16.begin(), utf16.end());
        if (chars.empty()) {
            return env->NewStringUTF(""); // 空串不存在 Modified UTF-8 歧义
        }
        return env->NewString(chars.data(), static_cast<jsize>(chars.size()));
    } catch (...) {
        return nullptr; // OOM：保留 JNI 的 pending OutOfMemoryError
    }
}

// jlong 来自 Java，可被伪造或引用已 destroy 的实例：统一经 magic 浅校验。
aqua_client_t* as_client(jlong handle) noexcept
{
    auto* client = reinterpret_cast<aqua_client_t*>(handle);
    return aqua_client_handle_valid(client) ? client : nullptr;
}

constexpr jlong ms_to_us(double ms) noexcept
{
    return aqua::capi::detail::scaled_i64(ms, 1000.0).value_or(0);
}

constexpr jlong ratio_scale(double value) noexcept
{
    const auto scaled = aqua::capi::detail::scaled_i64(value, 1'000'000.0);
    if (!scaled) {
        __android_log_print(ANDROID_LOG_WARN, kTagAqua,
            "event=jni.ratio_scale_fallback reason=non_finite");
        return 1'000'000;
    }
    return static_cast<jlong>(*scaled);
}

template <typename Array>
constexpr void put(Array& out, std::size_t& index, jlong value) noexcept
{
    out[index++] = value;
}

template <std::size_t N>
jlongArray to_long_array(JNIEnv* env, const std::array<jlong, N>& values)
{
    auto array = env->NewLongArray(static_cast<jsize>(N));
    if (array == nullptr) {
        return nullptr;
    }
    env->SetLongArrayRegion(array, 0, static_cast<jsize>(N), values.data());
    return array;
}

// ---- 快照写入（constexpr：写入条数由编译期锁定）----

struct StateBuild {
    std::array<jlong, AQUA_STATE_FIELD_COUNT> values { };
    std::size_t count = 0;
};

constexpr StateBuild build_state(const aqua_state_snapshot_t& s) noexcept
{
    StateBuild out;
    std::size_t i = 0;
    put(out.values, i, static_cast<jlong>(AQUA_STATE_FIELD_COUNT));
    put(out.values, i, s.state);
    put(out.values, i, s.playback_state);
    put(out.values, i, s.route_mode);
    put(out.values, i, s.switch_outcome);
    put(out.values, i, s.switch_error);
    put(out.values, i, ms_to_us(static_cast<double>(s.switch_duration_ms)));
    put(out.values, i, static_cast<jlong>(s.switch_seq));
    put(out.values, i, s.concealment);
    put(out.values, i, s.splice);
    put(out.values, i, s.rate_control);
    out.count = i;
    return out;
}

static_assert(build_state(aqua_state_snapshot_t { }).count == AQUA_STATE_FIELD_COUNT,
    "JNI state 写入条数与 AQUA_STATE_FIELD_COUNT 不一致");

struct StreamBuild {
    std::array<jlong, AQUA_STREAM_FIELD_COUNT> values { };
    std::size_t count = 0;
};

constexpr StreamBuild build_stream(const aqua_stream_snapshot_t& s) noexcept
{
    StreamBuild out;
    std::size_t i = 0;
    put(out.values, i, static_cast<jlong>(AQUA_STREAM_FIELD_COUNT));
    put(out.values, i, static_cast<jlong>(s.backend));
    put(out.values, i, static_cast<jlong>(s.sample_rate));
    put(out.values, i, static_cast<jlong>(s.channels));
    put(out.values, i, s.performance_mode);
    put(out.values, i, static_cast<jlong>(s.frames_per_burst));
    put(out.values, i, static_cast<jlong>(s.buffer_capacity_frames));
    put(out.values, i, static_cast<jlong>(s.buffer_size_frames));
    put(out.values, i, static_cast<jlong>(s.output_buffering_frames));
    put(out.values, i, ms_to_us(s.output_buffering_ms));
    put(out.values, i, static_cast<jlong>(s.current_padding_frames));
    put(out.values, i, ms_to_us(s.endpoint_latency_ms));
    put(out.values, i, static_cast<jlong>(s.callback_count));
    put(out.values, i, static_cast<jlong>(s.xrun_count));
    put(out.values, i, s.sample_rate_adjusted);
    put(out.values, i, static_cast<jlong>(s.callback_frames));
    put(out.values, i, static_cast<jlong>(s.callback_cost_ns));
    put(out.values, i, static_cast<jlong>(s.callback_cost_max_ns));
    put(out.values, i, static_cast<jlong>(s.callback_overruns));
    put(out.values, i, static_cast<jlong>(s.stale_events_dropped));
    put(out.values, i, static_cast<jlong>(s.empty_event_skips));
    put(out.values, i, static_cast<jlong>(s.catchup_frames));
    put(out.values, i, static_cast<jlong>(s.catchup_frames_max));
    put(out.values, i, static_cast<jlong>(s.format_stage_overflows));
    out.count = i;
    return out;
}

static_assert(build_stream(aqua_stream_snapshot_t { }).count == AQUA_STREAM_FIELD_COUNT,
    "JNI stream 写入条数与 AQUA_STREAM_FIELD_COUNT 不一致");

struct NetBuild {
    std::array<jlong, AQUA_NET_FIELD_COUNT> values { };
    std::size_t count = 0;
};

constexpr NetBuild build_net(const aqua_net_snapshot_t& s) noexcept
{
    NetBuild out;
    std::size_t i = 0;
    put(out.values, i, static_cast<jlong>(AQUA_NET_FIELD_COUNT));
    put(out.values, i, static_cast<jlong>(s.rx_packets));
    put(out.values, i, static_cast<jlong>(s.rx_bytes));
    put(out.values, i, static_cast<jlong>(s.rx_errors));
    put(out.values, i, static_cast<jlong>(s.rx_unreachable));
    put(out.values, i, static_cast<jlong>(s.tx_packets));
    put(out.values, i, static_cast<jlong>(s.tx_bytes));
    put(out.values, i, static_cast<jlong>(s.tx_errors));
    put(out.values, i, static_cast<jlong>(s.tx_dropped));
    put(out.values, i, static_cast<jlong>(s.tx_enqueue_failures));
    put(out.values, i, static_cast<jlong>(s.tx_queue_depth));
    put(out.values, i, static_cast<jlong>(s.audio_frames_accepted));
    put(out.values, i, static_cast<jlong>(s.rx_audio_gap_events));
    put(out.values, i, static_cast<jlong>(s.rx_audio_missing_frames));
    put(out.values, i, static_cast<jlong>(s.malformed_datagrams));
    put(out.values, i, static_cast<jlong>(s.unexpected_sender_datagrams));
    put(out.values, i, static_cast<jlong>(s.wrong_session_acks));
    put(out.values, i, static_cast<jlong>(s.audio_payload_mismatches));
    put(out.values, i, static_cast<jlong>(s.non_audio_datagrams));
    put(out.values, i, static_cast<jlong>(s.heartbeat_ack_count));
    put(out.values, i, static_cast<jlong>(s.heartbeat_ack_misses));
    put(out.values, i, ms_to_us(static_cast<double>(s.heartbeat_ack_age_ms)));
    put(out.values, i, s.heartbeat_failed);
    put(out.values, i, static_cast<jlong>(s.heartbeat_handshake_send_attempts));
    put(out.values, i, ms_to_us(s.estimator_jitter_ms));
    put(out.values, i, ms_to_us(s.estimator_base_delay_ms));
    put(out.values, i, ms_to_us(s.estimator_transit_ms));
    put(out.values, i, s.estimator_base_set);
    put(out.values, i, static_cast<jlong>(s.estimator_packets));
    put(out.values, i, static_cast<jlong>(s.estimator_missing_packets));
    put(out.values, i, static_cast<jlong>(s.estimator_gap_events));
    put(out.values, i, static_cast<jlong>(s.estimator_reordered_packets));
    put(out.values, i, static_cast<jlong>(s.estimator_duplicate_packets));
    put(out.values, i, static_cast<jlong>(s.estimator_late_packets));
    put(out.values, i, static_cast<jlong>(s.rx_consecutive_errors));
    put(out.values, i, s.udp_family);
    out.count = i;
    return out;
}

static_assert(build_net(aqua_net_snapshot_t { }).count == AQUA_NET_FIELD_COUNT,
    "JNI net 写入条数与 AQUA_NET_FIELD_COUNT 不一致");

struct PlayoutBuild {
    std::array<jlong, AQUA_PLAYOUT_FIELD_COUNT> values { };
    std::size_t count = 0;
};

constexpr PlayoutBuild build_playout(const aqua_playout_snapshot_t& s) noexcept
{
    PlayoutBuild out;
    std::size_t i = 0;
    put(out.values, i, static_cast<jlong>(AQUA_PLAYOUT_FIELD_COUNT));
    put(out.values, i, ms_to_us(s.capacity_ms));
    put(out.values, i, ms_to_us(s.packet_ms));
    put(out.values, i, ms_to_us(s.target_ms));
    put(out.values, i, ms_to_us(s.fixed_target_ms));
    put(out.values, i, ms_to_us(s.init_target_ms));
    put(out.values, i, ms_to_us(s.max_target_ms));
    put(out.values, i, ms_to_us(s.headroom_ms));
    put(out.values, i, ms_to_us(s.geometric_floor_ms));
    put(out.values, i, ms_to_us(s.drift_floor_ms));
    put(out.values, i, ms_to_us(s.lead_ms));
    put(out.values, i, ms_to_us(s.lead_p50_ms));
    put(out.values, i, ms_to_us(s.lead_p99_ms));
    put(out.values, i, ratio_scale(s.water_level));
    put(out.values, i, ms_to_us(s.start_lead_ms));
    put(out.values, i, ms_to_us(s.start_skip_ms));
    put(out.values, i, static_cast<jlong>(s.target_changes));
    put(out.values, i, static_cast<jlong>(s.target_generation));
    put(out.values, i, s.adaptive);
    put(out.values, i, s.anchored);
    put(out.values, i, static_cast<jlong>(s.play_sequence));
    put(out.values, i, static_cast<jlong>(s.frontier));
    put(out.values, i, static_cast<jlong>(s.media_frontier));
    put(out.values, i, static_cast<jlong>(s.epoch));
    put(out.values, i, static_cast<jlong>(s.pull_calls));
    put(out.values, i, static_cast<jlong>(s.pull_frames));
    put(out.values, i, static_cast<jlong>(s.pull_silence_frames));
    put(out.values, i, static_cast<jlong>(s.missing_slots));
    put(out.values, i, static_cast<jlong>(s.late));
    put(out.values, i, static_cast<jlong>(s.out_of_window));
    put(out.values, i, static_cast<jlong>(s.plc_slots));
    put(out.values, i, static_cast<jlong>(s.fill_slots));
    put(out.values, i, static_cast<jlong>(s.plc_fail_slots));
    put(out.values, i, static_cast<jlong>(s.decode_fail_slots));
    put(out.values, i, ratio_scale(s.missing_ratio));
    put(out.values, i, ratio_scale(s.fill_duty));
    put(out.values, i, static_cast<jlong>(s.reanchor_count));
    put(out.values, i, static_cast<jlong>(s.forward_reanchors));
    put(out.values, i, static_cast<jlong>(s.stream_restart_reanchors));
    put(out.values, i, s.reanchor_reason);
    put(out.values, i, static_cast<jlong>(s.drop_events));
    put(out.values, i, static_cast<jlong>(s.drop_frames));
    put(out.values, i, static_cast<jlong>(s.resync_events));
    put(out.values, i, static_cast<jlong>(s.conceal_source_slots));
    put(out.values, i, static_cast<jlong>(s.conceal_loss_slots));
    put(out.values, i, static_cast<jlong>(s.stall_events));
    put(out.values, i, ms_to_us(s.stall_peak_ms));
    put(out.values, i, ms_to_us(s.last_stall_gap_ms));
    put(out.values, i, ms_to_us(s.arrival_interval_ms));
    put(out.values, i, ms_to_us(s.tail_p99_ms));
    put(out.values, i, static_cast<jlong>(s.tail_samples));
    put(out.values, i, static_cast<jlong>(s.lead_over_double_target));
    put(out.values, i, ms_to_us(s.playout_age_ms));
    put(out.values, i, ms_to_us(s.playout_age_p99_ms));
    put(out.values, i, ms_to_us(s.e2e_ms));
    put(out.values, i, static_cast<jlong>(s.decode_mean_us));
    put(out.values, i, static_cast<jlong>(s.decode_p99_us));
    put(out.values, i, ratio_scale(s.rate_ratio));
    put(out.values, i, ms_to_us(s.bl_ewma_ms));
    // ppm 是小数（典型 ±10.5）；×1000 保到 0.001 ppm，Kotlin 除回 1000。
    put(out.values, i, aqua::capi::detail::scaled_i64(s.drift_ppm, 1000.0).value_or(0));
    put(out.values, i, s.drift_valid);
    put(out.values, i, static_cast<jlong>(s.playout_state));
    put(out.values, i, ms_to_us(s.arrival_ahead_ms));
    put(out.values, i, static_cast<jlong>(s.consecutive_oow));
    put(out.values, i, static_cast<jlong>(s.last_drop_reason));
    out.count = i;
    return out;
}

static_assert(build_playout(aqua_playout_snapshot_t { }).count == AQUA_PLAYOUT_FIELD_COUNT,
    "JNI playout 写入条数与 AQUA_PLAYOUT_FIELD_COUNT 不一致");

struct LedgerBuild {
    std::array<jlong, AQUA_LEDGER_FIELD_COUNT> values { };
    std::size_t count = 0;
};

constexpr LedgerBuild build_ledger(const aqua_ledger_snapshot_t& s) noexcept
{
    LedgerBuild out;
    std::size_t i = 0;
    put(out.values, i, static_cast<jlong>(AQUA_LEDGER_FIELD_COUNT));
    put(out.values, i, ms_to_us(s.total_ms));
    put(out.values, i, ms_to_us(s.sum_ms));
    put(out.values, i, ms_to_us(s.unaccounted_ms));
    put(out.values, i, ms_to_us(s.decode_ms));
    put(out.values, i, ms_to_us(s.store_ms));
    put(out.values, i, ms_to_us(s.endpoint_ms));
    out.count = i;
    return out;
}

static_assert(build_ledger(aqua_ledger_snapshot_t { }).count == AQUA_LEDGER_FIELD_COUNT,
    "JNI ledger 写入条数与 AQUA_LEDGER_FIELD_COUNT 不一致");

// ---- 动态注册表 ----

jlong nativeCreate(JNIEnv* env, jobject, jstring server_ip, jstring client_name,
    jdoubleArray payload)
{
    if (server_ip == nullptr || payload == nullptr) {
        return 0;
    }
    try {
        const Utf16Chars server_ip_utf(env, server_ip);
        if (!server_ip_utf) {
            return 0; // OOM 已抛出
        }
        std::string server_ip_utf8;
        if (!aqua::util::utf16_to_utf8(server_ip_utf.get(),
                static_cast<std::size_t>(server_ip_utf.length()), server_ip_utf8)) {
            __android_log_print(ANDROID_LOG_ERROR, kTagAqua,
                "event=jni.config_rejected reason=server_ip_nul");
            return 0;
        }

        std::string client_name_utf8;
        const char* client_name_utf8_ptr = nullptr;
        if (client_name != nullptr) {
            const Utf16Chars client_name_utf(env, client_name);
            if (!client_name_utf) {
                return 0;
            }
            if (!aqua::util::utf16_to_utf8(client_name_utf.get(),
                    static_cast<std::size_t>(client_name_utf.length()), client_name_utf8)) {
                __android_log_print(ANDROID_LOG_ERROR, kTagAqua,
                    "event=jni.config_rejected reason=client_name_nul");
                return 0;
            }
            client_name_utf8_ptr = client_name_utf8.c_str();
        }

        const jsize length = env->GetArrayLength(payload);
        if (length != static_cast<jsize>(kConfigPayloadSize)) {
            __android_log_print(ANDROID_LOG_ERROR, kTagAqua,
                "event=jni.config_rejected reason=length actual=%d expected=%zu",
                static_cast<int>(length), kConfigPayloadSize);
            return 0;
        }
        std::array<jdouble, kConfigPayloadSize> values { };
        env->GetDoubleArrayRegion(payload, 0, length, values.data());
        if (env->ExceptionCheck()) {
            return 0;
        }

        ParsedConfig parsed;
        const auto check = parse_config_payload(values.data(), kConfigPayloadSize,
            server_ip_utf8.c_str(), client_name_utf8_ptr, parsed);
        if (check != ConfigPayloadCheck::Ok) {
            __android_log_print(ANDROID_LOG_ERROR, kTagAqua,
                "event=jni.config_rejected reason=%s", config_payload_check_name(check));
            return 0;
        }
        return reinterpret_cast<jlong>(aqua_client_create(&parsed.config));
    } catch (...) {
        __android_log_print(ANDROID_LOG_ERROR, kTagAqua,
            "event=jni.create_failed reason=exception");
        return 0;
    }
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
    return aqua_client_get_last_audio_error(as_client(handle));
}

jlong nativeGetAudioErrorEpoch(JNIEnv*, jobject, jlong handle)
{
    return static_cast<jlong>(aqua_client_get_audio_error_epoch(as_client(handle)));
}

jstring nativeGetLastError(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return new_string_utf8(env, "");
    }
    char size_probe = '\0';
    const int required = aqua_client_get_last_error(client, &size_probe, 1);
    if (required <= 0) {
        return new_string_utf8(env, "");
    }
    std::string text;
    try {
        text.assign(static_cast<std::size_t>(required) + 1, '\0');
        const int written = aqua_client_get_last_error(client, text.data(), required + 1);
        if (written < 0) {
            return new_string_utf8(env, "");
        }
        text.resize(static_cast<std::size_t>(written));
    } catch (...) {
        // 异常不得越过 JNI 边界（Android 整进程崩）。这条路径是 UI 轮询的错误串，
        // 低内存时正是最容易 OOM 的时候：丢一条错误文本可以接受，让轮询把进程带走
        // 不行。返回空串 = "无错误"，调用方照常继续。
        return new_string_utf8(env, "");
    }
    return new_string_utf8(env, text.c_str());
}

jstring nativeGetVersion(JNIEnv* env, jobject)
{
    return new_string_utf8(env, aqua_version());
}

// 进程级日志级别，立即生效（对应 aqua_set_log_level）。
void nativeSetLogLevel(JNIEnv*, jobject, jint level)
{
    aqua_set_log_level(level);
}

jstring nativeGetGitHash(JNIEnv* env, jobject)
{
    return new_string_utf8(env, aqua_git_hash());
}

// 连接结果：[session_id, advertised_port, encoding, channels, sample_rate,
// frame_count, codec, stream_id, ssrc, packet_us, opus_kbps, learned_port]。
jlongArray nativeGetConnectResult(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_connect_result_t result { };
    if (aqua_client_get_connect_result(client, &result) != AQUA_OK) {
        return nullptr;
    }
    const std::array<jlong, 12> values = {
        static_cast<jlong>(result.session_id),
        static_cast<jlong>(result.advertised_udp_port),
        result.audio_encoding,
        static_cast<jlong>(result.channels),
        static_cast<jlong>(result.sample_rate),
        static_cast<jlong>(result.frame_count),
        result.codec,
        static_cast<jlong>(result.stream_id),
        static_cast<jlong>(result.ssrc),
        ms_to_us(result.packet_ms),
        static_cast<jlong>(result.opus_bitrate_kbps),
        static_cast<jlong>(result.learned_udp_port),
    };
    return to_long_array(env, values);
}

// UDP 地址：[advertised, learned]；未连接返回 null，learned 未学到为空串。
jobjectArray nativeGetUdpAddresses(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_connect_result_t result { };
    if (aqua_client_get_connect_result(client, &result) != AQUA_OK) {
        return nullptr;
    }
    const jclass string_cls = env->FindClass("java/lang/String");
    if (string_cls == nullptr) {
        return nullptr;
    }
    jobjectArray array = env->NewObjectArray(2, string_cls, nullptr);
    if (array == nullptr) {
        return nullptr;
    }
    const jstring advertised = new_string_utf8(env, result.advertised_udp_address);
    if (env->ExceptionCheck()) {
        return array;
    }
    env->SetObjectArrayElement(array, 0, advertised);
    if (env->ExceptionCheck()) {
        return array;
    }
    const jstring learned = new_string_utf8(env, result.learned_udp_address);
    if (env->ExceptionCheck()) {
        return array;
    }
    env->SetObjectArrayElement(array, 1, learned);
    return array;
}

jlongArray nativeGetStateDiag(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_state_snapshot_t snapshot { };
    if (aqua_client_get_state_snapshot(client, &snapshot) != AQUA_OK) {
        return nullptr;
    }
    const auto build = build_state(snapshot);
    return to_long_array(env, build.values);
}

jlongArray nativeGetStreamDiag(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_stream_snapshot_t snapshot { };
    if (aqua_client_get_stream_snapshot(client, &snapshot) != AQUA_OK) {
        return nullptr;
    }
    const auto build = build_stream(snapshot);
    return to_long_array(env, build.values);
}

jlongArray nativeGetNetDiag(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_net_snapshot_t snapshot { };
    if (aqua_client_get_net_snapshot(client, &snapshot) != AQUA_OK) {
        return nullptr;
    }
    const auto build = build_net(snapshot);
    return to_long_array(env, build.values);
}

jlongArray nativeGetPlayoutDiag(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_playout_snapshot_t snapshot { };
    if (aqua_client_get_playout_snapshot(client, &snapshot) != AQUA_OK) {
        return nullptr;
    }
    const auto build = build_playout(snapshot);
    return to_long_array(env, build.values);
}

jlongArray nativeGetLedgerDiag(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_ledger_snapshot_t snapshot { };
    if (aqua_client_get_ledger_snapshot(client, &snapshot) != AQUA_OK) {
        return nullptr;
    }
    const auto build = build_ledger(snapshot);
    return to_long_array(env, build.values);
}

// 设备 id 字符串：[requested, stream]；空串 = 无 / 未知。
jobjectArray nativeGetDeviceIds(JNIEnv* env, jobject, jlong handle)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return nullptr;
    }
    aqua_state_snapshot_t snapshot { };
    if (aqua_client_get_state_snapshot(client, &snapshot) != AQUA_OK) {
        return nullptr;
    }
    const jclass string_cls = env->FindClass("java/lang/String");
    if (string_cls == nullptr) {
        return nullptr;
    }
    jobjectArray array = env->NewObjectArray(2, string_cls, nullptr);
    if (array == nullptr) {
        return nullptr;
    }
    const jstring requested = new_string_utf8(env, snapshot.requested_device_id);
    if (env->ExceptionCheck()) {
        return array;
    }
    env->SetObjectArrayElement(array, 0, requested);
    if (env->ExceptionCheck()) {
        return array;
    }
    const jstring stream = new_string_utf8(env, snapshot.stream_device_id);
    if (env->ExceptionCheck()) {
        return array;
    }
    env->SetObjectArrayElement(array, 1, stream);
    return array;
}

// 设备切换：deviceId < 0 = 跟随系统；否则编码为 "android:N"。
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

// 设备集合推送：当前输出 sink id 全集；core 内部做全部路由决策。
void nativeNotifyDevicesChanged(JNIEnv* env, jobject, jlong handle, jintArray ids)
{
    auto* client = as_client(handle);
    if (client == nullptr) {
        return;
    }
    try {
        const jsize count = ids != nullptr ? env->GetArrayLength(ids) : 0;
        if (ids != nullptr && env->ExceptionCheck()) {
            return;
        }
        std::vector<std::string> encoded;
        std::vector<const char*> pointers;
        if (count > 0) {
            encoded.reserve(static_cast<std::size_t>(count));
            pointers.reserve(static_cast<std::size_t>(count));
            std::vector<jint> values(static_cast<std::size_t>(count));
            env->GetIntArrayRegion(ids, 0, count, values.data());
            if (env->ExceptionCheck()) {
                return;
            }
            for (const jint id : values) {
                char buffer[32];
                std::snprintf(buffer, sizeof(buffer), "android:%d", static_cast<int>(id));
                encoded.emplace_back(buffer);
            }
            for (const auto& item : encoded) {
                pointers.push_back(item.c_str());
            }
        }
        aqua_client_notify_devices_changed(client, pointers.data(),
            static_cast<std::int32_t>(pointers.size()));
    } catch (...) {
        // 异常已在边界内吸收：本次快照丢失，下一次去抖快照会补上。
    }
}

const JNINativeMethod kMethods[] = {
    { "nativeCreate", "(Ljava/lang/String;Ljava/lang/String;[D)J",
        reinterpret_cast<void*>(&nativeCreate) },
    { "nativeStart", "(J)I", reinterpret_cast<void*>(&nativeStart) },
    { "nativeStop", "(J)I", reinterpret_cast<void*>(&nativeStop) },
    { "nativeDestroy", "(J)V", reinterpret_cast<void*>(&nativeDestroy) },
    { "nativeGetState", "(J)I", reinterpret_cast<void*>(&nativeGetState) },
    { "nativeGetLastAudioError", "(J)I",
        reinterpret_cast<void*>(&nativeGetLastAudioError) },
    { "nativeGetAudioErrorEpoch", "(J)J",
        reinterpret_cast<void*>(&nativeGetAudioErrorEpoch) },
    { "nativeGetLastError", "(J)Ljava/lang/String;",
        reinterpret_cast<void*>(&nativeGetLastError) },
    { "nativeGetVersion", "()Ljava/lang/String;",
        reinterpret_cast<void*>(&nativeGetVersion) },
    { "nativeSetLogLevel", "(I)V",
        reinterpret_cast<void*>(&nativeSetLogLevel) },
    { "nativeGetGitHash", "()Ljava/lang/String;",
        reinterpret_cast<void*>(&nativeGetGitHash) },
    { "nativeGetConnectResult", "(J)[J",
        reinterpret_cast<void*>(&nativeGetConnectResult) },
    { "nativeGetUdpAddresses", "(J)[Ljava/lang/String;",
        reinterpret_cast<void*>(&nativeGetUdpAddresses) },
    { "nativeGetStateDiag", "(J)[J",
        reinterpret_cast<void*>(&nativeGetStateDiag) },
    { "nativeGetStreamDiag", "(J)[J",
        reinterpret_cast<void*>(&nativeGetStreamDiag) },
    { "nativeGetNetDiag", "(J)[J",
        reinterpret_cast<void*>(&nativeGetNetDiag) },
    { "nativeGetPlayoutDiag", "(J)[J",
        reinterpret_cast<void*>(&nativeGetPlayoutDiag) },
    { "nativeGetLedgerDiag", "(J)[J",
        reinterpret_cast<void*>(&nativeGetLedgerDiag) },
    { "nativeGetDeviceIds", "(J)[Ljava/lang/String;",
        reinterpret_cast<void*>(&nativeGetDeviceIds) },
    { "nativeSetPlaybackDevice", "(JI)I",
        reinterpret_cast<void*>(&nativeSetPlaybackDevice) },
    { "nativeNotifyDevicesChanged", "(J[I)V",
        reinterpret_cast<void*>(&nativeNotifyDevicesChanged) },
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
