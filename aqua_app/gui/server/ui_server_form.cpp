#include "ui_server_internal.h"

#include "app_style.h"
#include "log_buffer.h"
#include "ui_layout.h"

#include <aqua/audio/devices/audio_device_manager.h>
#include <aqua/audio/devices/audio_route.h>
#include <aqua/logger/logger.h>
#include <aqua/net/address/address_utils.h>
#include <aqua/net/address/ip_family.h>

#include <asio.hpp>
#include <imgui.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace aqua::gui {
namespace server_ui_detail {

    int encoding_index_of(aqua::audio::AudioEncoding encoding)
    {
        for (int i = 0; i < aqua::gui::kEncodingChoiceCount; ++i) {
            if (aqua::gui::kEncodingChoices[i].encoding == encoding) {
                return i;
            }
        }
        return 2; // 未知编码按默认显示
    }

    const char* encoding_name_of(aqua::audio::AudioEncoding encoding)
    {
        return aqua::gui::kEncodingChoices[encoding_index_of(encoding)].name;
    }

} // namespace server_ui_detail

namespace {
    using namespace server_ui_detail;

// ---- 采集设备缓存 ----
// 枚举是毫秒级的系统调用（WASAPI 实测 5–8ms / 6 个设备），只在**停止时**每 3s
// 刷一次；运行中表单禁用，不枚举。
    struct DeviceCache {
        std::unique_ptr<aqua::audio::AudioDeviceManager> manager;
        double last_refresh = -100.0;
        double last_error_log_at = -1000.0;
        int source = -1;
    };

    DeviceCache& device_cache()
    {
        static DeviceCache cache;
        return cache;
    }

    bool parse_port(const char* text, std::uint16_t& out)
    {
        if (text == nullptr || *text == '\0') {
            return false;
        }
        char* end = nullptr;
        const long value = std::strtol(text, &end, 10);
        if (end == text || *end != '\0' || value <= 0 || value > 65535) {
            return false;
        }
        out = static_cast<std::uint16_t>(value);
        return true;
    }

// 只接受该族**原生**的 IP 字面量（与 CLI 的 --bind-ipv4/--bind-ipv6 同一约定：
// 不做 DNS；v4-mapped `::ffff:a.b.c.d` 不算原生 v6）。zone id 由
// parse_ip_address 处理（Windows 只认十进制 ifIndex）。
    bool parse_ip_literal_for_family(const char* text, aqua::net::IpFamily family,
        asio::ip::address& out)
    {
        if (text == nullptr || *text == '\0') {
            return false;
        }
        try {
            out = aqua::net::parse_ip_address(text);
        } catch (const std::exception&) {
            return false;
        }
        return aqua::net::is_native_family(out, family);
    }

} // namespace

namespace server_ui_detail {

