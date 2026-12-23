#include "audio/devices/pipewire/pipewire_device_manager.h"

#include "audio/devices/pipewire/pipewire_common.h"
#include "audio/devices/pipewire/pipewire_format_caps.h"
#include "aqua/logger/logger.h"

#include <pipewire/extensions/metadata.h>
#include <pipewire/node.h>
#include <pipewire/pipewire.h>
#include <spa/param/param.h>
#include <spa/utils/dict.h>
#include <spa/utils/hook.h>
#include <spa/utils/json.h>

#include <algorithm>
#include <charconv>
#include <cerrno>
#include <cstdint>
#include <deque>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace aqua::audio::pipewire {
namespace {

struct NodeState {
    AudioDevice device;
    int priority = 0;
    PipeWireFormatCaps caps {};
    pw_node* proxy = nullptr;
    spa_hook hook {};
    bool hook_added = false;
};

struct DeviceSnapshot {
    AudioDevice device;
    int priority = 0;
    PipeWireFormatCaps caps;
};

class Query final {
public:
    explicit Query(bool query_formats) noexcept
        : query_formats_(query_formats)
    {
    }

    ~Query()
    {
        for (auto& node : nodes_) {
            if (node.hook_added) spa_hook_remove(&node.hook);
            if (node.proxy != nullptr) pw_proxy_destroy(reinterpret_cast<pw_proxy*>(node.proxy));
        }
        if (metadata_hook_added_) spa_hook_remove(&metadata_hook_);
        if (metadata_ != nullptr) pw_proxy_destroy(reinterpret_cast<pw_proxy*>(metadata_));
        if (registry_hook_added_) spa_hook_remove(&registry_hook_);
        if (registry_ != nullptr) pw_proxy_destroy(reinterpret_cast<pw_proxy*>(registry_));
        if (core_hook_added_) spa_hook_remove(&core_hook_);
        if (core_ != nullptr) pw_core_disconnect(core_);
        if (context_ != nullptr) pw_context_destroy(context_);
        if (timer_ != nullptr) pw_loop_destroy_source(pw_main_loop_get_loop(loop_), timer_);
        if (loop_ != nullptr) pw_main_loop_destroy(loop_);
    }

    bool run()
    {
        ensure_pipewire_initialized();
        loop_ = pw_main_loop_new(nullptr);
        if (loop_ == nullptr) return false;
        timer_ = pw_loop_add_timer(pw_main_loop_get_loop(loop_), on_timeout, this);
        timespec timeout { 3, 0 };
        if (timer_ == nullptr || pw_loop_update_timer(pw_main_loop_get_loop(loop_), timer_,
                &timeout, nullptr, false) < 0) return false;
        context_ = pw_context_new(pw_main_loop_get_loop(loop_), nullptr, 0);
        if (context_ == nullptr) return false;
        core_ = pw_context_connect(context_, nullptr, 0);
        if (core_ == nullptr) {
            permission_denied_ = errno == EACCES || errno == EPERM;
            return false;
        }

        static const pw_core_events core_events = [] {
            pw_core_events events {};
            events.version = PW_VERSION_CORE_EVENTS;
            events.done = on_done;
            events.error = on_error;
            return events;
        }();
        pw_core_add_listener(core_, &core_hook_, &core_events, this);
        core_hook_added_ = true;

        registry_ = pw_core_get_registry(core_, PW_VERSION_REGISTRY, 0);
        if (registry_ == nullptr) return false;
        static const pw_registry_events registry_events {
            .version = PW_VERSION_REGISTRY_EVENTS,
            .global = on_global,
            .global_remove = nullptr,
        };
        if (pw_registry_add_listener(registry_, &registry_hook_, &registry_events, this) < 0) {
            return false;
        }
        registry_hook_added_ = true;

        sync_seq_ = pw_core_sync(core_, PW_ID_CORE, 0);
        if (sync_seq_ < 0) return false;
        (void)pw_main_loop_run(loop_);
        return done_ && !failed_;
    }

