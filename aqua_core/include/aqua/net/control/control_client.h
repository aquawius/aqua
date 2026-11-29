#ifndef AQUA_NET_CONTROL_CONTROL_CLIENT_H
#define AQUA_NET_CONTROL_CONTROL_CLIENT_H

// 控制面客户端（TCP，自有协议；见 control_protocol.h）。
//
// 与旧 gRPC 客户端保持同一套语义，方便 runtime 平移：
//   connect_to_server(ip, port)  建立 TCP 连接（只接受 IP 字面量，不解析 DNS）
//   connect(name, out)           Connect 往返，填充 session + 数据面参数
//   disconnect(session_id)        best-effort，失败不阻塞退出
//   start_keepalive(...)         独立探活线程：TransportDead / SessionGone 判死一次
//
// 数据面地址由**控制连接的 remote_endpoint**推导：服务端不再下发地址。
//
// 线程：connect_to_server / connect / disconnect 应在同一线程按序调用；探活线程
// 是唯一例外（start_keepalive 内部创建）。所有请求串行化在同一把锁下，因此同一条
// 连接上不会出现两个并发请求。

#include "aqua/audio/audio_format.h"
#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/duration.h"
#include "aqua/compat/move_only_function.h"
#include "aqua/net/address/ip_family.h"
#include "aqua/net/control/stream_table.h"
#include "aqua/config/network_config.h"
#include "aqua/session/stream_profile.h"

#include <asio.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace aqua::net {

enum class ControlClientError {
    InvalidAddress, // 不是 IP 字面量
    ConnectFailed, // TCP 连接失败
    IoFailed, // 写/读失败或超时
    MalformedReply, // 对端回了不合法的帧
    Rejected, // 服务端返回非 Ok 状态
    InvalidPreference, // 流偏好非法（packet_ms 既不是 0 也不在 (0, 100] 内）
};

[[nodiscard]] constexpr const char* control_client_error_name(ControlClientError error) noexcept
{
    switch (error) {
    case ControlClientError::InvalidAddress:
        return "invalid_address";
    case ControlClientError::ConnectFailed:
        return "connect_failed";
    case ControlClientError::IoFailed:
        return "io_failed";
    case ControlClientError::MalformedReply:
        return "malformed_reply";
    case ControlClientError::Rejected:
        return "rejected";
    case ControlClientError::InvalidPreference:
        return "invalid_preference";
    }
    return "unknown";
}

// 握手偏好的唯一 wire 投影点：配置/CLI 只说毫秒，wire 只认微秒。
// 0 = 不表态（wire 0，保持"由服务端补齐"）；正毫秒走共享
// audio::duration_us_from_ms 取整。非法值返回 nullopt，由 ControlClient::connect
// 显式拒绝——调用方不得把非法值静默钳成 0。
[[nodiscard]] constexpr std::optional<std::uint32_t> wire_packet_us_from_ms(
    double packet_ms) noexcept
{
    if (packet_ms == 0.0) {
        return std::uint32_t { 0 };
    }
    return audio::duration_us_from_ms(packet_ms, config::UDP_AUDIO_MAX_PACKET_MS);
}

// 握手结果：后续建立 UDP 数据面所需的全部信息（地址由控制连接推导）。
struct ConnectResult {
    std::uint32_t session_id = 0;
    std::string udp_address; // = 控制连接的 server 地址
    std::uint16_t udp_port = 0;
    net::IpFamily udp_family { net::IpFamily::Unknown };
    audio::AudioFormat audio_format;
    audio::MediaCodecKind codec { audio::MediaCodecKind::Pcm };
    std::uint32_t frame_count = 0;
    // 协商结果：客户端被放在哪条流上。0 = 服务端未协商（旧路径）。
    // 上面的 codec / frame_count 已经是**这条流**的值，不是会话的。
    std::uint32_t stream_id = 0;
    std::uint32_t ssrc = 0;
    std::uint32_t packet_us = 0;
    // Opus 流的实际编码码率（服务端钳位后的值，kbps）；PCM 流为 0。
    std::uint32_t opus_bitrate_kbps = 0;

    [[nodiscard]] session::StreamProfile profile() const noexcept
    {
        return { audio_format, codec, frame_count };
    }

    [[nodiscard]] bool is_valid() const noexcept
    {
        if (session_id == 0 || udp_address.empty() || udp_port == 0
            || udp_family == net::IpFamily::Unknown || !profile().is_valid()) {
            return false;
        }
        // packet_us=0 只允许旧的非协商路径；协商路径必须与 F/rate 同源。
        return packet_us == 0
            || packet_us == audio::duration_us_for_frames(frame_count, audio_format.sample_rate);
    }
};

class ControlClient final {
public:
    // 探活判死：TransportDead = 连续 N 次 IO 失败；SessionGone = 服务端明确说会话不在。
    // handler 在内部探活线程上触发一次，之后线程退出（重连不是本类的职责）。
    enum class KeepaliveStatus {
        TransportDead,
        SessionGone,
    };
    using KeepaliveHandler = compat::MoveOnlyFunction<void(KeepaliveStatus status)>;

