#ifndef AQUA_AUDIO_DEVICES_PIPEWIRE_PIPEWIRE_DEVICE_MANAGER_H
#define AQUA_AUDIO_DEVICES_PIPEWIRE_PIPEWIRE_DEVICE_MANAGER_H
#include "aqua/audio/devices/audio_device_manager.h"
namespace aqua::audio::pipewire {
class PipeWireAudioDeviceManager final : public AudioDeviceManager {
public:
    [[nodiscard]] std::vector<AudioDevice> enumerate(AudioDeviceDirection direction) const override;
    [[nodiscard]] std::optional<AudioDevice> default_device(AudioDeviceDirection direction) const override;
    [[nodiscard]] std::expected<AudioFormat, AudioError> default_format(
        AudioDeviceDirection direction, const std::optional<AudioDeviceId>& requested) const override;
    // Strict-native check against the node's advertised SPA_PARAM_EnumFormat.
    // Returns false when the format is not advertised; returns true when the
    // node did not expose parseable format capabilities. A failed PipeWire
    // query is returned as an error rather than being misreported as an
    // unsupported format. Overrides AudioDeviceManager::supports_format.
    [[nodiscard]] std::expected<bool, AudioError> supports_format(
        AudioDeviceDirection direction, const AudioDeviceId& device_id,
        const AudioFormat& format) const override;
    [[nodiscard]] std::expected<AudioDevice, AudioError> resolve(
        AudioDeviceDirection direction, const std::optional<AudioDeviceId>& requested) const override;
    [[nodiscard]] std::expected<std::vector<AudioDevice>, AudioError>
    enumerate_checked(AudioDeviceDirection direction) const override;
};
}
#endif