    std::vector<DeviceSnapshot> devices(AudioDeviceDirection direction) const
    {
        std::vector<DeviceSnapshot> selected;
        for (const auto& node : nodes_) {
            if (node.device.direction == direction) {
                selected.push_back(DeviceSnapshot { .device = node.device,
                    .priority = node.priority, .caps = node.caps });
            }
        }
        if (!selected.empty()) {
            const bool default_seen = direction == AudioDeviceDirection::OUTPUT
                ? default_sink_seen_ : default_source_seen_;
            const auto& default_name = direction == AudioDeviceDirection::OUTPUT
                ? default_sink_ : default_source_;
            const auto configured = std::find_if(selected.begin(), selected.end(),
                [&](const auto& entry) { return entry.device.id.value() == default_name; });
            if (configured != selected.end()) {
                configured->device.is_default = true;
            } else if (!default_seen) {
                // Only invent a priority-based default when the session manager
                // exposed no default metadata at all. A configured default that
                // points at a missing node is an honest "no default" state.
                auto best = std::max_element(selected.begin(), selected.end(),
                    [](const DeviceSnapshot& a, const DeviceSnapshot& b) {
                        return a.priority < b.priority;
                    });
                best->device.is_default = true;
            }
        }
        return selected;
    }

    bool permission_denied() const noexcept { return permission_denied_; }

private:
    static void on_timeout(void* data, uint64_t)
    {
        auto& self = *static_cast<Query*>(data);
        self.failed_ = true;
        pw_main_loop_quit(self.loop_);
    }

    static void on_done(void* data, uint32_t id, int seq)
    {
        auto& self = *static_cast<Query*>(data);
        if (id != PW_ID_CORE || seq != self.sync_seq_) return;
        // The metadata binding is made while processing registry globals.
        // Wait for its initial properties as well as the registry snapshot.
        if (self.metadata_ != nullptr && !self.metadata_synced_) {
            self.metadata_synced_ = true;
            self.sync_seq_ = pw_core_sync(self.core_, PW_ID_CORE, 0);
            if (self.sync_seq_ >= 0) return;
            self.failed_ = true;
        }
        if (self.query_formats_ && !self.params_requested_ && !self.nodes_.empty()) {
            self.params_requested_ = true;
            bool requested = false;
            // Ask for every advertised EnumFormat object; nodes may expose
            // several alternative format profiles instead of one combined pod.
            constexpr std::uint32_t kMaxEnumFormatParams = 64;
            for (auto& node : self.nodes_) {
                if (node.proxy != nullptr
                    && pw_node_enum_params(node.proxy, 0, SPA_PARAM_EnumFormat, 0,
                           kMaxEnumFormatParams, nullptr) >= 0) {
                    requested = true;
                }
            }
            if (requested) {
                self.sync_seq_ = pw_core_sync(self.core_, PW_ID_CORE, 0);
                if (self.sync_seq_ >= 0) return;
                self.failed_ = true;
            }
        }
        self.done_ = true;
        pw_main_loop_quit(self.loop_);
    }

    static void on_node_param(void* data, int, uint32_t id, uint32_t index,
        uint32_t, const spa_pod* param)
    {
        if (id != SPA_PARAM_EnumFormat || param == nullptr) return;
        (void)index;
        auto& node = *static_cast<NodeState*>(data);
        try {
            merge_format_caps(node.caps, param);
        } catch (...) {
        }
    }

    static int on_metadata(void* data, uint32_t subject, const char* key,
        const char*, const char* value)
    {
        auto& self = *static_cast<Query*>(data);
        if (subject != 0 || key == nullptr) return 0;
        const std::string_view name(key);
        if (name != "default.audio.sink" && name != "default.audio.source") return 0;
        try {
            const bool sink = name == "default.audio.sink";
            (sink ? self.default_sink_seen_ : self.default_source_seen_) = true;
            auto& target = sink ? self.default_sink_ : self.default_source_;
            target.clear();
            if (value != nullptr) {
                // Use the 1.0.x-compatible tokenizer API: spa_json_begin_object /
                // spa_json_object_find only exist in newer PipeWire headers, while
                // Ubuntu 24.04 ships PipeWire 1.0.x.
                spa_json object;
                spa_json_init(&object, value, std::char_traits<char>::length(value));
                spa_json members;
                if (spa_json_enter_object(&object, &members) > 0) {
                    char member_key[64];
                    while (spa_json_get_string(&members, member_key, sizeof(member_key)) > 0) {
                        const char* token = nullptr;
                        const int length = spa_json_next(&members, &token);
                        if (length <= 0) break;
                        if (std::string_view(member_key) != "name") continue;
                        char decoded[4096];
                        if (spa_json_parse_stringn(token, length, decoded, sizeof(decoded)) >= 0) {
                            target = decoded;
                        }
                        break;
                    }
                }
            }
        } catch (...) {
            self.failed_ = true;
        }
        return 0;
    }

