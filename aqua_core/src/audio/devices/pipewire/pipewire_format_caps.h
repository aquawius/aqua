#ifndef AQUA_AUDIO_DEVICES_PIPEWIRE_PIPEWIRE_FORMAT_CAPS_H
#define AQUA_AUDIO_DEVICES_PIPEWIRE_PIPEWIRE_FORMAT_CAPS_H

#include "audio/devices/pipewire/pipewire_common.h"

#include <pipewire/pipewire.h>
#include <spa/param/audio/raw.h>
#include <spa/param/format.h>
#include <spa/param/param.h>
#include <spa/pod/iter.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>

namespace aqua::audio::pipewire {

// Parsed SPA_PARAM_EnumFormat capabilities for one PipeWire node.
// `supports()` is a best-effort strict-native check against what the node
// advertises; `parsed == false` means the node did not expose parseable
// EnumFormat and callers keep the permissive fallback.
struct PipeWireFormatCaps {
    std::optional<AudioFormat> default_format;
    std::vector<AudioEncoding> encodings;
    std::vector<std::uint32_t> rates;
    std::uint32_t rate_min = 0;
    std::uint32_t rate_max = 0;
    std::uint32_t channels = 0;
    bool parsed = false;

    [[nodiscard]] bool supports(const AudioFormat& format) const noexcept
    {
        if (!parsed) return true;
        if (!format.is_valid()) return false;
        if (channels != 0 && format.channels != channels) return false;
        if (!encodings.empty()
            && std::find(encodings.begin(), encodings.end(), format.encoding) == encodings.end()) {
            return false;
        }
        if (!rates.empty()) {
            return std::find(rates.begin(), rates.end(), format.sample_rate) != rates.end();
        }
        if (rate_min != 0 || rate_max != 0) {
            return format.sample_rate >= rate_min
                && (rate_max == 0 || format.sample_rate <= rate_max);
        }
        return true;
    }
};

namespace detail {

struct PodValues {
    std::uint32_t choice = SPA_CHOICE_None;
    std::vector<std::uint32_t> values;
};

inline bool read_pod_uint(const std::byte* data, std::uint32_t size,
    std::uint32_t type, std::uint32_t& out) noexcept
{
    if (type == SPA_TYPE_Id) {
        if (size < sizeof(std::uint32_t)) return false;
        std::memcpy(&out, data, sizeof(out));
        return true;
    }
    if (type == SPA_TYPE_Int) {
        if (size < sizeof(std::int32_t)) return false;
        std::int32_t value = 0;
        std::memcpy(&value, data, sizeof(value));
        if (value < 0) return false;
        out = static_cast<std::uint32_t>(value);
        return true;
    }
    if (type == SPA_TYPE_Long) {
        if (size < sizeof(std::int64_t)) return false;
        std::int64_t value = 0;
        std::memcpy(&value, data, sizeof(value));
        if (value < 0 || value > static_cast<std::int64_t>(UINT32_MAX)) return false;
        out = static_cast<std::uint32_t>(value);
        return true;
    }
    return false;
}

inline bool extract_values(const spa_pod& pod, PodValues& out)
{
    std::uint32_t count = 0;
    std::uint32_t choice = SPA_CHOICE_None;
    const spa_pod* values = spa_pod_get_values(&pod, &count, &choice);
    if (values == nullptr || count == 0) return false;
    const auto type = values->type;
    const auto stride = values->size;
    if (stride == 0) return false;
    const auto* body = static_cast<const std::byte*>(SPA_POD_BODY_CONST(values));
    out.choice = choice;
    out.values.clear();
    out.values.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t parsed = 0;
        if (!read_pod_uint(body + static_cast<std::size_t>(i) * stride, stride, type, parsed)) {
            out.values.clear();
            return false;
        }
        out.values.push_back(parsed);
    }
    return !out.values.empty();
}

inline bool parse_prop(const spa_pod_object& object, std::uint32_t key, PodValues& out)
{
    const auto* prop = spa_pod_object_find_prop(&object, nullptr, key);
    return prop != nullptr && extract_values(prop->value, out);
}

} // namespace detail

inline void merge_format_caps(PipeWireFormatCaps& caps, const spa_pod* param)
{
    if (param == nullptr || !spa_pod_is_object_type(param, SPA_TYPE_OBJECT_Format)) return;
    const auto& object = *reinterpret_cast<const spa_pod_object*>(param);
    detail::PodValues media;
    if (detail::parse_prop(object, SPA_FORMAT_mediaType, media)
        && media.values[0] != SPA_MEDIA_TYPE_audio) {
        return;
    }
    detail::PodValues subtype;
    if (detail::parse_prop(object, SPA_FORMAT_mediaSubtype, subtype)
        && subtype.values[0] != SPA_MEDIA_SUBTYPE_raw) {
        return;
    }

    detail::PodValues formats;
    detail::PodValues channels;
    detail::PodValues rate;
    if (!detail::parse_prop(object, SPA_FORMAT_AUDIO_format, formats)
        || !detail::parse_prop(object, SPA_FORMAT_AUDIO_channels, channels)
        || !detail::parse_prop(object, SPA_FORMAT_AUDIO_rate, rate)) {
        return;
    }

    std::optional<AudioEncoding> default_encoding;
    for (std::size_t i = 0; i < formats.values.size(); ++i) {
        const auto encoding = from_spa_format(static_cast<spa_audio_format>(formats.values[i]));
        if (!encoding) continue;
        if (!default_encoding) default_encoding = encoding;
        if (std::find(caps.encodings.begin(), caps.encodings.end(), *encoding)
            == caps.encodings.end()) {
            caps.encodings.push_back(*encoding);
        }
    }
    if (!default_encoding) return;

    caps.channels = channels.values[0];
    const std::uint32_t default_rate = rate.values[0];
    caps.rates.clear();
    caps.rate_min = 0;
    caps.rate_max = 0;
    if (rate.choice == SPA_CHOICE_Enum) {
        for (const auto value : rate.values) {
            if (value != 0
                && std::find(caps.rates.begin(), caps.rates.end(), value) == caps.rates.end()) {
                caps.rates.push_back(value);
            }
        }
    } else if ((rate.choice == SPA_CHOICE_Range || rate.choice == SPA_CHOICE_Step)
        && rate.values.size() >= 3) {
        caps.rate_min = rate.values[1];
        caps.rate_max = rate.values[2];
    } else {
        caps.rate_min = default_rate;
        caps.rate_max = default_rate;
    }

    const AudioFormat candidate {
        .encoding = *default_encoding,
        .channels = caps.channels,
        .sample_rate = default_rate,
    };
    if (candidate.is_valid()) {
        caps.default_format = candidate;
        caps.parsed = true;
    } else if (!caps.encodings.empty() && caps.channels != 0) {
        caps.parsed = true;
    }
}

} // namespace aqua::audio::pipewire

#endif // AQUA_AUDIO_DEVICES_PIPEWIRE_PIPEWIRE_FORMAT_CAPS_H
