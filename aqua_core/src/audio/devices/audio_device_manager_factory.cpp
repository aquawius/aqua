#include "aqua/audio/devices/audio_device_manager.h"

#include "aqua/logger/logger.h"

#ifdef _WIN32
#include "audio/devices/wasapi/wasapi_device_manager.h"
#elif defined(__ANDROID__)
#include "audio/devices/aaudio/aaudio_device_manager.h"
#elif defined(__linux__)
#include "audio/devices/pipewire/pipewire_device_manager.h"
#endif

namespace aqua::audio {

std::unique_ptr<AudioDeviceManager> create_device_manager()
{
#ifdef _WIN32
    log_debug("event=device.backend_selected backend=wasapi");
    return std::make_unique<wasapi::WasapiAudioDeviceManager>();
#elif defined(__ANDROID__)
    log_debug("event=device.backend_selected backend=aaudio");
    return std::make_unique<aaudio::AAudioAudioDeviceManager>();
#elif defined(__linux__)
    log_debug("event=device.backend_selected backend=pipewire");
    return std::make_unique<pipewire::PipeWireAudioDeviceManager>();
#else
    log_debug("event=device.backend_unavailable");
    // Linux（PipeWire/ALSA）与 macOS（CoreAudio）后端尚未实现。
    return nullptr;
#endif
}

} // namespace aqua::audio
