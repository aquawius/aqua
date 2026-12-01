#include "aqua/runtime/client_runtime.h"
#include "aqua/runtime/timeline_jump.h"
#include "aqua/audio/audio_format.h"
#include "aqua/audio/playback/playout/playout_config.h"
#include "aqua/audio/playback/playout/playout_policy.h"

#include "aqua/config/diagnostics_config.h"
#include "aqua/logger/logger.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <utility>

namespace aqua::runtime {

namespace {

// reanchor 应用事件的节流状态：每次重锚定都意味着扔掉
    // 一批已缓存音频（可闻断裂），值得一行 warn；风暴期按秒汇总次数，
    // 不逐次刷屏。同样只在 arrival observer 内读写。
    struct ReanchorLogState {
        std::uint64_t count = 0;
        std::int64_t last_log_ns = 0;
        bool logged = false;
    };

    // push strand 事件节流周期（reject 门内日志与 reanchor 无门日志共用）。
    constexpr std::int64_t kRejectLogIntervalNs
        = static_cast<std::int64_t>(config::LOG_REJECT_INTERVAL_MS * 1'000'000.0);

} // namespace

std::expected<void, std::string> ClientRuntime::setup_playback(
    const audio::AudioFormat& format, std::uint32_t frame_count)
{
    // start() 的聚合校验已先过这一道；setup 自身再守一次，确保未来新增调用方
    // 也不能在格式映射/解码器/窗口分配之后才发现几何超限。
    if (config_.playback.frames_per_buffer > audio::StreamResampler::kMaxFramesPerProcess) {
        log_error_fmt("event=client.playback_setup_failed reason=invalid_frames_per_buffer frames_per_buffer={} max_frames={}",
            config_.playback.frames_per_buffer, audio::StreamResampler::kMaxFramesPerProcess);
        return std::unexpected(std::format("播放设备回调帧数无效：{}（上限 {}）",
            config_.playback.frames_per_buffer, audio::StreamResampler::kMaxFramesPerProcess));
    }
    if (state_.load(std::memory_order_acquire) != RuntimeState::Starting) {
        log_error("event=client.playback_setup_failed reason=not_starting");
        return std::unexpected("播放管线启动状态无效");
    }
    if (!format.is_valid() || frame_count == 0) {
        log_error_fmt("event=client.playback_setup_failed reason=invalid_geometry format_valid={} frame_count={}",
            format.is_valid(), frame_count);
        return std::unexpected("服务器下发的音频帧几何无效");
    }
    const auto frame_bytes = format.frame_bytes();
    if (frame_bytes == 0
        || static_cast<std::size_t>(frame_count)
            > std::numeric_limits<std::size_t>::max() / frame_bytes) {
        log_error_fmt("event=client.playback_setup_failed reason=frame_geometry_overflow frame_count={} frame_bytes={}",
            frame_count, frame_bytes);
        return std::unexpected("服务器下发的音频帧大小无效");
    }
    frame_count_ = frame_count;
    sample_rate_ = format.sample_rate;
    frame_bytes_ = frame_bytes;

    // Query the selected WASAPI endpoint's real shared-mode mix geometry before
    // opening playback. Android intentionally keeps the negotiated/session identity
    // format because AAudioAudioDeviceManager does not expose endpoint format queries.
    playback_endpoint_format_ = format;
    bool require_endpoint_format_match = false;
    std::optional<audio::AudioFormat> endpoint_format;
    if (device_mgr_ != nullptr) {
        const auto requested = config_.playback.route.endpoint_request();
        auto queried = device_mgr_->default_format(audio::AudioDeviceDirection::OUTPUT, requested);
        if (queried) {
            endpoint_format = *queried;
        } else if (requested.has_value()) {
            // A pinned device may disappear between the control handshake and start;
            // use the system endpoint geometry for the existing startup fallback path.
            auto fallback = device_mgr_->default_format(audio::AudioDeviceDirection::OUTPUT, std::nullopt);
            if (fallback) {
                endpoint_format = *fallback;
            } else if (queried.error() != audio::AudioError::NotSupported
                && queried.error() != audio::AudioError::InvalidArgument) {
                log_error_fmt("event=client.playback_setup_failed reason=endpoint_format_query requested_error={} fallback_error={}",
                    audio::audio_error_name(queried.error()), audio::audio_error_name(fallback.error()));
                return std::unexpected(std::format("无法查询播放设备格式：{} / {}",
                    audio::audio_error_name(queried.error()), audio::audio_error_name(fallback.error())));
            }
        } else if (queried.error() != audio::AudioError::NotSupported
            && queried.error() != audio::AudioError::InvalidArgument) {
            log_error_fmt("event=client.playback_setup_failed reason=endpoint_format_query error={}",
                audio::audio_error_name(queried.error()));
            return std::unexpected(std::format("无法查询播放设备格式：{}",
                audio::audio_error_name(queried.error())));
        }
    }
    // 开设备的格式选**会话格式**，不是端点混音格式：共享模式下 WASAPI 允许请求与
    // 混音格式不同的几何（IsFormatSupported 返回 S_FALSE），由引擎自己重采样。
    // 这样 PCM 数据一路直通到设备，不需要在客户端再做一次 SRC。
    // 端点混音格式只用来诊断——"设备 44.1k、会话 48k"意味着引擎在重采样，
    // 那段延迟我们看不到，必须在日志里说清楚，而不是假装没有。
    playback_endpoint_format_ = format;
    require_endpoint_format_match = false;
    if (endpoint_format.has_value()
        && endpoint_format->sample_rate != format.sample_rate) {
        log_info_fmt("event=client.device_mix device_sample_rate_hz={} session_sample_rate_hz={}",
            endpoint_format->sample_rate, format.sample_rate);
    }
    const auto stage_max_frames = static_cast<std::size_t>(std::max<std::uint32_t>(
                                      config_.playback.frames_per_buffer, audio::StreamResampler::kMaxFramesPerProcess))
        + 8u;
    const auto stage_result = playback_format_stage_.configure(
        format, playback_endpoint_format_, stage_max_frames);
    if (!stage_result) {
        log_error_fmt("event=client.playback_setup_failed reason=unsupported_format_map session_channels={} session_sample_rate_hz={} session_encoding={} endpoint_channels={} endpoint_sample_rate_hz={} endpoint_encoding={} error={}",
            format.channels, format.sample_rate, static_cast<int>(format.encoding),
            playback_endpoint_format_.channels, playback_endpoint_format_.sample_rate,
            static_cast<int>(playback_endpoint_format_.encoding),
            audio::audio_error_name(stage_result.error()));
        return std::unexpected(std::format("播放格式映射失败：{}",
            audio::audio_error_name(stage_result.error())));
    }
    config_.playback.format = playback_endpoint_format_;
    config_.playback.require_endpoint_format_match = require_endpoint_format_match;
    log_info_fmt("event=client.playback_format session_channels={} session_sample_rate_hz={} session_encoding={} endpoint_channels={} endpoint_sample_rate_hz={} endpoint_encoding={} mode={} strict_endpoint_match={}",
        format.channels, format.sample_rate, static_cast<int>(format.encoding),
        playback_endpoint_format_.channels, playback_endpoint_format_.sample_rate,
        static_cast<int>(playback_endpoint_format_.encoding),
        playback_format_stage_.identity() ? "identity" : "mono_to_stereo",
        require_endpoint_format_match);
    // 解码边界：几何在构造期锁定，decode() 只做一次 O(1) 校验（PCM）或
    // 定长解码（Opus）。失败的 payload 由 receive 侧直接丢弃，不进播放窗口。
    decoder_ = audio::make_media_decoder(connect_result_.codec, format, frame_count);
    if (!decoder_) {
        log_error_fmt("event=client.playback_setup_failed reason=decoder_create codec={} frame_count={} frame_bytes={}",
            audio::media_codec_kind_name(connect_result_.codec), frame_count, frame_bytes);
        return std::unexpected("无法创建音频解码器");
    }
    lead_trend_.reset();
    // 毫秒口径 → 槽：容量与起步 target 始终按会话 F 换算。
    // 换算结果随会话 ptime 变化（110ms 在 2ms 槽上是 55 槽、5ms 槽上是 22 槽），
    // 所以下面必须按换算后的槽值做边界检查。
    const auto resolved_capacity_slots = aqua::audio::slots_for_ms(
        config_.playout_capacity_ms, frame_count, format.sample_rate);
    const auto resolved_startup_target_slots = aqua::audio::slots_for_ms_ceil(
        config_.playout_startup_target_ms, frame_count, format.sample_rate);
    // 毫秒是权威单位，但一个槽值多少毫秒由会话 F 决定：4ms 容量在 Opus 10ms
    // 槽上只有 1 槽。换算后必须落在结构边界内，否则开局就会退化。
    if (resolved_capacity_slots < config::PLAYOUT_MIN_CAPACITY_SLOTS
        || resolved_capacity_slots > config::PLAYOUT_MAX_CAPACITY_SLOTS) {
        log_error_fmt("event=client.playback_setup_failed reason=window_out_of_range capacity_slots={} capacity_ms={:g} packet_ms={:.3f} min_slots={} max_slots={}",
            resolved_capacity_slots, config_.playout_capacity_ms,
            1000.0 * static_cast<double>(frame_count) / static_cast<double>(format.sample_rate),
            config::PLAYOUT_MIN_CAPACITY_SLOTS, config::PLAYOUT_MAX_CAPACITY_SLOTS);
        return std::unexpected(std::format(
            "播放窗口容量无效：{} 槽（允许 {}..{}），当前每包 {:.3f} ms",
            resolved_capacity_slots, config::PLAYOUT_MIN_CAPACITY_SLOTS,
            config::PLAYOUT_MAX_CAPACITY_SLOTS,
            1000.0 * static_cast<double>(frame_count) / static_cast<double>(format.sample_rate)));
    }
    // ---- 连续速率执行器 ----
    // 重采样器只支持 f32 / s16 的 PCM 字节；会话编码是 s24/s32/u8 时禁用（调试日志
    // 会说明）。注意这里的 format 是**会话格式**：Opus 会话的 ack.format 也是
    // s16/f32，所以速率执行在"解码后的 PCM 域"对 Opus 同样生效
    // （doc/client_playback.md §6.4 的顺序契约：速率在解码/掩盖之后、格式映射之前）。
    const auto rate_control_enabled = config_.playout_rate_control
        && config_.playout_rate_actuator.enabled
        && (format.encoding == audio::AudioEncoding::PCM_F32LE
            || format.encoding == audio::AudioEncoding::PCM_S16LE);
    rate_control_active_.store(rate_control_enabled, std::memory_order_relaxed);
    if (config_.playout_rate_control && !rate_control_enabled) {
        log_warn_fmt("event=client.rate_control_disabled reason=unsupported_encoding encoding={}",
            static_cast<int>(format.encoding));
    }
    packet_ms_ = 1000.0 * static_cast<double>(frame_count) / static_cast<double>(format.sample_rate);
    log_debug_fmt("event=client.rate_control state={} requested={} encoding={} packet_ms={:.3f}",
        rate_control_enabled ? "enabled" : "disabled", config_.playout_rate_control,
        static_cast<int>(format.encoding), packet_ms_);
    const double packet_ms = static_cast<double>(frame_count) * 1000.0
        / static_cast<double>(format.sample_rate);
    // 手工 target 硬下限（--floor-target-ms）：连接期用**会话实际几何**
    // 精确校验。CLI/start 期只能按毫秒容量估算 T_max；这里 capacity 已换算成槽，
    // 必须再验一次，越界直接拒绝启动（不静默钳制），否则 target_ms_for 的
    // [floor, T_max] 区间会反转，安全帽被下界击穿。
    if (const auto floor_error = validate_playout_floor_target(
            config_, resolved_capacity_slots, packet_ms)) {
        log_error_fmt("event=client.playback_setup_failed reason=invalid_floor_target capacity_slots={} packet_ms={:.3f} err=\"{}\"",
            resolved_capacity_slots, packet_ms, aqua::log_quote(*floor_error));
        return std::unexpected("手工硬下限无效：" + *floor_error);
    }
    // 固定 target 也在连接期按**会话实际几何**再验一次（CLI/start 期只能按毫秒容量
    // 估算 T_max；槽取整会让实际 T_max 略偏离）。越界拒绝启动，绝不静默钳制。
    if (const auto fixed_error = validate_playout_fixed_target(
            config_, resolved_capacity_slots, packet_ms)) {
        log_error_fmt("event=client.playback_setup_failed reason=invalid_fixed_target capacity_slots={} packet_ms={:.3f} err=\"{}\"",
            resolved_capacity_slots, packet_ms, aqua::log_quote(*fixed_error));
        return std::unexpected("固定目标无效：" + *fixed_error);
    }
    const auto headroom_slots = static_cast<std::uint32_t>(std::ceil(
        audio::PlayoutPolicyConfig { }.target_headroom_ms / packet_ms));
    const auto max_target_slots = resolved_capacity_slots > headroom_slots
        ? resolved_capacity_slots - headroom_slots
        : 1u;
    // 几何地板：一次 playback callback 能消耗的包数（向上取整）。target 低于它
    // 必然在每一拍抽空，所以它是策略层唯一无条件的下限。
    const auto engine_frames = config_.playback.frames_per_buffer == 0
        ? format.sample_rate / 100 // 10 ms 名义引擎周期（后端解析后由 sync 校正）
        : config_.playback.frames_per_buffer;
    const auto geometric_floor = std::min<std::uint32_t>(
        audio::geometric_floor_slots(engine_frames, frame_count, format.sample_rate),
        resolved_capacity_slots > 0 ? resolved_capacity_slots - 1 : 0);
    applied_geometric_floor_slots_.store(geometric_floor, std::memory_order_relaxed);

    // 起步 target（槽）由 Core 的 target 模式决定：
    //   - 固定毫秒：ceil(fixed_ms / 槽) 槽（slots_for_ms_ceil 守住"不低于请求值"），
    //     只受结构容量（capacity−1）约束；固定目标**不套** capacity×2/3 的产品比例，
    //     也不被几何地板抬高（低于地板只 warn，见下）。
    //   - 自适应（默认）：max(startup, 几何地板 + 1)，钳到 2/3 上限（留抖动吸收）。
    const auto target_mode = resolve_playout_target_mode(config_);
    const auto fixed_geometry = resolve_playout_fixed_target_geometry(config_,
        frame_count, format.sample_rate, geometric_floor, resolved_capacity_slots);
    const auto target_cap = std::max<std::uint32_t>(1,
        static_cast<std::uint32_t>(static_cast<double>(resolved_capacity_slots)
            * config::PLAYOUT_TARGET_CAPACITY_RATIO));
    std::uint32_t initial_target_slots = 0;
    if (target_mode.fixed) {
        initial_target_slots = fixed_geometry.slots;
    } else {
        initial_target_slots = std::max(resolved_startup_target_slots,
            geometric_floor + static_cast<std::uint32_t>(1));
        initial_target_slots = std::clamp(initial_target_slots, 1u, target_cap);
    }
    if (target_mode.fixed) {
        log_info_fmt("event=client.playout_fixed_target source=ms fixed_target_ms={:g} fixed_target_slots={} t_max_ms={:.3f} max_target_slots={} initial_target_slots={}",
            target_mode.fixed_ms, initial_target_slots,
            static_cast<double>(max_target_slots) * packet_ms, max_target_slots,
            initial_target_slots);
        // 低于几何地板只警告（固定就是固定）：target 比一次 callback 能抽走的还浅，
        // 每拍都可能欠载。不拒绝、也不偷偷抬高。
        if (fixed_geometry.below_geometric_floor) {
            log_warn_fmt("event=client.fixed_target_below_floor fixed_target_ms={:g} fixed_target_slots={} geometric_floor_slots={} note=\"fixed target is not raised to the geometric floor; a playback callback can drain more than the target\"",
                target_mode.fixed_ms, initial_target_slots, geometric_floor);
        }
    }
    // ClientRuntime 只有一条媒体路径：u64 exact-media（push_received_frame 恒调用
    // u64 push 重载）。u16 legacy 只存在于直接构造 PlayoutController 的旧调用方，
    // 因此这里的 floor 播种只作用于 u64 生产会话；u16 冻结由 controller 内部的
    // has_u64_media() 门控保证（startup_target_slots / update_target）。
    constexpr bool kSessionUsesU64ExactMedia = true;
    // 手工硬下限也约束**起步**：开播/prefill/reset 重播种都走 policy.initial_target_ms
    // 与 controller 的 startup 口径；不抬这一项就会出现"开播低于请求下限、等第一次
    // 5s 评估才抬"的窗口。floor 只允许把上限从 2/3 比例放宽到 T_max，绝不越过 T_max。
    // 固定 target 与 floor 互斥（validate_client_playout_config 已拒绝），所以固定
    // 模式下这一段不会执行。
    if (kSessionUsesU64ExactMedia && config_.playout_floor_target_ms > 0.0) {
        const auto floor_target_slots = aqua::audio::slots_for_ms_ceil(
            config_.playout_floor_target_ms, frame_count, format.sample_rate);
        initial_target_slots = std::max(initial_target_slots, floor_target_slots);
        // 上限只从 2/3 比例放宽到 floor 本身；不因为开了 floor 就顺便抬其他项。
        initial_target_slots = std::min(initial_target_slots,
            std::max(target_cap, floor_target_slots));
        log_info_fmt("event=client.playout_floor_target floor_target_ms={:g} t_max_ms={:.3f} max_target_slots={} initial_target_slots={}",
            config_.playout_floor_target_ms, static_cast<double>(max_target_slots) * packet_ms,
            max_target_slots, initial_target_slots);
    }
    playout_capacity_slots_ = resolved_capacity_slots;
    playout_initial_target_ms_ = static_cast<double>(initial_target_slots) * packet_ms;

    // 测试注入：按比例换算出万分比 / basis points；0 时完全零开销（不走到哈希）。
    drop_basis_points_ = static_cast<std::uint32_t>(config_.drop_audio_percent * 100.0);
    if (drop_basis_points_ != 0) {
        log_info_fmt("event=client.audio_drops_injected drop_pct={:.2f}",
            config_.drop_audio_percent);
    }

    // PacketStore + PlayoutController 是**唯一**的播放路径（旧 JitterBuffer 已删除）。
    // 门槛：非 PCM 会话必须有可用解码器，否则 store 会把压缩字节当 PCM 播。
    if (connect_result_.codec != audio::MediaCodecKind::Pcm && decoder_ == nullptr) {
        log_error_fmt("event=client.playback_setup_failed reason=decoder_required");
        return std::unexpected("压缩音频流缺少可用解码器");
    }
    audio::PlayoutPolicyConfig policy;
    policy.initial_target_ms = playout_initial_target_ms_;
    // 固定毫秒 target：把**已解析的槽数**交给策略，起步/prefill/reset 都直接用它，
    // 避免 ms→槽 ceil 在浮点往返里漂成别的槽数。自适应不写（走 initial_target_ms
    // 的既有路径，行为逐位不变）。
    policy.fixed_initial_target_slots = target_mode.fixed ? initial_target_slots : 0u;
    policy.target_floor_ms = static_cast<double>(geometric_floor) * packet_ms;
    // 手工 target 硬下限（0 = 关闭，默认 → 策略行为逐位不变）。controller 在每次
    // 评估里把它并进 effective_floor，并在构造/reset/prefill 时抬起步 target。
    // 固定 target 与 floor 互斥（连接期已由 start 的聚合校验拒绝），这里 0 即可。
    policy.target_floor_min_ms = config_.playout_floor_target_ms;
    // 现场旋钮必须真的接进策略，否则"解析了、记录了、没生效"：
    //   --disable-concealment：全局关闭 PCM 渲染器与 Opus decode_plc
    //   --disable-splice ：关掉接缝淡化（身份路径 A/B）
    //   --stall-peak-cap-ms：毫秒口径，>=0（含 0 = 关闭）直接生效；
    //   <0 时直接使用策略默认值
    policy.concealment = config_.playout_concealment;
    policy.splice = config_.playout_splice_enabled;
    policy.stall_cap_ms = resolve_playout_stall_cap_ms(config_, packet_ms);
    // stall 事件触发评估：阈值 0 = 关闭；间隔 <=0 同样在 controller 门里关闭。
    // 与 stall 上限一样，解析后的值必须真的接进策略，否则就是"解析了、没生效"。
    policy.event_eval_stall_threshold_ms = config_.event_eval_stall_peak_ms;
    policy.event_eval_min_interval_ms = config_.playout_event_eval_min_interval_ms;
    {
        auto store_player = audio::PlayoutController::create(playout_capacity_slots_,
            frame_count_, format.frame_bytes(), format.silence_byte(), policy,
            format.encoding);
        if (!store_player) {
            log_error_fmt("event=client.playback_setup_failed reason=playout_store_create error={}",
                audio::audio_error_name(store_player.error()));
            return std::unexpected(std::format("无法创建播放窗口：{}",
                audio::audio_error_name(store_player.error())));
        }
        playout_controller_ = std::shared_ptr<audio::PlayoutController>(std::move(*store_player));
        // 毫秒口径的地基：packet_ms / lead_ms 都靠它换算，必须在任何 pull 之前接上。
        playout_controller_->set_sample_rate(connect_result_.audio_format.sample_rate);
        // 测试钩子（test-only，默认 0=off）：强制 T 设定值到旧几何 cap−2，
        // 供 e2e 确定性复现锁死（删除快攻后控制律自身顶不到 cap）。
        playout_controller_->set_test_forced_target_slots(config_.playout_test_force_target_slots);
        // PCM 不注入（直通、字节不变）；Opus 注入同一会话的解码器。
        if (connect_result_.codec != audio::MediaCodecKind::Pcm) {
            playout_controller_->set_decoder(decoder_.get());
        }
        audio::StorePlaybackConfig stage_config;
        stage_config.frame_bytes = frame_bytes_;
        stage_config.channels = format.channels;
        stage_config.encoding = format.encoding;
        stage_config.packet_ms = packet_ms_;
        stage_config.sample_rate = connect_result_.audio_format.sample_rate;
        stage_config.rate_control = rate_control_enabled;
        stage_config.actuator = config_.playout_rate_actuator;
        stage_config.max_frames = static_cast<std::uint32_t>(
            std::max(config_.playback.frames_per_buffer,
                audio::StreamResampler::kMaxFramesPerProcess));
        if (!store_stage_.configure(*playout_controller_, stage_config)) {
            log_error_fmt("event=client.playback_setup_failed reason=store_stage_configure");
            return std::unexpected("播放管线配置失败");
        }
        log_info_fmt("event=client.playout_store prefill_slots={} capacity_slots={}",
            initial_target_slots, playout_capacity_slots_);
    }
    // estimator 与播放窗口同几何构造（timestamp_rate = sample_rate）。
    // controller 与 estimator 同寿（自适应开时）。
    // stall 门在 Core 解析成最终毫秒值（--stall-threshold-ms）：0 = 关检测
    // （"stall 剔除到底有没有用"的唯一 A/B 手段），>0 = 精确门（不再套 15ms 下限），
    // <0 = auto。峰值衰减速度决定"峰值记多久"（0 = 永久保持）。语义与极值含义见
    // playout_config.h。
    const auto stall_gate = resolve_estimator_stall_gate(config_, packet_ms);
    if (stall_gate.below_floor) {
        // 显式门低于采集块成串间隔（实测 7~11ms）时只警告一次：正常发包的块间
        // 空档可能被误判成 stall 并把 target 抬高，但显式值不静默改写。
        log_warn_fmt("event=client.stall_gate_below_floor threshold_ms={:.3f} floor_ms={:g} threshold_source={} note=\"capture burst gaps are 7-11ms; an explicit gate below the floor can classify steady-state sending as a stall\"",
            stall_gate.threshold_ms, config::ESTIMATOR_STALL_FLOOR_MS,
            aqua::audio::estimator_stall_gate_source_name(stall_gate.source));
    }
    estimator_ = std::make_shared<audio::JitterEstimator>(
        format.sample_rate, frame_count, stall_gate.threshold_ms,
        config_.estimator_stall_peak_decay_ms_per_sec, stall_gate.source);
    // 源时钟观测器，与 estimator 同几何/同 strand。纯观测，不改播放决策。
    source_clock_ = std::make_shared<audio::SourceClockTracker>(format.sample_rate);
    // pull 线程读 tracker 快照的 marker_media 做 SourceSilence ratchet（只读）。
    if (playout_controller_ != nullptr) {
        playout_controller_->set_source_clock(source_clock_.get());
    }
    // observer 在 start_receive 之前安装（UdpClient 要求启动前配置）：
    // estimator →（自适应时）store.update_target，全部在 push strand 上。
    auto arrival_observer =
        [estimator = estimator_, store = playout_controller_, packet_ms,
            tracker = source_clock_,
            adaptive = playout_target_is_adaptive(config_),
            push_gate = push_gate_, receive_lifetime = receive_lifetime_gate_,
            // 时间戳连续性观测（只观测，不改播放行为）：同一时间线内，相邻 seq 的
            // RTP timestamp 差必须恰好是 frame_count。差得更多 = 服务端那条时间线
            // 在这里跳了；而 seq 仍是连续的，客户端若只看 seq 会把两段相差 N ms 的
            // 音频拼起来播。
            prev_seq = std::uint64_t { 0 }, prev_ts = std::uint32_t { 0 }, have_prev_ts = false,
            ts_jumps = std::uint64_t { 0 }, ts_jump_log = ReanchorLogState { },
            frame_count = frame_count, sample_rate = format.sample_rate,
            last_stalls = std::uint64_t { 0 },
            observer_hook = test_arrival_observer_hook_,
            packet_trace = config_.playout_packet_trace](
            std::uint64_t sequence, std::uint32_t timestamp,
            std::uint32_t ssrc, std::int64_t arrival_ns) mutable {
            auto lifetime = receive_lifetime->try_acquire();
            // 收包生命门先于 resync 门：stop 后生命门永不恢复，排队的成功
            // 收包 handler 不触碰 estimator/tracker/store。两个门都不阻塞。
            if (!lifetime || !push_gate->allows_push()) {
                return;
            }
            if (observer_hook) {
                observer_hook();
            }
            estimator->observe(sequence, timestamp, ssrc, arrival_ns);
            const auto jump_delta = observe_timeline_jump(have_prev_ts, prev_seq,
                prev_ts, sequence, timestamp, frame_count, ts_jumps);
            if (jump_delta != 0) {
                const bool first = !ts_jump_log.logged;
                if (first || arrival_ns - ts_jump_log.last_log_ns >= kRejectLogIntervalNs) {
                    // t_ns = transport strand 的 arrival_ns，与 TGT_*/EST_* 行同一单调钟，
                    // 可直接把"源时间线跳变"与 target 决策/estimator 事件按时间 join。
                    log_warn_fmt("event=client.timeline_jump t_ns={} prev_seq={} seq={} delta_frames={} expected_frames={} delta_ms={:.1f} cumulative_jumps={}",
                        arrival_ns, prev_seq, sequence, jump_delta, frame_count,
                        static_cast<double>(jump_delta) * 1000.0
                            / static_cast<double>(sample_rate),
                        ts_jumps);
                    ts_jump_log.logged = true;
                    ts_jump_log.last_log_ns = arrival_ns;
                }
                if (tracker != nullptr) {
                    tracker->note_timeline_jump();
                }
            }
            prev_seq = sequence;
            prev_ts = timestamp;
            have_prev_ts = true;

            const auto estimates = estimator->estimates();
            // 源时钟观测 + 快照发布（纯观测）。playhead/loss/deficit 读现有访问器，
            // 不反写 controller/store/estimator。playhead_media 用槽量化 play_sequence×F
            // （亚槽偏移才精确发布）。
            if (tracker != nullptr) {
                tracker->observe(sequence, timestamp, ssrc, arrival_ns);
                tracker->publish(store != nullptr ? store->play_sequence() * frame_count : 0,
                    0, estimates.gap_events, store != nullptr ? store->late_deficit() : 0);
            }
            // 动态目标水位：跟随实测抖动，只改设定值，不动播放头。
            // 末四项播放侧反馈 observe-only（只记录+诊断，不进 T）。
            // loss_events 接 loss_gap_events（乱序回填窗关闭后已剔瞬态乱序），
            // 不再接 gap_events（全量含乱序，会污染 controller clean 窗）。loss_events
            // 唯一用途 = clean_window（loss_clean），不驱动 T。tracker->publish 的
            // gap_events 是源时钟纯观测/诊断（只进 dsc.loss_events），保持不变。
            if (store != nullptr && adaptive) {
                store->update_target(
                    audio::PlayoutController::TargetInput { estimates.tail_p99_ms,
                        estimates.stall_peak_ms, estimates.loss_gap_events,
                        estimates.arrival_gap_p99_ms, store->lead_frames(),
                        store->late_deficit(), store->rate_saturated(),
                        store->conceal_loss_slots() },
                    arrival_ns);
            }
            if (estimates.stall_events != last_stalls) {
                // t_ns 与 timeline jump / TGT_* / EST_* 同域（arrival_ns），
                // 便于把"网络断流"与当次 target 评估/变更按时间对齐。
                log_debug_fmt("event=client.network_stall t_ns={} gap_ms={:.1f} packet_ms={} stalls={} jitter_ms={:.2f} transit_ms={:.1f} stall_peak_ms={:.1f}",
                    arrival_ns, estimates.last_stall_gap_ms, packet_ms,
                    estimates.stall_events, estimates.jitter_ms, estimates.transit_ms,
                    estimates.stall_peak_ms);
                last_stalls = estimates.stall_events;
            }
            // 逐包 trace（--packet-trace，默认关）：字段取够离线重放（seq/ts/arr_ns），
            // 尾巴是当时的观测与决策。级别 trace：274 行/s 不该进默认 debug 视图。
            if (packet_trace) {
                log_trace_fmt(
                    "event=playout.pot seq={} timestamp={} arrival_ns={} jitter_ms={:.3f} tail_p99_ms={:.2f} tail_samples={} stall_peak_ms={:.1f} target_slots={} lead_slots={} transit_ms={:.2f} transit_level_ms={:.2f} transit_steps={}",
                    sequence, timestamp, arrival_ns, estimates.jitter_ms,
                    estimates.tail_p99_ms, estimates.tail_samples, estimates.stall_peak_ms,
                    store != nullptr ? store->target_slots() : 0u,
                    store != nullptr ? store->lead_slots() : 0u, estimates.transit_ms,
                    estimates.transit_level_ms, estimates.transit_step_events);
            }
        };
    // 到达观测只挂 UDP（音频唯一入口；不共享可变状态）。
    udp_.set_arrival_observer(std::move(arrival_observer));
    // 时钟 marker 观测：与 arrival observer 同 strand，把源媒体时钟注解交给 estimator
    // 做跳变佐证（仅观测，不改播放）。marker 是 UDP PT=98 注解。
    udp_.set_marker_observer(
        [estimator = estimator_, store = playout_controller_, tracker = source_clock_,
            frame_count = frame_count, push_gate = push_gate_,
            receive_lifetime = receive_lifetime_gate_](
            std::uint32_t timestamp, std::uint32_t ssrc, std::int64_t arrival_ns) mutable {
        // 与 arrival/frame 同一顺序：终身门先于可恢复的 resync 门。
            auto lifetime = receive_lifetime->try_acquire();
            if (!lifetime || !push_gate->allows_push()) {
                return;
            }
            estimator->note_marker(timestamp, ssrc, arrival_ns);
        // marker 喂源时钟观测（源静默/marker 媒体位置）。
            if (tracker != nullptr) {
                tracker->note_marker(timestamp, ssrc, arrival_ns);
            // 静默期只有 marker 无音频，arrival observer 的 publish 不会触发；
            // 这里补 publish，pull 线程才能读到新鲜 marker_media 做 SourceSilence ratchet。
                tracker->publish(store != nullptr ? store->play_sequence() * frame_count : 0,
                    0, estimator->estimates().gap_events,
                    store != nullptr ? store->late_deficit() : 0);
            }
        // 把源断档位置交给播放窗口，Missing 槽据此区分源断档（静音）与丢包（PLC）。
            if (store != nullptr) {
                store->note_source_gap(timestamp);
            }
        });
    return { };
}

} // namespace aqua::runtime
