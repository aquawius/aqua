#include "cli_parser_server.h"

#include <aqua_app/cli/cli_version.h>

#include "aqua/audio/audio_error.h"
#include "aqua/audio/devices/audio_device_manager.h"
#include "aqua/config/control_config.h"
#include "aqua/config/network_config.h"

#include <cxxopts.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <format>
#include <iostream>
#include <iterator>
#include <string>

namespace aqua::cli {
namespace {

    void print_devices(const aqua::audio::AudioDeviceManager& manager, aqua::audio::AudioDeviceDirection direction)
    {
        const auto devices = manager.enumerate(direction);
        const char* label = direction == aqua::audio::AudioDeviceDirection::INPUT ? "INPUT" : "OUTPUT";
        std::cout << "[" << label << "] devices (" << devices.size() << ")\n";
        for (const auto& device : devices) {
            std::cout << "  " << (device.is_default ? "* " : "  ")
                      << device.name << "\n"
                      << "      id: " << device.id.value() << "\n";
            const auto format = manager.default_format(direction, device.id);
            if (format) {
                std::cout << "      default format: " << format->channels << "ch/"
                          << format->sample_rate << "Hz/" << audio_encoding_name(format->encoding) << "\n";
            } else {
                std::cout << "      default format: unavailable ("
                          << aqua::audio::audio_error_name(format.error()) << ")\n";
            }
        }
    }

