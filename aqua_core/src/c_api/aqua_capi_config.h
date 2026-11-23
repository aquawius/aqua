#ifndef AQUA_CAPI_CONFIG_H
#define AQUA_CAPI_CONFIG_H

// C API 配置装配的**纯函数**（不构造 runtime、不写日志）：aqua_capi.cpp 的
// create/create_ex 与 host 契约测试共用同一份实现。
//
// 为什么单独抽出来：C API 测试要证明 v2 的七个毫秒旋钮确实落到
// ClientRuntimeConfig 的对应字段。只经 create_ex + start() 观察不到映射
// ——start 失败对任何配置都返回同一个错误码；测试必须直接读装配结果，而且
// 被测实现必须就是生产路径那一份，不能是测试里复制的一份映射。
//
// 本头不是安装头，也不是 ABI；只在 src/c_api 内使用。

#include "aqua/c_api/aqua_capi.h"
#include "aqua/audio/devices/audio_route.h"
#include "aqua/audio/playback/playout/playout_config.h"
#include "aqua/runtime/client_runtime_config.h"

#include <chrono>
#include <cmath>
#include <cstdint>

namespace aqua::capi::detail {

// v2 结构体的**封装合法性**（不是数值合法性）：struct_size/abi_version/
// reserved/present 位图。数值的 finite/range 由 Core 的
// validate_client_playout_config 在 start() 前统一拒绝，C API 不复制第二套规则。
enum class MsConfigCheck {
    Ok,
    StructTooSmall,
    AbiVersionMismatch,
    ReservedNotZero,
    UnknownPresentBits,
};

inline constexpr const char* ms_config_check_name(MsConfigCheck check) noexcept
{
    switch (check) {
    case MsConfigCheck::Ok:
        return "ok";
    case MsConfigCheck::StructTooSmall:
        return "struct_size";
    case MsConfigCheck::AbiVersionMismatch:
        return "abi_version";
    case MsConfigCheck::ReservedNotZero:
        return "reserved";
    case MsConfigCheck::UnknownPresentBits:
        return "unknown_present_bits";
    }
    return "unknown";
}

inline MsConfigCheck check_ms_config(const aqua_client_ms_config_t& ms) noexcept
{
    // struct_size 是调用方编译期看到的尺寸。小于本库当前结构体表示后续字段
    // 不可安全读取；不能把缺失字段当成 0（那会静默改变语义），必须拒绝。
    // 更大表示调用方来自更新的头：允许，本库只读自己认识的字段。
    if (ms.struct_size < sizeof(aqua_client_ms_config_t)) {
        return MsConfigCheck::StructTooSmall;
    }
    if (ms.abi_version != AQUA_CAPI_ABI_VERSION) {
        return MsConfigCheck::AbiVersionMismatch;
    }
    if (ms.reserved != 0) {
        return MsConfigCheck::ReservedNotZero;
    }
    if ((ms.present & ~static_cast<uint32_t>(AQUA_MS_ALL)) != 0) {
        return MsConfigCheck::UnknownPresentBits;
    }
    return MsConfigCheck::Ok;
}

// v1 create 的完整装配（行为冻结）。create() 与 create_ex(ms = NULL) 共用本函数：
// 旧入口的映射只允许存在这一份实现。
inline aqua::runtime::ClientRuntimeConfig legacy_runtime_config(
    const aqua_client_config_t& config)
{
    aqua::runtime::ClientRuntimeConfig cfg;
    cfg.rpc_ip = config.rpc_ip;
    cfg.rpc_port = config.rpc_port != 0 ? config.rpc_port : aqua::config::DEFAULT_TCP_PORT;
    if (config.client_name != nullptr && config.client_name[0] != '\0') {
        cfg.client_name = config.client_name;
    }
    if (config.jb_capacity_slots != 0) {
        cfg.playout_capacity_slots = config.jb_capacity_slots;
    }
    if (config.heartbeat_handshake_interval_ms != 0) {
        cfg.heartbeat_handshake_interval = std::chrono::milliseconds(config.heartbeat_handshake_interval_ms);
    }
    if (config.playback_frames_per_buffer != 0) {
        cfg.playback.frames_per_buffer = config.playback_frames_per_buffer;
    } else {
        // 0 = backend 自行决定（aqua_capi.h 契约）：显式透传 0，而不是保留 480
        // 默认，否则 AAudio 永远收到显式 480 容量（"不显式设置"设计被架空）。
        cfg.playback.frames_per_buffer = 0;
    }
    if (config.udp_force_port != 0) {
        cfg.udp_force_port = config.udp_force_port;
    }
    cfg.playback.low_latency = config.playback_low_latency != 0;
    cfg.playback_prefer_current = config.playback_prefer_current != 0;
    // 起步目标播放设备（初始化首流前选定）：非空字符串 = Application 权威；
    // 空 = 跟随系统。
    if (config.playback_device_id != nullptr && config.playback_device_id[0] != '\0') {
        cfg.playback.route = aqua::audio::AudioRoute::pin(
            aqua::audio::AudioDeviceId(config.playback_device_id));
    } else {
        cfg.playback.route = aqua::audio::AudioRoute::follow_system();
    }
    // 0 = 自适应开（默认）；非 0 = 历史固定 4 槽 target（C ABI 语义冻结，
    // **不映射**到毫秒口径 playout_fixed_target_ms）。
    cfg.playout_adaptive_target = config.jb_fixed_target == 0;
    // 0 = 掩盖总开关开（默认）；非 0 = 关闭（PCM 与 Opus PLC 都跳过，缺帧静音 v1 行为）。
    cfg.playout_concealment = config.jb_disable_concealment == 0;
    if (config.jb_min_target_slots != 0) {
        cfg.playout_startup_target_slots = config.jb_min_target_slots;
    }
    // 现场调优旋钮：zero-init 惯例——0 / 负值 / 非有限 = core 默认值。
    if (config.jb_stall_peak_cap_slots > 0.0 && std::isfinite(config.jb_stall_peak_cap_slots)) {
        cfg.playout_stall_peak_cap_slots = config.jb_stall_peak_cap_slots;
    }
    if (config.jb_stall_peak_decay_ms_per_sec > 0.0
        && std::isfinite(config.jb_stall_peak_decay_ms_per_sec)) {
        cfg.estimator_stall_peak_decay_ms_per_sec = config.jb_stall_peak_decay_ms_per_sec;
    }
    if (config.jb_stall_threshold_packets > 0.0
        && std::isfinite(config.jb_stall_threshold_packets)) {
        cfg.estimator_stall_threshold_packets = config.jb_stall_threshold_packets;
    }
    return cfg;
}

// 在 v1 装配结果上叠加 present 置位的 v2 毫秒旋钮。只读置位字段；未置位的
// 值字段任意（包括未初始化垃圾）都不会被读。
//
// 与 legacy 的优先级冲突必须在这里一次性处理干净：
//   - core 的 *_slots 覆盖优先于 *_ms（playout_capacity_slots / startup_slots），
//     所以 ms 置位时要显式清掉对应 slots，否则 legacy 槽值会压住新毫秒值；
//   - stall cap 的 ms 字段 <0 时会回退旧槽字段，ms 置位时必须把旧槽清成 -1，
//     否则显式 0（关闭）会被 legacy 重新解释；
//   - stall 门的 ms 字段 <0（auto）时会回退旧包周期字段，ms 置位时把旧包周期
//     恢复默认 5.0，保证"ms 置位即胜出"（负数也按 auto 处理，不再吃 legacy）。
inline void apply_ms_config(const aqua_client_ms_config_t& ms,
    aqua::runtime::ClientRuntimeConfig& cfg)
{
    if ((ms.present & AQUA_MS_CAPACITY) != 0) {
        cfg.playout_capacity_ms = ms.playout_capacity_ms;
        cfg.playout_capacity_slots = 0;
    }
    if ((ms.present & AQUA_MS_STARTUP_TARGET) != 0) {
        cfg.playout_startup_target_ms = ms.playout_startup_target_ms;
        cfg.playout_startup_target_slots = 0;
    }
    if ((ms.present & AQUA_MS_FIXED_TARGET) != 0) {
        cfg.playout_fixed_target_ms = ms.playout_fixed_target_ms;
        // >0 = 毫秒固定模式（关闭自适应）；0 = 自适应并压掉旧布尔
        // （负值也先按自适应映射，随后由 Core 的 finite/>=0 校验拒绝）。
        cfg.playout_adaptive_target = !(ms.playout_fixed_target_ms > 0.0);
    }
    if ((ms.present & AQUA_MS_FLOOR_TARGET) != 0) {
        cfg.playout_floor_target_ms = ms.playout_floor_target_ms;
    }
    if ((ms.present & AQUA_MS_STALL_PEAK_CAP) != 0) {
        cfg.playout_stall_peak_cap_ms = ms.playout_stall_peak_cap_ms;
        cfg.playout_stall_peak_cap_slots = -1.0;
    }
    if ((ms.present & AQUA_MS_STALL_DECAY) != 0) {
        cfg.estimator_stall_peak_decay_ms_per_sec = ms.estimator_stall_peak_decay_ms_per_sec;
    }
    if ((ms.present & AQUA_MS_STALL_THRESHOLD) != 0) {
        cfg.estimator_stall_threshold_ms = ms.estimator_stall_threshold_ms;
        cfg.estimator_stall_threshold_packets
            = aqua::config::ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS;
    }
}

inline aqua::runtime::ClientRuntimeConfig build_runtime_config(
    const aqua_client_config_t& config, const aqua_client_ms_config_t* ms)
{
    auto cfg = legacy_runtime_config(config);
    if (ms != nullptr) {
        apply_ms_config(*ms, cfg);
    }
    return cfg;
}

} // namespace aqua::capi::detail

#endif // AQUA_CAPI_CONFIG_H
