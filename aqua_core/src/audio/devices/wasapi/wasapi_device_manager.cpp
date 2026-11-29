#include "audio/devices/wasapi/wasapi_device_manager.h"
#include "aqua/logger/logger.h"
#include "audio/public/wasapi/wasapi_audio_format.h"
#include "audio/public/wasapi/wasapi_com.h"
#include "audio/public/wasapi/wasapi_string.h"

// clang-format off: SDK 头顺序是 load-bearing（mmdeviceapi.h 必须先于
// functiondiscoverykeys_devpkey.h，否则 DEFINE_PROPERTYKEY 不可见），禁止排序。
// 注意包含顺序：functiondiscoverykeys_devpkey.h 在本 SDK（10.0.26100）中不自带
// DEFINE_PROPERTYKEY（其内部 #include <devpropdef.h> 被注释掉），该宏由
// mmdeviceapi.h（经 propsys.h -> propkeydef.h）提供并重新定义，因此必须先包含
// mmdeviceapi.h 再包含 functiondiscoverykeys_devpkey.h。
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <functiondiscoverykeys_devpkey.h>
// clang-format on

#include <propidl.h>
#include <propsys.h>
#include <windows.h>

#include <algorithm>
#include <cwchar>
#include <memory>
#include <string>
#include <vector>

namespace aqua::audio::wasapi {
namespace {

    [[nodiscard]] ComPtr<IMMDeviceEnumerator> create_enumerator() noexcept
    {
        IMMDeviceEnumerator* raw = nullptr;
        const HRESULT hr = ::CoCreateInstance(
            __uuidof(MMDeviceEnumerator),
            nullptr,
            CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator),
            reinterpret_cast<void**>(&raw));

        if (FAILED(hr)) {
            return { };
        }
        return ComPtr<IMMDeviceEnumerator>(raw);
    }

    [[nodiscard]] EDataFlow to_data_flow(AudioDeviceDirection direction) noexcept
    {
        switch (direction) {
        case AudioDeviceDirection::INPUT:
            return eCapture;
        case AudioDeviceDirection::OUTPUT:
            return eRender;
        case AudioDeviceDirection::NONE:
            break;
        }
        return EDataFlow(-1);
    }

    [[nodiscard]] AudioDeviceDirection from_data_flow(EDataFlow flow) noexcept
    {
        switch (flow) {
        case eCapture:
            return AudioDeviceDirection::INPUT;
        case eRender:
            return AudioDeviceDirection::OUTPUT;
        case eAll:
            break;
        }
        return AudioDeviceDirection::NONE;
    }

    // RAII 持有 COM 任务内存：utf8_from_wide 构造 std::string 可能抛 bad_alloc，
    // 裸 CoTaskMemFree 会被跳过。函数**不再标 noexcept**——分配失败应沿
    // enumerate()（非 noexcept）正常传播，而不是 terminate。
    [[nodiscard]] std::string device_id(IMMDevice& device)
    {
        LPWSTR raw_id = nullptr;
        const HRESULT hr = device.GetId(&raw_id);
        if (FAILED(hr) || raw_id == nullptr) {
            return { };
        }

        const CoTaskPtr<WCHAR> owned_id(raw_id);
        return utf8_from_wide(owned_id.get());
    }

    [[nodiscard]] std::string default_endpoint_id(
        IMMDeviceEnumerator& enumerator,
        EDataFlow flow) noexcept
    {
        IMMDevice* raw_device = nullptr;
        const HRESULT hr = enumerator.GetDefaultAudioEndpoint(flow, eConsole, &raw_device);
        if (FAILED(hr) || raw_device == nullptr) {
            return { };
        }
        ComPtr<IMMDevice> device(raw_device);
        // device_id() 非 noexcept（utf8_from_wide 可抛 bad_alloc）：noexcept 边界内必须兜住，
        // 否则异常逃逸即 terminate。
        try {
            return device_id(*device);
        } catch (...) {
            return { };
        }
    }