    bool build_config_from_form(ServerUiState& s, aqua::runtime::ServerRuntimeConfig& out)
    {
        const auto fail = [&s](std::string message) {
        // 表单拒绝也要进运行日志：无头回归靠它判"是被表单挡下的，而不是 core 报错"。
            log_warn_fmt("event=gui.form_rejected err=\"{}\"", aqua::log_quote(message));
            s.form_error = std::move(message);
            return false;
        };

        std::uint16_t tcp_port = 0;
        if (!parse_port(s.tcp_port, tcp_port)) {
            return fail("控制面端口必须是 1–65535");
        }

    // 勾选框 = 控制面与 UDP 数据面是否服务该族。未勾选等价于 CLI 的
    // --bind-ipv4/--bind-ipv6 none。
        if (!s.ipv4_enabled && !s.ipv6_enabled) {
            return fail("至少启用一个地址族（控制面与 UDP 数据面共用）：勾选 IPv4 或 IPv6");
        }
        if (s.ipv4_enabled) {
            asio::ip::address address;
            if (!parse_ip_literal_for_family(s.ipv4, aqua::net::IpFamily::V4, address)) {
                return fail("IPv4 绑定地址不是合法的 IPv4 字面量（例如 0.0.0.0）；"
                            "不想服务 IPv4 请取消勾选");
            }
        }
        if (s.ipv6_enabled) {
            asio::ip::address address;
            if (!parse_ip_literal_for_family(s.ipv6, aqua::net::IpFamily::V6, address)) {
                return fail("IPv6 绑定地址不是合法的 IPv6 字面量（例如 ::）；"
                            "不想服务 IPv6 请取消勾选");
            }
        // link-local 目标必须带 zone id，否则内核无法判断走哪块网卡。
            if (address.to_v6().is_link_local()
                && std::string_view(s.ipv6).find('%') == std::string_view::npos) {
                return fail("IPv6 link-local 地址需要 zone id（例如 fe80::1%24）");
            }
        }
        std::uint16_t udp_port = 0;
        if (!parse_port(s.udp_port, udp_port)) {
            return fail("数据面端口必须是 1–65535");
        }

    // 从 CLI 配置出发，只覆盖表单控制的字段：CLI 上没显式列进表单的项
    // （例如 --log-file）继续原样生效；显式列进表单的项由下面逐项覆盖。
        out = s.config;

        out.tcp_port = tcp_port;
        out.ipv4 = s.ipv4_enabled ? s.ipv4 : std::string();
        out.ipv6 = s.ipv6_enabled ? s.ipv6 : std::string();
        out.udp_port = udp_port;
    // GUI 的输入全是毫秒：F 由 core 按「默认编码 + 默认打包时长 + 会话采样率」
    // 派生。即使 CLI 传了开发用的 --audio-packet-frames，也不让它从 GUI 路径生效。
        out.packet_frames = 0;
        out.default_codec = (s.codec_index == 1) ? aqua::audio::MediaCodecKind::Opus
                                                 : aqua::audio::MediaCodecKind::Pcm;

    // ---- 默认编码 / 允许协商的编码 ----
        out.allow_pcm_connection = s.allow_pcm;
        out.allow_opus_connection = s.allow_opus;
        if (!out.allow_pcm_connection && !out.allow_opus_connection) {
            return fail("至少允许一种编码（PCM 或 Opus）");
        }
        if (out.default_codec == aqua::audio::MediaCodecKind::Pcm && !out.allow_pcm_connection) {
            return fail("默认编码是 PCM，必须允许 PCM；想关掉它请先把默认编码切成 Opus");
        }
        if (out.default_codec == aqua::audio::MediaCodecKind::Opus && !out.allow_opus_connection) {
            return fail("默认编码是 Opus，必须允许 Opus；想关掉它请先把默认编码切成 PCM");
        }

    // ---- 默认打包时长（毫秒）----
        if (!std::isfinite(s.default_pcm_packet_ms) || s.default_pcm_packet_ms <= 0.0
            || s.default_pcm_packet_ms > aqua::config::UDP_AUDIO_MAX_PACKET_MS) {
            return fail(format_printf("PCM 默认打包时长必须在 0–%g ms 之间（不含 0）",
                aqua::config::UDP_AUDIO_MAX_PACKET_MS));
        }
        const bool opus_ms_ok = std::any_of(std::begin(kOpusPacketMsMenu), std::end(kOpusPacketMsMenu),
            [&s](double candidate) { return std::fabs(s.default_opus_packet_ms - candidate) < 1e-9; });
        if (!opus_ms_ok) {
            return fail("Opus 默认打包时长只接受 2.5 / 5 / 10 / 20 ms");
        }
        out.default_pcm_packet_duration_ms = s.default_pcm_packet_ms;
        out.default_opus_packet_duration_ms = s.default_opus_packet_ms;
        const bool opus_kbps_ok = std::any_of(std::begin(kOpusBitrateMenu),
            std::end(kOpusBitrateMenu),
            [&s](std::uint32_t candidate) { return s.default_opus_kbps == candidate; });
        if (!opus_kbps_ok) {
            return fail("默认 Opus 码率只接受 32 / 64 / 80 / 96 / 128 / 160 / 192 / 256 / 320 kbps");
        }
        out.default_opus_bitrate_kbps = s.default_opus_kbps;

    // ---- 会话存活 ----
        if (s.session_timeout_ms == 0) {
            return fail("会话超时必须大于 0 ms");
        }
        if (s.session_reap_interval_ms == 0) {
            return fail("清理扫描周期必须大于 0 ms");
        }
        out.session_timeout = std::chrono::milliseconds(s.session_timeout_ms);
        out.session_reap_interval = std::chrono::milliseconds(s.session_reap_interval_ms);

    // ---- 音频格式 ----
        if (s.follow_format) {
            out.format.reset();
        } else {
            aqua::audio::AudioFormat format;
            format.encoding = aqua::gui::kEncodingChoices[std::clamp(s.encoding_index, 0, aqua::gui::kEncodingChoiceCount - 1)].encoding;
            format.channels = static_cast<std::uint32_t>(std::clamp(s.channels, 1, 64));
            format.sample_rate = static_cast<std::uint32_t>(std::clamp(s.sample_rate, 1, 768000));
            if (!format.is_valid()) {
                return fail("音频格式不合法：声道 1–64、采样率 1–768000");
            }
            if (out.default_codec == aqua::audio::MediaCodecKind::Opus) {
            // 采集格式可以是 44.1k 等设备原生率，core 会在会话边界 SRC 到 48k；
            // GUI 只拒绝 Opus 编码器本身不支持的声道/位深。
                if (format.channels > 2) {
                    return fail("Opus 只支持 1–2 声道");
                }
                if (format.encoding != aqua::audio::AudioEncoding::PCM_S16LE
                    && format.encoding != aqua::audio::AudioEncoding::PCM_F32LE) {
                    return fail("Opus 只接受 PCM S16LE 或 F32LE 输入");
                }
            }
            out.format = format;

        // 显式格式下可以当场算出打包时长是否可表达（core 也会拒绝，但它的
        // 报错只提 frame_count，对 GUI 用户不可读）。F 只在这里内部用一次。
            const double duration_ms = (out.default_codec == aqua::audio::MediaCodecKind::Opus)
                ? s.default_opus_packet_ms
                : s.default_pcm_packet_ms;
            auto geometry_format = format;
            if (out.default_codec == aqua::audio::MediaCodecKind::Opus) {
                geometry_format.sample_rate = aqua::config::DEFAULT_AUDIO_SAMPLE_RATE;
            }
            const std::uint32_t frames = aqua::audio::frame_count_for_duration(
                geometry_format, duration_ms);
            if (frames < aqua::config::MIN_FRAMES_PER_SLOT) {
                return fail(format_printf("默认打包时长 %g ms 在当前格式下不足 %u 个采样帧；"
                                          "请加大时长或提高采样率",
                    duration_ms, aqua::config::MIN_FRAMES_PER_SLOT));
            }
            if (format.bytes_for_frames(frames) > aqua::config::UDP_AUDIO_MAX_FRAME_BYTES) {
                return fail(format_printf("默认打包时长 %g ms 在当前格式下单帧超过 %zu 字节上限；"
                                          "请减小时长、采样率或声道数",
                    duration_ms, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES));
            }
            if (out.default_codec == aqua::audio::MediaCodecKind::Opus
                && !aqua::audio::is_product_opus_frame_count(frames)) {
                return fail("Opus 默认打包时长只接受 2.5 / 5 / 10 / 20 ms");
            }
        }

        out.capture.source = (s.capture_source == 1)
            ? aqua::audio::AudioCaptureSource::INPUT_DEVICE
            : aqua::audio::AudioCaptureSource::OUTPUT_LOOPBACK;
        if (s.pin_device && s.pinned_device_id.empty()) {
            return fail("勾选了「固定使用此设备」，但没有选择具体设备");
        }
        out.capture.route = (s.pin_device && !s.pinned_device_id.empty())
            ? aqua::audio::AudioRoute::pin(aqua::audio::AudioDeviceId(s.pinned_device_id))
            : aqua::audio::AudioRoute::follow_system();
        out.capture.format.reset(); // 与 CLI 一致：采集侧用设备默认格式
        return true;
    }

} // namespace server_ui_detail

