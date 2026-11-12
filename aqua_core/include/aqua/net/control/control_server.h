#ifndef AQUA_NET_CONTROL_CONTROL_SERVER_H
#define AQUA_NET_CONTROL_CONTROL_SERVER_H

// 控制面服务端（TCP，自有协议；见 control_protocol.h）。
//
// 逐族监听（D7/D8）：每个启用的族一条 acceptor，v6 侧 socket 保持 v6_only。
// 因此**连接来自哪条 acceptor，peer 的族就是确定的**——不需要解析对端地址，
// 也不会出现 ::ffff: 或"族未定"。
//
// 一个 TCP 连接 = 一个客户端的控制通道；请求/响应严格交替：服务端在回复写完
// 之后才重新挂读，所以同一连接上不会出现两个并发的 async_write。
//
// 线程模型：start() 绑定并开始 accept（非阻塞，可在任意线程调用）；run() 阻塞
// 在 io_context 上，只应在一个线程里调用；shutdown() 可从任意线程调用。所有
// 连接状态只在 run() 的线程里被访问，SessionManager 自身是线程安全的。

#include "aqua/audio/audio_format.h"
#include "aqua/net/address/ip_family.h"
#include "aqua/net/control/control_protocol.h"
#include "aqua/net/control/stream_table.h"
#include "aqua/session/session_manager.h"
#include "aqua/session/stream_profile.h"

#include <asio.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace aqua::net {

enum class ControlError {
    InvalidConfig, // 地址/端口/几何非法
    BindFailed, // 某族绑定失败（不静默降级）
    AlreadyStarted,
};

[[nodiscard]] constexpr const char* control_error_name(ControlError error) noexcept
{
    switch (error) {
    case ControlError::InvalidConfig:
        return "invalid_config";
    case ControlError::BindFailed:
        return "bind_failed";
    case ControlError::AlreadyStarted:
        return "already_started";
    }
    return "unknown";
}

// 服务端在一次运行内固定的会话参数 + 监听计划。
struct ControlServerConfig {
    // 逐族绑定地址：**控制面 TCP 与数据面 UDP 共用**（D8）。
    //   ""         不监听该族（= 该族两条面都关闭）
    //   "0.0.0.0"  所有 IPv4 接口
    //   "::"       所有 IPv6 接口（socket 内部强制 v6_only）
    std::string ipv4;
    std::string ipv6;
    // 控制面端口；0 = 内核分配（测试用）。两族共用同一个端口。
    std::uint16_t tcp_port = 0;
    // 握手下发的数据面端口（D9：不再下发数据面地址）。0 = 配置非法。
    std::uint16_t udp_port = 0;
    // 本次运行的会话 profile（格式 / codec / F / filler）。所有连接共享它。
    session::StreamProfile profile;
    // TCP 媒体通道的单帧上限（= RTP 头 + UDP payload 预算）。0 = 拒绝服务。
    std::uint16_t max_media_frame_bytes = 0;
    // 按客户端编码的流表（V4 P3）。nullptr = 不做协商，沿用"服务端定格式"的旧路径
    // （测试与单流部署走这条）。非空时 Connect 会走 negotiate() 并在应答里回传
    // stream_id / ssrc / 实际打包时长；客户端请求不合适时返回结构化拒绝。
    // 生命周期由 ServerRuntime 持有，必须比 ControlServer 长。
    net::StreamTable* streams = nullptr;
};

class ControlServer final {
public:
    ControlServer(session::SessionManager& sessions, ControlServerConfig config);
    ~ControlServer();

    ControlServer(const ControlServer&) = delete;
    ControlServer& operator=(const ControlServer&) = delete;

    // 逐族绑定 + listen。任一启用的族绑定失败即整体失败（不静默降级）。
    [[nodiscard]] std::expected<void, ControlError> start();

    // 阻塞直到 shutdown()（或 io_context 无工作）。
    void run();

    // 通知 run() 返回（线程安全、幂等）。
    void shutdown() noexcept;

    // ---- TCP 媒体通道（S8）----
    // 客户端在第二条 TCP 连接上发 MediaSubscribe 后，这条连接转为推送模式：
    // 服务端按"每帧一次 broadcast"把 RTP 帧推给它。线程安全：可从 dispatcher
    // 线程（或任意线程）调用，内部 post 到 io_context 线程再触碰连接状态。
    // 返回值是"这次广播投递到的订阅者数"（0 = 当前没有 TCP 客户端，正常）。
    std::size_t broadcast_media(std::shared_ptr<const std::vector<std::byte>> frame);
    [[nodiscard]] std::uint64_t media_frames_pushed() const noexcept
    {
        return media_frames_pushed_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t media_frames_dropped() const noexcept
    {
        return media_frames_dropped_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::size_t media_subscribers() const noexcept
    {
        return media_subscribers_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] bool is_started() const noexcept { return started_.load(std::memory_order_acquire); }
    [[nodiscard]] bool serves(net::IpFamily family) const noexcept;
    // 实际监听的端口（配置为 0 时为内核分配的端口）；未启动返回 0。
    [[nodiscard]] std::uint16_t bound_port() const noexcept { return bound_port_.load(std::memory_order_acquire); }

private:
    class Connection;

    void accept_on(std::size_t slot);
    void handle_frame(const std::shared_ptr<Connection>& connection, MessageType type,
        std::span<const std::byte> body);
    void close_all() noexcept;
    void attach_media(const std::shared_ptr<Connection>& connection, std::uint32_t session_id);
    void detach_media(const Connection* connection) noexcept;

    session::SessionManager& sessions_;
    ControlServerConfig config_;
    asio::io_context ioc_;
    // slot 0 = IPv4，slot 1 = IPv6。
    std::array<std::optional<asio::ip::tcp::acceptor>, 2> acceptors_;
    std::array<bool, 2> serving_ { false, false };
    std::atomic<std::uint16_t> bound_port_ { 0 };
    std::atomic<bool> started_ { false };
    std::atomic<bool> stopping_ { false };
    // 媒体订阅者（**强引用**：进入媒体模式后连接上没有任何在途操作，用 weak_ptr
    // 会在 MediaReady 写完后立刻析构）。close() 负责从列表里摘除自己。
    // 只在 io_context 线程里被读写。
    std::vector<std::shared_ptr<Connection>> media_connections_;
    std::atomic<std::uint64_t> media_frames_pushed_ { 0 };
    std::atomic<std::uint64_t> media_frames_dropped_ { 0 };
    std::atomic<std::size_t> media_subscribers_ { 0 };
};

} // namespace aqua::net

#endif // AQUA_NET_CONTROL_CONTROL_SERVER_H
