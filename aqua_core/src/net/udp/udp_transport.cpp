#include "aqua/net/udp/udp_transport.h"

#include "aqua/diagnostics/diagnostics_config.h"

#if defined(_WIN32)
// WSAIoctl / SIO_UDP_CONNRESET：关掉 Windows 把 ICMP port unreachable 回送给
// 收包路径的行为。这两个常量在部分 SDK 下不在 winsock2.h 里，故按需补定义。
#include <winsock2.h>
#include <mswsock.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#ifndef SIO_UDP_NETRESET
#define SIO_UDP_NETRESET _WSAIOW(IOC_VENDOR, 15)
#endif
#endif

#include <cerrno>

#include "aqua/logger/logger.h"
#include "aqua/net/address/address_utils.h"
#include "aqua/net/address/ip_family.h"

#include <asio/steady_timer.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <system_error>
#include <utility>

namespace aqua::net {

namespace {

    // 收包错误退避：连续错误达到阈值后延迟重新武装接收。
    // 阈值取得较高（8）——偶发的单包错误（正常的 ICMP port unreachable）不受
    // 影响，仍立即重新武装；只有"每次收包都失败"的病态循环才退避。
    constexpr std::uint32_t kRxBackoffThreshold = 8;
    constexpr std::uint32_t kRxBackoffBaseMs = 5;
    constexpr std::uint32_t kRxBackoffMaxMs = 250;

