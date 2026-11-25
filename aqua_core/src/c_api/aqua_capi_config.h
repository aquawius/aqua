#ifndef AQUA_CAPI_CONFIG_H
#define AQUA_CAPI_CONFIG_H

// C API 配置装配的**纯函数**（不构造 runtime、不写日志）：aqua_capi.cpp 的
// create 与 host 契约测试共用同一份实现。
//
// 为什么单独抽出来：测试要证明配置字段确实落到 ClientRuntimeConfig 的对应成员。
// 只经 create + start() 观察不到映射（start 失败对任何配置都返回同一个错误码），
// 测试必须直接读装配结果，而且被测实现必须就是生产路径那一份。
//
// 本头不是安装头，也不是 ABI；只在 src/c_api 内使用。

#include "aqua/c_api/aqua_capi.h"
#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/devices/audio_route.h"
#include "aqua/audio/playback/playout/playout_config.h"
#include "aqua/runtime/client_runtime_config.h"

#include <cstdint>

namespace aqua::capi::detail {

// 结构体合法性：struct_size 必须与本库完全一致。库与 APK 一起重建，没有
// “新库读旧结构体/旧库读新结构体”的方向需要兼容；不一致就是构建产物错配，
// 必须拒绝而不是按某个旧布局解释。
enum class ConfigCheck {
    Ok,
    NullConfig,
    StructSizeMismatch,
    InvalidServerIp,
    InvalidCodec,
};

inline constexpr const char* config_check_name(ConfigCheck check) noexcept
{
    switch (check) {
    case ConfigCheck::Ok:
        return "ok";
    case ConfigCheck::NullConfig:
        return "null_config";
    case ConfigCheck::StructSizeMismatch:
        return "struct_size";
    case ConfigCheck::InvalidServerIp:
        return "server_ip";
    case ConfigCheck::InvalidCodec:
        return "request_codec";
    }
    return "unknown";
}

inline ConfigCheck check_config(const aqua_client_config_t* config) noexcept
{
    if (config == nullptr) {
        return ConfigCheck::NullConfig;
    }
    if (config->struct_size != sizeof(aqua_client_config_t)) {
        return ConfigCheck::StructSizeMismatch;
    }
    if (config->server_ip == nullptr || config->server_ip[0] == '\0') {
        return ConfigCheck::InvalidServerIp;
    }
    if (config->request_codec < AQUA_CODEC_AUTO || config->request_codec > AQUA_CODEC_OPUS) {
        return ConfigCheck::InvalidCodec;
    }
    return ConfigCheck::Ok;
}

// C 边界 -> Core 配置。只做搬运与单位/枚举翻译，不做数值区间校验
// （validate_client_* 在 start() 前统一拒绝；C API 不复制第二套规则）。
inline aqua::runtime::ClientRuntimeConfig build_runtime_config(
    const aqua_client_config_t& config)
{
    aqua::runtime::ClientRuntimeConfig cfg;
    cfg.server_ip = config.server_ip;
    if (config.server_port != 0) {
        cfg.server_port = config.server_port;
    }
    if (config.udp_port_override != 0) {
        cfg.udp_force_port = config.udp_port_override;
    }
    if (config.client_name != nullptr && config.client_name[0] != '\0') {
        cfg.client_name = config.client_name;
    }

    // ---- 握手流偏好 ----
    if (config.request_codec != AQUA_CODEC_AUTO) {
        cfg.request_codec = static_cast<audio::MediaCodecKind>(config.request_codec);
    }
    cfg.request_packet_ms = config.request_packet_ms;
    cfg.request_opus_bitrate_kbps = config.request_opus_kbps;

    // ---- 播放窗口（毫秒是唯一口径；槽字段不再由 C API 写入）----
    cfg.playout_capacity_ms = config.capacity_ms;
    cfg.playout_capacity_slots = 0;
    cfg.playout_startup_target_ms = config.startup_target_ms;
    cfg.playout_startup_target_slots = 0;
    cfg.playout_fixed_target_ms = config.fixed_target_ms;
    // 有效自适应 = fixed_target_ms <= 0 && playout_adaptive_target；旧布尔只为
    // 兼容 GUI/C++ 直接装配保留，C API 这里显式压成“毫秒字段说了算”。
    cfg.playout_adaptive_target = !(config.fixed_target_ms > 0.0);
    cfg.playout_floor_target_ms = config.floor_target_ms;
    cfg.playout_stall_peak_cap_ms = config.stall_peak_cap_ms;
    cfg.playout_stall_peak_cap_slots = -1.0;
    cfg.estimator_stall_peak_decay_ms_per_sec = config.stall_peak_decay_ms_per_sec;
    cfg.estimator_stall_threshold_ms = config.stall_threshold_ms;
    cfg.estimator_stall_threshold_packets = config::ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS;
    cfg.event_eval_stall_peak_ms = config.stall_event_eval_threshold_ms;
    cfg.playout_event_eval_min_interval_ms = config.stall_event_eval_interval_ms;

    // ---- 输出设备 ----
    cfg.playback.frames_per_buffer = config.device_buffer_frames;
    cfg.playback.low_latency = config.low_latency != 0;
    if (config.device_id != nullptr && config.device_id[0] != '\0') {
        cfg.playback.route = audio::AudioRoute::pin(audio::AudioDeviceId(config.device_id));
    } else {
        cfg.playback.route = audio::AudioRoute::follow_system();
    }
    cfg.playback_prefer_current = config.prefer_current != 0;

    // ---- 播放开关 ----
    cfg.playout_concealment = config.concealment != 0;
    cfg.playout_splice_enabled = config.splice != 0;
    cfg.playout_rate_control = config.rate_control != 0;
    return cfg;
}

} // namespace aqua::capi::detail

#endif // AQUA_CAPI_CONFIG_H