    static void on_error(void* data, uint32_t id, int, int, const char*)
    {
        auto& self = *static_cast<Query*>(data);
        if (id == PW_ID_CORE) {
            self.failed_ = true;
            pw_main_loop_quit(self.loop_);
        }
    }

    static void on_global(void* data, uint32_t id, uint32_t, const char* type,
        uint32_t version, const spa_dict* props)
    {
        auto& self = *static_cast<Query*>(data);
        if (type == nullptr || props == nullptr) return;
        if (std::string_view(type) == PW_TYPE_INTERFACE_Metadata) {
            const char* name = spa_dict_lookup(props, PW_KEY_METADATA_NAME);
            if (self.metadata_ == nullptr && name != nullptr && std::string_view(name) == "default") {
                self.metadata_ = static_cast<pw_metadata*>(pw_registry_bind(self.registry_, id,
                    PW_TYPE_INTERFACE_Metadata, std::min(version, uint32_t{PW_VERSION_METADATA}), 0));
                static const pw_metadata_events events { .version = PW_VERSION_METADATA_EVENTS, .property = on_metadata };
                if (self.metadata_ == nullptr
                    || pw_metadata_add_listener(self.metadata_, &self.metadata_hook_, &events, &self) < 0) {
                    self.failed_ = true;
                } else {
                    self.metadata_hook_added_ = true;
                }
            }
            return;
        }
        if (std::string_view(type) != PW_TYPE_INTERFACE_Node) {
            return;
        }
        try {
            const char* media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
            const char* node_name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
            if (media_class == nullptr || node_name == nullptr || node_name[0] == '\0') return;

            AudioDeviceDirection direction = AudioDeviceDirection::NONE;
            if (std::string_view(media_class) == "Audio/Sink") {
                direction = AudioDeviceDirection::OUTPUT;
            } else if (std::string_view(media_class) == "Audio/Source") {
                direction = AudioDeviceDirection::INPUT;
            } else {
                return;
            }

            int priority = 0;
            if (const char* value = spa_dict_lookup(props, PW_KEY_PRIORITY_SESSION)) {
                (void)std::from_chars(value, value + std::char_traits<char>::length(value), priority);
            }
            const char* description = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
            self.nodes_.push_back(NodeState {
                .device = AudioDevice {
                    .id = AudioDeviceId(node_name),
                    .name = description != nullptr && description[0] != '\0' ? description : node_name,
                    .direction = direction,
                    .is_default = false,
                },
                .priority = priority,
            });
            if (self.query_formats_) {
                auto& node = self.nodes_.back();
                node.proxy = static_cast<pw_node*>(pw_registry_bind(self.registry_, id,
                    PW_TYPE_INTERFACE_Node, std::min(version, uint32_t{PW_VERSION_NODE}), 0));
                if (node.proxy != nullptr) {
                    static const pw_node_events node_events {
                        .version = PW_VERSION_NODE_EVENTS,
                        .info = nullptr,
                        .param = on_node_param,
                    };
                    if (pw_node_add_listener(node.proxy, &node.hook, &node_events, &node) >= 0) {
                        node.hook_added = true;
                    }
                }
            }
        } catch (...) {
            self.failed_ = true;
        }
    }

    pw_main_loop* loop_ = nullptr;
    spa_source* timer_ = nullptr;
    pw_context* context_ = nullptr;
    pw_core* core_ = nullptr;
    pw_registry* registry_ = nullptr;
    pw_metadata* metadata_ = nullptr;
    spa_hook core_hook_ {};
    spa_hook registry_hook_ {};
    spa_hook metadata_hook_ {};
    bool core_hook_added_ = false;
    bool registry_hook_added_ = false;
    bool metadata_hook_added_ = false;
    bool metadata_synced_ = false;
    bool query_formats_ = false;
    bool params_requested_ = false;
    bool done_ = false;
    bool failed_ = false;
    bool permission_denied_ = false;
    int sync_seq_ = -1;
    std::string default_sink_;
    std::string default_source_;
    bool default_sink_seen_ = false;
    bool default_source_seen_ = false;
    std::deque<NodeState> nodes_;
};

std::expected<std::vector<DeviceSnapshot>, AudioError> query_devices(
    AudioDeviceDirection direction, bool with_formats)
{
    if (direction != AudioDeviceDirection::INPUT && direction != AudioDeviceDirection::OUTPUT) {
        return std::unexpected(AudioError::InvalidArgument);
    }
    Query query(with_formats);
    if (!query.run()) {
        log_debug_fmt("event=device.enumerate_failed backend=pipewire permission_denied={}",
            query.permission_denied());
        return std::unexpected(query.permission_denied()
                ? AudioError::PermissionDenied
                : AudioError::BackendFailed);
    }
    return query.devices(direction);
}

std::vector<AudioDevice> devices_from_snapshots(const std::vector<DeviceSnapshot>& snapshots)
{
    std::vector<AudioDevice> devices;
    devices.reserve(snapshots.size());
    for (const auto& snapshot : snapshots) devices.push_back(snapshot.device);
    return devices;
}

} // namespace