    // 判定 ec 是否为“对端不可达”伪错误：这类错误不表示本端 socket 损坏，
    // 只是内核把上一次 sendto 触发的 ICMP（port / net unreachable）回送给了
    // 收包路径。socket 仍然可用，必须继续收包，只是不该计入真故障。
    [[nodiscard]] bool is_unreachable_noise(const asio::error_code& ec) noexcept
    {
        if (!ec) {
            return false;
        }
#if defined(_WIN32)
        // asio 在 Windows 上用自有 system category，值就是 WSA 码。
        // 10054 WSAECONNRESET 最常见；回环地址上表现为 10061 WSAECONNREFUSED。
        switch (ec.value()) {
        case WSAECONNRESET:
        case WSAECONNREFUSED:
        case WSAENETRESET:
        case WSAENETUNREACH:
        case WSAEHOSTUNREACH:
            return true;
        default:
            return false;
        }
#else
        // POSIX：未连接 UDP socket 默认不报 ICMP 错误；若报了也是同一语义。
        return ec == std::error_code(ECONNREFUSED, std::system_category())
            || ec == std::error_code(ECONNRESET, std::system_category())
            || ec == std::error_code(ENETUNREACH, std::system_category())
            || ec == std::error_code(EHOSTUNREACH, std::system_category());
#endif
    }

#if defined(_WIN32)
    // 关掉 Windows 对 UDP 的 ICMP port-unreachable 上报（KB 263823）。
    //
    // 默认开启时：对端进程被强杀后，本端继续向已死端点发送会收到 ICMP
    // port unreachable，Winsock 把它挂在本端 socket 上，使**之后每一次**
    // async_receive_from 立即失败（日志上表现为 rx 冻结 + 不可达计数单调上涨），
    // socket 从此再也收不到任何 datagram，直到进程重启 —— 一个 peer 的死亡
    // 会瘫痪所有 peer。
    //
    // Linux/macOS 上未连接 UDP socket 默认不报这类错误，所以这里只是把 Windows
    // 拉回其它平台的默认行为，不是绕过本项目的缺陷。同一做法见于 Go net、
    // Rust tokio/mio、.NET runtime、pjsip、Dart/Flutter。
    void disable_windows_udp_unreachable_reporting(asio::ip::udp::socket& socket) noexcept
    {
        BOOL disable = FALSE;
        DWORD ignored = 0;
        const int rc_connreset = ::WSAIoctl(socket.native_handle(), SIO_UDP_CONNRESET,
            &disable, sizeof(disable), nullptr, 0, &ignored, nullptr, nullptr);
        const int rc_netreset = ::WSAIoctl(socket.native_handle(), SIO_UDP_NETRESET,
            &disable, sizeof(disable), nullptr, 0, &ignored, nullptr, nullptr);
        if (rc_connreset != 0 && rc_netreset != 0) {
            // 平台不支持时不影响建链：上层仍会把这类错误归类为不可达噪声，
            // 不计入真故障，也不终止接收循环。
            log_debug_fmt("UdpTransport: SIO_UDP_CONNRESET/NETRESET unavailable (rc={}/{}), "
                          "ICMP unreachable will still surface on receive",
                rc_connreset, rc_netreset);
        }
    }
#endif

} // namespace

// 构造：创建独立的 State（strand + 绑定到 strand 的 socket）。
// 此时不打开 socket；打开由 bind() / open() / set_remote() 触发。
UdpTransport::UdpTransport(asio::io_context& ioc)
    : state_(std::make_shared<State>(ioc))
{
    log_debug("UdpTransport created");
}

// 析构：自动 stop() 关闭 socket、清空发送队列。
// State 由 shared_ptr 管理：即使已排队的异步 handler 尚未执行，State 也存活，
// 不会访问到已析构的 transport（详见头文件生命周期模型说明）。
UdpTransport::~UdpTransport()
{
    stop();
}

std::expected<void, NetError> UdpTransport::bind(const std::string& bind_ip, std::uint16_t port)
{
    std::lock_guard lock(config_mutex_);
    log_debug_fmt("UdpTransport bind requested: {}", format_host_port(bind_ip, port));
    return open_and_bind_locked(bind_ip, port);
}

std::expected<void, NetError> UdpTransport::open()
{
    std::lock_guard lock(config_mutex_);
    log_debug("UdpTransport open requested: ephemeral local endpoint");
    if (state_->open.load(std::memory_order_acquire)) {
        const auto current = state_->local_endpoint;
        log_debug_fmt("UdpTransport open already satisfied: local={}",
            format_host_port(current.address().to_string(), current.port()));
        return { }; // 幂等：已打开直接成功
    }
    // 客户端不需要 SO_REUSEADDR：绑定的是临时端口，不存在固定端口复用冲突。
    return open_and_bind_locked("0.0.0.0", 0);
}

std::expected<void, NetError> UdpTransport::open_and_bind_locked(const std::string& bind_ip,
    std::uint16_t port)
{
    const auto& state = state_;
    if (state->stopped.load(std::memory_order_acquire)) {
        log_debug("UdpTransport open ignored: transport already stopped");
        return std::unexpected(NetError::Stopped);
    }

    try {
        const auto bind_address = ::aqua::net::parse_ip_address(bind_ip);

        // 交给套接字层的地址必须是**本族原生形态**。`::ffff:a.b.c.d` 归一化后是 v4，
        // 文本形态却是 v6 —— 它会让 socket.open(v6) 开出一条 AF_INET6 socket 并
        // `set_option(v6_only(true))`，于是产生一条"名义上是 v4 绑定、实际是 v6"的
        // socket：既与"一个 socket 一族、::ffff: 不进入系统"冲突，也会让后续
        // `local_endpoint().address().is_v4()` 之类的判断全线错位。
        // 上层调用方（ServerRuntime / UdpServer 适配器）各自校验过，但本类是最底层的
        // 公共 API，也是"地址原样交给套接字层"的最后一个关口，因此自己再拒绝一次。
        if (!::aqua::net::is_native_family(bind_address,
                ::aqua::net::effective_family(bind_address))) {
            log_error_fmt("UdpTransport::bind rejected {}: a v4-mapped IPv6 literal has no consistent "
                          "address family (write the plain IPv4 address instead)",
                bind_ip);
            return std::unexpected(NetError::InvalidEndpoint);
        }

        // 重复 open/bind 必须是同一 endpoint 才视为幂等成功；如果调用方试图改绑定
        // 地址或端口，不能静默成功，否则上层会以为新 endpoint 已生效。切换地址族
        // 或绑定位置请创建新的 transport。
        // 注意 port=0 的边界：首次以 port=0 绑定会由 OS 分配临时端口，local_endpoint
        // 记录的是实际端口；此时若再次以 port=0 调用，会因 0 != 实际端口被当作
        // "不同 endpoint"而拒绝。需要幂等重入请传实际端口（open() 路径有
        // is_open() 短路，不会踩到该分支）。
        if (is_open()) {
            const auto& current = state->local_endpoint;
            if (bind_address == current.address() && port == current.port()) {
                log_debug_fmt("UdpTransport open ignored: transport already bound on {}",
                    current.address().to_string());
                return { };
            }
            log_debug_fmt("UdpTransport open rejected: already bound on {}, requested {}",
                format_host_port(current.address().to_string(), current.port()),
                format_host_port(bind_ip, port));
            return std::unexpected(NetError::AlreadyBound);
        }
        const auto protocol = bind_address.is_v6() ? asio::ip::udp::v6() : asio::ip::udp::v4();

        // 根据 bind 地址族打开对应 UDP socket。配置锁保证不会与其它配置线程或 stop() 并发。
        state->socket.open(protocol);
        if (bind_address.is_v6()) {
            // 明确使用 IPv6-only，避免同一个 listener 出现原生 IPv6 与
            // IPv4-mapped IPv6 两种 endpoint 表示。双栈请分别创建 IPv4/IPv6 实例。
            state->socket.set_option(asio::ip::v6_only(true));
        }
#if defined(_WIN32)
        // 必须在 bind 之前：一旦开始收发，Winsock 可能已经把 ICMP 错误挂上来。
        disable_windows_udp_unreachable_reporting(state->socket);
#endif

        // Aqua 不启用 SO_REUSEADDR。UDP 没有 TCP 风格的 TIME_WAIT；而某些 POSIX
        // 平台允许多个进程复用同一 UDP 端口，会把 datagram 分流到不同进程，导致
        // server 看似启动成功却随机收不到 heartbeat。固定 listener 采用单一 owner 模型。

        // 显式设置内核接收缓冲区：Windows 默认约 8KB，高负载下易丢包。
        // 用 error_code 版本避免失败中断，仅记录 debug 便于排查。
        asio::error_code rcvbuf_ec;
        state->socket.set_option(
            asio::socket_base::receive_buffer_size(config::UDP_RECV_BUFFER_BYTES), rcvbuf_ec);
        if (rcvbuf_ec) {
            log_warn_fmt("UdpTransport: failed to set SO_RCVBUF on {} - {}",
                format_host_port(bind_ip, port), format_system_error_message(rcvbuf_ec));
        }
        // **回读**实际生效值：请求值不等于生效值。Linux 会为自身记账把请求值翻倍、
        // 并在 net.core.rmem_max 处截断（该值常见 212992，也可能被 sysctl 调小）；
        // Windows 按字面生效。旧实现只打请求值，被静默截断的内核完全不可见 ——
        // 而"内核接收队列不够 → 突发丢包 → 对端测成 jitter → 抬 target"这条链正是
        // 本项目要对抗的，所以这里必须能看到真实余量。
        int granted_rcvbuf = 0;
        asio::socket_base::receive_buffer_size rcvbuf_query(granted_rcvbuf);
        asio::error_code rcvbuf_read_ec;
        state->socket.get_option(rcvbuf_query, rcvbuf_read_ec);
        const auto granted = rcvbuf_query.value();
        if (!rcvbuf_read_ec && granted > 0 && granted < config::UDP_RECV_BUFFER_BYTES) {
            log_warn_fmt(
                "UdpTransport: SO_RCVBUF capped below the request on {}: requested={} granted={} "
                "(raise net.core.rmem_max / SO_RCVBUFFORCE, or burst loss will show up as jitter)",
                format_host_port(bind_ip, port), config::UDP_RECV_BUFFER_BYTES, granted);
        }

        // 显式设置内核发送缓冲区：用于吸收短时间发送突发（应用层仍有独立的
        // 有界 datagram 队列，见 UDP_MAX_QUEUED_DATAGRAMS）。
        asio::error_code sndbuf_ec;
        state->socket.set_option(
            asio::socket_base::send_buffer_size(config::UDP_SEND_BUFFER_BYTES), sndbuf_ec);
        if (sndbuf_ec) {
            log_warn_fmt("UdpTransport: failed to set SO_SNDBUF on {} - {}",
                format_host_port(bind_ip, port), format_system_error_message(sndbuf_ec));
        }

        // 绑定本地地址；bind_ip 为 "0.0.0.0" 表示监听所有接口。
        const auto ep = asio::ip::udp::endpoint(bind_address, port);
        state->socket.bind(ep);
        // 保存本地 endpoint 快照：之后 local_endpoint() 直接返回快照，
        // 避免跨线程访问 socket（bind 后 local_endpoint 不再变化）。
        state->local_endpoint = state->socket.local_endpoint();
        state->open.store(true, std::memory_order_release);
        log_debug_fmt("UdpTransport socket configured: family={} rcvbuf_requested={} sndbuf={}",
            bind_address.is_v6() ? "IPv6" : "IPv4", config::UDP_RECV_BUFFER_BYTES,
            config::UDP_SEND_BUFFER_BYTES);
        const auto bound_endpoint = ::aqua::net::format_host_port(
            state->local_endpoint.address().to_string(), state->local_endpoint.port());
        if (port == 0) {
            log_debug_fmt("UdpTransport opened ephemeral socket on {}", bound_endpoint);
        } else {
            log_info_fmt("UdpTransport bound on {}", bound_endpoint);
        }
        return { };
    } catch (const std::system_error& e) {
        // 绑定失败（端口被占用、地址非法等）：关闭 socket、复位状态并上报。
        asio::error_code ec;
        state->socket.close(ec);
        state->local_endpoint = { };
        state->open.store(false, std::memory_order_release);
        log_error_fmt("UdpTransport bind failed on {} - code={} message={}",
            format_host_port(bind_ip, port), e.code().value(), format_system_error_message(e.code()));
        return std::unexpected(NetError::BindFailed);
    } catch (const std::exception& e) {
        asio::error_code ec;
        state->socket.close(ec);
        state->local_endpoint = { };
        state->open.store(false, std::memory_order_release);
        log_error_fmt("UdpTransport bind failed on {} - {}", format_host_port(bind_ip, port), format_exception_message(e));
        return std::unexpected(NetError::BindFailed);
    }
}

// 设置默认发送目标（endpoint 版）。先校验端口非 0，再确保 socket 已打开。
std::expected<void, NetError> UdpTransport::set_remote(const asio::ip::udp::endpoint& remote)
{
    std::lock_guard lock(config_mutex_);
    // 端口 0 不是合法对端（0 表示"未指定/通配"），直接拒绝，避免后续
    // send 把数据发往无效目标。
    if (remote.port() == 0) {
        log_error("UdpTransport::set_remote rejected: remote port is 0");
        return std::unexpected(NetError::InvalidEndpoint);
    }
    // 与 bind 同一条规则：v4-mapped 目标必须在这里被拒绝。它归一化后是 v4，
    // 文本却是 v6，下面"按远端族选 socket"的分支会因此开出一条 AF_INET6 socket，
    // 之后所有基于 `is_v4()` 的一致性判断都会错位。客户端侧的族自证（GrpcClient）
    // 已经拒绝过这类地址，本层再拦一次，保证最底层不依赖上层。
    if (!::aqua::net::is_native_family(remote.address(),
            ::aqua::net::effective_family(remote.address()))) {
        log_error_fmt("UdpTransport::set_remote rejected {}: a v4-mapped IPv6 literal has no "
                      "consistent address family (write the plain IPv4 address instead)",
            ::aqua::net::format_host_port(remote.address().to_string(), remote.port()));
        return std::unexpected(NetError::InvalidEndpoint);
    }
    if (!is_open()) {
        // 未打开时根据远端地址族选择 socket：IPv4 绑定 0.0.0.0:0，
        // IPv6 绑定 :::0。打开 socket 后地址族不可再切换，因此必须在
        // 第一次 set_remote() 时决定。
        const char* bind_ip = remote.address().is_v6() ? "::" : "0.0.0.0";
        if (const auto opened = open_and_bind_locked(bind_ip, 0); !opened) {
            return opened;
        }
    } else if (state_->local_endpoint.address().is_v4() != remote.address().is_v4()) {
        log_error("UdpTransport::set_remote rejected: remote address family differs from open socket");
        return std::unexpected(NetError::AddressFamilyMismatch);
    }
    {
        // 加锁写入：send() 线程可能正在 remote_endpoint() 读它。
        std::lock_guard remote_lock(remote_mutex_);
        remote_ = remote;
    }
    log_debug_fmt("UdpTransport remote set to {}", ::aqua::net::format_host_port(remote.address().to_string(), remote.port()));
    return { };
}

// 设置默认发送目标（字符串版）：解析 IP 字面量（不支持 DNS 主机名）。IPv6
// 地址可带方括号，例如 [2001:db8::1]；本函数会自动选择 IPv6 socket。
std::expected<void, NetError> UdpTransport::set_remote(const std::string& remote_ip, std::uint16_t port)
{
    if (port == 0) {
        log_error_fmt("UdpTransport::set_remote rejected: remote port is 0 for {}", remote_ip);
        return std::unexpected(NetError::InvalidEndpoint);
    }
    try {
        return set_remote(asio::ip::udp::endpoint(::aqua::net::parse_ip_address(remote_ip), port));
    } catch (const std::exception& e) {
        // make_address 对非法 IP 字面量抛异常，转为返回 false 并记录。
        log_error_fmt("UdpTransport set_remote failed: invalid address {} - {}",
            format_host_port(remote_ip, port), format_exception_message(e));
        return std::unexpected(NetError::InvalidEndpoint);
    }
}

// 是否已设置默认发送目标：端口 0 表示未设置。
bool UdpTransport::has_remote() const noexcept
{
    std::lock_guard lock(remote_mutex_);
    return remote_.port() != 0;
}

// 获取默认发送目标（锁内拷贝，返回快照，不暴露内部引用）。
asio::ip::udp::endpoint UdpTransport::remote_endpoint() const noexcept
{
    std::lock_guard lock(remote_mutex_);
    return remote_;
}

// 启动接收循环。先做快速检查（未打开/已停止直接拒绝），真正的状态切换
// （handler 赋值、receiving 标志、首次投递）dispatch 到 strand 上执行，
// 这样即使多个调用线程竞争启动接收也是安全的。
std::expected<void, NetError> UdpTransport::start_receive(ReceiveHandler handler)
{
    const auto& state = state_;
    if (!state->open.load(std::memory_order_acquire)
        || state->stopped.load(std::memory_order_acquire)) {
        log_debug("UdpTransport::start_receive ignored: socket is not open");
        return std::unexpected(NetError::NotOpen);
    }

    // start_receive() 通常在 io_context::run() 之前调用。把状态切换串行化到
    // transport strand 上，即使多个调用线程竞相启动接收也安全。dispatch/接收
    // 启动仍可能同步抛异常（如自定义 executor/socket 失败），因此要兜住该路径并回滚状态。
    try {
        asio::dispatch(state->strand, [state, handler = std::move(handler)]() mutable {
            // 到达 strand 时可能已被 stop()/close（dispatch 排在关闭任务之后），再查一次。
            if (state->stopped.load(std::memory_order_acquire)
                || !state->socket.is_open()) {
                return;
            }
            // 防重复启动：receiving 为 true 说明已有接收循环在跑，忽略第二次调用。
            if (state->receiving) {
                log_warn("UdpTransport::start_receive called twice, ignoring");
                return;
            }
            state->handler = std::move(handler);
            state->receiving = true;
            try {
                do_receive(state); // 投递第一个 async_receive_from
            } catch (const std::system_error& e) {
                state->handler = { };
                state->receiving = false;
                log_error_fmt("UdpTransport::start_receive failed: code={} message={}",
                    e.code().value(), format_system_error_message(e.code()));
            } catch (const std::exception& e) {
                state->handler = { };
                state->receiving = false;
                log_error_fmt("UdpTransport::start_receive failed: {}", format_exception_message(e));
            } catch (...) {
                state->handler = { };
                state->receiving = false;
                log_error("UdpTransport::start_receive failed: unknown exception");
            }
        });
    } catch (const std::system_error& e) {
        log_error_fmt("UdpTransport::start_receive scheduling failed: code={} message={}",
            e.code().value(), format_system_error_message(e.code()));
        return std::unexpected(NetError::ReceiveStartFailed);
    } catch (const std::exception& e) {
        log_error_fmt("UdpTransport::start_receive scheduling failed: {}", format_exception_message(e));
        return std::unexpected(NetError::ReceiveStartFailed);
    } catch (...) {
        log_error("UdpTransport::start_receive scheduling failed: unknown exception");
        return std::unexpected(NetError::ReceiveStartFailed);
    }
    log_debug_fmt("UdpTransport receive loop start scheduled on {}", format_host_port(state->local_endpoint.address().to_string(), state->local_endpoint.port()));
    return { };
}

// 定向发送（拷贝语义）：把 data 复制进新分配的 shared_ptr 缓冲后走 send_to_shared 入队。
// 异常（bad_alloc 等）不允许传出——调用方可能是 packetizer 或 IO 回调线程，
// 抛出会使其异常退出；统一降级为 debug 日志。
void UdpTransport::send_to(const asio::ip::udp::endpoint& target,
    std::span<const std::byte> data)
{
    try {
        auto buf = std::make_shared<std::vector<std::byte>>(data.begin(), data.end());
        send_to_shared(target, std::move(buf));
    } catch (const std::system_error& e) {
        state_->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
        log_debug_fmt("UDP send not queued: code={} message={}",
            e.code().value(), format_system_error_message(e.code()));
    } catch (...) {
        state_->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
        log_debug("UDP send not queued: unknown exception");
    }
}

// 定向发送（共享缓冲）：调用线程只进入一个真正有界的 MPSC 风格用户态队列。
// 队列由 mutex 保护，strand 只负责 socket async_send_to；连续多个 send_to_shared()
// 最多触发一个等待中的发送泵 task，从结构上避免"一个 datagram 一个 asio::post"
// 导致 executor 队列本身无界增长。
void UdpTransport::send_to_shared(
    const asio::ip::udp::endpoint& target,
    std::shared_ptr<const std::vector<std::byte>> data)
{
    if (!data || data->empty() || target.port() == 0) {
        return;
    }

    bool need_schedule = false;
    bool dropped_oldest = false;
    try {
        {
            std::lock_guard lock(state_->tx_queue_mutex);
            if (state_->stopped.load(std::memory_order_acquire)) {
                return;
            }

            // 只有待发送项可被丢弃。in-flight 项由单独所有权持有，
            // 永远不会因队列溢出而被移除。
            if (state_->send_queue.size() >= config::UDP_MAX_QUEUED_DATAGRAMS) {
                state_->send_queue.pop_front();
                state_->tx_dropped.fetch_add(1, std::memory_order_relaxed);
                dropped_oldest = true;
            }

            state_->send_queue.push_back(PendingSend { target, std::move(data) });
            state_->tx_queue_depth.store(state_->send_queue.size(), std::memory_order_release);
            if (log_level_enabled(LogLevel::Trace)) {
                log_trace_fmt("UDP datagram queued: bytes={} target={} queue_depth={}",
                    state_->send_queue.back().payload->size(),
                    format_host_port(target.address().to_string(), target.port()),
                    state_->send_queue.size());
            }
            if (!state_->send_pump_scheduled) {
                state_->send_pump_scheduled = true;
                need_schedule = true;
            }
        }

        if (dropped_oldest) {
            // 曾经在 tx_queue_mutex 内直接打日志：一次落盘/控制台阻塞会把整个发送
            // 队列锁住，所有 fan-out 调用者一起等。现在只在锁外、按秒节流地记一条。
            const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                                    .count();
            const auto last = state_->tx_drop_log_ns.load(std::memory_order_relaxed);
            if (last == 0 || now_ns - last >= config::LOG_THROTTLE_INTERVAL_NS) {
                state_->tx_drop_log_ns.store(now_ns, std::memory_order_relaxed);
                log_warn_fmt(
                    "UdpTransport TX queue full: dropped oldest pending datagram (limit={} "
                    "dropped_total={})",
                    config::UDP_MAX_QUEUED_DATAGRAMS,
                    state_->tx_dropped.load(std::memory_order_relaxed));
            }
        }

        if (need_schedule) {
            asio::post(state_->strand, [state = state_] { start_next_send(state); });
        }
    } catch (const std::system_error& e) {
        state_->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
        if (need_schedule) {
            std::lock_guard lock(state_->tx_queue_mutex);
            const auto pending = state_->send_queue.size();
            state_->send_queue.clear();
            state_->send_pump_scheduled = false;
            state_->tx_queue_depth.store(0, std::memory_order_release);
            if (pending != 0) {
                state_->tx_dropped.fetch_add(pending, std::memory_order_relaxed);
            }
        }
        log_debug_fmt("UDP send not queued: code={} message={}",
            e.code().value(), format_system_error_message(e.code()));
    } catch (const std::exception& e) {
        state_->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
        if (need_schedule) {
            std::lock_guard lock(state_->tx_queue_mutex);
            const auto pending = state_->send_queue.size();
            state_->send_queue.clear();
            state_->send_pump_scheduled = false;
            state_->tx_queue_depth.store(0, std::memory_order_release);
            if (pending != 0) {
                state_->tx_dropped.fetch_add(pending, std::memory_order_relaxed);
            }
        }
        log_debug_fmt("UDP send not queued: {}", format_exception_message(e));
    } catch (...) {
        state_->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
        if (need_schedule) {
            std::lock_guard lock(state_->tx_queue_mutex);
            const auto pending = state_->send_queue.size();
            state_->send_queue.clear();
            state_->send_pump_scheduled = false;
            state_->tx_queue_depth.store(0, std::memory_order_release);
            if (pending != 0) {
                state_->tx_dropped.fetch_add(pending, std::memory_order_relaxed);
            }
        }
        log_debug("UDP send not queued: unknown exception");
    }
}

// 便捷发送：先取默认目标快照（锁内拷贝，避免持锁调用定向发送），再走拷贝语义入队。
void UdpTransport::send(std::span<const std::byte> data)
{
    const auto remote = remote_endpoint();
    if (remote.port() == 0) {
        log_debug("UdpTransport::send ignored: remote endpoint not set");
        return;
    }
    send_to(remote, data);
}

// 便捷发送（共享缓冲版）：同上，走 send_to_shared 的零拷贝队列路径。
void UdpTransport::send_shared(std::shared_ptr<const std::vector<std::byte>> data)
{
    const auto remote = remote_endpoint();
    if (remote.port() == 0) {
        log_debug("UdpTransport::send_shared ignored: remote endpoint not set");
        return;
    }
    send_to_shared(remote, std::move(data));
}

// 发送泵（strand 上执行）：从唯一的有界队列中串行发送 datagram。
// 队列本身由 tx_queue_mutex 保护，因为 send_to_shared() 可以由任意业务/音频线程调用。
// pump 在存在在途 async_send_to 时保持 scheduled 状态；发送完成后继续泵送下一项。
// 队列清空时才释放 scheduled 状态，这样下一个生产者会重新安排一个 task。
void UdpTransport::start_next_send(const std::shared_ptr<State>& state)
{
    if (state->stopped.load(std::memory_order_acquire) || !state->socket.is_open()) {
        std::lock_guard lock(state->tx_queue_mutex);
        // 让 in_flight 保活到 async_send_to 完成回调运行为止。完成回调自身持有 State，
        // 因此即使 stop() 与在途发送并发调用，缓冲仍然有效。
        const auto pending = state->send_queue.size();
        state->send_pump_scheduled = false;
        state->send_queue.clear();
        state->tx_queue_depth.store(0, std::memory_order_release);
        if (pending != 0) {
            state->tx_dropped.fetch_add(pending, std::memory_order_relaxed);
        }
        return;
    }

    {
        std::lock_guard lock(state->tx_queue_mutex);
        if (state->in_flight.has_value()) {
            return;
        }
        if (state->send_queue.empty()) {
            state->send_pump_scheduled = false;
            state->tx_queue_depth.store(0, std::memory_order_release);
            return;
        }
        state->in_flight.emplace(std::move(state->send_queue.front()));
        state->send_queue.pop_front();
        state->tx_queue_depth.store(state->send_queue.size(), std::memory_order_release);
    }

    auto payload = state->in_flight->payload;
    auto target = state->in_flight->target;
    if (log_level_enabled(LogLevel::Trace)) {
        log_trace_fmt("UDP send begin: bytes={} target={}", payload->size(),
            format_host_port(target.address().to_string(), target.port()));
    }

    try {
        state->socket.async_send_to(
            asio::buffer(*payload), target,
            asio::bind_executor(state->strand,
                [state](const asio::error_code& ec, std::size_t sent) {
                    {
                        std::lock_guard lock(state->tx_queue_mutex);
                        state->in_flight.reset();
                        state->tx_queue_depth.store(state->send_queue.size(), std::memory_order_release);
                        if (state->send_queue.empty()
                            || state->stopped.load(std::memory_order_acquire)) {
                            state->send_pump_scheduled = false;
                        }
                    }

                    if (ec) {
                        const bool expected_shutdown = ec == asio::error::operation_aborted
                            && state->stopped.load(std::memory_order_acquire);
                        if (!expected_shutdown) {
                            state->tx_errors.fetch_add(1, std::memory_order_relaxed);
                        }
                        if (ec != asio::error::operation_aborted
                            && !state->stopped.load(std::memory_order_acquire)) {
                            const auto now_ns
                                = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                      .count();
                            auto last = state->tx_error_log_ns.load(std::memory_order_relaxed);
                            if (last == 0 || now_ns - last >= config::LOG_THROTTLE_INTERVAL_NS) {
                                state->tx_error_log_ns.store(now_ns, std::memory_order_relaxed);
                                log_debug_fmt(
                                    "UDP send failed: {} (errors_total={})",
                                    format_system_error_message(ec),
                                    state->tx_errors.load(std::memory_order_relaxed));
                            }
                        }
                    } else {
                        state->tx_packets.fetch_add(1, std::memory_order_relaxed);
                        state->tx_bytes.fetch_add(sent, std::memory_order_relaxed);
                        log_trace_fmt("UDP send complete: bytes={}", sent);
                    }

                    if (!state->stopped.load(std::memory_order_acquire)) {
                        start_next_send(state);
                    }
                }));
    } catch (const std::exception& e) {
        {
            std::lock_guard lock(state->tx_queue_mutex);
            state->in_flight.reset();
            const auto pending = state->send_queue.size();
            state->send_queue.clear();
            state->send_pump_scheduled = false;
            state->tx_queue_depth.store(0, std::memory_order_release);
            state->tx_dropped.fetch_add(1 + pending, std::memory_order_relaxed);
            state->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
        }
        log_error_fmt("UDP async_send_to initiation failed: {}", format_exception_message(e));
    } catch (...) {
        {
            std::lock_guard lock(state->tx_queue_mutex);
            state->in_flight.reset();
            const auto pending = state->send_queue.size();
            state->send_queue.clear();
            state->send_pump_scheduled = false;
            state->tx_queue_depth.store(0, std::memory_order_release);
            state->tx_dropped.fetch_add(1 + pending, std::memory_order_relaxed);
            state->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
        }
        log_error("UDP async_send_to initiation failed: unknown exception");
    }
}

// 停止：幂等。置 stopped 后 post 关闭任务到 strand；关闭任务只持有 State，
// 不捕获 this，因此即使 transport 析构早于关闭任务执行也不会 UAF。
void UdpTransport::stop() noexcept
{
    std::lock_guard lock(config_mutex_);
    const auto state = state_;
    if (state->stopped.exchange(true, std::memory_order_acq_rel)) {
        return; // 已经停止，跳过重复关闭
    }
    log_debug("UdpTransport stop requested");
    state->open.store(false, std::memory_order_release);

    try {
        // close 必须与 async_send_to / async_receive_from 在同一 strand 串行
        // 执行，这里只 post，不在调用方线程直接碰 socket。
        asio::post(state->strand, [state] { close_state(state); });
    } catch (const std::system_error& e) {
        log_debug_fmt("UdpTransport stop could not be queued: code={} message={}",
            e.code().value(), format_system_error_message(e.code()));
    } catch (const std::exception& e) {
        // post 失败（极少见，如 executor 不再可用）：不跨线程直接操作 socket，
        // 避免破坏 strand 的并发边界；最终由 State 析构关闭底层句柄。此时调用方
        // 应保持 io_context 运行直到关闭任务可执行，或在 stop() 后尽快析构 transport。
        log_debug_fmt("UdpTransport stop could not be queued: {}", format_exception_message(e));
    } catch (...) {
        log_debug("UdpTransport stop could not be queued: unknown exception");
        // 同上：若 io_context 已无法继续执行 handler，最终由 State 析构释放句柄。
    }
}

// 关闭 State：复位接收/发送标志、清空队列与回调，然后 cancel + close socket。
// cancel 使在途 async_receive_from / async_send_to 以 operation_aborted 完成，
// 其回调随后复位自己的标志并停止续发。noexcept：析构/回滚路径不能抛异常。
void UdpTransport::close_state(const std::shared_ptr<State>& state) noexcept
{
    state->receiving = false;
    {
        std::lock_guard lock(state->tx_queue_mutex);
        const auto pending = state->send_queue.size();
        state->send_pump_scheduled = false;
        state->send_queue.clear();
        state->tx_queue_depth.store(0, std::memory_order_release);
        if (pending != 0) {
            state->tx_dropped.fetch_add(pending, std::memory_order_relaxed);
        }
    }
    state->handler = { };
    // 连续错误计数归零：流已关闭，"上次错误后连续失败了 N 次"这件事到此结束。
    // 不清的话，停止后诊断里会一直挂着一个陈旧的退避计数（流已经不存在了）。
    state->rx_consecutive_errors.store(0, std::memory_order_relaxed);
    state->rx_last_error_code.store(0, std::memory_order_relaxed);

    asio::error_code ec;
    state->socket.cancel(ec); // 取消在途异步操作
    state->socket.close(ec); // 关闭底层句柄
    log_debug("UdpTransport socket closed on strand");
}

// 是否已打开：读 open 快照（bind/open 成功时由 open_and_bind_locked 写入）。
bool UdpTransport::is_open() const noexcept
{
    return state_->open.load(std::memory_order_acquire);
}

// 返回 bind 成功时的本地 endpoint 快照（open_and_bind_locked 中保存），不访问 socket，
// 因此线程安全且不会抛异常。
asio::ip::udp::endpoint UdpTransport::local_endpoint() const noexcept
{
    std::lock_guard lock(config_mutex_);
    return state_->local_endpoint;
}

// 聚合统计快照。计数项均为 relaxed 读，多线程下是近似值；tx_queue_depth 用
// acquire 读，表示最近一次队列深度快照。
UdpTransportStats UdpTransport::stats() const noexcept
{
    const auto& state = state_;
    return UdpTransportStats {
        state->rx_packets.load(std::memory_order_relaxed),
        state->rx_bytes.load(std::memory_order_relaxed),
        state->rx_errors.load(std::memory_order_relaxed),
        state->rx_unreachable.load(std::memory_order_relaxed),
        state->tx_packets.load(std::memory_order_relaxed),
        state->tx_bytes.load(std::memory_order_relaxed),
        state->tx_errors.load(std::memory_order_relaxed),
        state->tx_dropped.load(std::memory_order_relaxed),
        state->tx_enqueue_failures.load(std::memory_order_relaxed),
        state->tx_queue_depth.load(std::memory_order_acquire),
        state->rx_consecutive_errors.load(std::memory_order_relaxed),
        static_cast<std::int32_t>(state->rx_last_error_code.load(std::memory_order_relaxed)),
    };
}

// 接收循环：投递下一个 async_receive_from 并处理收包。仅在 strand 上调用。
void UdpTransport::do_receive(const std::shared_ptr<State>& state)
{
    // 已停止或 socket 未打开：退出接收循环并复位标志，不再投递。
    if (state->stopped.load(std::memory_order_acquire) || !state->socket.is_open()) {
        state->receiving = false;
        return;
    }

    // 注：此处故意无日志。曾经每投递一次打一行 local endpoint（常量，零信息），
    // 在 trace 视图里和每个包的 datagram 行 1:1 重复；循环活着由收包行自证，
    // 起停由 start/stop 行覆盖。
    state->socket.async_receive_from(
        asio::buffer(state->recv_buf), state->recv_endpoint,
        asio::bind_executor(state->strand,
            [state](const asio::error_code& ec, std::size_t bytes) {
                if (ec) {
                    // operation_aborted：socket 被 stop() 取消/关闭，正常退出，
                    // 不再投递接收。
                    if (ec == asio::error::operation_aborted
                        || state->stopped.load(std::memory_order_acquire)) {
                        state->receiving = false;
                        return;
                    }
                    // 其它错误（如对端关闭后内核回送的 ICMP port unreachable /
                    // connection_refused / connection_reset）不应终止接收循环：
                    // server 仍需为其它 session 接收数据。降为 debug 避免日志风暴。
                    // 但连续出错时要退避：立即重新武装会变成无间隔的忙循环（Windows
                    // 上 WSAECONNRESET 会持续触发），空转打满一个核。
                    const auto consec = state->rx_consecutive_errors.fetch_add(
                                            1, std::memory_order_relaxed)
                        + 1;
                    // 记下原始错误码（诊断：WSAEMSGSIZE / WSAENOBUFS / ECONNRESET
                    // 的处置完全不同，混在一个 rx_errors 里分不出来）。
                    state->rx_last_error_code.store(
                        static_cast<std::uint32_t>(ec.value()), std::memory_order_relaxed);
                    // 分类：ICMP 不可达是“对端不存在”的伪错误，socket 仍然可用，
                    // 不计入 rx_errors（否则真故障被噪声淹没，也看不出性质差别）。
                    if (is_unreachable_noise(ec)) {
                        state->rx_unreachable.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        state->rx_errors.fetch_add(1, std::memory_order_relaxed);
                    }
                    // 连续错误只在首条以 debug 暴露（"某 client 非正常退出 / 端口不可达"）。
                    // Windows 上这类错误已由 SIO_UDP_CONNRESET 从源头关掉；若平台不支持
                    // 则退回此处：只计入 rx_unreachable 噪声、不终止循环、按退避重武装。
                    // 后续重复项降为 trace：force-kill 后 Windows 会让同一 socket 持续回送
                    // WSAECONNRESET，consecutive 会一路涨到上百，debug 刷屏反而淹没真正信号。
                    // 退避逻辑仍按 consec 阈值生效，不受日志级别影响。
                    if (consec == 1) {
                        log_debug_fmt("UDP recv error: {} (consecutive=1)",
                            format_system_error_message(ec));
                    } else {
                        log_trace_fmt("UDP recv error: {} (consecutive={})",
                            format_system_error_message(ec), consec);
                    }
                    if (state->socket.is_open()) {
                        if (consec >= kRxBackoffThreshold) {
                            const auto shift = std::min<std::uint32_t>(
                                consec - kRxBackoffThreshold, 5u);
                            const auto delay_ms = std::min<std::uint32_t>(
                                kRxBackoffMaxMs, kRxBackoffBaseMs << shift);
                            // timer 绑定到 strand，回调与收发路径同线程序；
                            // 捕获 timer/state 的 shared_ptr 保证两者存活。
                            auto timer = std::make_shared<asio::steady_timer>(state->strand);
                            timer->expires_after(std::chrono::milliseconds(delay_ms));
                            timer->async_wait([state, timer](const asio::error_code&) {
                                if (!state->stopped.load(std::memory_order_acquire)
                                    && state->socket.is_open()) {
                                    do_receive(state);
                                } else {
                                    state->receiving = false;
                                }
                            });
                        } else {
                            do_receive(state); // 继续保活接收循环
                        }
                    } else {
                        state->receiving = false;
                    }
                    return;
                }

                // 成功收包：更新统计后上交回调。
                if (log_level_enabled(LogLevel::Trace)) {
                    log_trace_fmt("UDP datagram received: bytes={} from={}", bytes,
                        format_host_port(state->recv_endpoint.address().to_string(), state->recv_endpoint.port()));
                }
                state->rx_packets.fetch_add(1, std::memory_order_relaxed);
                state->rx_bytes.fetch_add(bytes, std::memory_order_relaxed);
                // 成功收包：连续错误计数归零（只有"持续失败"才退避）。若刚从错误态
                // 恢复，记一条 debug 与上面的首错配对，便于排障且不刷屏。
                const auto prev_errors = state->rx_consecutive_errors.exchange(
                    0, std::memory_order_relaxed);
                if (prev_errors > 1) {
                    log_debug_fmt("UDP recv recovered after {} consecutive errors", prev_errors);
                }

                if (state->handler) {
                    try {
                        state->handler(state->recv_endpoint,
                            std::span<const std::byte> { state->recv_buf.data(), bytes });
                    } catch (const std::exception& e) {
                        // 用户回调不能把异常带出 asio handler，否则 IO 线程会
                        // 直接 terminate，表现为"网络突然静默"。继续保活接收循环。
                        log_error_fmt("UDP receive handler exception: {}", format_exception_message(e));
                    } catch (...) {
                        log_error("UDP receive handler unknown exception");
                    }
                }

                // 回调执行期间 stop() 可能已发生，此时不应再投递新的接收。
                if (!state->stopped.load(std::memory_order_acquire)) {
                    do_receive(state); // 继续接收
                } else {
                    state->receiving = false;
                }
            }));
}

} // namespace aqua::net