    // PROPVARIANT 的 RAII：pwszVal / bstrVal 指向 COM 分配内存，PropVariantClear
    // 必须在所有路径执行——包括中途抛异常的路径（原写法在异常时跳过 Clear）。
    class PropVariantGuard final {
    public:
        PropVariantGuard() noexcept { ::PropVariantInit(&value_); }
        ~PropVariantGuard() { (void)::PropVariantClear(&value_); }

        PropVariantGuard(const PropVariantGuard&) = delete;
        PropVariantGuard& operator=(const PropVariantGuard&) = delete;

        [[nodiscard]] PROPVARIANT* address() noexcept { return &value_; }
        [[nodiscard]] const PROPVARIANT& get() const noexcept { return value_; }

    private:
        PROPVARIANT value_;
    };

    [[nodiscard]] std::string friendly_name(IMMDevice& device)
    {
        IPropertyStore* raw_store = nullptr;
        const HRESULT open_hr = device.OpenPropertyStore(STGM_READ, &raw_store);
        if (FAILED(open_hr) || raw_store == nullptr) {
            return { };
        }
        ComPtr<IPropertyStore> store(raw_store);

        PropVariantGuard value;
        const HRESULT get_hr = store->GetValue(PKEY_Device_FriendlyName, value.address());
        if (FAILED(get_hr)) {
            return { };
        }

        const auto& v = value.get();
        if (v.vt == VT_LPWSTR && v.pwszVal != nullptr) {
            return utf8_from_wide(v.pwszVal);
        }
        if (v.vt == VT_BSTR && v.bstrVal != nullptr) {
            return utf8_from_wide(v.bstrVal);
        }
        return { };
    }

    [[nodiscard]] bool is_active(IMMDevice& device) noexcept
    {
        DWORD state = DEVICE_STATE_DISABLED;
        return SUCCEEDED(device.GetState(&state)) && state == DEVICE_STATE_ACTIVE;
    }

    [[nodiscard]] std::optional<AudioDevice> describe_device(
        IMMDevice& device,
        AudioDeviceDirection expected_direction,
        bool is_default)
    {
        if (!is_active(device)) {
            return std::nullopt;
        }

        std::string id = device_id(device);
        if (id.empty()) {
            return std::nullopt;
        }

        std::string name = friendly_name(device);
        if (name.empty()) {
            name = id;
        }

        AudioDevice result;
        result.id = AudioDeviceId(std::move(id));
        result.name = std::move(name);
        result.direction = expected_direction;
        result.is_default = is_default;
        return result;
    }

    [[nodiscard]] std::optional<AudioDevice> describe_device_with_query(
        IMMDevice& device,
        bool is_default)
    {
        IMMEndpoint* endpoint = nullptr;
        const HRESULT hr = device.QueryInterface(__uuidof(IMMEndpoint), reinterpret_cast<void**>(&endpoint));
        if (FAILED(hr) || endpoint == nullptr) {
            return std::nullopt;
        }
        ComPtr<IMMEndpoint> endpoint_ptr(endpoint);

        EDataFlow flow = eAll;
        if (FAILED(endpoint_ptr->GetDataFlow(&flow))) {
            return std::nullopt;
        }

        const AudioDeviceDirection direction = from_data_flow(flow);
        if (direction == AudioDeviceDirection::NONE) {
            return std::nullopt;
        }

        return describe_device(device, direction, is_default);
    }

    [[nodiscard]] AudioError error_from_hresult(HRESULT hr) noexcept
    {
        if (hr == E_INVALIDARG) {
            return AudioError::InvalidArgument;
        }

        if (hr == E_ACCESSDENIED || hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED)) {
            return AudioError::PermissionDenied;
        }

        if (hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND)) {
            return AudioError::DeviceNotFound;
        }

        return AudioError::BackendFailed;
    }

} // namespace

WasapiAudioDeviceManager::WasapiAudioDeviceManager()
{
    log_debug("event=device.manager_created backend=wasapi");
}

std::vector<AudioDevice>
WasapiAudioDeviceManager::enumerate(AudioDeviceDirection direction) const
{
    // 兼容既有展示/CLI 调用。控制面必须使用 enumerate_checked()，否则无法
    // 区分“枚举失败”与“成功但零设备”。
    auto result = enumerate_checked(direction);
    if (!result) {
        return { };
    }
    return std::move(*result);
}