void normalize_form_for_codec(ServerUiState& s, bool format_explicit)
{
    if (s.codec_index == 1) {
        s.allow_opus = true;
        if (!s.follow_format && !format_explicit) {
            s.channels = std::clamp(s.channels, 1, 2);
            const auto encoding
                = aqua::gui::kEncodingChoices[std::clamp(s.encoding_index, 0, aqua::gui::kEncodingChoiceCount - 1)].encoding;
            if (encoding != aqua::audio::AudioEncoding::PCM_S16LE
                && encoding != aqua::audio::AudioEncoding::PCM_F32LE) {
                s.encoding_index = 2; // PCM F32LE
            }
        }
    } else {
        s.allow_pcm = true;
    }
    if (!s.allow_pcm && !s.allow_opus) {
        s.allow_pcm = true;
        s.allow_opus = true;
    }
}

void load_form_from_config(ServerUiState& s, const aqua::runtime::ServerRuntimeConfig& config)
{
    std::snprintf(s.tcp_port, sizeof(s.tcp_port), "%u", static_cast<unsigned>(config.tcp_port));

    // CLI 的 "none" 在配置里就是空串：空 = 该族关闭。界面用勾选框表达，
    // 地址框保留一个可编辑的默认值（重新勾选时不用重新输入）。
    s.ipv4_enabled = !config.ipv4.empty();
    s.ipv6_enabled = !config.ipv6.empty();
    std::snprintf(s.ipv4, sizeof(s.ipv4), "%s",
        s.ipv4_enabled ? config.ipv4.c_str() : "0.0.0.0");
    std::snprintf(s.ipv6, sizeof(s.ipv6), "%s",
        s.ipv6_enabled ? config.ipv6.c_str() : "::");
    std::snprintf(s.udp_port, sizeof(s.udp_port), "%u", static_cast<unsigned>(config.udp_port));

    s.follow_format = !config.format.has_value();
    if (config.format.has_value()) {
        s.sample_rate = static_cast<int>(config.format->sample_rate);
        s.channels = static_cast<int>(config.format->channels);
        s.encoding_index = encoding_index_of(config.format->encoding);
    }
    s.codec_index = (config.default_codec == aqua::audio::MediaCodecKind::Opus) ? 1 : 0;
    s.allow_pcm = config.allow_pcm_connection;
    s.allow_opus = config.allow_opus_connection;
    s.default_pcm_packet_ms = config.default_pcm_packet_duration_ms;
    s.default_opus_packet_ms = config.default_opus_packet_duration_ms;
    s.default_opus_kbps = config.default_opus_bitrate_kbps;
    s.session_timeout_ms = static_cast<std::uint32_t>(std::clamp<std::int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(config.session_timeout).count(),
        1, static_cast<std::int64_t>(UINT32_MAX)));
    s.session_reap_interval_ms = static_cast<std::uint32_t>(std::clamp<std::int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            config.session_reap_interval)
            .count(),
        1, static_cast<std::int64_t>(UINT32_MAX)));
    s.capture_source = (config.capture.source == aqua::audio::AudioCaptureSource::INPUT_DEVICE) ? 1 : 0;

    const auto& route = config.capture.route;
    if (route.is_pinned() && route.device.has_value()) {
        s.pin_device = true;
        s.pinned_device_id = route.device->value();
    }
}

