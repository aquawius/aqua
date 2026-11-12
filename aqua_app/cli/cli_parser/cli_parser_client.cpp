#include "cli_parser_client.h"

#include <aqua_app/cli/cli_version.h>

#include "aqua/net/control/control_config.h"
#include "aqua/runtime/client_runtime.h"

#include <cxxopts.hpp>

#include <cstdint>
#include <format>
#include <iostream>
#include <string>

namespace aqua::cli {
namespace {

    void print_output_devices(const aqua::audio::AudioDeviceManager& manager)
    {
        const auto devices = manager.enumerate(aqua::audio::AudioDeviceDirection::OUTPUT);
        std::cout << "[OUTPUT] devices (" << devices.size() << ")\n";
        for (const auto& device : devices) {
            std::cout << "  " << (device.is_default ? "* " : "  ")
                      << device.name << "\n"
                      << "      id: " << device.id.value() << "\n";
            const auto format = manager.default_format(aqua::audio::AudioDeviceDirection::OUTPUT, device.id);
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

ParseOutcome parse_client_cli(int argc, char** argv, runtime::ClientRuntimeConfig& config,
    LogLevel& log_level, std::string& log_file)
{
    cxxopts::Options options("aqua_client", "Aqua audio client (TCP control + UDP data plane)");
    // clang-format off: cxxopts 选项链刻意一选项一行；formatter 的 BinPack 输出不可读。
    options.add_options()
        ("rpc-ip", "IP address of the server to connect to (its TCP control-plane address). Required. Must be a concrete IP literal (IPv4 or IPv6) - DNS host names are not resolved and wildcard addresses are rejected.",
            cxxopts::value<std::string>())
        ("rpc-port", "TCP port (1..65535) of the server's TCP control plane, which carries Connect / Disconnect / Keepalive. Default 50051. The UDP audio port is learned from the server over gRPC, not from this option.",
            cxxopts::value<std::uint16_t>()->default_value(std::to_string(kDefaultRpcPort)))
        ("udp-force-port", "UDP port (1..65535) to use instead of the one the server advertised; useful when a NAT or port-forward requires a different port. Defaults to the server-advertised port.",
            cxxopts::value<std::uint16_t>())
        ("client-name", "Client name sent to the server, used only for identification and logging (1..128 bytes). Default 'aqua-client'.",
            cxxopts::value<std::string>()->default_value(aqua::config::DEFAULT_CLIENT_NAME))
        ("jb-no-rate-control", "Disable the continuous rate actuator and take the identity playout path instead: the jitter buffer then hands slots to the device untouched. This is the only mode in which the bytes the buffer plays are the bytes it stored, so it is what --playout-store-check requires. It also removes the resampler one-frame group delay. Normal playback should leave rate control on.",
            cxxopts::value<bool>()->default_value("false"))
        ("jb-rate-control", "Enable the continuous rate actuator (default false while it is being validated): instead of skipping or repeating a whole slot to correct the water level, adjust playback speed by up to 0.5% (inaudible) through a cubic fractional resampler. Step corrections remain as the emergency fallback above warning_high and below normal_low, because a real capture/playback clock difference can exceed what 0.5% can absorb.",
            cxxopts::value<bool>()->default_value("true"))
        ("request-codec", "Ask the server for this session codec: pcm|opus. Empty (default) = no preference, follow whatever the server runs. The server may refuse; the reason is reported. A second codec can be served only when the frame geometry stays the same, because one capture frame cannot be repacketized per client.",
            cxxopts::value<std::string>()->default_value(""))
        ("request-packet-ms", "Ask for this packet duration in milliseconds (0 = no preference). Must match the server's own packet duration; a different one would need per-client repacketization.",
            cxxopts::value<double>()->default_value("0"))
        ("request-opus-kbps", "Ask for this Opus bitrate (0 = no preference; Opus only).",
            cxxopts::value<std::uint32_t>()->default_value("0"))
        ("jb-capacity-ms", "Playback jitter buffer capacity in MILLISECONDS (default 110; 4..2000). This is the authoritative latency/stability dial: one capacity covers the same physical buffer whether the session is PCM (F=175, 3.65ms slots) or Opus (F=480, 10ms slots), so switching codec no longer silently changes how much buffer you have. Converted to slots at connect time with the session frame size.",
            cxxopts::value<double>()->default_value(std::to_string(aqua::config::JB_DEFAULT_CAPACITY_MS)))
        ("jb-min-target-ms", "Hard lower bound in MILLISECONDS for the adaptive target (default 11ms). The effective floor is max(this, geometric floor), and the geometric floor (one playback pull + one 10ms capture block) always wins - it exists for the same reason as this knob: the buffer must cover one consumption burst plus one production burst. Raise it to buy a higher latency floor on a link that keeps underrunning;",
            cxxopts::value<double>()->default_value(std::to_string(aqua::config::JB_ADAPTIVE_DEFAULT_MIN_TARGET_MS)))
        ("jb-stall-peak-cap", "Upper bound in slots for the stall-peak term of the adaptive target (default 12.0; only used when adaptive jitter is on). A stall is a recovery-risk signal that already happened, not a new steady-state latency requirement, so this value decides how much target one isolated large stall may buy: margin = max(tail_margin, min(recent_worst_gap/packet_ms + 1, this cap)). 12 slots = 44ms at 3.646ms packets and reaches into the third observed stall band (19-25ms normal, 30-34ms scheduling, 50ms+ genuine incidents); the previous 8 slots (29ms) stopped short of that last band and left it entirely to the underrun penalty, concealment and reanchor. It matches the value used by jitter_buffer_control_design.md section 9 for Wi-Fi. 0 disables the stall-peak term entirely (margin falls back to the pure tail term), which is the cleanest way to isolate how much of the target comes from the peak term. Negative values silently fall back to the default.",
            cxxopts::value<double>()->default_value(std::format("{:g}", aqua::config::JB_ADAPTIVE_STALL_PEAK_CAP_SLOTS)))
        ("jb-stall-decay", "Decay speed in ms/s for the tracked worst-case stall gap (default 5.0; only used when adaptive jitter is on). This is 'how long a peak is remembered': the peak is refreshed to max(peak, this gap) on every stall and decays linearly at this rate otherwise. Deliberately slow, because the target workload is INTERMITTENT links (Wi-Fi that is rock steady most of the time and then stalls hard): decaying too fast forgets the lesson between two storms, so every storm has to be re-learned by underrunning first. At 5ms/s a 40ms peak takes 8s to reach zero and a 170ms incident 34s, which spans typical lulls; the price is that the target stays high longer after one big incident. Smaller keeps sparse stalls remembered for longer; larger forgets faster (latency recovers sooner) but may dip too low between sparse stalls and underrun again. 0 keeps the peak forever, turning 'recent worst gap' into 'historical worst gap' - an extreme that reproduces target-pinning symptoms. Negative values silently fall back to the default.",
            cxxopts::value<double>()->default_value(std::format("{:g}", aqua::config::JB_ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC)))
        ("jb-stall-threshold", "Stall gate in packet periods (default 5.0; only used when adaptive jitter is on). An arrival gap longer than this many packet periods counts as a time discontinuity: it stays out of the RFC 3550 jitter estimate J and is only counted (and fed to the stall-peak tracker). It must stay above the burst inter-burst gap (~2.7 packet periods) or normal burst sending gets misclassified as a stall. <= 0 DISABLES the gate so every gap goes into J, i.e. raw RFC 3550 behaviour - this is the only A/B switch for 'does excluding stalls from J actually help'.",
            cxxopts::value<double>()->default_value(std::format("{:g}", aqua::config::JB_ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS)))
        ("jb-underrun-penalty", "Slots added to the adaptive target's LOWER BOUND per audible underrun event (default 1.0, cumulative cap 6 slots, decaying at 0.5 slot/s; only used when adaptive jitter is on). Only gaps that concealment cannot cover (past the repeat-last cap) count - isolated short gaps are masked and buy no delay. The tail-quantile predictor cannot cover random tails or packet loss; this feedback term covers that hole. It raises the floor instead of adding to the margin, so a high tail term is not double-counted, and it stays 0 on a clean link. 0 DISABLES the whole underrun feedback loop, which is the key control when separating how much the predictive term and the feedback term each contribute. Negative values silently fall back to the default.",
            cxxopts::value<double>()->default_value(std::format("{:g}", aqua::config::JB_ADAPTIVE_UNDERRUN_PENALTY_SLOTS)))
        ("jb-fixed-target", "Disable the adaptive jitter target: use the fixed target and startup water levels (0.60 / 0.50 of capacity) instead of adapting to measured arrival jitter. Default is adaptive. Useful as an A/B baseline when tuning.",
            cxxopts::value<bool>()->default_value("false"))
        ("jb-no-conceal", "Disable PCM concealment: play silence for missing packets instead of repeating the last valid packet with a short fade-out (up to 5 packets, then silence). Default is concealment on. Turn it off if you would rather hear dropouts than smeared audio.",
            cxxopts::value<bool>()->default_value("false"))
        ("jb-no-splice", "Disable splice crossfade: use hard whole-packet splices at DROP landings, FILL replays, concealment edges, silence transitions and post-reanchor holds (v1 behaviour). Default is crossfade on (1.33ms fade from the last played sample; output samples only, timeline and control untouched). Turn it off for a bit-exact A/B of whether crossfade smears transients.",
            cxxopts::value<bool>()->default_value("false"))
        ("jb-trace", "Log one line per received audio packet on the push strand (seq, RTP timestamp, arrival time, jitter, P99 tail, stall peak, resulting target and lead), so a real field run can be replayed offline (tests/audio/jitter_trace_replay_test.cpp via AQUA_JB_TRACE). Off by default: ~274 lines/s (~1.5MB/min, ~90MB/h) - pair it with --log-file, and be ready to redirect stdout (the console cannot usefully display a firehose). Requires --log-level trace: the lines are trace level, and a startup warning is printed if the level filters them out.",
            cxxopts::value<bool>()->default_value("false"))
        ("packet-store-audit", "P1.2 shadow audit: feed every received audio packet to a second, independent net::PacketStore and compare payloads byte for byte, then report push/ok/mismatch/holes/extension-mismatch on the psa{} diagnostics line. It never influences playback, and it is off by default because the extra copy costs one packet per arrival. Use it to prove the store agrees with the current path before the store replaces the jitter buffer storage.",
            cxxopts::value<bool>()->default_value("false"))
        ("drop-audio-percent", "TEST ONLY: inject artificial loss on the audio path by discarding this percentage of received audio packets (0..100, default 0 = no injection and no cost). Dropped packets are dropped after the arrival estimator has already seen them, so the adaptive target does not react - the point is to isolate how playback behaves around a gap, not to simulate a network. Selection is a deterministic hash of the sequence number, so two runs with the same frame size and percentage drop exactly the same packets. Control-plane traffic is unaffected.",
            cxxopts::value<double>()->default_value("0"))
        ("legacy-jitter-buffer", "Play from the jitter buffer instead of the PacketStore. This is the pre-P3.60 path, kept for offline byte-for-byte comparison and as an escape hatch; it is the only way back to it. Also implied by --jb-no-rate-control, whose identity path only exists there.",
            cxxopts::value<bool>()->default_value("false"))
        ("playout-store", "Deprecated no-op: the PacketStore is the default path now; use --legacy-jitter-buffer to go back. Kept so existing command lines keep working.",
            cxxopts::value<bool>()->default_value("false"))
        ("playout-store-check", "P1.3 playout-side check: feed every received PCM packet to a second net::PacketStore, then for each slot the jitter buffer actually plays, pull the packet with that sequence out and compare the bytes. The jitter buffer stays authoritative - this measures whether the store holds the same bytes it would need to replace it. Reported as psc{slot same diff absent}; diff must stay 0, absent counts slots the store no longer holds. Ignored for Opus, where decode order makes the comparison meaningless.",
            cxxopts::value<bool>()->default_value("false"))
        ("media-transport", "Audio path: udp|tcp. udp (default) is low latency, has no head-of-line blocking, and relies on the jitter buffer to hide loss. tcp opens a second connection to the same control port and receives the identical frames reliably - the option for NAT/firewall setups that drop UDP - at the cost of head-of-line blocking on loss.", cxxopts::value<std::string>()->default_value("udp"))
        ("playback-buffer-frames", "Requested playback device I/O granularity in sample frames; default 0 asks the backend for the SMALLEST period the device allows, i.e. the lowest latency this option can reach. This is the AUDIO-LAYER buffer, NOT the network packet size: the per-packet sample frame count F is derived from the MTU budget (1400B payload, capped at 5ms) and is chosen by the server. The two only meet in the jitter buffer's geometric floor, ceil(device callback frames / F) + 1 -- 'how many network packets one callback drains' -- which is also a hard lower bound on the adaptive target (ADR-3); shrinking it lowers the device term and the floor together but does not change what one slot is worth in milliseconds (that is F). On WASAPI the request is rounded to the nearest multiple of the engine fundamental period and clamped to [minimum, maximum] (IAudioClient3); the engine default period -- usually the 10ms shared-engine tick, about 480 frames at 48kHz -- is deliberately NOT what 0 means, pass that frame count explicitly to get it back. The trade is real-time scheduling headroom: a period the CPU cannot keep up with shows up as device-level glitches, which the jitter buffer can neither observe nor conceal.",
            cxxopts::value<std::uint32_t>()->default_value("0"))
        ("playback-device-id", "Pin playback to this OUTPUT device instead of following the system default; list available IDs with --list-devices. While pinned the OS output switcher no longer re-routes Aqua (the stream is bound to that endpoint); omit this flag to hand routing back to the OS. Ignored if the device cannot be resolved as an OUTPUT endpoint.",
            cxxopts::value<std::string>())
        ("log-level", "Verbosity of log output; allowed values: trace|debug|info|warn|error|fatal. 'debug' additionally prints a one-line diagnostics snapshot once per second.",
            cxxopts::value<std::string>()->default_value(aqua::log_level_name(aqua::default_log_level())))
        ("log-file", "Tee all log output to this file as well as the console (created/truncated at startup: one file per run). The file receives exactly the same stream as the console, so verbosity is still controlled by --log-level; to keep the console quiet while capturing everything, redirect stdout (e.g. `> NUL`).",
            cxxopts::value<std::string>())
        ("list-devices", "List available OUTPUT playback devices with their IDs and default formats, then exit.",
            cxxopts::value<bool>()->default_value("false"))
        ("h,help", "Print this help text and exit.")
        ("version", "Print the client version and exit.",
            cxxopts::value<bool>()->default_value("false"));
    // clang-format on

    try {
        auto result = options.parse(argc, argv);
        if (result.count("help") != 0) {
            std::cout << options.help() << '\n';
            return ParseOutcome::Help;
        }

        if (result["version"].as<bool>()) {
            std::cout << "aqua_client " AQUA_CLIENT_CLI_VERSION << '\n';
            return ParseOutcome::Version;
        }

        if (result["list-devices"].as<bool>()) {
            auto manager = audio::create_device_manager();
            if (!manager) {
                std::cerr << "audio device enumeration is unavailable on this platform\n";
                return ParseOutcome::Error;
            }
            print_output_devices(*manager);
            return ParseOutcome::ListDevices;
        }

        if (result.count("rpc-ip") == 0) {
            std::cerr << "missing required option --rpc-ip\n";
            return ParseOutcome::Error;
        }
        // 速率控制默认是**开**的（帮助文字曾写 false，与代码不符，已改正）。
        // --jb-no-rate-control 显式关闭，用于需要恒等直通（逐字节对账）的场合。
        config.jb_rate_control = !result["jb-no-rate-control"].as<bool>();
        config.jb_capacity_ms = result["jb-capacity-ms"].as<double>();
        // 握手偏好（V4 P3）：空/0 = 不表态。
        {
            const auto codec_name = result["request-codec"].as<std::string>();
            if (codec_name == "pcm") {
                config.request_codec = aqua::audio::MediaCodecKind::Pcm;
            } else if (codec_name == "opus") {
                config.request_codec = aqua::audio::MediaCodecKind::Opus;
            } else if (!codec_name.empty()) {
                std::cerr << "invalid --request-codec: expected pcm|opus or empty\n";
                return ParseOutcome::Error;
            }
            const auto requested_ms = result["request-packet-ms"].as<double>();
            if (requested_ms < 0.0 || requested_ms > 100.0) {
                std::cerr << "invalid --request-packet-ms: expected 0 or (0, 100]\n";
                return ParseOutcome::Error;
            }
            config.request_packet_us = static_cast<std::uint32_t>(requested_ms * 1000.0 + 0.5);
            config.request_opus_bitrate_kbps = result["request-opus-kbps"].as<std::uint32_t>();
        }
        config.jb_adaptive_target = !result["jb-fixed-target"].as<bool>();
        config.jb_pcm_concealment = !result["jb-no-conceal"].as<bool>();
        config.jb_splice_enabled = !result["jb-no-splice"].as<bool>();
        config.jb_packet_trace = result["jb-trace"].as<bool>();
        config.packet_store_audit = result["packet-store-audit"].as<bool>();
        config.playout_store_check = result["playout-store-check"].as<bool>();
        // 恒等直通（逐字节对账）只在 JB 路径上成立：jb-no-rate-control 隐含 legacy，
        // 否则它会在 store 路径上静默无效。
        const bool legacy = result["legacy-jitter-buffer"].as<bool>()
            || result["jb-no-rate-control"].as<bool>();
        config.playout_from_store = !legacy;
        // --playout-store 曾是开关，现在是 no-op：e2e 脚本还在传，删了会让老命令行直接报错。
        if (result["playout-store"].as<bool>() && !legacy) {
            std::cerr << "note: --playout-store is now the default and has no effect; "
                         "use --legacy-jitter-buffer to go back to the jitter buffer\n";
        }
        // 这个模式比的正是"JB 播的字节"与"store 存的字节"，store 模式下无意义。
        if (config.playout_store_check && !legacy) {
            throw std::invalid_argument(
                "--playout-store-check needs --legacy-jitter-buffer: it compares the jitter "
                "buffer's played bytes against the store, and the store path does not play "
                "through the buffer at all");
        }
        config.drop_audio_percent = result["drop-audio-percent"].as<double>();
        if (config.drop_audio_percent < 0.0 || config.drop_audio_percent > 100.0) {
            throw std::invalid_argument("--drop-audio-percent must be within 0..100");
        }

        // 数据面传输（S8）：只影响音频走哪条通道，控制面恒为 TCP。
        const auto transport = result["media-transport"].as<std::string>();
        if (transport == "tcp") {
            config.media_transport = aqua::runtime::MediaTransportKind::Tcp;
        } else if (transport == "udp") {
            config.media_transport = aqua::runtime::MediaTransportKind::Udp;
        } else {
            std::cerr << "aqua_client: --media-transport must be udp or tcp\n";
            return ParseOutcome::Error;
        }
        config.jb_min_target_ms = result["jb-min-target-ms"].as<double>();
        config.jb_stall_peak_cap_slots = result["jb-stall-peak-cap"].as<double>();
        config.jb_stall_peak_decay_ms_per_sec = result["jb-stall-decay"].as<double>();
        config.jb_stall_threshold_packets = result["jb-stall-threshold"].as<double>();
        config.jb_underrun_penalty_slots = result["jb-underrun-penalty"].as<double>();
        // 来源记录（显式指定 vs 取默认）：只喂启动期那行 effective config 诊断
        // （client_main），不参与任何运行时决策。
        {
            auto& prov = config.jb_option_provenance;
            prov.stall_peak_cap = result.count("jb-stall-peak-cap") != 0;
            prov.stall_decay = result.count("jb-stall-decay") != 0;
            prov.stall_threshold = result.count("jb-stall-threshold") != 0;
            prov.underrun_penalty = result.count("jb-underrun-penalty") != 0;
            prov.splice = result.count("jb-no-splice") != 0;
        }
        config.rpc_ip = result["rpc-ip"].as<std::string>();
        config.rpc_port = result["rpc-port"].as<std::uint16_t>();
        config.client_name = result["client-name"].as<std::string>();

        // --jb-capacity 的下限是结构性的（低于 4 时五个水位带无法保持严格序），
        // 上限只是护栏。
        // min-target 不做区间限制：低于几何地板时被地板无条件托底，高于 capacity
        // 时被 floor_target() 夹回容量（另有 soft warning）。
        // stall-peak-cap / stall-decay / underrun-penalty 同样不做区间限制：这三项
        // 的 0 与负值语义**不同**（0 = 关闭该机制，负值 = 退回默认），做区间检查会把
        // 极值实验的唯一入口砍掉——而极值实验正是这几个旋钮存在的理由。
        // stall-threshold 是例外：它的 ≤ 0（含负值）一律 = 关检测，没有"退回默认"这一档
        // （实现见 jitter_estimator.cpp：stall_threshold_packet_periods > 0 才取用）。
        // 0 = 由 --jb-capacity-ms 推导（毫秒是权威单位）；非 0 才是显式槽覆盖。
        if (config.jb_capacity_slots != 0
            && (config.jb_capacity_slots < aqua::config::JB_MIN_CAPACITY_SLOTS
                || config.jb_capacity_slots > kMaxJbCapacitySlots)) {
            std::cerr << "invalid --jb-capacity: expected " << aqua::config::JB_MIN_CAPACITY_SLOTS
                      << ".." << kMaxJbCapacitySlots
                      << " (below " << aqua::config::JB_MIN_CAPACITY_SLOTS
                      << " the five water-level bands cannot stay strictly ordered)\n";
            return ParseOutcome::Error;
        }
        // soft warning（不阻断）：min-target 高于 capacity 会被 floor_target()
        // 钳到容量，起步 target 直接顶满环、毫无抖动余量——几乎必然是填错了
        // 数量级，值得出声提醒而不是静默钳制。
        if (config.jb_min_target_slots != 0 && config.jb_capacity_slots != 0
            && config.jb_min_target_slots > config.jb_capacity_slots) {
            std::cerr << "warning: --jb-min-target " << config.jb_min_target_slots
                      << " exceeds --jb-capacity " << config.jb_capacity_slots
                      << "; the floor will be clamped to capacity and playback will start"
                      << " pinned at a full buffer with no jitter headroom\n";
        }
        // 端点规则只有一份：Core 的 runtime::validate_client_endpoint（C API / JNI 也走它，
        // 见 client_runtime.h）。这里只把"原因"转成 CLI 的失败退出 —— 此前这段手抄了一份
        // 等价规则却抄漏了 v4-mapped，于是 --rpc-ip ::ffff:127.0.0.1 能过 CLI、到 Core 才被拒。
        if (const auto endpoint_error = runtime::validate_client_endpoint(config)) {
            std::cerr << "invalid --rpc-ip/--rpc-port: " << *endpoint_error << "\n";
            return ParseOutcome::Error;
        }
        if (result.count("udp-force-port") != 0) {
            const auto port = result["udp-force-port"].as<std::uint16_t>();
            if (port == 0) {
                std::cerr << "invalid --udp-force-port: must be > 0\n";
                return ParseOutcome::Error;
            }
            config.udp_force_port = port;
        } else {
            config.udp_force_port.reset();
        }
        // 不变量本身由 Core 的 validate_client_identity 守（cli_parser_client 是唯一
        // 非 CLI 入口无法复用的地方）；CLI 只做消息转译，把 Core 的原因写清楚。
        if (const auto identity_error = aqua::runtime::validate_client_identity(config)) {
            std::cerr << "invalid --client-name: " << *identity_error << "\n";
            return ParseOutcome::Error;
        }
        const auto parsed_log_level = aqua::string_to_log_level_enum(result["log-level"].as<std::string>());
        if (!parsed_log_level) {
            std::cerr << "invalid --log-level: expected trace|debug|info|warn|error|fatal\n";
            return ParseOutcome::Error;
        }
        log_level = *parsed_log_level;
        if (result.count("log-file") != 0) {
            log_file = result["log-file"].as<std::string>();
        }
        // 回放设备 I/O 粒度（采样帧）。0 = 取设备允许的最小周期（最低延迟）。
        // 这是**音频层**缓冲，与链路层每包帧数 F（由 MTU 预算决定、由 Server 下发）
        // 无关；两者只在几何地板 ceil(本值 / F) + 1 处交汇（见 audio_playback_config.h）。
        // 折算交给后端：WASAPI 取最接近的 fundamental 倍数并钳到 [min, max]。
        config.playback.frames_per_buffer = result["playback-buffer-frames"].as<std::uint32_t>();

        if (result.count("playback-device-id") != 0) {
            const auto id = result["playback-device-id"].as<std::string>();
            if (id.empty()) {
                std::cerr << "invalid --playback-device-id: value must not be empty\n";
                return ParseOutcome::Error;
            }
            config.playback.route = audio::AudioRoute::pin(audio::AudioDeviceId(id));
            if (auto manager = audio::create_device_manager()) {
                const auto resolved = manager->resolve(audio::AudioDeviceDirection::OUTPUT,
                    config.playback.route.endpoint_request());
                if (!resolved) {
                    std::cerr << "invalid --playback-device-id: cannot resolve the specified OUTPUT playback endpoint "
                              << "(device may not exist or is not an OUTPUT endpoint)\n";
                    return ParseOutcome::Error;
                }
            }
        } else {
            config.playback.route = audio::AudioRoute::follow_system();
        }

        return ParseOutcome::Run;
    } catch (const std::exception& e) {
        std::cerr << format_exception_message(e) << '\n';
        return ParseOutcome::Error;
    }
}

} // namespace aqua::cli
