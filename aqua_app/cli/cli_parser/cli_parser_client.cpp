#include "cli_parser_client.h"

#include <aqua_app/cli/cli_version.h>

#include "aqua/audio/devices/audio_device_manager.h"
#include "aqua/net/control/control_config.h"
#include "aqua/net/udp/udp_config.h"
#include "aqua/runtime/client_runtime_config.h"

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
    cxxopts::Options options(program_name_from_argv(argc, argv, "aqua_client"),
        "Aqua audio client (TCP control + UDP data plane)");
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
        ("playback-no-rate-control", "Disable the continuous rate actuator and take the identity path instead: the playout window then hands slots to the device untouched, so the played bytes are exactly the stored bytes, and the resampler one-frame group delay disappears. Useful for bit-exact A/B. Normal playback should leave rate control on. Shorthand for --playback-rate-control=false; it wins if both forms are supplied.",
            cxxopts::value<bool>()->default_value("false"))
        ("playback-rate-control", "Enable the continuous rate actuator (default on): instead of skipping or repeating a whole slot, adjust playback speed by up to 1% through a cubic fractional resampler to absorb capture/playback clock drift. Missing data is still handled by concealment and the high/low water failsafes; a real clock difference can exceed the actuator range, so those remain. Accepts an explicit --playback-rate-control=true/false; --playback-no-rate-control is the shorthand override and wins if both forms are supplied.",
            cxxopts::value<bool>()->default_value("true"))
        ("request-codec", "Ask the server for this session codec: pcm|opus. Empty (default) = no preference, follow whatever the server runs. This is a preference, not a requirement: the server may refuse (the reason is reported), and with its per-stream packet-duration capability it may serve a different packet duration than requested. The actual codec, frame count, packet duration and Opus bitrate are reported in the session log (event=client.stream_negotiated); do not assume the requested values were accepted.",
            cxxopts::value<std::string>()->default_value(""))
        ("request-packet-ms", "Ask for this packet duration in milliseconds (0 = no preference). The server treats this as a preference/capability negotiation, not a hard requirement: when its per-stream packet-duration capability allows it, the served stream may use a different duration, and the accepted value is reported in the session log (event=client.stream_negotiated). The served duration determines the frame count F and therefore the playout slot width.",
            cxxopts::value<double>()->default_value("0"))
        ("request-opus-kbps", "Ask for this Opus bitrate (0 = no preference; Opus only).",
            cxxopts::value<std::uint32_t>()->default_value("0"))
        ("playback-capacity-ms", "Playback window capacity in MILLISECONDS (default 110; must convert to 4..512 slots for the session packet duration). This is the authoritative latency/stability dial: one capacity covers the same physical buffer whatever the negotiated packet duration (e.g. PCM at 2ms -> F=96, Opus at 5ms -> F=240, but the server may negotiate another duration), so switching codec/duration does not silently change how much buffer you have. Converted to slots at connect time with the session frame size.",
            cxxopts::value<double>()->default_value(std::format("{:g}", aqua::config::PLAYOUT_DEFAULT_CAPACITY_MS)))
        ("playback-startup-target-ms", "Starting target for the adaptive playout window, in MILLISECONDS (default 11ms). The starting target is max(this, geometric floor + 1); the geometric floor (one playback pull + one 10ms capture block) always wins. Raise it to start with more buffer on a link that keeps underrunning. This knob only affects the STARTING target; the runtime floor is composed from the geometric and drift floors, so it is not a continuous hard lower bound. For a continuous manual hard floor on the u64 exact-media path, use --playback-floor-target-ms instead.",
            cxxopts::value<double>()->default_value(std::format("{:g}", aqua::config::PLAYOUT_DEFAULT_STARTUP_TARGET_MS)))
        ("playback-floor-target-ms", "Advanced opt-in: hard runtime lower bound for the adaptive target, in MILLISECONDS (default 0 = off). Applies ONLY to the u64 exact-media production playback path; the u16 legacy path is frozen and ignores it (if >0 is configured on a u16 session, a one-time event=playout.floor_target_ignored diagnostic is logged). >0 raises every u64 target evaluation's floor to max(geometric floor, drift floor, this value) AND raises the u64 starting/prefill/reset target, so u64 playback never begins or settles below it. This is a manual latency floor, not an automatic profile: it permanently raises steady-state latency and does not adapt to the link. It is a hard runtime floor and is distinct from --playback-startup-target-ms (start-only, not a runtime floor). It does NOT change drift estimation, the rate actuator/feed-forward, the 5s evaluation cadence, or concealment/reanchor. Must be strictly less than T_max = capacity - 20ms headroom (default capacity 110ms -> T_max 90ms); values >= T_max are rejected at startup/connect with a clear error and are never silently clamped. Negative and non-finite values are rejected.",
            cxxopts::value<double>()->default_value("0"))
        ("playback-stall-peak-cap-ms", "Upper bound for the stall-peak term of the adaptive target, in MILLISECONDS (default -1 = the policy default 44 ms). A stall is a recovery-risk signal that already happened, not a new steady-state latency requirement, so this value decides how much target one isolated large stall may buy. The cap is independent of packet duration: 12 means 12 ms at both PCM 2 ms and Opus 5 ms. >0 = override in milliseconds; 0 DISABLES the stall-peak term (target falls back to the pure tail term), which is the cleanest way to isolate how much of the target comes from the peak term; negative = policy default (44 ms).",
            cxxopts::value<double>()->default_value("-1"))
        ("playback-stall-decay", "Decay speed in ms/s for the tracked worst-case stall gap (default 20.0; only used when the adaptive target is on). This is 'how long a peak is remembered': the peak is refreshed to max(peak, this gap) on every stall and decays linearly otherwise. At 20ms/s a 40ms peak clears in 2s and a 170ms incident in 8.5s, so one big stall does not pin the target for tens of seconds; the previous 5ms/s kept a 40ms peak for 8s, which measured as a latency ratchet under host scheduling jitter (20-55ms gaps). Smaller keeps sparse stalls remembered for longer; larger forgets faster (latency recovers sooner) but may dip too low between sparse stalls and underrun again. 0 keeps the peak forever ('historical worst gap'), an extreme that reproduces target pinning. Negative values fall back to the default.",
            cxxopts::value<double>()->default_value(std::format("{:g}", aqua::config::ESTIMATOR_STALL_PEAK_DECAY_MS_PER_SEC)))
        ("playback-stall-threshold-ms", "Stall gate in MILLISECONDS (default -1 = auto: max(5 x packet_ms, 15ms); only used when the adaptive target is on). An arrival gap whose excess over the sender timeline is longer than this counts as a time discontinuity: it stays out of the RFC 3550 jitter estimate J and is only counted (and fed to the stall-peak tracker). >0 = EXACT physical gate in ms - an explicit value is honored as-is, with NO 15ms floor (10 really means 10ms). 0 DISABLES the gate so every gap goes into J, i.e. raw RFC 3550 behaviour - this is the only A/B switch for 'does excluding stalls from J actually help'. Any negative value means auto (the default sentinel is -1); NaN/Inf are rejected. NOTE: a gate below 15ms overlaps the normal 7-11ms capture-block burst gaps, so steady-state sending may be classified as a stall; such a value is accepted but logs one startup warning event=client.stall_gate_below_floor. The old packet-period option --playback-stall-threshold is removed.",
            cxxopts::value<double>()->default_value(std::format("{:g}", aqua::config::ESTIMATOR_STALL_THRESHOLD_AUTO_MS)))
        ("playback-event-eval-threshold-ms", "Stall-triggered target evaluation threshold in MILLISECONDS (default 30; only used when adaptive target is on and only on the u64 exact-media playback path). When one push sees an estimator stall peak above this value, the target is evaluated immediately instead of waiting for the next 5 s grid; the evaluation body, the 25 ms-per-eval rise cap, the clean-window fall gate and the reserve are all unchanged, and the periodic 5 s grid phase is NOT shifted. The 30 ms default sits above the measured clean-5G worst stall (~19 ms) and below the measured ~45 ms congestion-transient stalls; the 2.4G PCM10 profile has a 50 ms stall gate, so it is not expected to trigger. 0 DISABLES event evaluation (pure 5 s grid). Negative values are rejected.",
            cxxopts::value<double>()->default_value(std::format("{:g}", aqua::config::PLAYOUT_EVENT_EVAL_STALL_THRESHOLD_MS)))
        ("playback-event-eval-interval-ms", "Minimum real time in MILLISECONDS between two event-triggered target evaluations (default 1000). One trigger performs one normal evaluation; repeated pushes above the threshold are coalesced to at most one evaluation per interval. Must be > 0 whenever --playback-event-eval-threshold-ms is > 0; values <= 0 are reported as invalid in that case. <= 0 together with a 0 threshold is inert and means event evaluation is off.",
            cxxopts::value<double>()->default_value(std::format("{:g}", aqua::config::PLAYOUT_EVENT_EVAL_MIN_INTERVAL_MS)))
        ("playback-fixed-target-ms", "Fixed playout target in MILLISECONDS (default 0 = adaptive). 0 keeps the adaptive target (start = max(startup target, geometric floor + 1), then slow 5s re-evaluation from measured tail/stall jitter). >0 DISABLES the adaptive target entirely: no periodic or stall-triggered evaluation, no rise/fall voting, no reserve, no drift floor. The starting/prefill/reset target becomes slots_for_ms_ceil(this value) and stays put for the session; it is clamped only by structural capacity (capacity-1), not by the adaptive 2/3 starting cap. Must be finite and strictly less than T_max = capacity - 20ms headroom (default capacity 110ms -> T_max 90ms); values >= T_max are rejected at startup/connect and are never silently clamped. It cannot be combined with --playback-floor-target-ms (the floor is only evaluated by the adaptive control law, so a fixed target would silently ignore it); --playback-startup-target-ms is likewise ignored and logs a one-time warning. Distinct from both: startup target affects only the first start, floor target is a runtime hard floor inside adaptive evaluation, fixed target replaces the whole control law with a constant. Replaces the removed boolean --playback-fixed-target (which meant 4 slots).",
            cxxopts::value<double>()->default_value("0"))
        ("playback-no-conceal", "Disable PCM concealment: play silence for missing packets instead of repeating the last valid packet with a short fade-out (concealment runs for at most max_plc_ms = 50 ms, i.e. a ptime-dependent packet count, then falls to silence). Default is concealment on. Turn it off if you would rather hear dropouts than smeared audio.",
            cxxopts::value<bool>()->default_value("false"))
        ("playback-no-splice", "Disable splice crossfade: use hard whole-packet splices at DROP landings, FILL replays, concealment edges, silence transitions and post-reanchor holds. Default is crossfade on (1.33ms fade from the last played sample; output samples only, timeline and control untouched). Turn it off for a bit-exact A/B of whether crossfade smears transients.",
            cxxopts::value<bool>()->default_value("false"))
        ("playback-trace", "Log one line per received audio packet on the push strand (seq, RTP timestamp, arrival time, jitter, P99 tail, stall peak, resulting target and lead), so a real field run can be replayed offline. Off by default: the rate follows the packet rate (~200 lines/s at the Opus 5 ms default, ~500/s at PCM 2 ms), so pair it with --log-file and redirect stdout (the console cannot usefully display a firehose). Requires --log-level trace: the lines are trace level, and a startup warning is printed if the level filters them out.",
            cxxopts::value<bool>()->default_value("false"))
        ("drop-audio-percent", "TEST ONLY: inject artificial loss on the audio path by discarding this percentage of received audio packets (0..100, default 0 = no injection and no cost). Dropped packets are dropped after the arrival estimator has already seen them, so the adaptive target does not react - the point is to isolate how playback behaves around a gap, not to simulate a network. Selection is a deterministic hash of the sequence number, so two runs with the same frame size and percentage drop exactly the same packets. Control-plane traffic is unaffected.",
            cxxopts::value<double>()->default_value("0"))
        ("playback-test-force-target-slots", "TEST ONLY: force the playout target setting to this many slots (0 = off, default 0), clamped to the legacy capacity-2 geometry (53 slots at the default 55-slot window; this may exceed the u64 safe cap T_max). Bypasses the 5s target evaluation and the raise/lower voting, so the target stays pinned for the whole session. After the loss fast-attack removal the control law can no longer push the target to the window edge on its own; this hook deterministically recreates the forward-reanchor recovery geometry (T = capacity-2) so the recovery path can be reproduced end-to-end. Only the target setting is affected - playhead, window and concealment are untouched.",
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
        // 速率控制默认是**开**的。--playback-rate-control 的显式 true/false 都生效；
        // --playback-no-rate-control 是简写覆盖项，两种形式同时出现时以它为准。
        config.playout_rate_control = !result["playback-no-rate-control"].as<bool>()
            && result["playback-rate-control"].as<bool>();
        config.playout_capacity_ms = result["playback-capacity-ms"].as<double>();
        // 毫秒→槽依赖会话 F（connect 时才知道），这里只拒绝非正值与非有限值；
        // 换算后的 4..512 槽边界由 ClientRuntime 在握手后校验。
        if (!std::isfinite(config.playout_capacity_ms) || !(config.playout_capacity_ms > 0.0)) {
            std::cerr << "invalid --playback-capacity-ms: must be a finite value > 0\n";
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
            // 配置只收毫秒：原样落 request_packet_ms，解析器绝不换算成 µs。
            // 0 = 不表态（独立哨兵）；其余值仍在这里拒绝非有限/负值/超上界，
            // 与 Core 的 validate_client_playout_config 用同一条区间规则。
            config.request_packet_ms = result["request-packet-ms"].as<double>();
            if (config.request_packet_ms != 0.0
                && !aqua::config::is_valid_packet_duration_ms(config.request_packet_ms)) {
                std::cerr << "invalid --request-packet-ms: expected 0 or a finite value in (0, 100]\n";
                return ParseOutcome::Error;
            }
            config.request_opus_bitrate_kbps = result["request-opus-kbps"].as<std::uint32_t>();
        }
        // 固定 target（毫秒权威口径）：0 = 自适应（默认）；>0 = 关闭自适应评估并把
        // 起步/prefill/reset 固定到 ceil(ms/槽)。CLI **不再写**旧布尔
        // playout_adaptive_target（那是 C ABI/GUI 的 4 槽兼容路径）。
        // 合法性由 Core 的 validate_playout_fixed_target 统一给出（有限 / >=0 /
        // 严格 < T_max）；连接期 Core 还会按会话实际几何再验一次。
        config.playout_fixed_target_ms = result["playback-fixed-target-ms"].as<double>();
        if (const auto fixed_error = runtime::validate_playout_fixed_target(config)) {
            std::cerr << "invalid --playback-fixed-target-ms: " << *fixed_error << "\n";
            return ParseOutcome::Error;
        }
        config.playout_pcm_concealment = !result["playback-no-conceal"].as<bool>();
        config.playout_splice_enabled = !result["playback-no-splice"].as<bool>();
        config.playout_packet_trace = result["playback-trace"].as<bool>();
        config.drop_audio_percent = result["drop-audio-percent"].as<double>();
        if (!std::isfinite(config.drop_audio_percent) || config.drop_audio_percent < 0.0
            || config.drop_audio_percent > 100.0) {
            throw std::invalid_argument("invalid --drop-audio-percent: must be a finite value within 0..100");
        }
        // 测试钩子（test-only）：钳位由 controller 做（cap−2），这里只透传。
        config.playout_test_force_target_slots = result["playback-test-force-target-slots"].as<std::uint32_t>();

        config.playout_startup_target_ms = result["playback-startup-target-ms"].as<double>();
        if (!std::isfinite(config.playout_startup_target_ms) || config.playout_startup_target_ms < 0.0) {
            std::cerr << "invalid --playback-startup-target-ms: must be a finite value >= 0 "
                         "(0 = geometry floor only)\n";
            return ParseOutcome::Error;
        }
        // 手工 target 硬下限（opt-in）：0 = 关闭；>0 必须 < T_max。CLI 期只能按毫秒
        // 容量估算 T_max（会话 F 未知），连接期 Core 会按实际槽/包时长再验一次；
        // 这里先拒绝负数/非有限值/一眼越界的值，错误消息由 Core 的校验函数统一给出。
        config.playout_floor_target_ms = result["playback-floor-target-ms"].as<double>();
        if (const auto floor_error = runtime::validate_playout_floor_target(config)) {
            std::cerr << "invalid --playback-floor-target-ms: " << *floor_error << "\n";
            return ParseOutcome::Error;
        }
        // stall-peak-cap-ms / stall-decay 不做区间检查：0 = 关闭该机制、负值 = 退回默认，
        // 区间检查会把极值实验的唯一入口砍掉。stall 门是毫秒权威口径：<0 = auto、
        // 0 = 关检测、>0 = 精确物理门（不套 15ms 下限，低于 15ms 只警告不拒绝）。
        // 旧包周期字段 estimator_stall_threshold_packets 只服务 C ABI/GUI，CLI 不写。
        config.playout_stall_peak_cap_ms = result["playback-stall-peak-cap-ms"].as<double>();
        config.estimator_stall_peak_decay_ms_per_sec = result["playback-stall-decay"].as<double>();
        config.estimator_stall_threshold_ms = result["playback-stall-threshold-ms"].as<double>();
        // 这三个旋钮的负值是合法哨兵（= 策略默认 / 关检测 / auto），不做区间检查；但
        // NaN/±Inf 没有哨兵含义，必须显式拒绝而不是静默落成默认值。
        if (!std::isfinite(config.playout_stall_peak_cap_ms)) {
            std::cerr << "invalid --playback-stall-peak-cap-ms: must be a finite number\n";
            return ParseOutcome::Error;
        }
        if (!std::isfinite(config.estimator_stall_peak_decay_ms_per_sec)) {
            std::cerr << "invalid --playback-stall-decay: must be a finite number\n";
            return ParseOutcome::Error;
        }
        if (!std::isfinite(config.estimator_stall_threshold_ms)) {
            std::cerr << "invalid --playback-stall-threshold-ms: must be a finite number\n";
            return ParseOutcome::Error;
        }
        // stall 事件触发评估：阈值 0 = 关闭；负值/非有限值无效。间隔只在启用时必须 >0
        // （阈值 0 + 间隔 <=0 是"彻底关闭"，语义上自洽）。合法性由 parser 转译成
        // 固定英文消息，避免 policy 层静默接受一个用户以为在生效的值。
        config.playout_event_eval_stall_threshold_ms
            = result["playback-event-eval-threshold-ms"].as<double>();
        config.playout_event_eval_min_interval_ms
            = result["playback-event-eval-interval-ms"].as<double>();
        if (!std::isfinite(config.playout_event_eval_stall_threshold_ms)
            || config.playout_event_eval_stall_threshold_ms < 0.0) {
            std::cerr << "invalid --playback-event-eval-threshold-ms: must be >= 0 "
                         "(0 disables event evaluation)\n";
            return ParseOutcome::Error;
        }
        if (!std::isfinite(config.playout_event_eval_min_interval_ms)
            || (config.playout_event_eval_stall_threshold_ms > 0.0
                && config.playout_event_eval_min_interval_ms <= 0.0)) {
            std::cerr << "invalid --playback-event-eval-interval-ms: must be > 0 "
                         "when event evaluation is enabled\n";
            return ParseOutcome::Error;
        }
        // 来源记录（显式指定 vs 取默认）：只喂启动期那行 effective config 诊断
        // （client_main），不参与任何运行时决策。
        {
            auto& prov = config.playout_option_provenance;
            prov.capacity = result.count("playback-capacity-ms") != 0;
            prov.startup_target = result.count("playback-startup-target-ms") != 0;
            prov.floor_target = result.count("playback-floor-target-ms") != 0;
            prov.fixed_target = result.count("playback-fixed-target-ms") != 0;
            prov.stall_peak_cap = result.count("playback-stall-peak-cap-ms") != 0;
            prov.stall_decay = result.count("playback-stall-decay") != 0;
            prov.stall_threshold_ms = result.count("playback-stall-threshold-ms") != 0;
            prov.event_eval_threshold = result.count("playback-event-eval-threshold-ms") != 0;
            prov.event_eval_interval = result.count("playback-event-eval-interval-ms") != 0;
            prov.splice = result.count("playback-no-splice") != 0;
        }
        config.rpc_ip = result["rpc-ip"].as<std::string>();
        config.rpc_port = result["rpc-port"].as<std::uint16_t>();
        config.client_name = result["client-name"].as<std::string>();

        // 端点规则只有一份：Core 的 runtime::validate_client_endpoint（C API / JNI 也走它，
        // 见 client_runtime_config.h）。这里只把"原因"转成 CLI 的失败退出 —— 此前这段手抄了一份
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
        // 单源守卫：上面每个选项的报错负责给出 CLI 选项名；这里再走一次 Core 的
        // 聚合校验，保证"parser 接受 ⟺ Core start 接受"不会因两处手抄而漂移。
        if (const auto playout_error = aqua::runtime::validate_client_playout_config(config)) {
            std::cerr << "invalid client playout configuration: " << *playout_error << "\n";
            return ParseOutcome::Error;
        }
        if (!apply_log_level_option(result["log-level"].as<std::string>(), log_level)) {
            return ParseOutcome::Error;
        }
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