void poll_capture_devices(ServerUiState& s)
{
    const ServerPhase phase = s.snapshot.phase;
    if (phase == ServerPhase::Running || phase == ServerPhase::Starting
        || phase == ServerPhase::Stopping) {
        return; // 表单禁用期间不枚举（省掉系统调用的抖动）
    }
    DeviceCache& cache = device_cache();
    const double now = ImGui::GetTime();
    if (cache.source == s.capture_source && now - cache.last_refresh < 3.0) {
        return;
    }
    cache.source = s.capture_source;
    cache.last_refresh = now;
    const auto direction = (s.capture_source == 1)
        ? aqua::audio::AudioDeviceDirection::INPUT
        : aqua::audio::AudioDeviceDirection::OUTPUT;
    const bool refreshed = refresh_capture_device_snapshot(s, [&]() -> std::optional<std::vector<aqua::audio::AudioDevice>> {
        if (cache.manager == nullptr) {
            cache.manager = aqua::audio::create_device_manager();
        }
        if (cache.manager == nullptr) {
            return std::nullopt;
        }
        const auto enumerated = cache.manager->enumerate_checked(direction);
        if (!enumerated) {
            throw std::runtime_error(aqua::audio::audio_error_name(enumerated.error()));
        }
        return *enumerated;
    });
    if (!refreshed && now - cache.last_error_log_at >= 5.0) {
        cache.last_error_log_at = now;
        log_buffer().append(kLogWarn,
            std::string("audio device enumeration failed; keeping last snapshot: ")
                + s.enumeration_error);
    }
}

} // namespace aqua::gui
