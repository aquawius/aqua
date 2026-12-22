#include "aqua/audio/capture/audio_capture.h"

#include "aqua/logger/logger.h"

#ifdef _WIN32
#include "audio/capture/wasapi/wasapi_audio_capture.h"
#elif defined(__linux__) && !defined(__ANDROID__)
#include "audio/capture/pipewire/pipewire_audio_capture.h"
#endif

namespace aqua::audio {

std::unique_ptr<AudioCapture> create_capture(AudioDeviceManager& device_manager)
{
#ifdef _WIN32
    log_debug("event=capture.backend_selected backend=wasapi");
    return std::make_unique<wasapi::WasapiAudioCapture>(device_manager);
#elif defined(__linux__) && !defined(__ANDROID__)
    log_debug("event=capture.backend_selected backend=pipewire");
    return std::make_unique<pipewire::PipeWireAudioCapture>(device_manager);
#else
    static_cast<void>(device_manager);
    log_debug("event=capture.backend_unavailable");
    // macOS / Android 后端尚未实现.
    return nullptr;
#endif
}

} // namespace aqua::audio