    ControlClient() = default;
    ~ControlClient();

    ControlClient(const ControlClient&) = delete;
    ControlClient& operator=(const ControlClient&) = delete;

    // 建立 TCP 连接（阻塞）。只接受 IP 字面量：客户端的族因此在配置期就唯一确定。
    // 成功后可多次调用 connect()。
    [[nodiscard]] std::expected<void, ControlClientError> connect_to_server(
        const std::string& ip, std::uint16_t port);

    // Connect 往返。成功时 out 携带 session 与数据面参数；服务端拒绝时返回 Rejected。
    // 服务端拒绝的结构化信息由 last_rejection() 供调用方生成短错误文案。
    // 客户端的流偏好。0 = 不指定，由服务端用会话配置补齐。
    // 只表达"我想要什么"，不含服务端才能决定的几何（采样率/声道/帧数）。
    struct StreamPreference {
        // 想表达"我要哪种 codec"时必须填：PCM 的枚举值是 0，和"不表态"无法区分，
        // 所以这里用 optional。
        std::optional<audio::MediaCodecKind> codec;
        // 打包时长偏好（毫秒，配置口径）。0 = 不指定，由服务端补齐。
        // 只有 ControlClient 在发 Connect 前把它投影成 wire 的 packet_us；
        // ClientRuntimeConfig / CLI / GUI 都只说毫秒。
        double packet_ms = 0.0;
        std::uint32_t opus_bitrate_kbps = 0;
    };

    struct RejectionInfo {
        StreamReject reason = StreamReject::None;
        std::string detail;
        std::vector<std::string> server_can;
    };

    [[nodiscard]] RejectionInfo last_rejection() const
    {
        return last_rejection_;
    }

    // 注意：默认实参不能写成 `= { }`——StreamPreference 是嵌套类型且带默认成员
    // 初始化器，在**外层类定义内部**求值它是不完整的（clang 直接报错，MSVC 只是
    // 放行这个非标准扩展）。所以拆成两个重载：两参数版本转发给三参数版本。
    [[nodiscard]] std::expected<ConnectResult, ControlClientError> connect(
        const std::string& client_name, std::uint32_t capabilities)
    {
        return connect(client_name, capabilities, StreamPreference { });
    }

    [[nodiscard]] std::expected<ConnectResult, ControlClientError> connect(
        const std::string& client_name, std::uint32_t capabilities,
        const StreamPreference& preference);

    // best-effort：连接已断或超时都返回 false，不阻塞退出。
    [[nodiscard]] bool disconnect(std::uint32_t session_id);

    // 显式关闭 TCP socket（幂等、noexcept）。调用前应已 stop_keepalive()。
    void close() noexcept;

    // 启动探活（Connect 成功后调用一次）。重复启动会先停掉旧循环；start/stop 可并发调用。
    // failure handler 内不允许直接重启/停止，避免与外部 join 形成锁环。
    void start_keepalive(std::uint32_t session_id, std::chrono::milliseconds interval,
        KeepaliveHandler on_failure);

    // 停止探活并 join（幂等、noexcept）；仅 handler 自身调用是 no-op，外部调用等待退出。
    void stop_keepalive() noexcept;

    [[nodiscard]] bool is_connected() const noexcept;

private:
    // 一条请求/一条回复。调用方保证 socket_ 已连接。
    [[nodiscard]] std::expected<std::vector<std::byte>, ControlClientError> request(
        std::span<const std::byte> wire);

    mutable std::mutex io_mutex_;
    // stop_keepalive / close 用来打断非阻塞请求的 poll 等待；socket 的并发关闭仍由
    // close() 在 io_mutex_ 下执行，请求循环在 abort 后一个 50ms 切片内退出。
    std::atomic<bool> abort_request_ { false };
    // 声明顺序：ioc_ 必须先于 socket_ 构造、后于它析构（socket 持有它的引用）。
    asio::io_context ioc_;
    std::optional<asio::ip::tcp::socket> socket_;
    // 串行化 start/stop_keepalive，并覆盖旧线程停止、新线程构造和成员交换的完整生命周期。
    // ClientRuntime::stop() 在拿 lifecycle_mutex_ 之前调用 stop_keepalive()，监督线程与
    // UI 线程可能同时进入；持锁可避免对 joinable 线程重复 join 或并发赋值。
    mutable std::mutex keepalive_mutex_;
    std::mutex keepalive_handler_mutex_;
    std::thread::id keepalive_handler_thread_;
    std::atomic<bool> keepalive_handler_active_ { false };
    // 最近一次 Connect 被服务端拒绝的结构化现场；只在控制线程读写。
    RejectionInfo last_rejection_;
    // 声明顺序：jthread 殿后——成员按声明逆序析构，探活线程触碰上面的
    // keepalive_mutex_ / keepalive_handler_active_ 等状态，最后声明才能保证
    // 先 join 线程、再析构被触碰的成员。
    std::jthread keepalive_thread_;
};

} // namespace aqua::net

#endif // AQUA_NET_CONTROL_CONTROL_CLIENT_H
