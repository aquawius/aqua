#include "cli_parser_client.h"

#include <aqua_app/cli/cli_version.h>

#include "aqua/net/control/control_config.h"
#include "aqua/runtime/client_runtime.h"

#include <cxxopts.hpp>

#include <cstdint>
#include <cmath>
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
        ("rpc-port", "TCP port (1..65535) of the server's TCP control plane, which carries Connect / Disconnect / Keepalive. Default 50051. The UDP audio port is learned from the server over this control connection, not from this option.",
            cxxopts::value<std::uint16_t>()->default_value(std::to_string(kDefaultRpcPort)))
        ("udp-force-port", "UDP port (1..65535) to use instead of the one the server advertised; useful when a NAT or port-forward requires a different port. Defaults to the server-advertised port.",
            cxxopts::value<std::uint16_t>())
        ("client-name", "Client name sent to the server, used only for identification and logging (1..128 bytes). Default 'aqua-client'.",
            cxxopts::value<std::string>()->default_value(aqua::config::DEFAULT_CLIENT_NAME))
        ("jb-no-rate-control", "Disable the continuous rate actuator and take the identity path instead: the playout window then hands slots to the device untouched, so the played bytes are exactly the stored bytes, and the resampler one-frame group delay disappears. Useful for bit-exact A/B. Normal playback should leave rate control on.",
            cxxopts::value<bool>()->default_value("false"))
        ("jb-rate-control", "Enable the continuous rate actuator (default on): instead of skipping or repeating a whole slot, adjust playback speed by up to 1% through a cubic fractional resampler to absorb capture/playback clock drift. Missing data is still handled by concealment and the high/low water failsafes; a real clock difference can exceed the actuator range, so those remain.",
            cxxopts::value<bool>()->default_value("true"))
        ("request-codec", "Ask the server for this session codec: pcm|opus. Empty (default) = no preference, follow whatever the server runs. The server may refuse; the reason is reported. A second codec can be served only when the frame geometry stays the same, because one capture frame cannot be repacketized per client.",
            cxxopts::value<std::string>()->default_value(""))
        ("request-packet-ms", "Ask for this packet duration in milliseconds (0 = no preference). Must match the server's own packet duration; a different one would need per-client repacketization.",
            cxxopts::value<double>()->default_value("0"))
        ("request-opus-kbps", "Ask for this Opus bitrate (0 = no preference; Opus only).",
            cxxopts::value<std::uint32_t>()->default_value("0"))
        ("jb-capacity-ms", "Playback window capacity in MILLISECONDS (default 110; must convert to 4..512 slots for the session packet duration). This is the authoritative latency/stability dial: one capacity covers the same physical buffer whether the session is PCM (F=96, 2ms slots) or Opus (F=240, 5ms slots), so switching codec does not silently change how much buffer you have. Converted to slots at connect time with the session frame size.",
            cxxopts::value<double>()->default_value(std::format("{:g}", aqua::config::JB_DEFAULT_CAPACITY_MS)))
        ("jb-min-target-ms", "Hard lower bound in MILLISECONDS for the adaptive target (default 11ms). The effective floor is max(this, geometric floor), and the geometric floor (one playback pull + one 10ms capture block) always wins - it exists for the same reason as this knob: the buffer must cover one consumption burst plus one production burst. Raise it to buy a higher latency floor on a link that keeps underrunning.",
            cxxopts::value<double>()->default_value(std::format("{:g}", aqua::config::JB_ADAPTIVE_DEFAULT_MIN_TARGET_MS)))
        ("jb-stall-peak-cap", "Upper bound for the stall-peak term of the adaptive target, in SLOTS (the cap is converted with packet_ms; default -1 = the policy default 44 ms). A stall is a recovery-risk signal that already happened, not a new steady-state latency requirement, so this value decides how much target one isolated large stall may buy. 44 ms is the physical value of the old 12-slot @3.65 ms cap and spans the third observed stall band (50 ms+ incidents). >0 = override in slots; 0 DISABLES the stall-peak term (target falls back to the pure tail term), which is the cleanest way to isolate how much of the target comes from the peak term; negative = policy default.",
            cxxopts::value<double>()->default_value("-1"))
        ("jb-stall-decay", "Decay speed in ms/s for the tracked worst-case stall gap (default 20.0; only used when adaptive jitter is on). This is 'how long a peak is remembered': the peak is refreshed to max(peak, this gap) on every stall and decays linearly otherwise. At 20ms/s a 40ms peak clears in 2s and a 170ms incident in 8.5s, so one big stall does not pin the target for tens of seconds; the previous 5ms/s kept a 40ms peak for 8s, which measured as a latency ratchet under host scheduling jitter (20-55ms gaps). Smaller keeps sparse stalls remembered for longer; larger forgets faster (latency recovers sooner) but may dip too low between sparse stalls and underrun again. 0 keeps the peak forever ('historical worst gap'), an extreme that reproduces target pinning. Negative values silently fall back to the default.",
            cxxopts::value<double>()->default_value(std::format("{:g}", aqua::config::JB_ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC)))
        ("jb-stall-threshold", "Stall gate in packet periods (default 5.0; only used when adaptive jitter is on). An arrival gap longer than this many packet periods counts as a time discontinuity: it stays out of the RFC 3550 jitter estimate J and is only counted (and fed to the stall-peak tracker). The physical threshold is floored at 15 ms (JB_ESTIMATOR_STALL_FLOOR_MS): at a 2 ms ptime five periods are only 10 ms, i.e. shorter than a normal capture block's burst gap, which would misclassify steady-state sending as a stall. <= 0 DISABLES the gate so every gap goes into J, i.e. raw RFC 3550 behaviour - this is the only A/B switch for 'does excluding stalls from J actually help'.",
            cxxopts::value<double>()->default_value(std::format("{:g}", aqua::config::JB_ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS)))
        ("jb-fixed-target", "Disable the adaptive target: start at the fixed 4-slot target and do not follow measured arrival jitter. Default is adaptive. Useful as an A/B baseline when tuning.",
            cxxopts::value<bool>()->default_value("false"))
        ("jb-no-conceal", "Disable PCM concealment: play silence for missing packets instead of repeating the last valid packet with a short fade-out (up to 5 packets, then silence). Default is concealment on. Turn it off if you would rather hear dropouts than smeared audio.",
            cxxopts::value<bool>()->default_value("false"))
        ("jb-no-splice", "Disable splice crossfade: use hard whole-packet splices at DROP landings, FILL replays, concealment edges, silence transitions and post-reanchor holds. Default is crossfade on (1.33ms fade from the last played sample; output samples only, timeline and control untouched). Turn it off for a bit-exact A/B of whether crossfade smears transients.",
            cxxopts::value<bool>()->default_value("false"))
        ("jb-trace", "Log one line per received audio packet on the push strand (seq, RTP timestamp, arrival time, jitter, P99 tail, stall peak, resulting target and lead), so a real field run can be replayed offline. Off by default: the rate follows the packet rate (~200 lines/s at the Opus 5 ms default, ~500/s at PCM 2 ms), so pair it with --log-file and redirect stdout (the console cannot usefully display a firehose). Requires --log-level trace: the lines are trace level, and a startup warning is printed if the level filters them out.",
            cxxopts::value<bool>()->default_value("false"))
        ("drop-audio-percent", "TEST ONLY: inject artificial loss on the audio path by discarding this percentage of received audio packets (0..100, default 0 = no injection and no cost). Dropped packets are dropped after the arrival estimator has already seen them, so the adaptive target does not react - the point is to isolate how playback behaves around a gap, not to simulate a network. Selection is a deterministic hash of the sequence number, so two runs with the same frame size and percentage drop exactly the same packets. Control-plane traffic is unaffected.",
            cxxopts::value<double>()->default_value("0"))
        ("jb-test-force-target-slots", "TEST ONLY: force the playout target setting to this many slots (0 = off, default 0), clamped to the old window geometry capacity-2 (53 slots at the default 55-slot window). Bypasses the 5s target evaluation and the raise/lower voting, so the target stays pinned for the whole session. After the loss fast-attack removal the control law can no longer push the target to the window edge on its own; this hook deterministically recreates the forward-reanchor recovery geometry (T = capacity-2) so the recovery path can be reproduced end-to-end. Only the target setting is affected - playhead, window and concealment are untouched.",
            cxxopts::value<std::uint32_t>()->default_value("0"))
        ("playback-buffer-frames", "Requested playback device I/O granularity in sample frames; default 0 asks the backend for the SMALLEST period the device allows, i.e. the lowest latency this option can reach. This is the AUDIO-LAYER buffer, NOT the network packet size: the per-packet sample frame count F is derived from the packet duration (PCM 2 ms / Opus 5 ms by default) and is chosen by the server. The two only meet in the playout window's geometric floor, ceil(device callback frames / F) + 1 -- 'how many network packets one callback drains' -- which is also a hard lower bound on the adaptive target (ADR-3); shrinking it lowers the device term and the floor together but does not change what one slot is worth in milliseconds (that is F). On WASAPI the request is rounded to the nearest multiple of the engine fundamental period and clamped to [minimum, maximum] (IAudioClient3); the engine default period -- usually the 10ms shared-engine tick, about 480 frames at 48kHz -- is deliberately NOT what 0 means, pass that frame count explicitly to get it back. The trade is real-time scheduling headroom: a period the CPU cannot keep up with shows up as device-level glitches, which the playout window can neither observe nor conceal.",
            cxxopts::value<std::uint32_t>()->default_value("0"))
        ("playback-endpoint-padding-periods", "WASAPI shared-mode endpoint buffer water level, in multiples of the engine period (default 1.5). The endpoint is no longer kept full: each callback writes only enough to hold padding near this level, so the queued-audio latency drops from buffer/rate to about level/rate. 1.5 leaves half a period of underrun headroom for the lowest latency; raise it (e.g. 2.0) for more scheduling margin at the cost of latency, or set 0 (or any negative value) to restore the old keep-full behaviour. Values between 0 and 1 are clamped to one period (zero headroom). This is the DEVICE endpoint queue, independent of the jitter-buffer target; shrinking it reduces device-level underrun margin (watch xrun), which the playout window cannot observe. Ignored on non-WASAPI backends.",
            cxxopts::value<double>()->default_value("1.5"))
        ("playback-device-id", "Pin playback to this OUTPUT device instead of following the system default; list available IDs with --list-devices. While pinned the OS output switcher no longer re-routes Aqua (the stream is bound to that endpoint); omit this flag to hand routing back to the OS. The ID is checked at startup: if it is not a resolvable OUTPUT endpoint the client refuses to start rather than silently playing somewhere else. If a pinned endpoint disappears mid-run, playback falls back to the system default.",
            cxxopts::value<std::string>())
        ("log-level", "Verbosity of log output; allowed values: trace|debug|info|warn|error|fatal. The one-second diagnostics snapshot is logged at info level; 'debug' adds the effective startup configuration.",
            cxxopts::value<std::string>()->default_value(aqua::log_level_name(aqua::default_log_level())))
        ("log-file", "Tee all log output to this file as well as the console (created/truncated at startup: one file per run). The file receives exactly the same stream as the console, so verbosity is still controlled by --log-level; to keep the console quiet while capturing everything, redirect stdout (e.g. `> NUL`).",
            cxxopts::value<std::string>())
        ("list-devices", "List available OUTPUT playback devices with their IDs and default formats, then exit.",
            cxxopts::value<bool>()->default_value("false"))
        ("h,help", "Print this help text and exit.")
        ("version", "Print the client version and git commit hash, then exit.",
            cxxopts::value<bool>()->default_value("false"));
    // clang-format on

    try {
        auto result = options.parse(argc, argv);
        if (result.count("help") != 0) {
            std::cout << options.help() << '\n';
            return ParseOutcome::Help;
        }

        if (result["version"].as<bool>()) {
            std::cout << "aqua_client " AQUA_CLIENT_CLI_VERSION " (" AQUA_GIT_HASH ")\n";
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
        // 毫秒→槽依赖会话 F（connect 时才知道），这里只拒绝非正值；
        // 换算后的 4..512 槽边界由 ClientRuntime 在握手后校验。
        if (!(config.jb_capacity_ms > 0.0)) {
            std::cerr << "invalid --jb-capacity-ms: must be > 0\n";
            return ParseOutcome::Error;
        }
        // 握手偏好：空/0 = 不表态。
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
        config.drop_audio_percent = result["drop-audio-percent"].as<double>();
        if (config.drop_audio_percent < 0.0 || config.drop_audio_percent > 100.0) {
            throw std::invalid_argument("invalid --drop-audio-percent: must be within 0..100");
        }
        // 测试钩子（test-only）：钳位由 controller 做（cap−2），这里只透传。
        config.jb_test_force_target_slots = result["jb-test-force-target-slots"].as<std::uint32_t>();

        config.jb_min_target_ms = result["jb-min-target-ms"].as<double>();
        if (config.jb_min_target_ms < 0.0) {
            std::cerr << "invalid --jb-min-target-ms: must be >= 0 (0 = geometry floor only)\n";
            return ParseOutcome::Error;
        }
        config.jb_stall_peak_cap_slots = result["jb-stall-peak-cap"].as<double>();
        config.jb_stall_peak_decay_ms_per_sec = result["jb-stall-decay"].as<double>();
        config.jb_stall_threshold_packets = result["jb-stall-threshold"].as<double>();
        // 来源记录（显式指定 vs 取默认）：只喂启动期那行 effective config 诊断
        // （client_main），不参与任何运行时决策。
        {
            auto& prov = config.jb_option_provenance;
            prov.stall_peak_cap = result.count("jb-stall-peak-cap") != 0;
            prov.stall_decay = result.count("jb-stall-decay") != 0;
            prov.stall_threshold = result.count("jb-stall-threshold") != 0;
            prov.splice = result.count("jb-no-splice") != 0;
        }
        config.rpc_ip = result["rpc-ip"].as<std::string>();
        config.rpc_port = result["rpc-port"].as<std::uint16_t>();
        config.client_name = result["client-name"].as<std::string>();

        // --jb-capacity 的下限是结构性的（低于 4 时 target 与窗口边界无法保持严格序），
        // 上限只是护栏。
        // min-target 不做区间限制：低于几何地板时被地板无条件托底，高于 capacity
        // 时被夹回容量（另有 soft warning）。
        // stall-peak-cap / stall-decay 同样不做区间限制：这两项的 0 与负值语义**不同**
        // （0 = 关闭该机制，负值 = 退回默认），做区间检查会把极值实验的唯一入口砍掉。
        // stall-threshold 是例外：它的 ≤ 0（含负值）一律 = 关检测，没有"退回默认"这一档
        // （实现见 jitter_estimator.cpp：stall_threshold_packet_periods > 0 才取用）。
        // 0 = 由 --jb-capacity-ms 推导（毫秒是权威单位）；非 0 才是显式槽覆盖。
        if (config.jb_capacity_slots != 0
            && (config.jb_capacity_slots < aqua::config::JB_MIN_CAPACITY_SLOTS
                || config.jb_capacity_slots > kMaxJbCapacitySlots)) {
            std::cerr << "invalid --jb-capacity: expected " << aqua::config::JB_MIN_CAPACITY_SLOTS
                      << ".." << kMaxJbCapacitySlots
                      << " (below " << aqua::config::JB_MIN_CAPACITY_SLOTS
                      << " the target and window bounds cannot stay strictly ordered)\n";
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

        // 端点缓冲水位（引擎周期倍数）。<=0 = 灌满旧行为；>0 由后端钳到 [1周期, buffer]。
        const auto endpoint_periods = result["playback-endpoint-padding-periods"].as<double>();
        if (!std::isfinite(endpoint_periods)) {
            std::cerr << "invalid --playback-endpoint-padding-periods: must be a finite number\n";
            return ParseOutcome::Error;
        }
        config.playback.endpoint_padding_periods = endpoint_periods;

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
