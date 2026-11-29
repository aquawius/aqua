#ifndef AQUA_RUNTIME_SERVER_RUNTIME_H
#define AQUA_RUNTIME_SERVER_RUNTIME_H

#include "aqua/audio/audio_error.h"
#include "aqua/audio/audio_format.h"
#include "aqua/audio/capture/audio_capture.h"
#include "aqua/audio/capture/audio_capture_config.h"
#include "aqua/audio/capture/capture_manager.h"
#include "aqua/audio/capture/capture_timeline.h"
#include "aqua/audio/devices/audio_device_manager.h"
#include "aqua/audio/format/sample_rate_converter.h"
#include "aqua/audio/buffer/audio_block_ring.h"
#include "aqua/diagnostics/server_diagnostics_snapshot.h"
#include "aqua/config/control_config.h"
#include "aqua/net/control/control_server.h"
#include "aqua/net/control/stream_table.h"
#include "aqua/config/network_config.h"
#include "aqua/net/udp/packet_duration.h"
#include "aqua/net/udp/udp_server.h"
#include "aqua/runtime/audio_network_dispatcher.h"
#include "aqua/config/runtime_config.h"
#include "aqua/runtime/runtime_state.h"
#include "aqua/session/session_manager.h"

#include <asio.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace aqua::runtime {

// 音频格式在构造时一次性解析（config.format 优先，否则用后端默认格式），
// 会话内不可变（Format immutable）。采集设备运行期可切换：设备故障/默认
// 设备变化由 CaptureManager 按候选链重建采集端点（doc/devices_and_switching.md §5.3），
// 会话格式、packetizer 与时间线不受影响。
struct ServerRuntimeConfig {
    // nullopt = use capture backend shared-mode default format.
    // ServerRuntime 的唯一格式入口；capture.format 必须保持 nullopt，重复配置明确拒绝。
    std::optional<audio::AudioFormat> format;
    // 显式会话 F（`--audio-packet-frames`，开发/AB 用）：非 0 时**覆盖**会话默认
    // 打包时长，是会话几何的唯一来源。0 = 由 default_codec 对应默认时长派生。
    std::uint32_t packet_frames = 0;
    // 各 codec 的默认打包时长（毫秒）。会话本身的默认时长取
    // default_codec 那一项；客户端只指定 codec 而不指定时长时，按它请求的
    // codec 取对应项（per-stream 协商）。合法区间 (0, 100] ms，Opus 还必须在
    // 产品菜单 2.5/5/10/20 ms 内。校验在 CLI 与 start() 各有一道（Core 是公共入口）。
    double default_pcm_packet_duration_ms = config::DEFAULT_PCM_PACKET_MS;
    double default_opus_packet_duration_ms = config::DEFAULT_OPUS_PACKET_MS;
    // 未指定 Opus 码率的客户端（以及服务端自己的 Opus 流）使用的默认码率。
    // 客户端显式请求时以请求值为准；这里只决定"没表态"时的下发值。
    std::uint32_t default_opus_bitrate_kbps = config::DEFAULT_OPUS_BITRATE_KBPS;
    // 逐族绑定地址：**控制面 TCP 与数据面 UDP 共用**。空字符串 = 关闭该族
    // （两条面一起关，CLI 的 `none`）。IPv6 可带 zone id。
    std::string ipv4 = config::DEFAULT_UDP_IPV4;
    std::string ipv6 = config::DEFAULT_UDP_IPV6;
    // 控制面端口（TCP；数据面恒走 UDP，同一数字端口互不冲突）。
    std::uint16_t tcp_port = config::DEFAULT_TCP_PORT;
    // 会话/主 codec（`--default-codec`）：服务端自己的流、未表态客户端的默认，
    // 并决定会话格式（Opus 会话固定 48 kHz）与会话默认打包时长。一次运行一个值。
    audio::MediaCodecKind default_codec { audio::MediaCodecKind::Pcm };
    // 是否允许客户端按流协商 PCM / Opus（`--allow-pcm-connection` /
    // `--allow-opus-connection`）。直接灌进 ServerCapabilities.allow_pcm/opus；
    // 至少开一个，且 default_codec 必须在允许集合内。
    bool allow_pcm_connection = config::DEFAULT_ALLOW_PCM_CONNECTION;
    bool allow_opus_connection = config::DEFAULT_ALLOW_OPUS_CONNECTION;
    // 两族共用的数据面端口。必须 > 0：临时端口一旦被握手通告出去就是错的
    // （本层校验，不依赖 CLI 是否拦过）。
    std::uint16_t udp_port = config::DEFAULT_UDP_PORT;
    std::chrono::milliseconds session_timeout { aqua::config::SESSION_TIMEOUT };
    std::chrono::milliseconds session_reap_interval { aqua::config::SESSION_REAP_INTERVAL };
    audio::AudioCaptureConfig capture {
        .source = audio::AudioCaptureSource::OUTPUT_LOOPBACK,
        .route = audio::AudioRoute::follow_system(),
        .format = std::nullopt,
        .frames_per_buffer = config::DEFAULT_AUDIO_FRAMES_PER_BUFFER,
    };

