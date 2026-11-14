#include "cli_parser_server.h"

#include <aqua_app/cli/cli_version.h>

#include <cxxopts.hpp>

#include <chrono>
#include <cstdint>
#include <iostream>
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

} // namespace

ParseOutcome parse_server_cli(int argc, char** argv, runtime::ServerRuntimeConfig& config,
    LogLevel& log_level, std::string& log_file)
{
    cxxopts::Options options("aqua_server", "Aqua audio server (TCP control + UDP data plane)");
    // clang-format off: cxxopts 选项链刻意一选项一行；formatter 的 BinPack 输出不可读。
    options.add_options()
        ("ipv4", "IPv4 address the server binds to. The **same address** serves both planes: the TCP control plane (--tcp-port) and the UDP data plane (--udp-port). Use 'none' to disable IPv4 entirely (both planes). Default 0.0.0.0 (all IPv4 interfaces).",
            cxxopts::value<std::string>()->default_value(aqua::config::DEFAULT_UDP_IPV4))
        ("ipv6", "IPv6 address the server binds to, shared by both planes. Use 'none' to disable IPv6 entirely. Default :: (all IPv6 interfaces); the socket is IPv6-only, so ::ffff: addresses never enter the system. A link-local address needs its own zone id (e.g. fe80::1%24).",
            cxxopts::value<std::string>()->default_value(aqua::config::DEFAULT_UDP_IPV6))
        ("tcp-port", "TCP port (1..65535) of the control plane, where clients connect to start and stop sessions. Both families share it. Default 50051.",
            cxxopts::value<std::uint16_t>()->default_value(std::to_string(kDefaultRpcPort)))
        ("udp-port", "UDP port (1..65535) of the audio data plane, shared by the IPv4 and IPv6 sockets. It carries audio frames and the Heartbeat keepalive; clients learn it from the handshake. Default 50051, the same number as --tcp-port (TCP and UDP are different protocol spaces, so one number can serve both).",
            cxxopts::value<std::uint16_t>()->default_value(std::to_string(kDefaultUdpPort)))
        ("codec", "Session codec: pcm|opus. Sets the server's own stream and what a client that states no preference gets. A client may still negotiate the other codec when the frame geometry allows it (PCM is a passthrough of the same samples, Opus re-encodes them), so PCM-low-latency and Opus-bandwidth-saving receivers can coexist. Default pcm.",
            cxxopts::value<std::string>()->default_value("pcm"))
        ("audio-encoding", "PCM sample encoding for the stream; allowed values: s16|s24|s32|f32|u8. Must be set together with --audio-channels and --audio-sample-rate; omit all three to use the capture device's default format.",
            cxxopts::value<std::string>())
        ("audio-channels", "Number of audio channels in the stream. Must be set together with --audio-encoding and --audio-sample-rate; omit all three to use the capture device's default format.",
            cxxopts::value<std::uint32_t>())
        ("audio-sample-rate", "Sample rate in Hz for the stream. Must be set together with --audio-encoding and --audio-channels; omit all three to use the capture device's default format.",
            cxxopts::value<std::uint32_t>())
        ("dispatch-source", "Where the sender takes frames from: ring|queue. Default ring: a shared PCM block ring where each stream cuts its own frame size, which per-stream packet durations require. \"queue\" is the older single-frame-size path, kept for comparison.",
            cxxopts::value<std::string>()->default_value("ring"))
        ("packet-duration-ms", "Packet duration in milliseconds: the audio-domain knob. The server derives F = floor(ms x sample_rate / 1000) and reports the actual duration in the handshake (44.1 kHz cannot represent 2 ms exactly: 88 frames = 1.995 ms). Opus accepts 2.5/5/10/20 ms (product menu); PCM accepts any duration whose frame fits the 8 KiB frame ceiling. 0 = the codec product default (PCM 2 ms, Opus 5 ms). Frames above the datagram budget are fragmented by the transport. Cannot be combined with --audio-packet-frames.",
            cxxopts::value<double>()->default_value("0"))
        ("audio-packet-frames", "Explicit sample-frame count F packed into each UDP audio packet, for dev/AB runs; 0 = derive F from --packet-duration-ms (or the codec default). Must be 16 or more and fit the 8 KiB frame ceiling (a frame may span several datagrams). F is the latency/packet-rate trade-off: it is both the playout window's slot granularity and how often the server sends - halving F halves per-packet latency but doubles packets/s and makes the stream more sensitive to loss. F is fixed for the lifetime of the server.",
            cxxopts::value<std::uint32_t>()->default_value("0"))
        ("capture", "What the server captures; allowed values: loopback|input. loopback (default) records the system OUTPUT mix, so it needs an OUTPUT device; input records from a microphone or INPUT device. The choice also fixes which direction --capture-device-id resolves in.",
            cxxopts::value<std::string>()->default_value("loopback"))
        ("capture-device-id", "Pin capture to this device instead of following the system default. Must match the --capture direction (an OUTPUT device for loopback, an INPUT device for input); list available IDs with --list-devices. Unlike the client, a pinned capture source is strict: if it becomes unavailable the server stops rather than silently substituting another source.",
            cxxopts::value<std::string>())
        ("session-timeout-ms", "How long a client may stay silent (no proto Keepalive) before the server considers its session gone and removes it. Value in milliseconds, must be greater than 0. Default 5000ms. Should be several times the client keepalive interval (1000ms) so a single lost ping does not drop the session.",
            cxxopts::value<std::uint32_t>()->default_value(std::to_string(aqua::config::SESSION_TIMEOUT.count())))
        ("session-reap-interval-ms", "How often the server scans for sessions that have been silent longer than --session-timeout-ms. Value in milliseconds, must be greater than 0. Default 200ms. It only controls how promptly an already-dead session is reclaimed, so keep it at or below --session-timeout-ms.",
            cxxopts::value<std::uint32_t>()->default_value(std::to_string(aqua::config::SESSION_REAP_INTERVAL.count())))
        ("audio-queue-capacity", "Capacity (9..4096, default 48) of the buffer between audio capture and the network sender, measured in audio-packet slots. It absorbs capture/dispatch scheduling hiccups; it adds no steady-state latency because the queue stays near empty, and only delays audio if it actually fills up. Raise it if the capture thread and the network worker are scheduled on the same core. The lower bound (9) must exceed the pacing catch-up depth (8) so the queue cannot overflow before catch-up can drain it.",
            cxxopts::value<std::uint32_t>()->default_value(std::to_string(aqua::config::DEFAULT_AUDIO_QUEUE_CAPACITY_SLOTS)))
        ("log-level", "Verbosity of log output; allowed values: trace|debug|info|warn|error|fatal.",
            cxxopts::value<std::string>()->default_value(aqua::log_level_name(aqua::default_log_level())))
        ("log-file", "Tee all log output to this file as well as the console (created/truncated at startup: one file per run). The file receives exactly the same stream as the console, so verbosity is still controlled by --log-level; to keep the console quiet while capturing everything, redirect stdout (e.g. `> NUL`).",
            cxxopts::value<std::string>())
        ("list-devices", "List available INPUT and OUTPUT audio devices with their IDs and default formats, then exit.",
            cxxopts::value<bool>()->default_value("false"))
        ("h,help", "Print this help text and exit.")
        ("version", "Print the server version and exit.",
            cxxopts::value<bool>()->default_value("false"));
    // clang-format on

    try {
        auto result = options.parse(argc, argv);
        if (result.count("help") != 0) {
            std::cout << options.help() << '\n';
            return ParseOutcome::Help;
        }

        if (result["version"].as<bool>()) {
            std::cout << "aqua_server " AQUA_SERVER_CLI_VERSION << '\n';
            return ParseOutcome::Version;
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

        const bool has_encoding = result.count("audio-encoding") != 0;
        const bool has_channels = result.count("audio-channels") != 0;
        const bool has_sample_rate = result.count("audio-sample-rate") != 0;
        const bool any_format_option = has_encoding || has_channels || has_sample_rate;
        if (any_format_option && !(has_encoding && has_channels && has_sample_rate)) {
            std::cerr << "--audio-encoding, --audio-channels and --audio-sample-rate must be specified together; omit all three for backend default\n";
            return ParseOutcome::Error;
        }
        if (any_format_option) {
            const auto enc = parse_encoding(result["audio-encoding"].as<std::string>());
            if (!enc) {
                std::cerr << "invalid --audio-encoding\n";
                return ParseOutcome::Error;
            }
            const auto format = make_format(*enc,
                result["audio-channels"].as<std::uint32_t>(),
                result["audio-sample-rate"].as<std::uint32_t>());
            if (!format.is_valid()) {
                std::cerr << "invalid audio format (channels/rate/encoding out of range)\n";
                return ParseOutcome::Error;
            }
            config.format = format;
        } else {
            config.format.reset();
        }

        const auto capture_mode = result["capture"].as<std::string>();
        if (capture_mode != "loopback" && capture_mode != "input") {
            std::cerr << "invalid --capture: expected loopback|input\n";
            return ParseOutcome::Error;
        }

        const auto requested_packet_frames = result["audio-packet-frames"].as<std::uint32_t>();
        const auto requested_packet_ms = result["packet-duration-ms"].as<double>();
        if (requested_packet_ms < 0.0 || requested_packet_ms > 100.0) {
            std::cerr << "invalid --packet-duration-ms: must be 0 (unset) or within (0, 100] ms\n";
            return ParseOutcome::Error;
        }
        if (requested_packet_ms > 0.0 && requested_packet_frames != 0) {
            std::cerr << "--packet-duration-ms and --audio-packet-frames are mutually exclusive: "
                         "the duration derives F, so give only one of them\n";
            return ParseOutcome::Error;
        }
        config.packet_duration_ms = requested_packet_ms;
        if (requested_packet_frames != 0 && requested_packet_frames < kMinPacketFrames) {
            std::cerr << "invalid --audio-packet-frames: must be 0 (derive from duration) or at "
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

        const auto queue_capacity_slots = result["audio-queue-capacity"].as<std::uint32_t>();
        if (queue_capacity_slots < kMinAudioQueueCapacitySlots
            || queue_capacity_slots > kMaxAudioQueueCapacitySlots) {
            std::cerr << "invalid --audio-queue-capacity: expected "
                      << kMinAudioQueueCapacitySlots << ".." << kMaxAudioQueueCapacitySlots
                      << " (must exceed the pacing catch-up depth, or the queue drops frames "
                         "before catch-up can ever fire)\n";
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

        const auto codec_name = result["codec"].as<std::string>();
        if (codec_name == "pcm") {
            {
        const auto source = result["dispatch-source"].as<std::string>();
        if (source == "queue") {
            config.dispatch_from_block_ring = false;
        } else if (source != "ring") {
            std::cerr << "invalid --dispatch-source: expected ring|queue\n";
            return ParseOutcome::Error;
        }
    }
    config.codec = aqua::audio::MediaCodecKind::Pcm;
        } else if (codec_name == "opus") {
            config.codec = aqua::audio::MediaCodecKind::Opus;
        } else {
            std::cerr << "invalid --codec: expected pcm|opus\n";
            return ParseOutcome::Error;
        }
        if (config.codec == audio::MediaCodecKind::Opus) {
            // 产品档位（architecture.md §6.4）：40/60 ms 编码器支持，但产品不开放。
            const auto is_product_ms = [](double ms) {
                return ms == 2.5 || ms == 5.0 || ms == 10.0 || ms == 20.0;
            };
            if (requested_packet_ms > 0.0 && !is_product_ms(requested_packet_ms)) {
                std::cerr << "invalid --packet-duration-ms for Opus: the product offers "
                             "2.5/5/10/20 ms only\n";
                return ParseOutcome::Error;
            }
            if (requested_packet_frames != 0
                && !aqua::audio::is_product_opus_frame_count(requested_packet_frames)) {
                std::cerr << "invalid --audio-packet-frames for Opus: the product offers "
                             "120/240/480/960 frames (2.5/5/10/20 ms at 48 kHz) only\n";
                return ParseOutcome::Error;
            }
        }
        config.frame_count = requested_packet_frames;
        config.udp_port = result["udp-port"].as<std::uint16_t>();
        if (config.udp_port == 0) {
            std::cerr << "invalid --udp-port: must be > 0\n";
            return ParseOutcome::Error;
        }
        config.session_timeout = std::chrono::milliseconds(result["session-timeout-ms"].as<std::uint32_t>());
        config.session_reap_interval = std::chrono::milliseconds(result["session-reap-interval-ms"].as<std::uint32_t>());
        config.audio_queue_capacity_slots = queue_capacity_slots;
        config.capture.source = (capture_mode == "input")
            ? audio::AudioCaptureSource::INPUT_DEVICE
            : audio::AudioCaptureSource::OUTPUT_LOOPBACK;
        if (result.count("capture-device-id") != 0) {
            const auto id = result["capture-device-id"].as<std::string>();
            if (id.empty()) {
                std::cerr << "invalid --capture-device-id: value must not be empty\n";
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
                    std::cerr << "invalid --capture-device-id: cannot resolve the specified " << expected
                              << " capture endpoint (device may not exist or has the wrong direction)\n";
                    return ParseOutcome::Error;
                }
            }
        } else {
            config.capture.route = audio::AudioRoute::follow_system();
        }
        config.tcp_port = result["tcp-port"].as<std::uint16_t>();
        // 逐族绑定：`none` = 关闭该族（控制面与数据面一起关，D8）；否则必须是
        // **本族原生**字面量（v4 槽不收 v6/v4-mapped，反之亦然）。
        const auto ipv4 = parse_family_bind_address(
            result["ipv4"].as<std::string>(), "--ipv4", ::aqua::net::IpFamily::V4);
        if (!ipv4) {
            return ParseOutcome::Error;
        }
        const auto ipv6 = parse_family_bind_address(
            result["ipv6"].as<std::string>(), "--ipv6", ::aqua::net::IpFamily::V6);
        if (!ipv6) {
            return ParseOutcome::Error;
        }
        if (ipv4->empty() && ipv6->empty()) {
            std::cerr << "invalid --ipv4/--ipv6: at least one family must be enabled (both are 'none')\n";
            return ParseOutcome::Error;
        }
        config.ipv4 = *ipv4;
        config.ipv6 = *ipv6;

        const auto parsed_log_level = aqua::string_to_log_level_enum(result["log-level"].as<std::string>());
        if (!parsed_log_level) {
            std::cerr << "invalid --log-level: expected trace|debug|info|warn|error|fatal\n";
            return ParseOutcome::Error;
        }
        log_level = *parsed_log_level;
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