std::vector<AudioDevice> PipeWireAudioDeviceManager::enumerate(AudioDeviceDirection direction) const
{
    auto result = enumerate_checked(direction);
    return result ? std::move(*result) : std::vector<AudioDevice> {};
}

std::optional<AudioDevice> PipeWireAudioDeviceManager::default_device(AudioDeviceDirection direction) const
{
    auto result = enumerate_checked(direction);
    if (!result) return std::nullopt;
    const auto it = std::find_if(result->begin(), result->end(),
        [](const AudioDevice& device) { return device.is_default; });
    return it == result->end() ? std::nullopt : std::optional<AudioDevice>(*it);
}

std::expected<AudioFormat, AudioError> PipeWireAudioDeviceManager::default_format(
    AudioDeviceDirection direction, const std::optional<AudioDeviceId>& requested) const
{
    auto snapshots = query_devices(direction, true);
    if (!snapshots) return std::unexpected(snapshots.error());
    const auto it = requested && !requested->empty()
        ? std::find_if(snapshots->begin(), snapshots->end(),
              [&](const DeviceSnapshot& entry) { return entry.device.id == *requested; })
        : std::find_if(snapshots->begin(), snapshots->end(),
              [](const DeviceSnapshot& entry) { return entry.device.is_default; });
    if (it == snapshots->end()) return std::unexpected(AudioError::DeviceNotFound);
    if (it->caps.default_format) return *it->caps.default_format;
    log_warn_fmt("event=device.default_format_fallback backend=pipewire direction={} device=\"{}\"",
        static_cast<int>(direction), aqua::log_quote(it->device.id.value()));
    return AudioFormat { .encoding = AudioEncoding::PCM_F32LE, .channels = 2, .sample_rate = 48000 };
}

std::expected<bool, AudioError> PipeWireAudioDeviceManager::supports_format(
    AudioDeviceDirection direction, const AudioDeviceId& device_id,
    const AudioFormat& format) const
{
    auto snapshots = query_devices(direction, true);
    if (!snapshots) return std::unexpected(snapshots.error());
    const auto it = std::find_if(snapshots->begin(), snapshots->end(),
        [&](const DeviceSnapshot& entry) { return entry.device.id == device_id; });
    if (it == snapshots->end()) return std::unexpected(AudioError::DeviceNotFound);
    return it->caps.supports(format);
}

std::expected<AudioDevice, AudioError> PipeWireAudioDeviceManager::resolve(
    AudioDeviceDirection direction, const std::optional<AudioDeviceId>& requested) const
{
    auto result = enumerate_checked(direction);
    if (!result) return std::unexpected(result.error());
    if (requested && !requested->empty()) {
        const auto it = std::find_if(result->begin(), result->end(),
            [&](const AudioDevice& device) { return device.id == *requested; });
        return it == result->end()
            ? std::expected<AudioDevice, AudioError>(std::unexpected(AudioError::DeviceNotFound))
            : std::expected<AudioDevice, AudioError>(*it);
    }
    const auto it = std::find_if(result->begin(), result->end(),
        [](const AudioDevice& device) { return device.is_default; });
    return it == result->end()
        ? std::expected<AudioDevice, AudioError>(std::unexpected(AudioError::DeviceNotFound))
        : std::expected<AudioDevice, AudioError>(*it);
}

std::expected<std::vector<AudioDevice>, AudioError>
PipeWireAudioDeviceManager::enumerate_checked(AudioDeviceDirection direction) const
{
    auto snapshots = query_devices(direction, false);
    if (!snapshots) return std::unexpected(snapshots.error());
    return devices_from_snapshots(*snapshots);
}

} // namespace aqua::audio::pipewire