    // 该 codec 的默认打包时长（毫秒）。只读配置，不做 codec 合法性判断。
    [[nodiscard]] double default_packet_duration_ms(audio::MediaCodecKind codec) const noexcept
    {
        return codec == audio::MediaCodecKind::Opus ? default_opus_packet_duration_ms
                                                    : default_pcm_packet_duration_ms;
    }

    // 会话实际使用的打包时长请求（毫秒）：显式 F 存在时为 0（F 赢），否则取
    // default_codec 的默认值。非法值返回 0，交由 start() 的显式校验拒绝；
    // 这样构造期不会把 NaN/inf 喂进帧几何算式。
    [[nodiscard]] double session_packet_duration_ms() const noexcept
    {
        if (packet_frames != 0 || !net::is_valid_packet_duration_ms(
                default_packet_duration_ms(default_codec))) {
            return 0.0;
        }
        return default_packet_duration_ms(default_codec);
    }
};

// 由配置生成握手能力（纯函数）：allow_pcm/opus 直接取配置，per-codec 默认
// 打包时长按毫秒→微秒换算。start() 用同一函数，测试可不动设备直接钉住契约。
[[nodiscard]] net::ServerCapabilities make_server_capabilities(
    const ServerRuntimeConfig& config) noexcept;

// 每个被允许的 codec 都有一条"客户端只表态 codec、不表态时长"时使用的默认流。
// 这条流必须能在**当前会话几何**下表达（帧数/帧字节/包时长下限），否则不能把
// allow_xxx 广告出去。判定顺序固定为：先主 codec（config.default_codec），再次级
// codec；主 codec 失败 = start() 必须拒绝；次级失败 = 关闭该 codec 的 allow 位
// 并在启动日志里告警（例：44.1 kHz 会话无法提供 Opus，因为 Opus 固定 48 kHz）。
// start() 与测试共用这一个函数，避免"广告能力"和"校验默认流"各写一套。
struct DefaultStreamCapabilities {
    net::ServerCapabilities caps;
    // 非 None 表示主 codec 的默认流不可表达：start() 必须以该原因拒绝启动。
    net::StreamReject reject = net::StreamReject::None;
    std::string detail;
    // 默认流不可表达、因而已被关闭的次级 codec（caps.allow_* 同步置 false）。
    std::vector<audio::MediaCodecKind> disabled_codecs;
    // 第一个被关闭 codec 的原因（人类可读，含 codec/时长/几何）。
    std::string disabled_detail;
};

[[nodiscard]] DefaultStreamCapabilities validate_default_stream_capabilities(
    const ServerRuntimeConfig& config, const audio::AudioFormat& session_format);

class ServerRuntime final : public std::enable_shared_from_this<ServerRuntime> {
public:
    ServerRuntime(asio::io_context& ioc, const ServerRuntimeConfig& config);
    ~ServerRuntime();

    ServerRuntime(const ServerRuntime&) = delete;
    ServerRuntime& operator=(const ServerRuntime&) = delete;

    // 生命周期是一次性的：start() / stop() 内部串行化；stop() 可安全地从其它
    // 控制线程并发调用，但会等待当前 start() 完成后再执行 teardown。ServerRuntime
    // 必须由 std::shared_ptr 持有，因为 reap 定时器使用 weak_from_this()。
    bool start();
    void stop() noexcept;

