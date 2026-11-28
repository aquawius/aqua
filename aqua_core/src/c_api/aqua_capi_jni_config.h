#ifndef AQUA_CAPI_JNI_CONFIG_H
#define AQUA_CAPI_JNI_CONFIG_H

// Android JNI create 的**数值负载**（DoubleArray）→ aqua_client_config_t 的
// 纯函数映射。
//
// 为什么单独抽出来：aqua_jni.cpp 只在 Android 交叉编译时进入 aqua_capi 目标，
// host ctest 编译不到它；而“数组长度/整数范围/结构体装配”是纯数据逻辑，放在这个
// 不依赖 jni.h 的私有头里，JNI 与 host 测试共用同一份实现。
//
// 负载布局（JNI DoubleArray，元素数固定 kConfigPayloadSize）。整数也用 double
// 传输（|v| < 2^53 时精确），由这里检查必须为整数并落在声明区间内。
//
//   0  server_port            0..65535
//   1  udp_port_override      0..65535
//   2  log_level              -1..5
//   3  request_codec          -1..1
//   4  request_packet_ms      >= 0
//   5  request_opus_kbps      0..512
//   6  capacity_ms            > 0（区间最终由 Core 校验）
//   7  startup_target_ms
//   8  fixed_target_ms
//   9  floor_target_ms
//  10  stall_peak_cap_ms
//  11  stall_peak_decay_ms_per_sec
//  12  stall_threshold_ms
//  13  stall_event_eval_threshold_ms
//  14  stall_event_eval_interval_ms
//  15  device_buffer_frames    0..INT32_MAX
//  16  device_id               -1 = 跟随系统；>= 0 编码为 "android:N"
//  17  low_latency             0/1
//  18  prefer_current          0/1
//  19  concealment             0/1
//  20  splice                  0/1
//  21  rate_control            0/1
//
// 字符串（server_ip / client_name）不是数值，走 JNI 参数。

#include "aqua/c_api/aqua_capi.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace aqua::capi::detail {

enum class ConfigPayloadIndex : std::size_t {
    ServerPort = 0,
    UdpPortOverride,
    LogLevel,
    RequestCodec,
    RequestPacketMs,
    RequestOpusKbps,
    CapacityMs,
    StartupTargetMs,
    FixedTargetMs,
    FloorTargetMs,
    StallPeakCapMs,
    StallPeakDecayMsPerSec,
    StallThresholdMs,
    StallEventEvalThresholdMs,
    StallEventEvalIntervalMs,
    DeviceBufferFrames,
    DeviceId,
    LowLatency,
    PreferCurrent,
    Concealment,
    Splice,
    RateControl,
    Count,
};

inline constexpr std::size_t kConfigPayloadSize
    = static_cast<std::size_t>(ConfigPayloadIndex::Count);

enum class ConfigPayloadCheck {
    Ok,
    WrongLength,
    NotInteger,
    OutOfRange,
};

inline constexpr const char* config_payload_check_name(ConfigPayloadCheck check) noexcept
{
    switch (check) {
    case ConfigPayloadCheck::Ok:
        return "ok";
    case ConfigPayloadCheck::WrongLength:
        return "length";
    case ConfigPayloadCheck::NotInteger:
        return "not_integer";
    case ConfigPayloadCheck::OutOfRange:
        return "out_of_range";
    }
    return "unknown";
}

inline ConfigPayloadCheck read_index(const double* values, ConfigPayloadIndex index,
    std::size_t max, std::size_t& out) noexcept
{
    const double value = values[static_cast<std::size_t>(index)];
    if (!std::isfinite(value) || value < 0.0 || value != std::floor(value)) {
        return ConfigPayloadCheck::NotInteger;
    }
    // 必须在浮点转 size_t 之前按字段上限拒绝。字段上限均能由 double 精确表示；
    // 对 1e100 / DBL_MAX / 2^64 等值，先转整数会产生未定义行为或平台相关回绕。
    if (value > static_cast<double>(max)) {
        return ConfigPayloadCheck::OutOfRange;
    }
    out = static_cast<std::size_t>(value);
    return ConfigPayloadCheck::Ok;
}

// 解析成功时的产物：device_id 指向本结构体内部的定长缓冲，构造后即生效。
struct ParsedConfig {
    aqua_client_config_t config { };
    char device_storage[32] { };
};

