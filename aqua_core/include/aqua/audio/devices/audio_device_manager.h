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
};

// 工厂：创建当前平台的设备管理器（如 WASAPI）。该平台尚未实现时返回 nullptr。
std::unique_ptr<AudioDeviceManager> create_device_manager();

} // namespace aqua::audio

#endif // AQUA_AUDIO_DEVICES_AUDIO_DEVICE_MANAGER_H