    [[nodiscard]] std::size_t session_count() const noexcept { return sessions_ ? sessions_->session_count() : 0; }
    [[nodiscard]] RuntimeState state() const noexcept
    {
        return state_.load(std::memory_order_acquire);
    }
    [[nodiscard]] audio::AudioError last_audio_error() const noexcept
    {
        return last_audio_error_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t frames_encoded() const noexcept { return dispatcher_.frames_encoded(); }
    [[nodiscard]] std::uint64_t frames_broadcast() const noexcept { return dispatcher_.frames_broadcast(); }
    // 数据面**绑定成功**的族（语义与 `UdpServer::served_families()` 一致：`bind()` 是唯一
    // 写入者、`stop()` 不清除）。运行期读它等价于"正在服务的族"；但**停机后不要**拿它当
    // "当前还在服务"用。未服务的族在这里为 false，对应的通告槽也会是空的（客户端据此硬失败，
    // 服务端在 Connect 期直接拒绝）。
    [[nodiscard]] net::FamilySet udp_served_families() const noexcept { return udp_.served_families(); }
    [[nodiscard]] std::uint16_t udp_port() const noexcept
    {
        return udp_.local_endpoint().port();
    }
    [[nodiscard]] session::SessionManager::Stats session_stats() const noexcept { return sessions_->stats(); }
    // 存活 session 的一致性快照（GUI 的连接列表 / 排障用；冷路径，别在 RT 线程调）。
    [[nodiscard]] std::vector<session::SessionManager::SessionInfo> sessions_snapshot() const;
    // 按 stream_id 读取控制面实际协商出的流条目（GUI 冷路径）。0、尚未启动或
    // 已释放的流返回 nullopt；调用方据此显示“-”，不得用会话默认格式补猜。
    [[nodiscard]] std::optional<net::StreamEntry> stream_snapshot(std::uint32_t stream_id) const;
    [[nodiscard]] audio::AudioCaptureStats capture_stats() const noexcept
    {
        return capture_manager_ ? capture_manager_->stats() : audio::AudioCaptureStats { };
    }
    // TEST ONLY：直接驱动重采样进度记账，避免依赖真实 44.1kHz 设备。
    void test_record_resample_progress(std::span<const std::byte> input,
        std::size_t input_frame_bytes, audio::SampleRateConverter::Progress progress) noexcept
    {
        record_resample_progress(input, input_frame_bytes, progress);
    }
    [[nodiscard]] const audio::AudioFormat& audio_format() const noexcept { return effective_format_; }
    [[nodiscard]] std::uint32_t packet_frames() const noexcept { return effective_packet_frames_; }

    // TEST ONLY：注入 mock CaptureManager，跳过真实设备解析/后端创建。
    // 仅在 start() 前调用；配置仍需显式提供合法会话格式。
    void set_test_capture(std::unique_ptr<audio::CaptureManager> capture) noexcept
    {
        test_capture_ = std::move(capture);
    }

    [[nodiscard]] bool capture_running() const noexcept
    {
        return capture_manager_ != nullptr && capture_manager_->is_running();
    }

    // capture 切换决策的执行结果（doc/devices_and_switching.md §5.3 决策表）。
    enum class CaptureServiceAction : std::uint8_t {
        None, // 无事发生（无待处理错误、默认设备未变化）
        Restarted, // 执行了 restart 事务且成功（Running）
        Fatal, // capture 链耗尽 / 重试预算超限：调用方应 stop() 终止会话
    };

    // capture 切换服务（由 CLI 专用 control 线程每 500ms 驱动，不在网络 ioc 上
    // ——同步 WASAPI 枚举/设备事务不得卡停发送泵与心跳 ACK；
    // 经 lifecycle_mutex_ 与 stop()/start() 串行化）。决策表：
    //   - capture Fatal            -> 返回 Fatal（调用方 stop）；
    //   - 设备错误待处理           -> CaptureManager::restart_on_error
    //     （路由推导目标 + 候选链 + 共享重试预算），成功后清零锁存错误；
    //   - 否则                     -> CaptureManager::tick()（FollowSystem
    //     轮询系统默认设备变化并跟随，与错误驱动共享预算）；事务成功后
    //     吸收待处理错误标志并返回 Restarted（同一次设备变化只结算一次，
    //     防旧流临终错误引发二次 restart）。
    // 事务期间（Switching）到达的错误事件是旧流滞留错误，由
    // on_capture_event 的 Switching gate 直接丢弃，不进入本决策表。
    // restart 事务（stop/join/start）在本调用内同步完成；期间 packetizer
    // 无生产者，client 感知为一次普通网络抖动（JB 饥饿路径吸收）。
    CaptureServiceAction service_capture_switching() noexcept;

    // 一次性聚合诊断快照（字段契约见 aqua/diagnostics/server_diagnostics_snapshot.h）。
    // CLI 日志与 C API / GUI 前端共用；各字段为原子近似读值，任意线程可调用。
    [[nodiscard]] aqua::diagnostics::ServerDiagnosticsSnapshot take_diagnostics_snapshot() const noexcept;

private:
    struct ReapState;

    void on_capture_block(const audio::AudioBlock& block) noexcept;
    void record_resample_progress(std::span<const std::byte> input,
        std::size_t input_frame_bytes, audio::SampleRateConverter::Progress progress) noexcept;
    void on_capture_event(const audio::AudioStreamEvent& event) noexcept;
    // 时间线状态（Quiescent / Resumed）从 backend 实时线程到达：只允许原子写，
    // 不得记录日志/加锁/分配（RT 契约）。
    void on_capture_state(const audio::AudioCaptureStateEvent& event) noexcept;
    static void schedule_reap(const std::shared_ptr<ReapState>& reap,
        const std::weak_ptr<ServerRuntime>& weak_self,
        std::chrono::milliseconds interval, std::chrono::milliseconds timeout);
    void check_udp_receive_health(ReapState& reap, std::chrono::milliseconds interval) const;
    void stop_locked() noexcept;
    bool enter_starting() noexcept;
    bool enter_stopping() noexcept;
    void enter_stopped() noexcept;

    ServerRuntimeConfig config_;
    asio::io_context& ioc_;
    std::unique_ptr<audio::AudioDeviceManager> device_mgr_;
    // capture 生命周期管理边界（doc/devices_and_switching.md §5.3）：设备故障 /
    // 默认设备变化时按候选链重建采集端点，会话与时间线不受影响。
    // start() 内创建（晚于 device_mgr_）；stop_locked 停止。
    std::unique_ptr<audio::CaptureManager> capture_manager_;
    // TEST ONLY：start() 前注入，move 进 capture_manager_ 后为空。
    std::unique_ptr<audio::CaptureManager> test_capture_;
    // Capture device is resolved exactly once during construction, but ONLY for
    // format probing (packetizer/queue geometry must be fixed before start).
    // The runtime capture route derives from config.capture (FollowSystem /
    // PreferredDevice); restart re-resolves devices per candidate.
    // NOTE: must be declared before effective_format_ — resolve_effective_format reads
    // effective_capture_device_ during construction (members initialize in declaration order).
    std::optional<audio::AudioDeviceId> effective_capture_device_;
    // **设备格式**（采集后端实际给的）与会话格式是两个概念：
    //   capture_format_   = 设备/混音格式，采集块的数据就是这个几何；
    //   effective_format_ = 会话格式，编码器与 packetizer 认它；Opus 会话固定 48 kHz。
    // 两者采样率不同时由 resampler_ 在采集回调里转换。
    audio::AudioFormat capture_format_;
    audio::AudioFormat effective_format_;
    std::unique_ptr<audio::SampleRateConverter> resampler_;
    // 转换的输出暂存（只在采集线程用）：一帧最多多少字节由会话格式 × 块帧数决定，
    // 块是变长的，所以按"最大块 + 换算余量"预留。
    std::vector<std::byte> resample_scratch_;
    double resample_latency_ms_ = 0.0;
    // 转换器"只吃了一部分输入"的累计丢弃帧数；正常应为 0，不为 0 就说明
    // 输出 scratch 跟不上块大小。RT 只做原子计数，告警由控制线程节流。
    std::atomic<std::uint64_t> resample_short_consumed_ { 0 };
    std::uint64_t resample_warned_frames_ = 0;
    std::chrono::steady_clock::time_point last_resample_warn_at_ { };
    std::uint32_t effective_packet_frames_ = 0;
    std::string disabled_codec_detail_;
    // RTP 发送流身份（每 run 一组，构造期随机）：ssrc 供 client 钉住流身份
    // （流表种子也用它）；timestamp_offset 为首帧时间戳随机偏移（RFC 3550），
    // dispatcher 在 start() 前经 set_rtp_timestamp_offset 一次性接走。
    std::uint32_t rtp_ssrc_ = 0;
    std::uint32_t rtp_timestamp_offset_ = 0;
    std::shared_ptr<session::SessionManager> sessions_;
    net::UdpServer udp_;
    audio::CaptureTimeline timeline_;
    // 共享 PCM 块环：服务端唯一媒体分发路径（单流/多流都由它供数）。
    // optional：容量依赖 start 时才定稿的 effective_format_。
    std::optional<audio::AudioBlockRing> block_ring_;
    // 按客户端编码的流表。dispatcher_/control_ 持有指向它的裸指针，所以它必须比
    // 两者活得久：声明在 dispatcher_/control_ **之前**，逆序析构时它后析构（原声明在
    // 两者之后，析构顺序与"必须活得久"的注释相反，是潜在 UAF 陷阱）。block_ring_ 同理在前。
    std::optional<net::StreamTable> stream_table_;
    AudioNetworkDispatcher dispatcher_;
    std::unique_ptr<net::ControlServer> control_;
    std::jthread control_thread_;
    struct ReapState {
        using Strand = asio::strand<asio::io_context::executor_type>;
        explicit ReapState(asio::io_context& ioc)
            : strand(asio::make_strand(ioc))
            , timer(std::make_shared<asio::steady_timer>(strand))
        {
        }
        Strand strand;
        std::shared_ptr<asio::steady_timer> timer;
        // UDP 收包健康观测（仅 reap strand 访问，无需原子）：**逐族**记录心跳计数与
        // 静默拍数。合计口径做不到"v4 在跳、v6 死了"这件事——而那正是双栈下最可能的
        // 故障形状（客户端族不被服务 / 该族被防火墙挡住），所以闸门必须是逐族的（INV-6）。
        // index: 0 = v4, 1 = v6, 2 = 族未定的 pending session 桶（Connect 期 peer 族
        // 解析失败的 fail-open 路径；只有这个桶能覆盖这种 session）。
        std::array<std::uint64_t, 3> last_heartbeat { };
        std::array<std::uint32_t, 3> silent_ticks { };
    };
    std::shared_ptr<ReapState> reap_state_;
    mutable std::mutex lifecycle_mutex_;
    std::atomic<RuntimeState> state_ { RuntimeState::Created };
    std::atomic<audio::AudioError> last_audio_error_ { audio::AudioError::None };
    // capture 设备错误待处理标志（doc/devices_and_switching.md §5.3 路径 1）：
    // on_capture_event（backend event 线程）只置位，restart 事务由
    // service_capture_switching（CLI 专用 control 线程）执行——stop/join/start
    // 不得在回调线程执行。
    std::atomic<bool> capture_device_error_pending_ { false };
    // 控制线程私有：死流首拍只建立握手，给当前 generation 的错误事件一个
    // supervision tick 投递窗口；第二拍仍无错误才走 silent-death restart。
    bool capture_silent_death_pending_ = false;
    // capture 时间线状态（backend 实时线程写，快照/控制面读）：Quiescent 是
    // "源没有数据"的事实，不是错误；last gap 是最近一次恢复时的时间线欠账。
    std::atomic<bool> capture_quiescent_ { false };
    std::atomic<std::uint64_t> capture_last_gap_frames_ { 0 };
    // 控制线程的边沿日志状态（service_capture_switching 使用；RT 线程不碰）。
    bool capture_quiescent_logged_ = false;
    // 块龄的连续性基准（只在采集 RT 线程读写）：静默/停采后的首个真实块
    // 经常带着很旧的 QPC（WASAPI 唤醒时先吐出停采前的 packet），它不是
    // "采集块 → 写环"的正常耗时，不能进入块龄均值。
    std::uint64_t last_real_block_enqueue_ns_ = 0;
};

} // namespace aqua::runtime

#endif // AQUA_RUNTIME_SERVER_RUNTIME_H
