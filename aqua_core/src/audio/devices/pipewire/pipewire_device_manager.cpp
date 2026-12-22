#include "audio/devices/pipewire/pipewire_device_manager.h"

#include "audio/devices/pipewire/pipewire_common.h"
#include "aqua/logger/logger.h"

#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <spa/utils/dict.h>
#include <spa/utils/hook.h>
#include <spa/utils/json.h>

#include <algorithm>
#include <charconv>
#include <cerrno>
#include <expected>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace aqua::audio::pipewire {
namespace {

struct NodeRecord {
    AudioDevice device;
    int priority = 0;
};

class Query final {
public:
    ~Query()
    {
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

    std::vector<AudioDevice> devices(AudioDeviceDirection direction) const
    {
        std::vector<NodeRecord> selected;
        for (const auto& node : nodes_) {
            if (node.device.direction == direction) selected.push_back(node);
        }
        if (!selected.empty()) {
            auto best = std::max_element(selected.begin(), selected.end(),
                [](const auto& a, const auto& b) { return a.priority < b.priority; });
            const bool default_seen = direction == AudioDeviceDirection::OUTPUT
                ? default_sink_seen_ : default_source_seen_;
            const auto& default_name = direction == AudioDeviceDirection::OUTPUT
                ? default_sink_ : default_source_;
            const auto configured = std::find_if(selected.begin(), selected.end(),
                [&](const auto& node) { return node.device.id.value() == default_name; });
            if (configured != selected.end()) {
                configured->device.is_default = true;
            } else if (!default_seen) {
                // Only invent a priority-based default when the session manager
                // exposed no default metadata at all. A configured default that
                // points at a missing node is an honest "no default" state.
                best->device.is_default = true;
            }
        }
        std::vector<AudioDevice> result;
        result.reserve(selected.size());
        for (auto& node : selected) result.push_back(std::move(node.device));
        return result;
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
        if (id == PW_ID_CORE && seq == self.sync_seq_) {
            // The metadata binding is made while processing registry globals.
            // Wait for its initial properties as well as the registry snapshot.
            if (self.metadata_ != nullptr && !self.metadata_synced_) {
                self.metadata_synced_ = true;
                self.sync_seq_ = pw_core_sync(self.core_, PW_ID_CORE, 0);
                if (self.sync_seq_ >= 0) return;
                self.failed_ = true;
            }
            self.done_ = true;
            pw_main_loop_quit(self.loop_);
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
                spa_json object;
                const char* token = nullptr;
                if (spa_json_begin_object(&object, value, std::char_traits<char>::length(value)) > 0) {
                    const int length = spa_json_object_find(&object, "name", &token);
                    if (length > 0) {
                        char decoded[4096];
                        if (spa_json_parse_stringn(token, length, decoded, sizeof(decoded)) >= 0) target = decoded;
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
            self.nodes_.push_back(NodeRecord {
                .device = AudioDevice {
                    .id = AudioDeviceId(node_name),
                    .name = description != nullptr && description[0] != '\0' ? description : node_name,
                    .direction = direction,
                    .is_default = false,
                },
                .priority = priority,
            });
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
    bool done_ = false;
    bool failed_ = false;
    bool permission_denied_ = false;
    int sync_seq_ = -1;
    std::string default_sink_;
    std::string default_source_;
    bool default_sink_seen_ = false;
    bool default_source_seen_ = false;
    std::vector<NodeRecord> nodes_;
};

std::expected<std::vector<AudioDevice>, AudioError> query_devices(AudioDeviceDirection direction)
{
    if (direction != AudioDeviceDirection::INPUT && direction != AudioDeviceDirection::OUTPUT) {
        return std::unexpected(AudioError::InvalidArgument);
    }
    Query query;
    if (!query.run()) {
        log_debug_fmt("event=device.enumerate_failed backend=pipewire permission_denied={}",
            query.permission_denied());
        return std::unexpected(query.permission_denied()
                ? AudioError::PermissionDenied
                : AudioError::BackendFailed);
    }
    return query.devices(direction);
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
    const auto device = resolve(direction, requested);
    if (!device) return std::unexpected(device.error());
    return AudioFormat { .encoding = AudioEncoding::PCM_F32LE, .channels = 2, .sample_rate = 48000 };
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
    return query_devices(direction);
}

} // namespace aqua::audio::pipewire