inline ConfigPayloadCheck parse_config_payload(const double* values, std::size_t count,
    const char* server_ip, const char* client_name, ParsedConfig& out) noexcept
{
    if (values == nullptr || count != kConfigPayloadSize) {
        return ConfigPayloadCheck::WrongLength;
    }

    std::size_t server_port = 0;
    std::size_t udp_port = 0;
    std::size_t opus_kbps = 0;
    std::size_t device_frames = 0;
    std::size_t flags[5] { };

    if (const auto check = read_index(values, ConfigPayloadIndex::ServerPort, 65535,
            server_port);
        check != ConfigPayloadCheck::Ok) {
        return check;
    }
    if (const auto check = read_index(values, ConfigPayloadIndex::UdpPortOverride, 65535,
            udp_port);
        check != ConfigPayloadCheck::Ok) {
        return check;
    }
    if (const auto check = read_index(values, ConfigPayloadIndex::RequestOpusKbps, 512,
            opus_kbps);
        check != ConfigPayloadCheck::Ok) {
        return check;
    }
    if (const auto check = read_index(values, ConfigPayloadIndex::DeviceBufferFrames,
            static_cast<std::size_t>(INT32_MAX), device_frames);
        check != ConfigPayloadCheck::Ok) {
        return check;
    }

    const auto read_flag = [&values](ConfigPayloadIndex index, std::size_t& out_flag) {
        const double value = values[static_cast<std::size_t>(index)];
        if (value == 0.0) {
            out_flag = 0;
            return true;
        }
        if (value == 1.0) {
            out_flag = 1;
            return true;
        }
        return false;
    };
    if (!read_flag(ConfigPayloadIndex::LowLatency, flags[0])
        || !read_flag(ConfigPayloadIndex::PreferCurrent, flags[1])
        || !read_flag(ConfigPayloadIndex::Concealment, flags[2])
        || !read_flag(ConfigPayloadIndex::Splice, flags[3])
        || !read_flag(ConfigPayloadIndex::RateControl, flags[4])) {
        return ConfigPayloadCheck::OutOfRange;
    }

    // log_level: -1..5（负数）与 request_codec: -1..1 单独处理。
    const double log_value = values[static_cast<std::size_t>(ConfigPayloadIndex::LogLevel)];
    if (!std::isfinite(log_value) || log_value < -1.0 || log_value > 5.0
        || log_value != std::floor(log_value)) {
        return ConfigPayloadCheck::OutOfRange;
    }
    const double codec_value = values[static_cast<std::size_t>(ConfigPayloadIndex::RequestCodec)];
    if (!std::isfinite(codec_value) || codec_value < -1.0 || codec_value > 1.0
        || codec_value != std::floor(codec_value)) {
        return ConfigPayloadCheck::OutOfRange;
    }

    const double device_value = values[static_cast<std::size_t>(ConfigPayloadIndex::DeviceId)];
    if (!std::isfinite(device_value) || device_value < -1.0
        || device_value != std::floor(device_value)
        || device_value > static_cast<double>(INT32_MAX)) {
        return ConfigPayloadCheck::OutOfRange;
    }
    const auto device_index = static_cast<std::int32_t>(device_value);

    auto& config = out.config;
    config.struct_size = static_cast<std::uint32_t>(sizeof(aqua_client_config_t));
    config.server_ip = server_ip;
    config.server_port = static_cast<std::uint16_t>(server_port);
    config.udp_port_override = static_cast<std::uint16_t>(udp_port);
    config.client_name = client_name;
    config.log_level = static_cast<std::int32_t>(log_value);
    config.request_codec = static_cast<std::int32_t>(codec_value);
    config.request_packet_ms
        = values[static_cast<std::size_t>(ConfigPayloadIndex::RequestPacketMs)];
    config.request_opus_kbps = static_cast<std::uint32_t>(opus_kbps);
    config.capacity_ms = values[static_cast<std::size_t>(ConfigPayloadIndex::CapacityMs)];
    config.startup_target_ms
        = values[static_cast<std::size_t>(ConfigPayloadIndex::StartupTargetMs)];
    config.fixed_target_ms
        = values[static_cast<std::size_t>(ConfigPayloadIndex::FixedTargetMs)];
    config.floor_target_ms
        = values[static_cast<std::size_t>(ConfigPayloadIndex::FloorTargetMs)];
    config.stall_peak_cap_ms
        = values[static_cast<std::size_t>(ConfigPayloadIndex::StallPeakCapMs)];
    config.stall_peak_decay_ms_per_sec
        = values[static_cast<std::size_t>(ConfigPayloadIndex::StallPeakDecayMsPerSec)];
    config.stall_threshold_ms
        = values[static_cast<std::size_t>(ConfigPayloadIndex::StallThresholdMs)];
    config.stall_event_eval_threshold_ms
        = values[static_cast<std::size_t>(ConfigPayloadIndex::StallEventEvalThresholdMs)];
    config.stall_event_eval_interval_ms
        = values[static_cast<std::size_t>(ConfigPayloadIndex::StallEventEvalIntervalMs)];
    config.device_buffer_frames = static_cast<std::uint32_t>(device_frames);
    config.prefer_current = static_cast<std::int32_t>(flags[1]);
    config.low_latency = static_cast<std::int32_t>(flags[0]);
    config.concealment = static_cast<std::int32_t>(flags[2]);
    config.splice = static_cast<std::int32_t>(flags[3]);
    config.rate_control = static_cast<std::int32_t>(flags[4]);

    if (device_index >= 0) {
        std::snprintf(out.device_storage, sizeof(out.device_storage), "android:%d",
            static_cast<int>(device_index));
        config.device_id = out.device_storage;
    } else {
        config.device_id = nullptr;
    }
    return ConfigPayloadCheck::Ok;
}

} // namespace aqua::capi::detail

#endif // AQUA_CAPI_JNI_CONFIG_H
