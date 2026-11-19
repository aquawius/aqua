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

// WP-1.5a（#27）早戳测量 instrumentation 门控（默认 0 = 生产路径逐位不变）。
#ifndef AQUA_ARRIVAL_EARLY_MEASURE
#define AQUA_ARRIVAL_EARLY_MEASURE 0
#endif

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

// 向 strand 投递任务（WP-F PushGate drain 确认等静止协议）。与 start_receive
// 同模型：快速检查 stopped 后 post；任务只捕获 State 保活，不捕获 this。
// 任务体内不复查 stopped——调用方的任务自带守卫（如 PushGate 的 CAS，gate
// 已被 stop 路径还原时 CAS 自然失败），stop 后执行残留任务是 no-op。
bool UdpTransport::post_on_strand(std::function<void()> task)
{
    if (!task) {
        return false;
    }
    const auto& state = state_;
    if (state->stopped.load(std::memory_order_acquire)) {
        return false;
    }
    try {
        asio::post(state->strand, [state, task = std::move(task)]() mutable {
            task();
        });
        return true;
    } catch (const std::exception& e) {
        log_debug_fmt("UdpTransport::post_on_strand failed: {}", format_exception_message(e));
        return false;
    } catch (...) {
        log_debug("UdpTransport::post_on_strand failed");
        return false;
    }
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

// 定向发送（共享缓冲）：路由到目标 endpoint 自己的 lane（per-client 队列）。
// 外部生产者（唯一发送线程）走 SPSC 环；strand 上的调用方（heartbeat ACK）走
// strand 本地 deque。两条路径都不与发送泵共享任何锁：泵与完成回调直接捕获
// lane 的 shared_ptr，从不触碰注册表锁——旧 tx_queue_mutex 的每包
// send 线程↔ioc 泵 rendezvous 就此消除。溢出丢弃只影响本目标（lane）。
void UdpTransport::send_to_shared(
    const asio::ip::udp::endpoint& target,
    std::shared_ptr<const std::vector<std::byte>> data)
{
    if (!data || data->empty() || target.port() == 0) {
        return;
    }
    const auto& state = state_;
    if (state->stopped.load(std::memory_order_acquire)) {
        return;
    }

    const auto bytes = data->size();
    bool need_schedule = false;
    bool dropped = false;
    bool newest_dropped = false;
    std::shared_ptr<TxLane> lane;
    try {
        lane = find_or_create_lane(state, target);
        if (state->strand.running_in_this_thread()) {
            // strand 本地队列：生产与消费同在 strand 单线程串行，无锁。
            // ACK 类低频小包保持旧 drop-oldest 策略。
            if (lane->local.size() >= config::UDP_MAX_QUEUED_DATAGRAMS) {
                lane->local.pop_front();
                state->tx_dropped.fetch_add(1, std::memory_order_relaxed);
                dropped = true;
            }
            lane->local.push_back(std::move(data));
            lane->queued.store(
                lane->tail.load(std::memory_order_relaxed)
                    - lane->head.load(std::memory_order_relaxed) + lane->local.size(),
                std::memory_order_relaxed);
        } else {
            // SPSC 环：唯一外部生产者无锁入队。满则 drop-newest——生产者不得
            // 触碰消费者持有的头槽（无锁槽位所有权约束，见头文件 TxLane 注释）。
            const auto tail = lane->tail.load(std::memory_order_relaxed);
            if (tail - lane->head.load(std::memory_order_acquire)
                >= config::UDP_MAX_QUEUED_DATAGRAMS) {
                state->tx_dropped.fetch_add(1, std::memory_order_relaxed);
                dropped = true;
                newest_dropped = true;
            } else {
                lane->ring[tail & (config::UDP_MAX_QUEUED_DATAGRAMS - 1)] = std::move(data);
                lane->tail.store(tail + 1, std::memory_order_release);
                lane->queued.store(tail + 1 - lane->head.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
            }
        }

        if (dropped) {
            // 节流日志在一切锁外（注册表锁早已释放）：落盘/控制台阻塞不得
            // 拖住 pacing 线程或 strand。
            const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                                    .count();
            const auto last = state->tx_drop_log_ns.load(std::memory_order_relaxed);
            if (last == 0 || now_ns - last >= config::LOG_THROTTLE_INTERVAL_NS) {
                state->tx_drop_log_ns.store(now_ns, std::memory_order_relaxed);
                log_warn_fmt(
                    "UdpTransport TX lane full: dropped {} datagram (limit={} "
                    "dropped_total={} target={})",
                    newest_dropped ? "newest" : "oldest",
                    config::UDP_MAX_QUEUED_DATAGRAMS,
                    state->tx_dropped.load(std::memory_order_relaxed),
                    format_host_port(target.address().to_string(), target.port()));
            }
        }
        if (log_level_enabled(LogLevel::Trace)) {
            log_trace_fmt("UDP datagram queued: bytes={} target={} queue_depth={}",
                bytes, format_host_port(target.address().to_string(), target.port()),
                lane->queued.load(std::memory_order_relaxed));
        }

        if (!lane->scheduled.exchange(true, std::memory_order_acq_rel)) {
            need_schedule = true;
            asio::post(state->strand, [state, lane] { pump_lane(state, lane); });
        }
    } catch (const std::system_error& e) {
        state->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
        if (need_schedule && lane) {
            // post 失败（极少见，如 bad_alloc）：释放调度标志，让下一次入队
            // 重新安排泵。已入队数据保持有界滞留（≤64/lane），由后续泵或
            // close 流程清掉——不像旧实现那样跨线程清空队列（SPSC 下生产者
            // 无权动消费者侧）。
            lane->scheduled.store(false, std::memory_order_release);
        }
        log_debug_fmt("UDP send not queued: code={} message={}",
            e.code().value(), format_system_error_message(e.code()));
    } catch (const std::exception& e) {
        state->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
        if (need_schedule && lane) {
            lane->scheduled.store(false, std::memory_order_release);
        }
        log_debug_fmt("UDP send not queued: {}", format_exception_message(e));
    } catch (...) {
        state->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
        if (need_schedule && lane) {
            lane->scheduled.store(false, std::memory_order_release);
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

// 查找/创建 target 的 lane。lanes_mutex 只在这里（及 stats/close）短暂持有，
// 临界区是纳秒级指针扫描/拷贝；发送泵与完成回调捕获 lane 后永不取它。
// 范式同 SessionManager::published_connected_mutex_（不用 atomic<shared_ptr>：
// libc++/Android 无该特化）。
std::shared_ptr<UdpTransport::TxLane> UdpTransport::find_or_create_lane(
    const std::shared_ptr<State>& state, const asio::ip::udp::endpoint& target)
{
    std::lock_guard lock(state->lanes_mutex);
    for (const auto& [ep, lane] : state->lanes) {
        if (ep == target) {
            return lane;
        }
    }
    auto lane = std::make_shared<TxLane>();
    lane->target = target;
    state->lanes.emplace_back(target, lane);
    return lane;
}

// strand 侧清空 lane 的全部待发项并计数。环槽位按消费者所有权逐个释放
// （head 逐项 release 推进，让并发生产者尽早看到空位）；local 仅 strand 访问。
void UdpTransport::drain_lane(const std::shared_ptr<State>& state,
    const std::shared_ptr<TxLane>& lane) noexcept
{
    constexpr auto kMask = config::UDP_MAX_QUEUED_DATAGRAMS - 1;
    std::size_t dropped = 0;
    auto head = lane->head.load(std::memory_order_relaxed);
    const auto tail = lane->tail.load(std::memory_order_acquire);
    while (head != tail) {
        lane->ring[head & kMask].reset();
        ++head;
        ++dropped;
        lane->head.store(head, std::memory_order_release);
    }
    dropped += lane->local.size();
    lane->local.clear();
    if (dropped != 0) {
        state->tx_dropped.fetch_add(dropped, std::memory_order_relaxed);
    }
    lane->queued.store(0, std::memory_order_relaxed);
}

// 发送泵（strand 上执行）：逐 lane 独立驱动——取一项、发起一个 async_send_to、
// 由完成回调续泵。全程无锁：lane 由任务捕获，注册表锁不参与。一个 lane 的
// 在途发送只让它自己等完成，其它 lane 的泵照常运行（单 ioc 线程上每个泵任务
// 都短且不阻塞，慢客户端不再头端阻塞全族）。
//
// 调度协议（防丢唤醒）：生产者入队后 exchange(scheduled, true)，赢家 post 泵；
// 泵空退时先 store(false) 再复查队列——若复查发现新项且重新赢得调度则继续泵，
// 否则说明已有生产者 post 了泵任务，直接退出。
void UdpTransport::pump_lane(const std::shared_ptr<State>& state,
    const std::shared_ptr<TxLane>& lane)
{
    constexpr auto kMask = config::UDP_MAX_QUEUED_DATAGRAMS - 1;
    for (;;) {
        const bool dead = state->stopped.load(std::memory_order_acquire)
            || !state->socket.is_open();
        if (!dead && lane->sending) {
            return; // 在途发送的完成回调会续泵本 lane；scheduled 保持 true
        }
        bool initiate_failed = false;
        if (!dead) {
            std::shared_ptr<const std::vector<std::byte>> payload;
            const auto head = lane->head.load(std::memory_order_relaxed);
            if (head != lane->tail.load(std::memory_order_acquire)) {
                payload = std::move(lane->ring[head & kMask]);
                lane->head.store(head + 1, std::memory_order_release);
            } else if (!lane->local.empty()) {
                payload = std::move(lane->local.front());
                lane->local.pop_front();
            }
            if (payload) {
                lane->queued.store(
                    lane->tail.load(std::memory_order_relaxed)
                        - lane->head.load(std::memory_order_relaxed) + lane->local.size(),
                    std::memory_order_relaxed);
                lane->sending = true;
                if (log_level_enabled(LogLevel::Trace)) {
                    log_trace_fmt("UDP send begin: bytes={} target={}", payload->size(),
                        format_host_port(lane->target.address().to_string(), lane->target.port()));
                }
                try {
                    // payload 由完成回调捕获保活：即使 stop() 与在途发送并发，
                    // 缓冲也有效到回调运行结束（in-flight 永不因溢出被移除）。
                    state->socket.async_send_to(
                        asio::buffer(*payload), lane->target,
                        asio::bind_executor(state->strand,
                            [state, lane, payload](const asio::error_code& ec, std::size_t sent) {
                                lane->sending = false;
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
                                    if (log_level_enabled(LogLevel::Trace)) {
                                        log_trace_fmt("UDP send complete: bytes={}", sent);
                                    }
                                }
                                pump_lane(state, lane);
                            }));
                    return; // 完成回调驱动下一项
                } catch (const std::exception& e) {
                    lane->sending = false;
                    state->tx_dropped.fetch_add(1, std::memory_order_relaxed);
                    state->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
                    log_error_fmt("UDP async_send_to initiation failed: {}", format_exception_message(e));
                    initiate_failed = true; // 落到下方清空退出（与旧实现"发起失败即清空"同语义）。
                } catch (...) {
                    lane->sending = false;
                    state->tx_dropped.fetch_add(1, std::memory_order_relaxed);
                    state->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
                    log_error("UDP async_send_to initiation failed: unknown exception");
                    initiate_failed = true;
                }
            }
        }
        // 退出路径分两类，只有 dead / 发起失败才清空：
        // - dead / 发起失败：drain 清掉全部待发并计数。stopped 后生产者仍可能
        //   有一笔已过 stopped 检查的在途入队，复查循环保证它最终被清掉
        //   （生产者入口的 stopped 检查使这种入队有限）。
        // - 活流空退（alive-empty）：绝不能 drain——与空退竞争的生产者入队 E
        //   若 exchange 读到 scheduled==true 便不 post 泵（指望本泵处理 E）；
        //   此时 drain 会把刚入队的 E 直接销毁计入 tx_dropped（丢包而非滞留，
        //   fence 救不了已被销毁的数据）。正确做法是保留队列，走下方
        //   store(false)+fence+复查：要么本泵复查看到 E 重新赢得调度继续泵，
        //   要么生产者 exchange 读到 false 自行 post 泵——两条路都不丢不滞。
        if (dead || initiate_failed) {
            drain_lane(state, lane);
        }
        lane->scheduled.store(false, std::memory_order_release);
        // Dekker store-load 防丢唤醒：release/acquire 不约束 store→load 重排
        // （x86 TSO 下 store 可滞留 store buffer，复查 load 先执行）。若复查
        // 读到旧 tail 而生产者 exchange 又读到旧 scheduled==true，双方都不
        // 泵，数据滞留。seq_cst fence 与生产者的 locked exchange（全屏障）
        // 配对，保证至少一方看到对方的写。
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (lane->head.load(std::memory_order_relaxed) != lane->tail.load(std::memory_order_acquire)
            || !lane->local.empty()) {
            if (lane->scheduled.exchange(true, std::memory_order_acq_rel)) {
                return; // 已有泵任务拥有调度权，交给它
            }
            continue; // 重新赢得调度权，继续泵/清
        }
        return;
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
        std::lock_guard lock(state->lanes_mutex);
        for (const auto& [ep, lane] : state->lanes) {
            // stopped 已置位 ⇒ pump_lane 走清空分支（含防丢唤醒复查，
            // 覆盖"生产者刚过 stopped 检查"的在途入队）。
            pump_lane(state, lane);
        }
        state->lanes.clear();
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

// 聚合统计快照。计数项均为 relaxed 读，多线程下是近似值；tx_queue_depth 是
// 所有 lane 待发深度之和（P1 D-i 起为 per-target 合计口径，仍不含 in-flight）。
UdpTransportStats UdpTransport::stats() const noexcept
{
    const auto& state = state_;
    std::size_t depth = 0;
    {
        std::lock_guard lock(state->lanes_mutex);
        for (const auto& [ep, lane] : state->lanes) {
            depth += lane->queued.load(std::memory_order_relaxed);
        }
    }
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
        depth,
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
        asio::bind_executor(
#if AQUA_ARRIVAL_EARLY_MEASURE
            // WP-1.5a instrumented：completion 绑 io_context executor（非 strand）
            // → handler 在 IOCP dequeue 线程、strand 派发之前跑（1.5a-pre
            // rehearsal PASS，commit 57a0048）。initiation（本 do_receive）仍在
            // strand 上调用——socket(strand) 的 asio initiating-thread 契约天然满足。
            state->strand.get_inner_executor(),
#else
            state->strand,
#endif
            [state](const asio::error_code& ec, std::size_t bytes) {
#if AQUA_ARRIVAL_EARLY_MEASURE
                // io_context 线程：只做 O(1) 三件事（RT 契约：无锁、无重活、无日志）。
                const auto early_ns = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
                // 单 outstanding 不变量：本次完成 → strand re-arm 之间 recv_endpoint
                // 不被覆盖，off-strand 读/拷贝良性（契约见 udp_transport.h recv_endpoint）。
                const auto endpoint = state->recv_endpoint;
                // 错误路径 early_ns 无意义，但同样 post 到 strand 走原错误处理。
                // 重活（错误处理/退避/统计/handler/re-arm）全部留 strand。
                asio::post(state->strand, [state, ec, bytes, early_ns, endpoint] {
                    receive_completion_on_strand(state, ec, bytes, early_ns, endpoint);
                });
#else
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
#endif // AQUA_ARRIVAL_EARLY_MEASURE
            }));
}

#if AQUA_ARRIVAL_EARLY_MEASURE

// WP-1.5a instrumented 路径的 strand 侧 body：与 OFF 路径（上方 #else 分支）
// 逐位同语义——错误处理/退避/统计/handler 调用/re-arm 全部保留在 strand，
// 仅追加三戳诊断（queue_only + 最近原始戳）与 handler 的 early_ns 透传。
// 由 completion handler post 进 strand 后在 lambda 入口直接调用（入口即取
// strand_start_ns，中间无任何其它工作）。单 outstanding 不变：re-arm 仍在
// 本 body 末尾，空窗与 OFF 路径完全相同。
void UdpTransport::receive_completion_on_strand(const std::shared_ptr<State>& state,
    const asio::error_code& ec, std::size_t bytes, std::uint64_t early_ns,
    const asio::ip::udp::endpoint& endpoint)
{
    // strand lambda 入口戳（三戳之二）：queue_only = strand_start_ns − early_ns。
    const auto strand_start_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    if (ec) {
        // operation_aborted：socket 被 stop() 取消/关闭，正常退出，不再投递接收。
        if (ec == asio::error::operation_aborted
            || state->stopped.load(std::memory_order_acquire)) {
            state->receiving = false;
            return;
        }
        // 其它错误不终止接收循环；连续出错按退避重武装（语义与 OFF 路径一致）。
        const auto consec = state->rx_consecutive_errors.fetch_add(
                                1, std::memory_order_relaxed)
            + 1;
        state->rx_last_error_code.store(
            static_cast<std::uint32_t>(ec.value()), std::memory_order_relaxed);
        if (is_unreachable_noise(ec)) {
            state->rx_unreachable.fetch_add(1, std::memory_order_relaxed);
        } else {
            state->rx_errors.fetch_add(1, std::memory_order_relaxed);
        }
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

    // 成功收包：更新统计后上交回调（与 OFF 路径一致）。
    if (log_level_enabled(LogLevel::Trace)) {
        log_trace_fmt("UDP datagram received: bytes={} from={}", bytes,
            format_host_port(state->recv_endpoint.address().to_string(), state->recv_endpoint.port()));
    }
    state->rx_packets.fetch_add(1, std::memory_order_relaxed);
    state->rx_bytes.fetch_add(bytes, std::memory_order_relaxed);
    const auto prev_errors = state->rx_consecutive_errors.exchange(
        0, std::memory_order_relaxed);
    if (prev_errors > 1) {
        log_debug_fmt("UDP recv recovered after {} consecutive errors", prev_errors);
    }

    // 三戳诊断（只进诊断原子，不进控制）：queue_only = 纯 strand 排队段。
    // 原子加法 + 分桶（ArrivalMeasure 范式同 CodecTiming），无锁无日志。
    if (strand_start_ns >= early_ns) {
        state->queue_only.note(strand_start_ns - early_ns);
    }
    state->last_early_ns.store(early_ns, std::memory_order_relaxed);
    state->last_strand_start_ns.store(strand_start_ns, std::memory_order_relaxed);

    if (state->handler) {
        try {
            // early_ns 仅作额外诊断参数透传；测量期 arrival_ns 仍由 UdpClient
            // 原 now() 取（口径不漂移）。endpoint 用 completion 拷贝的副本
            //（单 outstanding 下与 state->recv_endpoint 等值）。
            state->handler(endpoint,
                std::span<const std::byte> { state->recv_buf.data(), bytes }, early_ns);
        } catch (const std::exception& e) {
            log_error_fmt("UDP receive handler exception: {}", format_exception_message(e));
        } catch (...) {
            log_error("UDP receive handler unknown exception");
        }
    }

    // 回调执行期间 stop() 可能已发生，此时不应再投递新的接收。
    // re-arm 仍在 strand handler 末尾（单 outstanding，空窗与 OFF 相同；
    // 且 socket(strand) 的 initiation 必须在 strand——asio 硬约束）。
    if (!state->stopped.load(std::memory_order_acquire)) {
        do_receive(state); // 继续接收
    } else {
        state->receiving = false;
    }
}

// WP-1.5a 测量诊断快照：queue_only 窗口分布（读清）+ 最近一次成功收包原始戳。
UdpTransport::QueueOnlyMeasure UdpTransport::take_queue_only_measure() const noexcept
{
    QueueOnlyMeasure out;
    out.queue_only = state_->queue_only.take();
    out.last_early_ns = state_->last_early_ns.load(std::memory_order_relaxed);
    out.last_strand_start_ns = state_->last_strand_start_ns.load(std::memory_order_relaxed);
    return out;
}

#endif // AQUA_ARRIVAL_EARLY_MEASURE

} // namespace aqua::net
