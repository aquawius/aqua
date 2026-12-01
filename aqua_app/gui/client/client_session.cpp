#include "client_session.h"

#include "log_buffer.h"
#include "ui_format.h"

#include <aqua/logger/logger.h>
#include <aqua/net/address/address_utils.h>
#include <aqua/runtime/client_runtime.h>

#include <asio.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <exception>
#include <memory>
#include <string>
#include <thread>
#include <utility>

namespace aqua::gui {
namespace {

    using namespace std::chrono_literals;

// 自动重连的**基础**等待时长由 SessionConfig::reconnect_delay_s 决定（设置 →
// 连接，1–10 秒，默认 3 秒——与 Android 侧同口径）；实际等待按次数指数退避。
    constexpr int kMaxReconnectAttempts = 20; // 超过就停在 Failed，不再无限重试
// 会话跑够这么久才算"健康"：断开时把重连计数清零。
// **不能一连上就清零**：服务端在连上 1 秒后崩掉会变成"每次都从第 1 次退避重来"，
// 退避不递增（连打 20 次也不给它 4 分钟的机会）；反过来完全不清零，则是
// "二十次各自健康的会话之后，第 21 次断开就永久放弃重连"——两种情况都错。
    constexpr auto kStableSessionDuration = std::chrono::seconds(10);
    constexpr int kMaxReconnectDelaySeconds = 15; // 退避上限

// 第 attempt 次（从 1 开始）重连前要等多久：base、2×base、4×base… 封顶 15 s。
    int reconnect_backoff_seconds(int base_s, int attempt)
    {
        int delay = std::max(1, base_s);
        for (int i = 1; i < attempt && delay < kMaxReconnectDelaySeconds; ++i) {
            delay *= 2;
        }
        return std::min(delay, kMaxReconnectDelaySeconds);
    }

// 诊断快照 + poll_control 周期（与 CLI 的 RUNTIME_CONTROL_POLL_INTERVAL 一致）。
    constexpr auto kControlTick = aqua::runtime::RUNTIME_CONTROL_POLL_INTERVAL;
// 可中断睡眠的分片长度：断开请求最多延迟一个分片被观察到。
    constexpr auto kSleepSlice = 100ms;

// 可中断睡眠（重连等待期间响应 disconnect）。
    void sleep_interruptible(const std::atomic<bool>& stop, std::chrono::milliseconds total)
    {
        for (std::chrono::milliseconds slept { 0 }; slept < total; slept += kSleepSlice) {
            if (stop.load(std::memory_order_acquire)) {
                return;
            }
            std::this_thread::sleep_for(std::min(kSleepSlice, total - slept));
        }
    }

