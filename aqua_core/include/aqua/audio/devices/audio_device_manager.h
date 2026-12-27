#ifndef AQUA_AUDIO_DEVICES_AUDIO_DEVICE_MANAGER_H
#define AQUA_AUDIO_DEVICES_AUDIO_DEVICE_MANAGER_H

// 设备系统入口：枚举 / 默认设备 / 按 ID 解析设备选择。
// requested == nullopt 表示“由当前平台选择默认设备”。
// 本类不持有音频流，不触碰 AudioCapture/AudioPlayback 的实时线程。

#include "aqua/audio/audio_error.h"
#include "aqua/audio/audio_format.h"
#include "aqua/audio/devices/audio_device.h"

#include <expected>
#include <memory>
#include <optional>
#include <vector>

namespace aqua::audio {

class AudioDeviceManager {
public:
    virtual ~AudioDeviceManager() = default;

    [[nodiscard]] virtual std::vector<AudioDevice>
    enumerate(AudioDeviceDirection direction) const = 0;

    [[nodiscard]] virtual std::optional<AudioDevice>
    default_device(AudioDeviceDirection direction) const = 0;

    // 查询指定 device（或该方向系统默认 device）的 backend shared-mode 默认音频格式。
    // 该查询不启动音频流；server runtime 用它在创建 packetizer/queue 前确定默认 AudioFormat。
    [[nodiscard]] virtual std::expected<AudioFormat, AudioError>
    default_format(AudioDeviceDirection direction,
        const std::optional<AudioDeviceId>& requested) const = 0;

    // 将“设备选择请求”解析成当前平台的具体设备。
    // requested == nullopt -> 平台默认设备；有值 -> 指定设备。
    // 返回的设备方向必须与 direction 一致。
    // 这是启动路径，因此用 expected 区分 DeviceNotFound / BackendFailed 等失败原因。
    [[nodiscard]] virtual std::expected<AudioDevice, AudioError>
    resolve(AudioDeviceDirection direction,
        const std::optional<AudioDeviceId>& requested) const = 0;

    // 控制面枚举入口：成功时即使设备数为零也表示“有效空集”；失败返回
    // AudioError，调用方不得把它解释为设备全部消失。默认实现兼容只提供
    // enumerate() 的平台；WASAPI 必须 override，以保留 COM/EnumAudioEndpoints
    // 的失败信息。该虚函数故意追加在既有虚函数之后，避免改变已有 vtable 槽位。
    [[nodiscard]] virtual std::expected<std::vector<AudioDevice>, AudioError>
    enumerate_checked(AudioDeviceDirection direction) const
    {
        return enumerate(direction);
    }

    // 跨后端格式能力查询：后端能否在 direction 方向、对指定 device 以“精确请求
    // 格式”启动一条流（严格原生格式，不依赖系统/引擎的隐式重采样或声道转换）。
    // 返回值语义必须严格区分：
    //   - true：后端能以该精确格式（encoding + channels + sample_rate 完全相等）
    //     原生启动流；
    //   - false：后端明确答复不支持该格式（例如 WASAPI 共享模式 IsFormatSupported
    //     返回 S_FALSE——引擎可重采样但非原生——也归为 false）；
    //   - 错误：查询本身无法完成（DeviceNotFound / BackendFailed / InvalidArgument /
    //     NotSupported 等）。调用方必须区分错误与 false，不得把查询失败当成
    //     “不支持”而静默换设备或静默降级。
    // 设备解析/校验沿用 resolve(direction, device_id) 的映射：device_id 为空或
    // 未知时返回对应的 InvalidArgument / DeviceNotFound，不会隐式回退到默认设备。
    // 默认实现返回 NotSupported，表示该后端没有能力查询（如 AAudio）；调用方应把
    // NotSupported 当作“未知/查询不可用”，不要当成 false；其它错误按查询失败传播。
    // 该虚函数故意追加在既有虚函数之后，避免改变已有 vtable 槽位。
    [[nodiscard]] virtual std::expected<bool, AudioError> supports_format(
        AudioDeviceDirection direction, const AudioDeviceId& device_id,
        const AudioFormat& format) const
    {
        (void)direction;
        (void)device_id;
        (void)format;
        return std::unexpected(AudioError::NotSupported);
    }
};

// 工厂：创建当前平台的设备管理器（如 WASAPI）。该平台尚未实现时返回 nullptr。
std::unique_ptr<AudioDeviceManager> create_device_manager();

} // namespace aqua::audio

#endif // AQUA_AUDIO_DEVICES_AUDIO_DEVICE_MANAGER_H
