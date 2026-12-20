#include "aqua/audio/playback/audio_playback.h"

#include "aqua/logger/logger.h"

#include "aqua/audio/devices/audio_device_manager.h"

#ifdef _WIN32
#include "audio/playback/wasapi/wasapi_audio_playback.h"
#elif defined(__ANDROID__)
#include "audio/playback/aaudio/aaudio_audio_playback.h"
#elif defined(__linux__)
#include "audio/playback/pipewire/pipewire_audio_playback.h"
#endif

namespace aqua::audio {

std::unique_ptr<AudioPlayback> create_playback(AudioDeviceManager& device_manager)
{
#ifdef _WIN32
    log_debug("event=playback.backend_selected backend=wasapi");
    return std::make_unique<wasapi::WasapiAudioPlayback>(device_manager);
#elif defined(__ANDROID__)
    log_debug("event=playback.backend_selected backend=aaudio");
    return std::make_unique<aaudio::AAudioAudioPlayback>(device_manager);
#elif defined(__linux__)
    log_debug("event=playback.backend_selected backend=pipewire");
    return std::make_unique<pipewire::PipeWireAudioPlayback>(device_manager);
#else
    static_cast<void>(device_manager);
    log_debug("event=playback.backend_unavailable");
    // Linux / macOS 后端尚未实现。
    return nullptr;
#endif
}

} // namespace aqua::audio
