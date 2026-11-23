#ifndef AQUA_CAPI_JNI_CONFIG_H
#define AQUA_CAPI_JNI_CONFIG_H

// Android JNI v2 create 的**毫秒负载**（DoubleArray）→ aqua_client_ms_config_t
// 的纯函数映射。
//
// 为什么单独抽出来：aqua_jni.cpp 只在 Android 交叉编译时进入 aqua_capi 目标，
// host ctest 编译不到它；而"数组长度/版本/present 位校验 + 结构体装配"是纯数据
// 逻辑，不该只靠 Android 编译期检查。放在这个不依赖 jni.h 的私有头里，JNI 与
// host 测试共用**同一份实现**（不是测试里复制一份映射）。
//
// 负载布局（JNI DoubleArray，元素数固定 kMsPayloadSize）：
//   [0] version       必须 == AQUA_CAPI_ABI_VERSION（当前 2）
//   [1] present       AQUA_MS_* 位图；只有置位字段被读取，未知位 = 拒绝
//   [2] capacity_ms
//   [3] startup_target_ms
//   [4] fixed_target_ms
//   [5] floor_target_ms
//   [6] stall_peak_cap_ms
//   [7] stall_decay_ms_per_sec
//   [8] stall_threshold_ms
//
// 本头只做**封装**校验（长度/版本/位图），与 aqua_client_create_ex 的
// check_ms_config 同一套规则；数值（finite/range、fixed 与 floor 互斥）由 Core
// 在 start() 前统一拒绝（validate_client_playout_config），这里不复制第二套。

#include "aqua/c_api/aqua_capi.h"

#include <cmath>
#include <cstddef>
#include <cstdint>

namespace aqua::capi::detail {

inline constexpr std::size_t kMsPayloadSize = 9;

enum class MsPayloadCheck {
    Ok,
    WrongLength, // 数组为空 / 元素数不是 9
    UnsupportedVersion, // version != AQUA_CAPI_ABI_VERSION
    InvalidPresent, // present 非 [0, AQUA_MS_ALL] 内的整数
};

inline constexpr const char* ms_payload_check_name(MsPayloadCheck check) noexcept
{
    switch (check) {
    case MsPayloadCheck::Ok:
        return "ok";
    case MsPayloadCheck::WrongLength:
        return "length";
    case MsPayloadCheck::UnsupportedVersion:
        return "version";
    case MsPayloadCheck::InvalidPresent:
        return "present";
    }
    return "unknown";
}

// 校验并装配 v2 结构体。失败时 out 不被写（调用方保持自己的零初始化值）。
// 数值字段只在对应 present 位置位时从 values 拷贝：未置位位置可以放 NaN/垃圾，
// 与 aqua_client_create_ex 的"未置位字段任意"契约逐字一致。
inline MsPayloadCheck parse_ms_payload(const double* values, std::size_t count,
    aqua_client_ms_config_t& out) noexcept
{
    if (values == nullptr || count != kMsPayloadSize) {
        return MsPayloadCheck::WrongLength;
    }
    // version 是 double：只接受精确的 ABI 版本值；NaN 在上面的比较里自然为 false。
    if (values[0] != static_cast<double>(AQUA_CAPI_ABI_VERSION)) {
        return MsPayloadCheck::UnsupportedVersion;
    }
    // present 必须是 [0, AQUA_MS_ALL] 内的整数值。先挡 NaN/负数/超范围，
    // 再判小数——直接 static_cast<uint32_t>(NaN) 是 UB。
    const double present_value = values[1];
    if (!std::isfinite(present_value) || present_value < 0.0
        || present_value > static_cast<double>(AQUA_MS_ALL)) {
        return MsPayloadCheck::InvalidPresent;
    }
    const auto present = static_cast<std::uint32_t>(present_value);
    if (static_cast<double>(present) != present_value) {
        return MsPayloadCheck::InvalidPresent;
    }

    aqua_client_ms_config_t config { };
    config.struct_size = static_cast<std::uint32_t>(sizeof(aqua_client_ms_config_t));
    config.abi_version = AQUA_CAPI_ABI_VERSION;
    config.present = present;
    config.reserved = 0; // 无位图变化的未来标志保留位，必须 0
    if ((present & AQUA_MS_CAPACITY) != 0) {
        config.playout_capacity_ms = values[2];
    }
    if ((present & AQUA_MS_STARTUP_TARGET) != 0) {
        config.playout_startup_target_ms = values[3];
    }
    if ((present & AQUA_MS_FIXED_TARGET) != 0) {
        config.playout_fixed_target_ms = values[4];
    }
    if ((present & AQUA_MS_FLOOR_TARGET) != 0) {
        config.playout_floor_target_ms = values[5];
    }
    if ((present & AQUA_MS_STALL_PEAK_CAP) != 0) {
        config.playout_stall_peak_cap_ms = values[6];
    }
    if ((present & AQUA_MS_STALL_DECAY) != 0) {
        config.estimator_stall_peak_decay_ms_per_sec = values[7];
    }
    if ((present & AQUA_MS_STALL_THRESHOLD) != 0) {
        config.estimator_stall_threshold_ms = values[8];
    }
    out = config;
    return MsPayloadCheck::Ok;
}

} // namespace aqua::capi::detail

#endif // AQUA_CAPI_JNI_CONFIG_H