    std::string endpoint_text(const SessionConfig& config)
    {
        return aqua::net::format_host_port(config.server_ip, config.server_port);
    }

// 清空"本次会话的固定信息"（音频格式 / 会话号 / 数据面）。离开 Connected 时调，
// 让 UI 回到占位态，而不是停在上一场会话的格式串上。调用方必须持 mutex_。
    void clear_session_facts(SessionSnapshot& snapshot)
    {
        snapshot.session_id = 0;
        snapshot.data_plane.clear();
        snapshot.audio_format.clear();
        snapshot.codec.clear();
        snapshot.sample_rate = 0;
        snapshot.channels = 0;
        snapshot.encoding.clear();
        snapshot.bitrate_kbps = 0;
        snapshot.packet_ms = 0.0;
        snapshot.rate_control_active = false;
        snapshot.stream_id = 0;
        snapshot.ssrc = 0;
        snapshot.rx_rate = 0.0;
    }

// 编码 / codec 标签走 common/ui_format：两端同一张表（Android 的 AquaEncoding
// 也是同一组名字），兜底统一为 "-"。

// 音频格式摘要（遥测面板第一行）。字段顺序：编码 / 采样率 / 声道 / 编码输入 /
// 实际码率 / 打包时长（毫秒）。F 只在 core 内部，不进入摘要。
    std::string audio_format_text(const aqua::net::ConnectResult& result)
    {
        const aqua::audio::AudioFormat& f = result.audio_format;
        if (!f.is_valid()) {
            return { };
        }
        const std::uint32_t rate = f.sample_rate;
        const std::uint32_t ch = f.channels;

        std::string text = codec_display_name(result.codec);
        text += " / ";
    // 格式化只走 ui_format：后者已经是婁托首行与统计页的唯一实现；
    // 自带一套会让同一台服务端在两处显示不同的单位。
        text += format_sample_rate(static_cast<int>(rate));
        text += std::string(" / ") + format_channels(static_cast<int>(ch));
        text += std::string(" / ") + encoding_display_name(f.encoding);
    // 码率：Opus 用服务端回传的编码码率；PCM 由字节率算出。
        const std::uint32_t kbps = (result.codec == aqua::audio::MediaCodecKind::Opus)
            ? result.opus_bitrate_kbps
            : (f.bytes_per_sample() > 0
                      ? f.bytes_per_sample() * ch * rate * 8 / 1000
                      : 0);
        if (kbps > 0) {
            text += " / " + std::to_string(kbps) + " kbps";
        }
        const double packet_ms = result.packet_us > 0
            ? static_cast<double>(result.packet_us) / 1000.0
            : (rate > 0 ? static_cast<double>(result.frame_count) * 1000.0 / rate : 0.0);
        if (packet_ms > 0.0) {
            text += " / 每包 " + format_ms(packet_ms);
        }
        return text;
    }

// 连接成功后的状态行：会话号 + 服务端通告的数据面地址 + 音频格式。
    std::string connected_text(const SessionConfig& config,
        const aqua::net::ConnectResult& result)
    {
        std::string text = "已连接 " + endpoint_text(config);
        if (result.session_id != 0) {
            char hex[16];
            std::snprintf(hex, sizeof(hex), "%08X", result.session_id);
            text += "（会话 0x";
            text += hex;
            if (!result.udp_address.empty()) {
                text += "，数据面 ";
                text += aqua::net::format_host_port(result.udp_address, result.udp_port);
            }
        // 协商结果：同一台服务端上两个同配置客户端会共享同一条流（同一个 ssrc），
        // 这里把它显示出来，排障时不用去翻日志。
            if (result.stream_id != 0) {
                char ssrc_hex[16];
                std::snprintf(ssrc_hex, sizeof(ssrc_hex), "%08X", result.ssrc);
                text += "，流 #" + std::to_string(result.stream_id) + "（ssrc 0x";
                text += ssrc_hex;
                if (result.packet_us != 0) {
                    char ms[16];
                    std::snprintf(ms, sizeof(ms), "%.2f", static_cast<double>(result.packet_us) / 1000.0);
                    text += "，";
                    text += ms;
                    text += " ms";
                }
                text += "）";
            }
            if (result.audio_format.sample_rate != 0) {
                text += "，" + std::to_string(result.audio_format.sample_rate) + "Hz/"
                    + std::to_string(result.audio_format.channels) + "ch";
            }
            text += "）";
        }
        return text;
    }

} // namespace

ClientSession::ClientSession() = default;

ClientSession::~ClientSession()
{
    stop_requested_.store(true, std::memory_order_release);
    // **stop() 必须在锁外**：它会等 core 的线程收尾（握手期还要等 start() 让出
    // lifecycle_mutex_），而 worker 线程收尾时自己也要 publish()——那要 mutex_。
    // 持锁调用就成了"我等 core、core 等 worker、worker 等我"的三方锁环：退出时
    // 窗口关不掉（core 的 ClientRuntime::stop() 刚修过同一类问题，这里是同一形状）。
    // 与 disconnect() 保持一致：先在锁内把 shared_ptr 拷出来，再在锁外 stop()。
    std::shared_ptr<aqua::runtime::ClientRuntime> runtime;
    std::shared_ptr<asio::io_context> ioc;
    {
        std::lock_guard lock(mutex_);
        runtime = runtime_;
        ioc = io_context_;
        runtime_.reset();
        io_context_.reset();
    }
    // 析构路径允许等待：进程正在退出，阻塞到 worker 收尾是可接受的。
    if (runtime != nullptr) {
        runtime->stop();
    }
    if (ioc != nullptr) {
        ioc->stop();
    }
    if (worker_.joinable()) {
        worker_.join();
    }
}

SessionStartResult ClientSession::connect(const SessionConfig& config)
{
    if (active_.load(std::memory_order_acquire)) {
        return SessionStartResult::AlreadyActive;
    }
    if (worker_.joinable()) {
        worker_.join(); // 上一轮已结束，回收线程
    }
    stop_requested_.store(false, std::memory_order_release);
    control_failed_.store(false, std::memory_order_release);
    {
        std::lock_guard lock(mutex_);
        terminal_phase_published_ = false;
    }
    active_.store(true, std::memory_order_release);
    publish(UiPhase::Connecting, "正在连接 " + endpoint_text(config));
    // 不再额外写 "client: connecting"：core 自己会打
    // `event=client.control_connect`，两行说同一件事是噪音。
    // std::thread 构造会抛（线程资源耗尽 / OS 拒绝）；此时 active_ 与
    // "正在连接"已经发布，若让异常穿到 ImGui 回调里，界面会永久卡在连接中，
    // 而且没有任何线程会再把 active_ 复位。与 server_session::start 同口径：
    // 兜住异常，落成可见的 Failed，并允许下次重试。
    try {
        worker_ = std::thread([this, config] { worker_main(config); });
    } catch (const std::exception& e) {
        active_.store(false, std::memory_order_release);
        // Windows 的 std::system_error::what() 可能是 ACP 窄字符；先归一化，
        // 再同时交给状态栏与 spdlog，避免 GUI buffer 收到乱码字节。
        const std::string message = aqua::format_exception_message(e);
        publish_terminal(UiPhase::Failed, std::string("无法创建会话线程：") + message);
        aqua::log_error_fmt("event=gui.session_start_failed err=\"{}\"", aqua::log_quote(message));
        return SessionStartResult::ThreadStartFailed;
    } catch (...) {
        active_.store(false, std::memory_order_release);
        publish_terminal(UiPhase::Failed, "无法创建会话线程（未知原因，详见运行日志）");
        aqua::log_error("event=gui.session_start_failed err=unknown_exception");
        return SessionStartResult::ThreadStartFailed;
    }
    return SessionStartResult::Started;
}

void ClientSession::disconnect()
{
    std::shared_ptr<aqua::runtime::ClientRuntime> runtime;
    std::shared_ptr<asio::io_context> ioc;
    {
        std::lock_guard lock(mutex_);
        // 终态发布与 Disconnecting 发布共用同一把锁：worker 若已先发布
        // Idle/Failed，UI 不能再用较晚的 Disconnecting 覆盖它。
        if (!active_.load(std::memory_order_acquire) || terminal_phase_published_) {
            return;
        }
        stop_requested_.store(true, std::memory_order_release);
        runtime = runtime_;
        ioc = io_context_;
        publish_locked(UiPhase::Disconnecting, "正在断开…");
    }
    // UI 只发停止意图；runtime->stop() 可能等待控制线程的设备事务，必须由
    // worker 在 join control 线程后执行，不能阻塞 UI。
    if (runtime != nullptr) {
        runtime->wake_control();
    }
    if (ioc != nullptr) {
        ioc->stop();
    }
}

SessionSnapshot ClientSession::poll() const
{
    std::lock_guard lock(mutex_);
    return snapshot_;
}

bool ClientSession::set_playback_device(std::optional<aqua::audio::AudioDeviceId> target)
{
    std::shared_ptr<aqua::runtime::ClientRuntime> runtime;
    {
        std::lock_guard lock(mutex_);
        runtime = runtime_;
    }
    if (runtime == nullptr || stop_requested_.load(std::memory_order_acquire)
        || runtime->state() != aqua::runtime::RuntimeState::Running) {
        return false;
    }
    {
        std::lock_guard lock(switch_mutex_);
        if (switch_pending_) {
            return false;
        }
        pending_switch_ = std::move(target);
        switch_pending_ = true;
        playback_switch_error_.reset();
    }
    runtime->wake_control();
    return true;
}

std::optional<std::string> ClientSession::take_playback_switch_error()
{
    std::lock_guard lock(switch_mutex_);
    auto error = std::move(playback_switch_error_);
    playback_switch_error_.reset();
    return error;
}

void ClientSession::notify_devices_changed(std::vector<aqua::audio::AudioDeviceId> present)
{
    // 热插拔：把"现在都有哪些输出设备"告诉 core（与 C API / JNI 同一入口）。
    // Windows 上以前没有任何人推——只有 Android 的 AudioManager 回调在推，
    // 所以桌面端拔掉正在用的设备时，core 只能等下一次错误才发现，而"跟随系统
    // 默认"也无法主动换端点。GUI 每 5 s 枚举一次设备，集合变化就在这里推一次。
    std::shared_ptr<aqua::runtime::ClientRuntime> runtime;
    {
        std::lock_guard lock(mutex_);
        runtime = runtime_;
    }
    if (runtime == nullptr) {
        return; // 未连接：没有消费者，下次连接会重新枚举
    }
    runtime->notify_devices_changed(std::move(present));
}

void ClientSession::worker_main(const SessionConfig& config)
{
    // **异常绝不能逃出线程函数**：std::thread 里未捕获的异常 = std::terminate，
    // 进程直接消失、没有任何提示。bad_alloc（重建 ClientRuntime / 拼接状态串）与
    // asio 的 system_error 都是现实路径。这里兜住并转成"会话失败"的可见状态。
    //
    // ⚠️ try 必须**包住配置转换**：下面那几行是 std::string 拷贝 + AudioRoute
    // 构造，都会分配内存，bad_alloc 时照样会逃出线程函数（原来的 try 从
    // for(;;) 才开始，转换段在它外面）。
    try {
    // UI 侧配置 → core 配置（一次转换，重连复用同一个 runtime_config）。
    // 播放窗口参数与播放路由都是"连接属性"：ClientRuntime 构造时固化，运行期不可改
    // ——这正是连接期间锁住这些控件的原因。
        aqua::runtime::ClientRuntimeConfig runtime_config;
        runtime_config.server_ip = config.server_ip;
        runtime_config.server_port = config.server_port;
        runtime_config.udp_force_port = config.udp_force_port;
        runtime_config.client_name = config.client_name;
        runtime_config.playback.route = (config.pin_device && !config.device_id.empty())
            ? aqua::audio::AudioRoute::pin(config.device_id)
            : aqua::audio::AudioRoute::follow_system();
    // 播放窗口参数：GUI 只写**毫秒权威字段**（与 CLI 同一口径）。
        runtime_config.playout_capacity_ms = config.playout.capacity_ms;
        runtime_config.playout_startup_target_ms = config.playout.startup_target_ms;
        runtime_config.startup_target_explicit = true;
        runtime_config.playout_stall_peak_cap_ms = config.playout.stall_peak_cap_ms;
        runtime_config.estimator_stall_peak_decay_ms_per_sec = config.playout.stall_peak_decay_ms_per_sec;
        runtime_config.estimator_stall_threshold_ms = config.playout.stall_threshold_ms;
        runtime_config.playout_fixed_target_ms = config.playout.fixed_target_ms;
        runtime_config.playout_floor_target_ms = config.playout.floor_target_ms;
        runtime_config.event_eval_stall_peak_ms = config.playout.event_eval_threshold_ms;
        runtime_config.playout_event_eval_min_interval_ms = config.playout.event_eval_interval_ms;
        runtime_config.playout_rate_control = config.playout_rate_control;
        runtime_config.playout_concealment = config.playout_concealment;
        runtime_config.playout_splice_enabled = config.playout_splice;
        runtime_config.playback.frames_per_buffer = config.playback_buffer_frames > 0
            ? static_cast<std::uint32_t>(config.playback_buffer_frames)
            : 0u;
        runtime_config.playback.endpoint_padding_periods = config.endpoint_padding_periods;
    // 流请求：0 = 跟随服务端/不指定。
        if (config.request_codec_index == 1) {
            runtime_config.request_codec = aqua::audio::MediaCodecKind::Pcm;
        } else if (config.request_codec_index == 2) {
            runtime_config.request_codec = aqua::audio::MediaCodecKind::Opus;
        }
        runtime_config.request_packet_ms = config.request_packet_ms;
        runtime_config.request_opus_bitrate_kbps = config.request_opus_kbps;

        int reconnect_attempt = 0;
        std::string last_failure;

        for (;;) {
            if (stop_requested_.load(std::memory_order_acquire)) {
                publish_terminal(UiPhase::Idle, "已断开");
                break;
            }

        // 上一次会话异常终止 → 等一个间隔再重建（期间仍可被 disconnect 打断）。
            if (reconnect_attempt > 0) {
            // 封顶：以前这里是无上限的 for(;;)，服务端一直不可达就会一直重试，
            // 而 UI 在那个阶段既停不下来也改不了地址（只能杀进程）。20 次 ×
            // 退避（3/6/12/15…）≈ 4 分钟，之后停在 Failed 让用户自己决定。
                if (reconnect_attempt > kMaxReconnectAttempts) {
                    publish_terminal(UiPhase::Failed,
                        "自动重连已停止（" + std::to_string(kMaxReconnectAttempts) + " 次均失败）"
                            + (last_failure.empty() ? "：" : "：" + last_failure + "；")
                            + "请检查服务端地址 / 网络后手动重试");
                    aqua::log_error_fmt("event=gui.reconnect_exhausted attempts={}",
                        kMaxReconnectAttempts);
                    break;
                }
                const int delay_s = reconnect_backoff_seconds(config.reconnect_delay_s, reconnect_attempt);
                if (!publish_nonterminal(UiPhase::Reconnecting,
                        "会话中断" + (last_failure.empty() ? std::string() : "（" + last_failure + "）")
                            + "，" + std::to_string(delay_s) + " 秒后重连（第 "
                            + std::to_string(reconnect_attempt) + "/" + std::to_string(kMaxReconnectAttempts)
                            + " 次）")) {
                    publish_terminal(UiPhase::Idle, "已断开");
                    break;
                }
                sleep_interruptible(stop_requested_, std::chrono::seconds(delay_s));
                if (stop_requested_.load(std::memory_order_acquire)) {
                    publish_terminal(UiPhase::Idle, "已断开");
                    break;
                }
            }

        // 每次尝试都重建 io_context + ClientRuntime：ClientRuntime 的生命周期是
        // 一次性的（Created → … → Stopped），重连就是重来一轮。
            rx_rate_last_packets_ = 0;
            rx_rate_last_at_ = { };
            rx_rate_has_base_ = false;
            rx_rate_ema_ = 0.0;
            auto ioc = std::make_shared<asio::io_context>();
            auto runtime = std::make_shared<aqua::runtime::ClientRuntime>(*ioc, runtime_config);
            std::optional<std::string> reconnect_detail;
            if (reconnect_attempt > 0) {
                reconnect_detail = "正在重连 " + endpoint_text(config) + "（第 "
                    + std::to_string(reconnect_attempt) + "/"
                    + std::to_string(kMaxReconnectAttempts) + " 次）";
            }
            bool cancelled = false;
            {
                std::lock_guard lock(mutex_);
                if (stop_requested_.load(std::memory_order_acquire)) {
                    publish_terminal_locked(UiPhase::Idle, "已断开");
                    cancelled = true;
                } else {
                    runtime_ = runtime;
                    io_context_ = ioc;
                    if (reconnect_detail) {
                        publish_locked(UiPhase::Connecting, *reconnect_detail);
                    }
                }
            }
            if (cancelled) {
                break;
            }
            {
                std::lock_guard lock(switch_mutex_);
                pending_switch_.reset();
                switch_pending_ = false;
                playback_switch_error_.reset();
                last_switch_seq_ = 0;
                last_switch_outcome_ = aqua::audio::SwitchOutcome::None;
            }

        // 首次连接的"正在连接 …"由 connect() 立即发布（UI 要立刻有反馈）；
        // 重连场景在锁内补一条，带上第几次。
            if (stop_requested_.load(std::memory_order_acquire)) {
                runtime->stop();
                clear_runtime_handles();
                publish_terminal(UiPhase::Idle, "已断开");
                break;
            }
            const bool started = runtime->start();
            if (stop_requested_.load(std::memory_order_acquire)) {
                runtime->stop();
                clear_runtime_handles();
                publish_terminal(UiPhase::Idle, "已断开");
                break;
            }

            if (!started) {
            // 用户在这轮握手期间点了取消：按"已断开"收尾，不要报"连接失败"
            // （那是我们把人家要连的东西掐了，不是服务端的问题）。
                if (stop_requested_.load(std::memory_order_acquire)) {
                    clear_runtime_handles();
                    publish_terminal(UiPhase::Idle, "已断开");
                    break;
                }
                if (reconnect_attempt == 0) {
                // 首次连接失败（拒绝 / 超时 / 配置被拒）不重试：这是服务端不可达
                // 或参数问题，自动重试只会让用户莫名等待。
                    const std::string why = runtime->last_start_error();
                    last_failure = why;
                    publish_terminal(UiPhase::Failed,
                        why.empty()
                            ? "连接失败：" + endpoint_text(config) + "（详见运行日志）"
                            : "连接失败：" + endpoint_text(config) + "：" + why);
                    aqua::log_error_fmt("event=gui.connect_failed peer=\"{}\" reason=\"{}\"",
                        aqua::log_quote(endpoint_text(config)), aqua::log_quote(why));
                    clear_runtime_handles();
                    break;
                }
            // 自动重连中的一次失败：服务端多半还没回来（重启 / 网络恢复中）。
            // 继续按间隔重试——用户随时可以点"断开"终止；放弃才是最差的选择。
                last_failure = runtime->last_start_error();
                clear_runtime_handles();
                ++reconnect_attempt;
                continue;
            }

            last_failure.clear();
            const aqua::net::ConnectResult result = runtime->connect_result();
            const std::string plane = result.udp_address.empty()
                ? std::string()
                : aqua::net::format_host_port(result.udp_address, result.udp_port);
            const std::string connected_detail = connected_text(config, result);
            bool connected_cancelled = false;
            {
                const aqua::audio::AudioFormat& f = result.audio_format;
                std::lock_guard lock(mutex_);
                if (stop_requested_.load(std::memory_order_acquire)) {
                    publish_terminal_locked(UiPhase::Idle, "已断开");
                    connected_cancelled = true;
                } else {
                // 会话固定信息与 Connected 必须在同一临界区发布；UI 的
                // Disconnecting 也持同一把锁并清空这些字段。
                    snapshot_.session_id = result.session_id;
                    snapshot_.data_plane = plane;
                    snapshot_.audio_format = audio_format_text(result);
                    snapshot_.codec = codec_display_name(result.codec);
                    snapshot_.sample_rate = static_cast<int>(f.sample_rate);
                    snapshot_.channels = static_cast<int>(f.channels);
                    snapshot_.encoding = encoding_display_name(f.encoding);
                    snapshot_.bitrate_kbps = result.codec == aqua::audio::MediaCodecKind::Opus
                        ? static_cast<int>(result.opus_bitrate_kbps)
                        : (f.bytes_per_sample() > 0
                                  ? static_cast<int>(f.bytes_per_sample() * f.channels * f.sample_rate * 8
                                        / 1000)
                                  : 0);
                    snapshot_.stream_id = result.stream_id;
                    snapshot_.ssrc = result.ssrc;
                    snapshot_.packet_ms = result.packet_us > 0
                        ? static_cast<double>(result.packet_us) / 1000.0
                        : (f.sample_rate > 0
                                  ? static_cast<double>(result.frame_count) * 1000.0 / f.sample_rate
                                  : 0.0);
                    snapshot_.rate_control_active = runtime->rate_control_active();
                    publish_locked(UiPhase::Connected, connected_detail);
                }
            }
            if (connected_cancelled) {
                runtime->stop();
                clear_runtime_handles();
                break;
            }
        // 只补一条 core 不会打的信息（数据面地址）；会话号 / 采样率 core 的
        // `event=client.started` 行里都有，重复一遍只是噪音。
            if (!plane.empty()) {
                aqua::log_info_fmt("event=gui.data_plane plane={}", plane);
            }

        // ---- 控制循环：独立线程，设备事务不得阻塞网络 io_context ----
            auto terminal = aqua::runtime::ClientRuntime::ControlPoll::Continue;
            const auto session_started = std::chrono::steady_clock::now();
            std::jthread control_thread([this, runtime, ioc, &terminal](std::stop_token st) {
            // jthread 不捕获线程函数异常；设备事务、诊断格式化或日志失败都必须
            // 在这里收口。catch 内的日志/UI 也可能抛，不能让它逃出线程边界。
                try {
                    const auto report_switch_failure = [this](std::string message) {
                        std::lock_guard lock(switch_mutex_);
                        playback_switch_error_ = std::move(message);
                    };
                    const auto publish_diagnostics_and_switch_result = [&]() {
                        auto diagnostics = runtime->take_diagnostics_snapshot();
                        if (diagnostics.switch_seq != last_switch_seq_
                            || diagnostics.switch_result.outcome != last_switch_outcome_) {
                            last_switch_seq_ = diagnostics.switch_seq;
                            last_switch_outcome_ = diagnostics.switch_result.outcome;
                            if (last_switch_outcome_ != aqua::audio::SwitchOutcome::None
                                && last_switch_outcome_ != aqua::audio::SwitchOutcome::Switched
                                && last_switch_outcome_ != aqua::audio::SwitchOutcome::RetryPending) {
                                report_switch_failure(std::string("设备切换失败：")
                                    + aqua::audio::switch_outcome_name(last_switch_outcome_)
                                    + "（" + aqua::audio::audio_error_name(diagnostics.switch_result.last_error)
                                    + "）；请查看“当前输出”确认实际设备");
                            }
                        }
                        publish_diagnostics(diagnostics);
                    };
                    const auto poll_once = [&]() -> bool {
                        std::optional<aqua::audio::AudioDeviceId> switch_target;
                        {
                            std::lock_guard lock(switch_mutex_);
                            if (switch_pending_) {
                                switch_target = std::move(pending_switch_);
                                pending_switch_.reset();
                                switch_pending_ = false;
                            }
                        }
                        if (switch_target) {
                            const auto result = runtime->set_playback_device(*switch_target);
                            if (!result.has_value()) {
                                report_switch_failure("设备切换失败：会话当前无法切换输出设备");
                                aqua::log_warn_fmt("event=gui.playback_switch_failed err={}",
                                    aqua::audio::audio_error_name(result.error()));
                            } else {
                                aqua::log_info_fmt("event=gui.playback_switch outcome={} err={} duration_ms={}",
                                    aqua::audio::switch_outcome_name(result->outcome),
                                    aqua::audio::audio_error_name(result->last_error),
                                    result->duration_ms);
                                if (result->outcome != aqua::audio::SwitchOutcome::Switched
                                    && result->outcome != aqua::audio::SwitchOutcome::RetryPending) {
                                    aqua::log_warn_fmt("event=gui.playback_switch_degraded outcome={} err={}",
                                        aqua::audio::switch_outcome_name(result->outcome),
                                        aqua::audio::audio_error_name(result->last_error));
                                }
                            }
                        }
                        const auto verdict = runtime->poll_control();
                        publish_diagnostics_and_switch_result();
                        if (verdict != aqua::runtime::ClientRuntime::ControlPoll::Continue) {
                            terminal = verdict;
                            runtime->stop();
                            ioc->stop();
                            return false;
                        }
                        return true;
                    };

                    auto next = std::chrono::steady_clock::now() + kControlTick;
                    while (!st.stop_requested()
                        && !stop_requested_.load(std::memory_order_acquire)) {
                        bool switch_pending = false;
                        {
                            std::lock_guard lock(switch_mutex_);
                            switch_pending = switch_pending_;
                        }
                        if (switch_pending) {
                            if (!poll_once()) {
                                return;
                            }
                            continue;
                        }
                        const auto remaining = next - std::chrono::steady_clock::now();
                        auto shard = std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
                        shard = std::clamp(shard, std::chrono::milliseconds { 0 },
                            std::chrono::milliseconds { 50 });
                        const bool event = runtime->wait_control_wake(shard);
                        if (st.stop_requested()
                            || stop_requested_.load(std::memory_order_acquire)) {
                            return;
                        }
                        const auto now = std::chrono::steady_clock::now();
                        if (now >= next) {
                            next = now + kControlTick;
                            if (!poll_once()) {
                                return;
                            }
                        } else if (event) {
                            if (!poll_once()) {
                                return;
                            }
                        }
                    }
                } catch (const std::exception& e) {
                    control_failed_.store(true, std::memory_order_release);
                    try {
                        const std::string message = aqua::format_exception_message(e);
                        aqua::log_error_fmt("event=gui.client_control_thread_failed err=\"{}\"",
                            aqua::log_quote(message));
                        publish_terminal(UiPhase::Failed,
                            "客户端控制线程异常终止，会话已停止；详见运行日志");
                    } catch (...) {
                    // 日志/UI 自身失败不能再次逃出 jthread。
                    }
                    runtime->stop();
                    ioc->stop();
                } catch (...) {
                    control_failed_.store(true, std::memory_order_release);
                    try {
                        aqua::log_error("event=gui.client_control_thread_failed err=unknown_exception");
                        publish_terminal(UiPhase::Failed,
                            "客户端控制线程异常终止（未知原因），会话已停止；详见运行日志");
                    } catch (...) {
                    }
                    runtime->stop();
                    ioc->stop();
                }
            });
            ioc->run();
            control_thread.request_stop();
            runtime->wake_control();
            if (control_thread.joinable()) {
                control_thread.join();
            }
            runtime->stop(); // 幂等：终态裁决已经停过也不会重复做事
            clear_runtime_handles();

        // 控制线程异常不是一次可重连的会话失败；禁止自动重连。若用户已
        // 在收尾前点击断开，仍必须把 UI 从 Disconnecting 收回 Idle。
            if (control_failed_.load(std::memory_order_acquire)) {
                if (stop_requested_.load(std::memory_order_acquire)) {
                    publish_terminal(UiPhase::Idle, "已断开");
                } else {
                    publish_terminal(UiPhase::Failed, "客户端控制线程异常终止，会话已停止；详见运行日志");
                }
                break;
            }

        // 这一轮跑了够久 ⇒ 它是健康的，重连计数清零（见 kStableSessionDuration）。
        // 少了这一步：reconnect_attempt 只会单调递增——二十次**各自都成功**的会话
        // 之后，第 21 次断开会被误判成"20 次重连均失败"并永久放弃；而且
        // `reconnect_attempt == 0`（首次连接失败不重试）这条分支从此再不可达。
            if (std::chrono::steady_clock::now() - session_started >= kStableSessionDuration) {
                reconnect_attempt = 0;
            }

            if (stop_requested_.load(std::memory_order_acquire)) {
                publish_terminal(UiPhase::Idle, "已断开");
                break;
            }

            const auto terminal_detail = client_terminal_status(
                terminal == aqua::runtime::ClientRuntime::ControlPoll::StopFatal,
                runtime->last_audio_error(), runtime->last_terminal_error());
            if (!config.auto_reconnect) {
                publish_terminal(UiPhase::Failed, terminal_detail);
                break;
            }
            last_failure = terminal_detail;
            ++reconnect_attempt; // 回到循环顶部，走重连等待
        }
    } catch (const std::exception& e) {
        // 兜底：drain 到 UI 可见状态，并清掉 runtime / io_context 句柄——否则旧
        // runtime 会一直挂到下次 connect() 或进程退出（线程与 socket 都不释放）。
        try {
            const std::string message = aqua::format_exception_message(e);
            aqua::log_error_fmt("event=gui.session_thread_failed err=\"{}\"", aqua::log_quote(message));
            publish_terminal(UiPhase::Failed, std::string("会话线程异常终止：") + message);
        } catch (...) {
            publish_terminal_noexcept(UiPhase::Failed);
        }
        clear_runtime_handles();
    } catch (...) {
        try {
            aqua::log_error("event=gui.session_thread_failed err=unknown_exception");
            publish_terminal(UiPhase::Failed, "会话线程异常终止（未知原因，详见运行日志）");
        } catch (...) {
            publish_terminal_noexcept(UiPhase::Failed);
        }
        clear_runtime_handles();
    }

    active_.store(false, std::memory_order_release);
}

void ClientSession::publish(UiPhase phase, std::string detail)
{
    std::lock_guard lock(mutex_);
    publish_locked(phase, std::move(detail));
}

void ClientSession::publish_locked(UiPhase phase, std::string detail)
{
    if (phase == UiPhase::Idle || phase == UiPhase::Failed) {
        terminal_phase_published_ = true;
    }
    snapshot_.phase = phase;
    snapshot_.status_detail = detail;
    ++snapshot_.snapshot_seq; // UI 趋势缓冲据此判断"有新的一帧"
    // 离开 Connected 就丢掉诊断与会话固定信息：指标条显示 "-"、音频格式行显示
    // "—"，而不是停在断线前那一场会话的数字 / 格式串（用户 2026-10-18 反馈：
    // "音频格式连接后再断开不会清空"）。
    if (phase != UiPhase::Connected) {
        snapshot_.has_diagnostics = false;
        snapshot_.diagnostics = { };
        clear_session_facts(snapshot_);
    }
    // 注意：这里**不写日志**。detail 是给人和状态栏看的中文，而运行日志面板要
    // 呈现的是与终端一致的 spdlog 输出（英文、统一格式）。会话层的关键事件在
    // 各转换点单独写英文行（见 worker_main / connect / disconnect）。
}

bool ClientSession::publish_nonterminal(UiPhase phase, std::string detail)
{
    std::lock_guard lock(mutex_);
    if (stop_requested_.load(std::memory_order_acquire)) {
        return false;
    }
    publish_locked(phase, std::move(detail));
    return true;
}

void ClientSession::publish_terminal_locked(UiPhase phase, std::string detail)
{
    if (stop_requested_.load(std::memory_order_acquire)) {
        phase = UiPhase::Idle;
        detail = "已断开";
    }
    publish_locked(phase, std::move(detail));
}

void ClientSession::publish_terminal(UiPhase phase, std::string detail)
{
    std::lock_guard lock(mutex_);
    publish_terminal_locked(phase, std::move(detail));
}

void ClientSession::publish_terminal_noexcept(UiPhase phase) noexcept
{
    try {
        std::lock_guard lock(mutex_);
        if (stop_requested_.load(std::memory_order_acquire)) {
            phase = UiPhase::Idle;
        }
        terminal_phase_published_ = true;
        snapshot_.phase = phase;
        snapshot_.status_detail.clear();
        ++snapshot_.snapshot_seq;
        snapshot_.has_diagnostics = false;
        snapshot_.diagnostics = { };
        clear_session_facts(snapshot_);
    } catch (...) {
    }
}

void ClientSession::publish_diagnostics(
    const aqua::diagnostics::ClientDiagnosticsSnapshot& snapshot)
{
    // 到达速率：core 只给累计收包数，速率是本拍与上一拍的差值 / 实际间隔。
    // 在这里（worker 线程、500ms 一拍）算，UI 侧就不用跨帧推算。
    const auto now = std::chrono::steady_clock::now();
    const std::uint64_t packets = snapshot.net.transport.rx_packets;
    if (rx_rate_has_base_) {
        const double dt = std::chrono::duration<double>(now - rx_rate_last_at_).count();
        const double dp = static_cast<double>(packets) - static_cast<double>(rx_rate_last_packets_);
        if (dp < 0.0) {
            rx_rate_ema_ = 0.0; // 计数器回退 = 新会话
        } else if (dt > 1.0e-3) {
            const double instant = dp / dt;
            rx_rate_ema_ = (rx_rate_ema_ > 0.0) ? (rx_rate_ema_ * 0.6 + instant * 0.4) : instant;
        }
    }
    rx_rate_last_packets_ = packets;
    rx_rate_last_at_ = now;
    rx_rate_has_base_ = true;

    std::lock_guard lock(mutex_);
    // 诊断线程可能慢半拍：UI 已经点断开并发布了 Disconnecting，这一拍诊断不得
    // 把 has_diagnostics 再置回 true（否则 live 会在断开中瞬时复活）。
    if (snapshot_.phase != UiPhase::Connected) {
        return;
    }
    snapshot_.has_diagnostics = true;
    snapshot_.diagnostics = snapshot;
    snapshot_.rx_rate = rx_rate_ema_;
    ++snapshot_.snapshot_seq;
}

void ClientSession::clear_runtime_handles()
{
    std::lock_guard lock(mutex_);
    runtime_.reset();
    io_context_.reset();
}

ClientSession& client_session()
{
    static ClientSession session;
    return session;
}

void apply_session_snapshot(const SessionSnapshot& snapshot, UiState& state)
{
    // 演示模式（AQUA_GUI_DEMO）不消费会话快照：它的 phase 由 demo 自己维护
    // （draw_main_window 首次置 Connected、toggle_connection 翻转），指标走
    // fill_demo_tiles。否则每帧被这里的 Idle 覆盖——界面预览会变成"未连接"。
    if (state.demo) {
        return;
    }
    state.phase = snapshot.phase;
    state.session.status_detail = snapshot.status_detail;
    state.session.live = snapshot.has_diagnostics;
    state.session.session_id = snapshot.session_id;
    state.session.data_plane = snapshot.data_plane;
    state.session.stream_id = snapshot.stream_id;
    state.session.packet_ms = snapshot.packet_ms;
    state.session.rate_control_active = snapshot.rate_control_active;
    state.session.audio_format = snapshot.audio_format;
    state.session.codec = snapshot.codec;
    state.session.sample_rate = snapshot.sample_rate;
    state.session.channels = snapshot.channels;
    state.session.encoding = snapshot.encoding;
    state.session.bitrate_kbps = snapshot.bitrate_kbps;
    state.session.ssrc = snapshot.ssrc;
    state.session.snapshot_seq = snapshot.snapshot_seq;
    state.session.rx_rate = snapshot.rx_rate;
    // 完整诊断整份透传（设置→统计的详表）：live=false 时它是残留值，
    // 统计页以 live 为门，不在这里清零——遥测面板还留着会话固定信息展示。
    state.session.diag = snapshot.diagnostics;
    if (!snapshot.has_diagnostics) {
        return;
    }
    const auto& diag = snapshot.diagnostics;
    // 充盈度 = lead p50 / 当前 target（1.0 = 正好压在目标上）。用 p50 而不是
    // 瞬时值：趋势线不该跟着每一拍抖。
    state.session.water_level = diag.playout.target_ms > 0.0
        ? std::clamp(diag.playout.lead_p50_ms / diag.playout.target_ms, 0.0, 1.0)
        : 0.0;
    state.session.lead_ms = diag.playout.lead_ms;
    state.session.target_ms = diag.playout.target_ms;
    state.session.jitter_ms = diag.net.estimator_jitter_ms;
    // 缺口率 = missing / (accepted + missing)。
    const std::uint64_t accepted = diag.net.audio_frames_accepted;
    const std::uint64_t missing = diag.net.rx_audio_sequence_missing_frames;
    state.session.gap_ratio = (accepted + missing) > 0
        ? static_cast<double>(missing) / static_cast<double>(accepted + missing)
        : 0.0;
    state.session.underrun_ratio = diag.playout.underrun_ratio;
}

} // namespace aqua::gui