std::expected<std::vector<AudioDevice>, AudioError>
WasapiAudioDeviceManager::enumerate_checked(AudioDeviceDirection direction) const
{
    std::vector<AudioDevice> devices;
    const EDataFlow flow = to_data_flow(direction);
    if (flow != eCapture && flow != eRender) {
        log_debug_fmt("event=device.enumerate_ignored backend=wasapi reason=invalid_direction direction={}", static_cast<int>(direction));
        return std::unexpected(AudioError::InvalidArgument);
    }

    const ScopedComInitialization com;
    if (!com.usable()) {
        log_debug("event=device.enumerate_failed backend=wasapi reason=com_unavailable");
        return std::unexpected(AudioError::BackendFailed);
    }

    auto enumerator = create_enumerator();
    if (!enumerator) {
        log_debug("event=device.enumerate_failed backend=wasapi reason=enumerator_create");
        return std::unexpected(AudioError::BackendFailed);
    }

    IMMDeviceCollection* raw_collection = nullptr;
    const HRESULT collection_hr = enumerator->EnumAudioEndpoints(
        flow,
        DEVICE_STATE_ACTIVE,
        &raw_collection);
    if (FAILED(collection_hr) || raw_collection == nullptr) {
        log_debug_fmt("event=device.enumerate_failed backend=wasapi reason=enum_endpoints err=0x{:08X}", static_cast<unsigned>(collection_hr));
        return std::unexpected(FAILED(collection_hr)
                ? error_from_hresult(collection_hr)
                : AudioError::BackendFailed);
    }
    ComPtr<IMMDeviceCollection> collection(raw_collection);

    UINT count = 0;
    const HRESULT count_hr = collection->GetCount(&count);
    if (FAILED(count_hr)) {
        log_debug_fmt("event=device.enumerate_failed backend=wasapi reason=collection_count err=0x{:08X}", static_cast<unsigned>(count_hr));
        return std::unexpected(error_from_hresult(count_hr));
    }

    devices.reserve(count);
    for (UINT index = 0; index < count; ++index) {
        IMMDevice* raw_device = nullptr;
        const HRESULT item_hr = collection->Item(index, &raw_device);
        if (FAILED(item_hr) || raw_device == nullptr) {
            log_debug_fmt("event=device.enumerate_failed backend=wasapi reason=collection_item index={} err=0x{:08X}",
                index, static_cast<unsigned>(item_hr));
            return std::unexpected(FAILED(item_hr)
                    ? error_from_hresult(item_hr)
                    : AudioError::BackendFailed);
        }
        ComPtr<IMMDevice> device(raw_device);

        DWORD device_state = DEVICE_STATE_DISABLED;
        const HRESULT state_hr = device->GetState(&device_state);
        if (FAILED(state_hr)) {
            log_debug_fmt("event=device.enumerate_failed backend=wasapi reason=device_state index={} err=0x{:08X}",
                index, static_cast<unsigned>(state_hr));
            return std::unexpected(error_from_hresult(state_hr));
        }
        if (device_state != DEVICE_STATE_ACTIVE) {
            continue;
        }
        auto id = device_id(*device);
        if (id.empty()) {
            log_debug_fmt("event=device.enumerate_failed backend=wasapi reason=device_id index={}", index);
            return std::unexpected(AudioError::BackendFailed);
        }
        auto name = friendly_name(*device);
        if (name.empty()) {
            name = id;
        }
        devices.push_back(AudioDevice { AudioDeviceId(std::move(id)), std::move(name), direction, false });
    }

    // 只需要默认端点的 id 来标记 is_default。这里刻意用轻量助手而不是
    // default_device(direction)：后者会重做一次 ScopedComInitialization +
    // create_enumerator + OpenPropertyStore + GetValue，而结果只用到 .id。
    // enumerate_checked() 是 DeviceSetPoller 每 500ms 的热路径，那份重复
    // 开销纯属浪费。
    const auto default_id = default_endpoint_id(*enumerator, flow);
    if (!default_id.empty()) {
        if (const auto it = std::ranges::find(devices, AudioDeviceId(default_id), &AudioDevice::id);
            it != devices.end()) {
            it->is_default = true;
        }
    }

    // 成功路径走 trace（与下面 default_device 的成功路径同级）：enumerate_checked
    // 是 DeviceSetPoller 每 500ms 的热路径，逐设备打在 debug 会把 debug 日志刷成
    // 设备清单，挤掉真正要看的 diagnostics。失败路径仍是 debug（见上）。
    for (const auto& device : devices) {
        log_trace_fmt("event=device.enumerated backend=wasapi direction={} id=\"{}\" name=\"{}\" default={}",
            static_cast<int>(device.direction), aqua::log_quote(device.id.value()), aqua::log_quote(device.name), device.is_default);
    }
    log_trace_fmt("event=device.enumerate_completed backend=wasapi direction={} count={}",
        static_cast<int>(direction), devices.size());
    return devices;
}