    // 默认时长用字符串接收后自己解析：这样 "nan"/"inf"/尾部垃圾都能给出
    // 带选项名的错误，而不是 cxxopts 的 "Argument 'nan' failed to parse"。
    [[nodiscard]] std::optional<double> parse_milliseconds(const std::string& text)
    {
        try {
            std::size_t consumed = 0;
            const double value = std::stod(text, &consumed);
            if (consumed != text.size()) {
                return std::nullopt;
            }
            return value;
        } catch (const std::exception&) {
            return std::nullopt;
        }
    }

} // namespace

ParseOutcome parse_server_cli(int argc, char** argv, runtime::ServerRuntimeConfig& config,
    LogLevel& log_level, std::string& log_file)
{
    cxxopts::Options options(program_name_from_argv(argc, argv, "aqua_server"),
        "Aqua audio server (TCP control + UDP data plane)");
    // clang-format off: cxxopts 选项链刻意一选项一行；formatter 的 BinPack 输出不可读。
    options.add_options()
        ("bind-ipv4", "IPv4 address the server binds to. The same address serves both planes: the TCP control plane (--tcp-port) and the UDP data plane (--udp-port). Use 'none' to disable IPv4 entirely (both planes). Default 0.0.0.0 (all IPv4 interfaces).",
            cxxopts::value<std::string>()->default_value(aqua::config::DEFAULT_UDP_IPV4))
        ("bind-ipv6", "IPv6 address the server binds to, shared by both planes. Use 'none' to disable IPv6 entirely. Default :: (all IPv6 interfaces); the socket is IPv6-only, so ::ffff: addresses never enter the system. A link-local address needs its own zone id (e.g. fe80::1%24).",
            cxxopts::value<std::string>()->default_value(aqua::config::DEFAULT_UDP_IPV6))
        ("tcp-port", "TCP port (1..65535) of the control plane, where clients connect to start and stop sessions. Both families share it. Default 50051.",
            cxxopts::value<std::uint16_t>()->default_value(std::to_string(kDefaultTcpPort)))
        ("udp-port", "UDP port (1..65535) of the audio data plane, shared by the IPv4 and IPv6 sockets. It carries audio frames and the Heartbeat keepalive; clients learn it from the handshake. Default 50051, the same number as --tcp-port (TCP and UDP are different protocol spaces, so one number can serve both).",
            cxxopts::value<std::uint16_t>()->default_value(std::to_string(kDefaultUdpPort)))
        ("default-codec", "Session/primary codec: pcm|opus. This is the server's own stream, the default for clients that state no codec preference, and it fixes the session format (Opus requires 48 kHz) and the session default packet duration (taken from the matching --default-*-packet-duration-ms). Clients may still negotiate the other codec as a per-stream codec when that codec is allowed. Default pcm.",
            cxxopts::value<std::string>()->default_value("pcm"))
        ("request-audio-encoding", "Request the exact session format: PCM sample encoding, one of s16|s24|s32|f32|u8. Must be set together with --request-audio-channels and --request-audio-sample-rate; omit all three to use the capture device's default format.",
            cxxopts::value<std::string>())
        ("request-audio-channels", "Request the exact session format: number of audio channels. Must be set together with --request-audio-encoding and --request-audio-sample-rate; omit all three to use the capture device's default format.",
            cxxopts::value<std::uint32_t>())
        ("request-audio-sample-rate", "Request the exact session format: sample rate in Hz. Must be set together with --request-audio-encoding and --request-audio-channels; omit all three to use the capture device's default format.",
            cxxopts::value<std::uint32_t>())
        ("default-pcm-packet-duration-ms", "Default packet duration in milliseconds for PCM streams: used by the session itself when --default-codec=pcm, and by any client that requests PCM without an explicit packet duration. The server derives F = floor(ms x sample_rate / 1000) and reports the actual duration in the handshake (44.1 kHz cannot represent 2 ms exactly: 88 frames = 1.995 ms). Must be finite and within (0, 100] ms. Default 2. Explicit --audio-packet-frames overrides the session F only.",
            cxxopts::value<std::string>()->default_value(std::format("{:g}", aqua::config::DEFAULT_PCM_PACKET_MS)))
        ("default-opus-packet-duration-ms", "Default packet duration in milliseconds for Opus streams: used by the session itself when --default-codec=opus, and by any client that requests Opus without an explicit packet duration. The product menu is 2.5/5/10/20 ms only (48 kHz: 120/240/480/960 frames). Default 5. Explicit --audio-packet-frames overrides the session F only.",
            cxxopts::value<std::string>()->default_value(std::format("{:g}", aqua::config::DEFAULT_OPUS_PACKET_MS)))
        ("default-opus-bitrate-kbps", "Default Opus bitrate for streams whose client does not request one. The client request still wins when present. Product menu: 32/64/80/96/128/160/192/256/320 kbps. Default 160.",
            cxxopts::value<std::uint32_t>()->default_value(std::to_string(aqua::config::DEFAULT_OPUS_BITRATE_KBPS)))
        ("allow-pcm-connection", "Allow clients to negotiate a PCM stream (true|false, default true). Use --allow-pcm-connection=false to refuse PCM; at least one of PCM/Opus must stay allowed and --default-codec must itself be allowed. The value is a cxxopts boolean: true|false|1|0, always written with '=' (a bare --allow-pcm-connection means true).",
            cxxopts::value<bool>()->default_value(aqua::config::DEFAULT_ALLOW_PCM_CONNECTION ? "true" : "false"))
        ("allow-opus-connection", "Allow clients to negotiate an Opus stream (true|false, default true). Use --allow-opus-connection=false to refuse Opus; at least one of PCM/Opus must stay allowed and --default-codec must itself be allowed. The value is a cxxopts boolean: true|false|1|0, always written with '=' (a bare --allow-opus-connection means true).",
            cxxopts::value<bool>()->default_value(aqua::config::DEFAULT_ALLOW_OPUS_CONNECTION ? "true" : "false"))
        ("audio-packet-frames", "Explicit session sample-frame count F, for dev/AB runs; 0 = derive F from the session default packet duration (the --default-*-packet-duration-ms of --default-codec). Overrides only the session F; per-stream clients still resolve their own codec's default duration unless they request one. Must be 16 or more and fit the 8 KiB frame ceiling (a frame may span several datagrams). With --default-codec=opus only the product counts 120/240/480/960 are accepted. F is the latency/packet-rate trade-off: it is both the playout window's slot granularity and how often the server sends - halving F halves per-packet latency but doubles packets/s and makes the stream more sensitive to loss. F is fixed for the lifetime of the server.",
            cxxopts::value<std::uint32_t>()->default_value("0"))
        ("capture-source", "Capture direction; allowed values: loopback|input. loopback (default) records the system OUTPUT mix, so it needs an OUTPUT device; input records from a microphone or INPUT device. The choice also fixes which direction --capture-device resolves in.",
            cxxopts::value<std::string>()->default_value("loopback"))
        ("capture-device", "Pin capture to this device ID instead of following the system default. Must match the --capture-source direction (an OUTPUT device for loopback, an INPUT device for input); list available IDs with --list-devices. Unlike the client, a pinned capture source is strict: if it becomes unavailable the server stops rather than silently substituting another source.",
            cxxopts::value<std::string>())
        ("session-timeout-ms", "How long a client may stay silent (no proto Keepalive) before the server considers its session gone and removes it. Value in milliseconds, must be greater than 0. Default 5000ms. Should be several times the client keepalive interval (1000ms) so a single lost ping does not drop the session.",
            cxxopts::value<std::uint32_t>()->default_value(std::to_string(aqua::config::SESSION_TIMEOUT.count())))
        ("session-reap-interval-ms", "How often the server scans for sessions that have been silent longer than --session-timeout-ms. Value in milliseconds, must be greater than 0. Default 200ms. It only controls how promptly an already-dead session is reclaimed, so keep it at or below --session-timeout-ms.",
            cxxopts::value<std::uint32_t>()->default_value(std::to_string(aqua::config::SESSION_REAP_INTERVAL.count())))
        ("log-level", "Verbosity of log output; allowed values: trace|debug|info|warn|error|fatal. The one-second diagnostics snapshot is logged at info level; 'debug' adds the effective startup configuration.",
            cxxopts::value<std::string>()->default_value(aqua::log_level_name(aqua::default_log_level())))
        ("log-file", "Tee all log output to this file as well as the console (created/truncated at startup: one file per run). The file receives exactly the same stream as the console, so verbosity is still controlled by --log-level; to keep the console quiet while capturing everything, redirect stdout (e.g. `> NUL`).",
            cxxopts::value<std::string>())
        ("list-devices", "List available INPUT and OUTPUT audio devices with their IDs and default formats, then exit.",
            cxxopts::value<bool>()->default_value("false"))
        ("h,help", "Print this help text and exit.")
        ("version", "Print the server version and git commit hash, then exit.",
            cxxopts::value<bool>()->default_value("false"));
    // clang-format on

    try {
        auto result = options.parse(argc, argv);
        if (result.count("help") != 0) {
            std::cout << options.help() << '\n';
            return ParseOutcome::Help;
        }

        if (result["version"].as<bool>()) {
            std::cout << "aqua_server " AQUA_SERVER_CLI_VERSION " (" AQUA_GIT_HASH ")\n";
            return ParseOutcome::Version;
        }

        // 布尔选项用 --name=false 表达；cxxopts 不会把 `--name false` 里的 false
        // 当成值（会设置 true 并把 false 留成位置参数）。这里把任何剩余参数
        // 响亮拒绝，避免"写了 false 却生效 true"。
        if (!result.unmatched().empty()) {
            std::cerr << "unexpected argument '" << result.unmatched().front()
                      << "'; boolean options take their value with '=' (e.g. --allow-pcm-connection=false)\n";
            return ParseOutcome::Error;
        }

        if (result["list-devices"].as<bool>()) {
            auto manager = audio::create_device_manager();
            if (!manager) {
                std::cerr << "audio device enumeration is unavailable on this platform\n";
                return ParseOutcome::Error;
            }
            print_devices(*manager, aqua::audio::AudioDeviceDirection::INPUT);
            print_devices(*manager, aqua::audio::AudioDeviceDirection::OUTPUT);
            return ParseOutcome::ListDevices;
        }

        const bool has_encoding = result.count("request-audio-encoding") != 0;
        const bool has_channels = result.count("request-audio-channels") != 0;
        const bool has_sample_rate = result.count("request-audio-sample-rate") != 0;
        const bool any_format_option = has_encoding || has_channels || has_sample_rate;
        if (any_format_option && !(has_encoding && has_channels && has_sample_rate)) {
            std::cerr << "--request-audio-encoding, --request-audio-channels and --request-audio-sample-rate must be specified together (the exact session format); omit all three for backend default\n";
            return ParseOutcome::Error;
        }
        if (any_format_option) {
            const auto enc = parse_encoding(result["request-audio-encoding"].as<std::string>());
            if (!enc) {
                std::cerr << "invalid --request-audio-encoding: expected s16|s24|s32|f32|u8\n";
                return ParseOutcome::Error;
            }
            const auto format = make_format(*enc,
                result["request-audio-channels"].as<std::uint32_t>(),
                result["request-audio-sample-rate"].as<std::uint32_t>());
            if (!format.is_valid()) {
                std::cerr << "invalid audio format (channels/rate/encoding out of range)\n";
                return ParseOutcome::Error;
            }
            config.format = format;
        } else {
            config.format.reset();
        }

        const auto default_codec_name = result["default-codec"].as<std::string>();
        if (default_codec_name == "pcm") {
            config.default_codec = aqua::audio::MediaCodecKind::Pcm;
        } else if (default_codec_name == "opus") {
            config.default_codec = aqua::audio::MediaCodecKind::Opus;
        } else {
            std::cerr << "invalid --default-codec: expected pcm|opus\n";
            return ParseOutcome::Error;
        }

        const auto default_pcm_ms = parse_milliseconds(
            result["default-pcm-packet-duration-ms"].as<std::string>());
        if (!default_pcm_ms || !aqua::net::is_valid_packet_duration_ms(*default_pcm_ms)) {
            std::cerr << "invalid --default-pcm-packet-duration-ms: must be finite and within (0, "
                      << aqua::config::UDP_AUDIO_MAX_PACKET_MS << "] ms\n";
            return ParseOutcome::Error;
        }
        config.default_pcm_packet_duration_ms = *default_pcm_ms;
        const auto default_opus_ms = parse_milliseconds(
            result["default-opus-packet-duration-ms"].as<std::string>());
        if (!default_opus_ms || !aqua::net::is_valid_packet_duration_ms(*default_opus_ms)) {
            std::cerr << "invalid --default-opus-packet-duration-ms: must be finite and within (0, "
                      << aqua::config::UDP_AUDIO_MAX_PACKET_MS << "] ms\n";
            return ParseOutcome::Error;
        }
        if (!aqua::audio::is_product_opus_packet_duration_ms(*default_opus_ms)) {
            std::cerr << "invalid --default-opus-packet-duration-ms: the product offers "
                         "2.5/5/10/20 ms only\n";
            return ParseOutcome::Error;
        }
        config.default_opus_packet_duration_ms = *default_opus_ms;

        const auto default_opus_kbps = result["default-opus-bitrate-kbps"].as<std::uint32_t>();
        constexpr std::uint32_t kOpusKbpsMenu[] = { 32, 64, 80, 96, 128, 160, 192, 256, 320 };
        const bool opus_kbps_ok = std::any_of(std::begin(kOpusKbpsMenu),
            std::end(kOpusKbpsMenu),
            [&](std::uint32_t candidate) { return default_opus_kbps == candidate; });
        if (!opus_kbps_ok) {
            std::cerr << "invalid --default-opus-bitrate-kbps: the product offers "
                         "32/64/80/96/128/160/192/256/320 kbps only\n";
            return ParseOutcome::Error;
        }
        config.default_opus_bitrate_kbps = default_opus_kbps;

        config.allow_pcm_connection = result["allow-pcm-connection"].as<bool>();
        config.allow_opus_connection = result["allow-opus-connection"].as<bool>();
        if (!config.allow_pcm_connection && !config.allow_opus_connection) {
            std::cerr << "invalid --allow-pcm-connection/--allow-opus-connection: at least one codec must stay allowed\n";
            return ParseOutcome::Error;
        }
        if (config.default_codec == audio::MediaCodecKind::Pcm
            && !config.allow_pcm_connection) {
            std::cerr << "invalid --default-codec pcm: --allow-pcm-connection=false forbids "
                         "the session's own codec\n";
            return ParseOutcome::Error;
        }
        if (config.default_codec == audio::MediaCodecKind::Opus
            && !config.allow_opus_connection) {
            std::cerr << "invalid --default-codec opus: --allow-opus-connection=false forbids "
                         "the session's own codec\n";
            return ParseOutcome::Error;
        }

        const auto requested_packet_frames = result["audio-packet-frames"].as<std::uint32_t>();
        if (requested_packet_frames != 0 && requested_packet_frames < kMinPacketFrames) {
            std::cerr << "invalid --audio-packet-frames: must be 0 (use the default duration) or at "
                         "least "
                      << kMinPacketFrames << "\n";
            return ParseOutcome::Error;
        }
        // 快错：显式 F 且格式已知时按**帧**上限拒绝（一帧可跨多个 datagram，
        // 所以不判单包预算；分片是 transport 的职责）。格式走后端默认时留给启动期。
        if (requested_packet_frames != 0 && config.format.has_value()) {
            const auto payload_bytes = config.format->bytes_for_frames(requested_packet_frames);
            if (payload_bytes == 0 || payload_bytes > aqua::config::UDP_AUDIO_MAX_FRAME_BYTES) {
                std::cerr << "invalid --audio-packet-frames: frame payload exceeds the "
                          << aqua::config::UDP_AUDIO_MAX_FRAME_BYTES
                          << " byte frame ceiling for the requested format\n";
                return ParseOutcome::Error;
            }
        }
        // 显式 F 只在会话自己跑 Opus 时受产品帧长菜单约束；PCM 会话的 F 可以是
        // 任意合法几何（请求 Opus 的客户端按 per-codec 默认时长单独成流）。
        if (config.default_codec == audio::MediaCodecKind::Opus
            && requested_packet_frames != 0
            && !aqua::audio::is_product_opus_frame_count(requested_packet_frames)) {
            std::cerr << "invalid --audio-packet-frames for Opus: the product offers "
                         "120/240/480/960 frames (2.5/5/10/20 ms at 48 kHz) only\n";
            return ParseOutcome::Error;
        }
        config.packet_frames = requested_packet_frames;

        const auto capture_mode = result["capture-source"].as<std::string>();
        if (capture_mode != "loopback" && capture_mode != "input") {
            std::cerr << "invalid --capture-source: expected loopback|input\n";
            return ParseOutcome::Error;
        }

        if (result["tcp-port"].as<std::uint16_t>() == 0) {
            std::cerr << "invalid --tcp-port: must be > 0\n";
            return ParseOutcome::Error;
        }
        if (result["session-timeout-ms"].as<std::uint32_t>() == 0) {
            std::cerr << "invalid --session-timeout-ms: must be > 0\n";
            return ParseOutcome::Error;
        }
        if (result["session-reap-interval-ms"].as<std::uint32_t>() == 0) {
            std::cerr << "invalid --session-reap-interval-ms: must be > 0\n";
            return ParseOutcome::Error;
        }

        config.udp_port = result["udp-port"].as<std::uint16_t>();
        if (config.udp_port == 0) {
            std::cerr << "invalid --udp-port: must be > 0\n";
            return ParseOutcome::Error;
        }
        config.session_timeout = std::chrono::milliseconds(result["session-timeout-ms"].as<std::uint32_t>());
        config.session_reap_interval = std::chrono::milliseconds(result["session-reap-interval-ms"].as<std::uint32_t>());
        config.capture.source = (capture_mode == "input")
            ? audio::AudioCaptureSource::INPUT_DEVICE
            : audio::AudioCaptureSource::OUTPUT_LOOPBACK;
        if (result.count("capture-device") != 0) {
            const auto id = result["capture-device"].as<std::string>();
            if (id.empty()) {
                std::cerr << "invalid --capture-device: value must not be empty\n";
                return ParseOutcome::Error;
            }
            config.capture.route = audio::AudioRoute::pin(audio::AudioDeviceId(id));
            if (auto manager = audio::create_device_manager()) {
                const auto direction = config.capture.source == audio::AudioCaptureSource::INPUT_DEVICE
                    ? audio::AudioDeviceDirection::INPUT
                    : audio::AudioDeviceDirection::OUTPUT;
                const auto resolved = manager->resolve(direction, config.capture.route.endpoint_request());
                if (!resolved) {
                    const char* expected = direction == audio::AudioDeviceDirection::INPUT ? "INPUT" : "OUTPUT (loopback)";
                    std::cerr << "invalid --capture-device: cannot resolve the specified " << expected
                              << " capture endpoint (device may not exist or has the wrong direction)\n";
                    return ParseOutcome::Error;
                }
            }
        } else {
            config.capture.route = audio::AudioRoute::follow_system();
        }
        config.tcp_port = result["tcp-port"].as<std::uint16_t>();
        // 逐族绑定：`none` = 关闭该族（控制面与数据面一起关）；否则必须是
        // **本族原生**字面量（v4 槽不收 v6/v4-mapped，反之亦然）。
        const auto ipv4 = parse_family_bind_address(
            result["bind-ipv4"].as<std::string>(), "--bind-ipv4", ::aqua::net::IpFamily::V4);
        if (!ipv4) {
            return ParseOutcome::Error;
        }
        const auto ipv6 = parse_family_bind_address(
            result["bind-ipv6"].as<std::string>(), "--bind-ipv6", ::aqua::net::IpFamily::V6);
        if (!ipv6) {
            return ParseOutcome::Error;
        }
        if (ipv4->empty() && ipv6->empty()) {
            std::cerr << "invalid --bind-ipv4/--bind-ipv6: at least one family must be enabled (both are 'none')\n";
            return ParseOutcome::Error;
        }
        config.ipv4 = *ipv4;
        config.ipv6 = *ipv6;

        if (!apply_log_level_option(result["log-level"].as<std::string>(), log_level)) {
            return ParseOutcome::Error;
        }
        if (result.count("log-file") != 0) {
            log_file = result["log-file"].as<std::string>();
        }

        return ParseOutcome::Run;
    } catch (const std::exception& e) {
        std::cerr << format_exception_message(e) << '\n';
        return ParseOutcome::Error;
    }
}

} // namespace aqua::cli
