#ifndef AQUA_AUDIO_DEVICES_WASAPI_WASAPI_DEVICE_MANAGER_H
#define AQUA_AUDIO_DEVICES_WASAPI_WASAPI_DEVICE_MANAGER_H

#include "aqua/audio/devices/audio_device_manager.h"

namespace aqua::audio::wasapi {

class WasapiAudioDeviceManager final : public AudioDeviceManager {
public:
    WasapiAudioDeviceManager();
    ~WasapiAudioDeviceManager() override = default;

    [[nodiscard]] std::vector<AudioDevice>
    enumerate(AudioDeviceDirection direction) const override;

    [[nodiscard]] std::optional<AudioDevice>
    default_device(AudioDeviceDirection direction) const override;

    [[nodiscard]] std::expected<AudioFormat, AudioError>
    default_format(AudioDeviceDirection direction,
        const std::optional<AudioDeviceId>& requested) const override;

    [[nodiscard]] std::expected<AudioDevice, AudioError>
    resolve(AudioDeviceDirection direction,
        const std::optional<AudioDeviceId>& requested) const override;

    [[nodiscard]] std::expected<std::vector<AudioDevice>, AudioError>
    enumerate_checked(AudioDeviceDirection direction) const override;

    // 严格原生格式查询：复用 resolve() 解析设备，激活 IAudioClient 后调用
    // IsFormatSupported(AUDCLNT_SHAREMODE_SHARED, ...)。仅 S_OK 返回 true；
    // S_FALSE（引擎可重采样）与 AUDCLNT_E_UNSUPPORTED_FORMAT 返回 false；
    // 方向/格式非法、设备不存在或 COM/激活失败按 AudioError 返回。
    // 注意：device_id 必须是具体 endpoint id，空 id 不会回退到默认设备。
    [[nodiscard]] std::expected<bool, AudioError>
    supports_format(AudioDeviceDirection direction,
        const AudioDeviceId& device_id,
        const AudioFormat& format) const override;
};

} // namespace aqua::audio::wasapi

#endif // AQUA_AUDIO_DEVICES_WASAPI_WASAPI_DEVICE_MANAGER_H