std::optional<AudioDevice>
WasapiAudioDeviceManager::default_device(AudioDeviceDirection direction) const
{
    const EDataFlow flow = to_data_flow(direction);
    if (flow != eCapture && flow != eRender) {
        return std::nullopt;
    }

    const ScopedComInitialization com;
    if (!com.usable()) {
        log_debug("event=device.default_resolve_failed backend=wasapi reason=com_unavailable");
        return std::nullopt;
    }

    auto enumerator = create_enumerator();
    if (!enumerator) {
        log_debug("event=device.default_resolve_failed backend=wasapi reason=enumerator_create");
        return std::nullopt;
    }

    IMMDevice* raw_device = nullptr;
    const HRESULT hr = enumerator->GetDefaultAudioEndpoint(flow, eConsole, &raw_device);
    if (FAILED(hr) || raw_device == nullptr) {
        log_debug_fmt("event=device.default_resolve_failed backend=wasapi direction={} err=0x{:08X}", static_cast<int>(direction), static_cast<unsigned>(hr));
        return std::nullopt;
    }
    ComPtr<IMMDevice> device(raw_device);

    auto described = describe_device(*device, direction, true);
    if (described) {
        log_trace_fmt("event=device.default_resolved backend=wasapi direction={} id=\"{}\" name=\"{}\"",
            static_cast<int>(direction), aqua::log_quote(described->id.value()), aqua::log_quote(described->name));
    }
    return described;
}

std::expected<AudioDevice, AudioError>
WasapiAudioDeviceManager::resolve(
    AudioDeviceDirection direction,
    const std::optional<AudioDeviceId>& requested) const
{
    const EDataFlow flow = to_data_flow(direction);
    if (flow != eCapture && flow != eRender) {
        return std::unexpected(AudioError::InvalidArgument);
    }

    const ScopedComInitialization com;
    if (!com.usable()) {
        log_debug("event=device.resolve_failed backend=wasapi reason=com_unavailable");
        return std::unexpected(AudioError::BackendFailed);
    }

    auto enumerator = create_enumerator();
    if (!enumerator) {
        log_debug("event=device.resolve_failed backend=wasapi reason=enumerator_create");
        return std::unexpected(AudioError::BackendFailed);
    }

    if (!requested) {
        log_debug_fmt("event=device.resolve_default backend=wasapi direction={}", static_cast<int>(direction));
        IMMDevice* raw_device = nullptr;
        const HRESULT hr = enumerator->GetDefaultAudioEndpoint(flow, eConsole, &raw_device);
        if (FAILED(hr) || raw_device == nullptr) {
            return std::unexpected(error_from_hresult(hr));
        }
        ComPtr<IMMDevice> device(raw_device);

        auto described = describe_device(*device, direction, true);
        if (!described) {
            return std::unexpected(AudioError::DeviceNotFound);
        }
        log_debug_fmt("event=device.default_resolved backend=wasapi direction={} id=\"{}\" name=\"{}\"",
            static_cast<int>(direction), aqua::log_quote(described->id.value()), aqua::log_quote(described->name));
        return std::move(*described);
    }

    if (requested->empty()) {
        log_error("event=device.resolve_failed backend=wasapi reason=device_id_empty");
        return std::unexpected(AudioError::InvalidArgument);
    }

    const std::wstring wide_id = wide_from_utf8(requested->value());
    if (wide_id.empty()) {
        log_error("event=device.resolve_failed backend=wasapi reason=device_id_utf8");
        return std::unexpected(AudioError::InvalidArgument);
    }
    IMMDevice* raw_device = nullptr;
    const HRESULT get_hr = enumerator->GetDevice(wide_id.c_str(), &raw_device);
    if (FAILED(get_hr) || raw_device == nullptr) {
        log_debug_fmt("event=device.resolve_failed backend=wasapi reason=device_not_found err=0x{:08X}", static_cast<unsigned>(get_hr));
        // 非空但无法解析的 id 视为「设备未找到」，
        // 即使 GetDevice 会以 E_INVALIDARG 拒绝格式非法的字符串。
        return std::unexpected(AudioError::DeviceNotFound);
    }
    ComPtr<IMMDevice> device(raw_device);

    auto described = describe_device_with_query(*device, false);
    if (!described) {
        return std::unexpected(AudioError::DeviceNotFound);
    }

    if (described->direction != direction) {
        log_debug_fmt("event=device.resolve_failed backend=wasapi reason=direction_mismatch requested={} actual={}", static_cast<int>(direction), static_cast<int>(described->direction));
        return std::unexpected(AudioError::DeviceNotFound);
    }

    described->is_default = described->id.value() == default_endpoint_id(*enumerator, flow);
    log_debug_fmt("event=device.resolved backend=wasapi direction={} id=\"{}\" name=\"{}\" default={}",
        static_cast<int>(direction), aqua::log_quote(described->id.value()), aqua::log_quote(described->name), described->is_default);
    return std::move(*described);
}

