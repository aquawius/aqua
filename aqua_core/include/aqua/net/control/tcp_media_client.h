#ifndef AQUA_NET_CONTROL_TCP_MEDIA_CLIENT_H
#define AQUA_NET_CONTROL_TCP_MEDIA_CLIENT_H

// TCP 媒体通道（S8）客户端。
//
// 与 UdpClient **同构**：对外都是 (sequence, payload) 回调，内部都做
// NetworkFrame 解码与 PT/长度校验。区别只有三点：
//
//   1. 连接：在**第二条** TCP 连接（同一 tcp_port）上，首帧发 MediaSubscribe，
//      把这条连接绑定到握手拿到的 session_id。控制连接保持一请求一应答不变。
//   2. 背压：TCP 没有丢包，但服务端每会话只有一个 8 帧的有界队列；满了丢最旧，
//      客户端看到 seq 缺口就按丢包处理（concealment）——语义是"传输跟不上"。
//   3. 头阻塞：一条 TCP 连接上一个段丢失会卡住后续所有帧。所以 TCP 媒体是
//      "可靠但延迟上界不保证"的通道，UDP 仍是默认。
//
// 线程模型：subscribe() 阻塞（连接 + 握手），start() 起一条只读的接收线程，
// stop() 用 shutdown() 打断阻塞读再 join。回调跑在接收线程上，与 UDP 的接收
// strand 上的回调是同一类调用者（都只 push JitterBuffer）。

#include "aqua/net/control/control_protocol.h"

#include <asio.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace aqua::control {

// TCP 媒体通道自己的失败分类：传输层的失败不该混进控制面的错误码（控制面
// 建连成功之后才谈得上媒体通道）。
enum class TcpMediaError {
    InvalidConfig, // 未订阅 / handler 为空
    ResolveFailed, // 名字解析失败
    ConnectFailed, // TCP 连不上（服务端没监听 / 被防火墙拦）
    Refused, // MediaReady 返回非 Ok（会话不存在 / 已过期）
    Malformed, // MediaReady 或媒体帧的 wire 不合法
    AlreadyStarted, // 重复订阅 / 重复 start
};

[[nodiscard]] constexpr const char* tcp_media_error_name(TcpMediaError error) noexcept
{
    switch (error) {
    case TcpMediaError::InvalidConfig:
        return "invalid_config";
    case TcpMediaError::ResolveFailed:
        return "resolve_failed";
    case TcpMediaError::ConnectFailed:
        return "connect_failed";
    case TcpMediaError::Refused:
        return "refused";
    case TcpMediaError::Malformed:
        return "malformed";
    case TcpMediaError::AlreadyStarted:
        return "already_started";
    }
    return "unknown";
}

class TcpMediaClient final {
public:
    // 与 UdpClient::FrameHandler 相同的形状：seq + payload（PCM 字节 / Opus 包 /
    // 空 = 源静默标记）。
    // RTP 头信息 + arrival_ns：TCP 路径也要喂 JitterEstimator，否则自适应 target
    // 永远不采样（实测 p99=-1、target 冻结在地板，掩盖量 6.6%）。时钟与 UdpClient
    // 一致（steady_clock 的 ns）。
    struct FrameInfo {
        std::uint16_t raw_sequence = 0;
        std::uint64_t extended_sequence = 0;
        std::uint32_t timestamp = 0;
        std::uint32_t ssrc = 0;
        std::int64_t arrival_ns = 0;
    };
    using FrameHandler = std::function<void(const FrameInfo& info, std::span<const std::byte> payload)>;

    TcpMediaClient() = default;
    ~TcpMediaClient();

    TcpMediaClient(const TcpMediaClient&) = delete;
    TcpMediaClient& operator=(const TcpMediaClient&) = delete;

    // 建立媒体连接并订阅：阻塞到 MediaReady 返回（超时由 socket 选项决定）。
    [[nodiscard]] std::expected<void, TcpMediaError> subscribe(
        const std::string& host, std::uint16_t port, std::uint32_t session_id);

    // 起接收线程。须先 subscribe() 成功。
    [[nodiscard]] std::expected<void, TcpMediaError> start(FrameHandler handler);

    // 幂等：打断阻塞读、join、关 socket。
    void stop() noexcept;

    [[nodiscard]] bool is_subscribed() const noexcept { return socket_.is_open(); }
    [[nodiscard]] std::uint16_t max_frame_bytes() const noexcept { return max_frame_bytes_; }
    [[nodiscard]] std::uint64_t frames_received() const noexcept
    {
        return frames_received_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t malformed_frames() const noexcept
    {
        return malformed_frames_.load(std::memory_order_relaxed);
    }

private:
    void read_loop(std::stop_token stoken) noexcept;
    // 返回 false = 对端关闭 / 出错，接收循环应退出。
    [[nodiscard]] bool read_exact(std::span<std::byte> dst) noexcept;

    asio::io_context ioc_;
    asio::ip::tcp::socket socket_ { ioc_ };
    std::jthread reader_;
    std::atomic<bool> running_ { false };
    std::atomic<std::uint64_t> frames_received_ { 0 };
    std::atomic<std::uint64_t> malformed_frames_ { 0 };
    std::uint16_t max_frame_bytes_ = 0;
    FrameHandler handler_;
    // 读缓冲在接收线程内复用，避免每帧分配。
    std::vector<std::byte> frame_buffer_;
};

} // namespace aqua::control

#endif // AQUA_NET_CONTROL_TCP_MEDIA_CLIENT_H