std::expected<AudioFormat, AudioError>
WasapiAudioDeviceManager::default_format(
    AudioDeviceDirection direction,
    const std::optional<AudioDeviceId>& requested) const
{
    const auto resolved = resolve(direction, requested);
    if (!resolved) {
        return std::unexpected(resolved.error());
    }

    const ScopedComInitialization com;
    if (!com.usable()) {
        return std::unexpected(AudioError::BackendFailed);
    }
    auto enumerator = create_enumerator();
    if (!enumerator) {
        return std::unexpected(AudioError::BackendFailed);
    }
    const std::wstring wide_id = wide_from_utf8(resolved->id.value());
    if (wide_id.empty()) {
        return std::unexpected(AudioError::InvalidArgument);
    }
    IMMDevice* raw_device = nullptr;
    const HRESULT device_hr = enumerator->GetDevice(wide_id.c_str(), &raw_device);
    if (FAILED(device_hr) || raw_device == nullptr) {
        return std::unexpected(AudioError::DeviceNotFound);
    }
    ComPtr<IMMDevice> device(raw_device);

    IAudioClient* raw_client = nullptr;
    const HRESULT activate_hr = device->Activate(
        __uuidof(IAudioClient), CLSCTX_ALL, nullptr,
        reinterpret_cast<void**>(&raw_client));
    if (FAILED(activate_hr) || raw_client == nullptr) {
        return std::unexpected(error_from_hresult(activate_hr));
    }
    ComPtr<IAudioClient> client(raw_client);

    WAVEFORMATEX* raw_mix = nullptr;
    const HRESULT mix_hr = client->GetMixFormat(&raw_mix);
    if (FAILED(mix_hr) || raw_mix == nullptr) {
        return std::unexpected(error_from_hresult(mix_hr));
    }
    std::unique_ptr<WAVEFORMATEX, decltype(&::CoTaskMemFree)> mix(raw_mix, &::CoTaskMemFree);
    const auto format = wasapi::audio_format_from_wave_format(*mix);
    if (!format) {
        return std::unexpected(AudioError::FormatUnsupported);
    }
    log_debug_fmt("event=device.default_format backend=wasapi direction={} device=\"{}\" channels={} sample_rate_hz={} encoding={}",
        static_cast<int>(direction), aqua::log_quote(resolved->id.value()), format->channels,
        format->sample_rate, static_cast<int>(format->encoding));
    return *format;
}

} // namespace aqua::audio::wasapi
