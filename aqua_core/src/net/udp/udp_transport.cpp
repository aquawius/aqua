#include "aqua/net/udp/udp_transport.h"

#include "aqua/config/diagnostics_config.h"

#if defined(_WIN32)
// WSAIoctl / SIO_UDP_CONNRESET：关掉 Windows 把 ICMP port unreachable 回送给
// 收包路径的行为。这两个常量在部分 SDK 下不在 winsock2.h 里，故按需补定义。
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#ifndef SIO_UDP_NETRESET
#define SIO_UDP_NETRESET _WSAIOW(IOC_VENDOR, 15)
#endif
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#endif

#include <cerrno>
#include <cstring>

#include "aqua/logger/logger.h"
#include "aqua/net/address/address_utils.h"
#include "aqua/net/address/ip_family.h"
#include "aqua/util/steady_time.h"

#include <asio/steady_timer.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <system_error>
#include <utility>

namespace aqua::net {

namespace {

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
            log_debug_fmt("event=udp.unreachable_filter_unavailable rc_connreset={} rc_netreset={}",
                rc_connreset, rc_netreset);
        }
    }
#endif

    // ---- PKTINFO：收包取「本端目的地址/入接口」，发包钉「回包源」----
    //
    // 多 IPv6 地址主机上内核按 RFC 6724 选源，常选中隐私临时地址；客户端打的是
    // 永久地址时，严格 SPI 防火墙按「回包源==请求目的」放行，回程会被丢。
    // 解法：IPV6_PKTINFO/IP_PKTINFO 收发对称——从哪来的包就从哪个地址回。
    // 绑定 ::/0.0.0.0 不变，仍监听全部地址。

    struct PktInfoRecv {
        enum class Status { Ok, WouldBlock, Error };
        Status status { Status::Error };
        std::size_t bytes { 0 };
        asio::error_code ec { };
        asio::ip::udp::endpoint sender { };
        ReplySource local { };
    };

    struct PktInfoSend {
        enum class Status { Ok, WouldBlock, Error };
        Status status { Status::Error };
        std::size_t bytes { 0 };
        asio::error_code ec { };
    };

#if defined(_WIN32)
    using WsaRecvMsgFn = int(WSAAPI*)(SOCKET, LPWSAMSG, LPDWORD, LPWSAOVERLAPPED,
        LPWSAOVERLAPPED_COMPLETION_ROUTINE);

    [[nodiscard]] WsaRecvMsgFn resolve_wsa_recv_msg(SOCKET s) noexcept
    {
        GUID guid = WSAID_WSARECVMSG;
        WsaRecvMsgFn fn = nullptr;
        DWORD bytes = 0;
        if (::WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid, sizeof(guid),
                &fn, sizeof(fn), &bytes, nullptr, nullptr)
            == SOCKET_ERROR) {
            return nullptr;
        }
        return fn;
    }
#endif

    // 在 socket 上启用 PKTINFO 收包通告。失败只降级（recv_local 恒空、发包退回
    // 内核选源），不阻止建链——单地址主机上即使没有 PKTINFO 也一切正常。
    [[nodiscard]] bool enable_pktinfo(asio::ip::udp::socket& socket, bool v6) noexcept
    {
        const auto fd = socket.native_handle();
        const int on = 1;
        const int level = v6 ? IPPROTO_IPV6 : IPPROTO_IP;
#if defined(_WIN32)
        // Windows：IP_PKTINFO / IPV6_PKTINFO 一身两职（开关 + cmsg 类型）。
        const int opt = v6 ? IPV6_PKTINFO : IP_PKTINFO;
        return ::setsockopt(fd, level, opt, reinterpret_cast<const char*>(&on), sizeof(on))
            != SOCKET_ERROR;
#else
        // Linux/Android：IPv6 开关是 IPV6_RECVPKTINFO（cmsg 类型才是 IPV6_PKTINFO）；
        // IPv4 **没有** IP_RECVPKTINFO 这个名字（bionic/glibc 均无，Android NDK 直接
        // 编译不过）——IP_PKTINFO 一身两职，与 Windows 同名同职。BSD/macOS 的 IPv4
        // 开关才是 IP_RECVPKTINFO。
#if defined(__linux__)
        const int opt = v6 ? IPV6_RECVPKTINFO : IP_PKTINFO;
#else
        const int opt = v6 ? IPV6_RECVPKTINFO : IP_RECVPKTINFO;
#endif
        return ::setsockopt(fd, level, opt, &on, sizeof(on)) == 0;
#endif
    }

    void fill_reply_source_from_cmsg(ReplySource& out, bool v6, const void* data) noexcept
    {
        if (!data) {
            return;
        }
        if (v6) {
            const auto* info = static_cast<const in6_pktinfo*>(data);
            std::array<unsigned char, 16> bytes { };
            std::memcpy(bytes.data(), &info->ipi6_addr, 16);
            out.address = asio::ip::address_v6(bytes);
            out.ifindex = static_cast<int>(info->ipi6_ifindex);
        } else {
            const auto* info = static_cast<const in_pktinfo*>(data);
#if defined(_WIN32)
            const auto raw = info->ipi_addr.S_un.S_addr;
#else
            const auto raw = info->ipi_addr.s_addr;
#endif
            out.address = asio::ip::address_v4(asio::ip::address_v4::bytes_type {
                static_cast<unsigned char>(raw & 0xFF),
                static_cast<unsigned char>((raw >> 8) & 0xFF),
                static_cast<unsigned char>((raw >> 16) & 0xFF),
                static_cast<unsigned char>((raw >> 24) & 0xFF),
            });
            out.ifindex = static_cast<int>(info->ipi_ifindex);
        }
    }

    // 非阻塞收一条 datagram，解析 PKTINFO 得到 sender + 本端目的地址。
    // 调用方须已保证 socket 可读；EAGAIN 归 WouldBlock。
    [[nodiscard]] PktInfoRecv recv_datagram_with_info(
        asio::ip::udp::socket& socket,
        std::span<std::byte> buf,
        bool v6) noexcept
    {
        (void)v6;
        PktInfoRecv out { };
        const auto fd = socket.native_handle();
        sockaddr_storage peer { };
        std::memset(&peer, 0, sizeof(peer));
        alignas(std::max_align_t) unsigned char cbuf[128] { };
        void* data_ptr = buf.data();

#if defined(_WIN32)
        WSABUF wsabuf { static_cast<ULONG>(buf.size()), static_cast<CHAR*>(data_ptr) };
        WSAMSG msg { };
        msg.name = reinterpret_cast<SOCKADDR*>(&peer);
        msg.namelen = sizeof(peer);
        msg.lpBuffers = &wsabuf;
        msg.dwBufferCount = 1;
        msg.Control.buf = reinterpret_cast<CHAR*>(cbuf);
        msg.Control.len = sizeof(cbuf);
        msg.dwFlags = 0;

        static thread_local WsaRecvMsgFn recv_msg_fn = nullptr;
        if (!recv_msg_fn) {
            recv_msg_fn = resolve_wsa_recv_msg(fd);
        }
        if (!recv_msg_fn) {
            out.status = PktInfoRecv::Status::Error;
            out.ec = asio::error::operation_not_supported;
            return out;
        }
        DWORD recvd = 0;
        const int rc = recv_msg_fn(fd, &msg, &recvd, nullptr, nullptr);
        if (rc == SOCKET_ERROR) {
            const int werr = ::WSAGetLastError();
            if (werr == WSAEWOULDBLOCK) {
                out.status = PktInfoRecv::Status::WouldBlock;
            } else {
                out.status = PktInfoRecv::Status::Error;
                out.ec = asio::error_code(werr, std::system_category());
            }
            return out;
        }
        out.status = PktInfoRecv::Status::Ok;
        out.bytes = recvd;
        if (peer.ss_family == AF_INET6) {
            const auto* a = reinterpret_cast<const sockaddr_in6*>(&peer);
            asio::ip::address_v6::bytes_type b { };
            std::memcpy(b.data(), &a->sin6_addr, 16);
            out.sender = asio::ip::udp::endpoint(
                asio::ip::address_v6(b), ntohs(a->sin6_port));
        } else if (peer.ss_family == AF_INET) {
            const auto* a = reinterpret_cast<const sockaddr_in*>(&peer);
            const auto raw = a->sin_addr.S_un.S_addr;
            out.sender = asio::ip::udp::endpoint(
                asio::ip::address_v4(asio::ip::address_v4::bytes_type {
                    static_cast<unsigned char>(raw & 0xFF),
                    static_cast<unsigned char>((raw >> 8) & 0xFF),
                    static_cast<unsigned char>((raw >> 16) & 0xFF),
                    static_cast<unsigned char>((raw >> 24) & 0xFF),
                }),
                ntohs(a->sin_port));
        }
        for (auto* hdr = WSA_CMSG_FIRSTHDR(&msg); hdr; hdr = WSA_CMSG_NXTHDR(&msg, hdr)) {
            if (hdr->cmsg_level == IPPROTO_IPV6 && hdr->cmsg_type == IPV6_PKTINFO) {
                fill_reply_source_from_cmsg(out.local, true, WSA_CMSG_DATA(hdr));
            } else if (hdr->cmsg_level == IPPROTO_IP && hdr->cmsg_type == IP_PKTINFO) {
                fill_reply_source_from_cmsg(out.local, false, WSA_CMSG_DATA(hdr));
            }
        }
        return out;
#else
        iovec iov { };
        iov.iov_base = data_ptr;
        iov.iov_len = buf.size();
        msghdr msg { };
        msg.msg_name = &peer;
        msg.msg_namelen = sizeof(peer);
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);
        msg.msg_flags = 0;

        const ssize_t recvd = ::recvmsg(fd, &msg, 0);
        if (recvd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                out.status = PktInfoRecv::Status::WouldBlock;
            } else {
                out.status = PktInfoRecv::Status::Error;
                out.ec = asio::error_code(errno, std::system_category());
            }
            return out;
        }
        out.status = PktInfoRecv::Status::Ok;
        out.bytes = static_cast<std::size_t>(recvd);
        if (peer.ss_family == AF_INET6) {
            const auto* a = reinterpret_cast<const sockaddr_in6*>(&peer);
            asio::ip::address_v6::bytes_type b { };
            std::memcpy(b.data(), &a->sin6_addr, 16);
            out.sender = asio::ip::udp::endpoint(
                asio::ip::address_v6(b), ntohs(a->sin6_port));
        } else if (peer.ss_family == AF_INET) {
            const auto* a = reinterpret_cast<const sockaddr_in*>(&peer);
            const auto raw = a->sin_addr.s_addr;
            out.sender = asio::ip::udp::endpoint(
                asio::ip::address_v4(asio::ip::address_v4::bytes_type {
                    static_cast<unsigned char>(raw & 0xFF),
                    static_cast<unsigned char>((raw >> 8) & 0xFF),
                    static_cast<unsigned char>((raw >> 16) & 0xFF),
                    static_cast<unsigned char>((raw >> 24) & 0xFF),
                }),
                ntohs(a->sin_port));
        }
        for (auto* hdr = CMSG_FIRSTHDR(&msg); hdr; hdr = CMSG_NXTHDR(&msg, hdr)) {
            if (hdr->cmsg_level == IPPROTO_IPV6 && hdr->cmsg_type == IPV6_PKTINFO) {
                fill_reply_source_from_cmsg(out.local, true, CMSG_DATA(hdr));
            } else if (hdr->cmsg_level == IPPROTO_IP && hdr->cmsg_type == IP_PKTINFO) {
                fill_reply_source_from_cmsg(out.local, false, CMSG_DATA(hdr));
            }
        }
        return out;
#endif
    }

    // 非阻塞发一条 datagram；source.valid() 时用 PKTINFO 钉源。
    [[nodiscard]] PktInfoSend send_datagram_with_info(
        asio::ip::udp::socket& socket,
        const asio::ip::udp::endpoint& target,
        std::span<const std::byte> data,
        const ReplySource& source) noexcept
    {
        PktInfoSend out { };
        const auto fd = socket.native_handle();
        const bool v6 = target.address().is_v6();

        sockaddr_storage peer { };
        std::memset(&peer, 0, sizeof(peer));
        socklen_t peer_len = 0;
        if (v6) {
            sockaddr_in6 a { };
            a.sin6_family = AF_INET6;
            a.sin6_port = htons(target.port());
            const auto b = target.address().to_v6().to_bytes();
            std::memcpy(&a.sin6_addr, b.data(), 16);
            a.sin6_scope_id = target.address().to_v6().scope_id();
            std::memcpy(&peer, &a, sizeof(a));
            peer_len = sizeof(a);
        } else {
            sockaddr_in a { };
            a.sin_family = AF_INET;
            a.sin_port = htons(target.port());
            const auto b = target.address().to_v4().to_bytes();
            std::memcpy(&a.sin_addr, b.data(), 4);
            std::memcpy(&peer, &a, sizeof(a));
            peer_len = sizeof(a);
        }

        alignas(std::max_align_t) unsigned char cbuf[128] { };
        void* data_ptr = const_cast<std::byte*>(data.data());

#if defined(_WIN32)
        WSABUF wsabuf { static_cast<ULONG>(data.size()), static_cast<CHAR*>(data_ptr) };
        WSAMSG msg { };
        msg.name = reinterpret_cast<SOCKADDR*>(&peer);
        msg.namelen = peer_len;
        msg.lpBuffers = &wsabuf;
        msg.dwBufferCount = 1;
        // 无 cmsg 时 Control.buf 必须为 NULL：buf 非空 + len=0 会让 WSASendMsg
        // 直接报 WSAEFAULT（实测；POSIX 则是 controllen=0 即忽略 msg_control）。
        msg.Control.buf = nullptr;
        msg.Control.len = 0;
        msg.dwFlags = 0;
        if (source.valid()) {
            msg.Control.buf = reinterpret_cast<CHAR*>(cbuf);
            msg.Control.len = static_cast<ULONG>(
                v6 ? WSA_CMSG_SPACE(sizeof(in6_pktinfo)) : WSA_CMSG_SPACE(sizeof(in_pktinfo)));
            std::memset(cbuf, 0, msg.Control.len);
            auto* hdr = WSA_CMSG_FIRSTHDR(&msg);
            if (!hdr) {
                out.status = PktInfoSend::Status::Error;
                out.ec = asio::error::invalid_argument;
                return out;
            }
            if (v6) {
                hdr->cmsg_level = IPPROTO_IPV6;
                hdr->cmsg_type = IPV6_PKTINFO;
                hdr->cmsg_len = WSA_CMSG_LEN(sizeof(in6_pktinfo));
                auto* info = reinterpret_cast<in6_pktinfo*>(WSA_CMSG_DATA(hdr));
                std::memset(info, 0, sizeof(*info));
                const auto b = source.address.to_v6().to_bytes();
                std::memcpy(&info->ipi6_addr, b.data(), 16);
                info->ipi6_ifindex = static_cast<ULONG>(source.ifindex);
            } else {
                hdr->cmsg_level = IPPROTO_IP;
                hdr->cmsg_type = IP_PKTINFO;
                hdr->cmsg_len = WSA_CMSG_LEN(sizeof(in_pktinfo));
                auto* info = reinterpret_cast<in_pktinfo*>(WSA_CMSG_DATA(hdr));
                std::memset(info, 0, sizeof(*info));
                const auto b = source.address.to_v4().to_bytes();
                // Windows 的 in_pktinfo 只有 ipi_addr + ipi_ifindex 两个成员
                // （无 ipi_spec_dst）：MSDN 明确 ipi_addr 在 WSASendMsg 时就是
                // 要写进 IP 头的源地址，收包时则是包的目的地址。
                info->ipi_addr.S_un.S_addr = static_cast<u_long>(b[0])
                    | (static_cast<u_long>(b[1]) << 8)
                    | (static_cast<u_long>(b[2]) << 16)
                    | (static_cast<u_long>(b[3]) << 24);
                info->ipi_ifindex = static_cast<ULONG>(source.ifindex);
            }
        }
        DWORD sent = 0;
        const int rc = ::WSASendMsg(fd, &msg, 0, &sent, nullptr, nullptr);
        if (rc == SOCKET_ERROR) {
            const int werr = ::WSAGetLastError();
            if (werr == WSAEWOULDBLOCK) {
                out.status = PktInfoSend::Status::WouldBlock;
            } else {
                out.status = PktInfoSend::Status::Error;
                out.ec = asio::error_code(werr, std::system_category());
            }
            return out;
        }
        out.status = PktInfoSend::Status::Ok;
        out.bytes = sent;
        return out;
#else
        iovec iov { };
        iov.iov_base = data_ptr;
        iov.iov_len = data.size();
        msghdr msg { };
        msg.msg_name = &peer;
        msg.msg_namelen = peer_len;
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        // 无 cmsg 时不留悬挂指针（controllen=0 时 POSIX 本就忽略 msg_control，
        // 但与 Windows 侧的 Control.buf=NULL 约定保持一致）。
        msg.msg_control = nullptr;
        msg.msg_controllen = 0;
        msg.msg_flags = 0;
        if (source.valid()) {
            if (v6) {
                std::memset(cbuf, 0, CMSG_SPACE(sizeof(in6_pktinfo)));
                msg.msg_control = cbuf;
                auto* hdr = reinterpret_cast<cmsghdr*>(cbuf);
                hdr->cmsg_level = IPPROTO_IPV6;
                hdr->cmsg_type = IPV6_PKTINFO;
                hdr->cmsg_len = CMSG_LEN(sizeof(in6_pktinfo));
                auto* info = reinterpret_cast<in6_pktinfo*>(CMSG_DATA(hdr));
                std::memset(info, 0, sizeof(*info));
                const auto b = source.address.to_v6().to_bytes();
                std::memcpy(&info->ipi6_addr, b.data(), 16);
                info->ipi6_ifindex = static_cast<unsigned>(source.ifindex);
                msg.msg_controllen = CMSG_SPACE(sizeof(in6_pktinfo));
            } else {
                std::memset(cbuf, 0, CMSG_SPACE(sizeof(in_pktinfo)));
                msg.msg_control = cbuf;
                auto* hdr = reinterpret_cast<cmsghdr*>(cbuf);
                hdr->cmsg_level = IPPROTO_IP;
                hdr->cmsg_type = IP_PKTINFO;
                hdr->cmsg_len = CMSG_LEN(sizeof(in_pktinfo));
                auto* info = reinterpret_cast<in_pktinfo*>(CMSG_DATA(hdr));
                std::memset(info, 0, sizeof(*info));
                const auto b = source.address.to_v4().to_bytes();
                const auto raw = static_cast<in_addr_t>(b[0])
                    | (static_cast<in_addr_t>(b[1]) << 8)
                    | (static_cast<in_addr_t>(b[2]) << 16)
                    | (static_cast<in_addr_t>(b[3]) << 24);
                // 发包源字段平台分歧（收包侧 ipi_addr=目的地址在各家一致）：
                //   Linux/Android：内核 ip_cmsg_send **只读 ipi_spec_dst** 作源地址，
                //     ipi_addr 在发送路径被忽略（它是收包目的字段）——只写 ipi_addr
                //     的钉源在 Linux 上是静默无效的；
                //   BSD/macOS：同样以 ipi_spec_dst 表示源地址（与 IP_SENDSRCADDR
                //     同语义）；部分版本对 IP_PKTINFO 发包 cmsg 支持不全，未支持时
                //     等同内核选源（无害降级）。
                // Windows 的 in_pktinfo 没有 ipi_spec_dst 成员（见上方 Windows 分支）。
                // 这里两个字段都写：谁被读谁生效，跨平台行为一致。
                info->ipi_addr.s_addr = raw;
                info->ipi_spec_dst.s_addr = raw;
                info->ipi_ifindex = static_cast<unsigned>(source.ifindex);
                msg.msg_controllen = CMSG_SPACE(sizeof(in_pktinfo));
            }
        }
        const ssize_t sent = ::sendmsg(fd, &msg, 0);
        if (sent < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                out.status = PktInfoSend::Status::WouldBlock;
            } else {
                out.status = PktInfoSend::Status::Error;
                out.ec = asio::error_code(errno, std::system_category());
            }
            return out;
        }
        out.status = PktInfoSend::Status::Ok;
        out.bytes = static_cast<std::size_t>(sent);
        return out;
#endif
    }

} // namespace

// 构造：创建独立的 State（strand + 绑定到 strand 的 socket）。
// 此时不打开 socket；打开由 bind() / open() / set_remote() 触发。
UdpTransport::UdpTransport(asio::io_context& ioc)
    : state_(std::make_shared<State>(ioc))
{
    log_debug("event=udp.created");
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
    log_debug_fmt("event=udp.bind_requested local={}", format_host_port(bind_ip, port));
    return open_and_bind_locked(bind_ip, port);
}

std::expected<void, NetError> UdpTransport::open()
{
    std::lock_guard lock(config_mutex_);
    log_debug("event=udp.open_requested ephemeral=true");
    if (state_->open.load(std::memory_order_acquire)) {
        const auto current = state_->local_endpoint;
        log_debug_fmt("event=udp.open_already_satisfied local={}",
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
        log_debug("event=udp.open_ignored reason=stopped");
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
            log_error_fmt("event=udp.bind_rejected address=\"{}\" reason=v4_mapped_ipv6_literal",
                aqua::log_quote(bind_ip));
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
                log_debug_fmt("event=udp.open_ignored reason=already_bound local={}",
                    current.address().to_string());
                return { };
            }
            log_debug_fmt("event=udp.open_rejected local={} requested={}",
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
        // 启用 PKTINFO 收包通告：拿到「本包目的地址/入接口」，回包才能从同一地址
        // 出去（多 IPv6 地址下否则被严格 SPI 丢弃）。失败只降级，不阻止建链。
        state->pktinfo_enabled = enable_pktinfo(state->socket, bind_address.is_v6());
        if (!state->pktinfo_enabled) {
            log_warn_fmt("event=udp.pktinfo_unavailable family={}",
                bind_address.is_v6() ? "v6" : "v4");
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
            log_warn_fmt("event=udp.rcvbuf_failed local={} err=\"{}\"",
                format_host_port(bind_ip, port), aqua::log_quote(format_system_error_message(rcvbuf_ec)));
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
        // 显式比较：granted 是 asio 的 int，常量是 std::size_t；混比会触发
        // signed/unsigned 警告（GCC -Wsign-compare / MSVC C4018）。
        if (!rcvbuf_read_ec && granted > 0
            && std::cmp_less(granted, config::UDP_RECV_BUFFER_BYTES)) {
            log_warn_fmt(
                "event=udp.rcvbuf_capped local={} requested={} granted={}",
                format_host_port(bind_ip, port), config::UDP_RECV_BUFFER_BYTES, granted);
        }

        // 显式设置内核发送缓冲区：用于吸收短时间发送突发（应用层仍有独立的
        // 有界 datagram 队列，见 UDP_MAX_QUEUED_DATAGRAMS）。
        asio::error_code sndbuf_ec;
        state->socket.set_option(
            asio::socket_base::send_buffer_size(config::UDP_SEND_BUFFER_BYTES), sndbuf_ec);
        if (sndbuf_ec) {
            log_warn_fmt("event=udp.sndbuf_failed local={} err=\"{}\"",
                format_host_port(bind_ip, port), aqua::log_quote(format_system_error_message(sndbuf_ec)));
        }

        // 绑定本地地址；bind_ip 为 "0.0.0.0" 表示监听所有接口。
        const auto ep = asio::ip::udp::endpoint(bind_address, port);
        state->socket.bind(ep);
        // 保存本地 endpoint 快照：之后 local_endpoint() 直接返回快照，
        // 避免跨线程访问 socket（bind 后 local_endpoint 不再变化）。
        state->local_endpoint = state->socket.local_endpoint();
        state->open.store(true, std::memory_order_release);
        log_debug_fmt("event=udp.socket_configured family={} rcvbuf_requested={} sndbuf_requested={}",
            bind_address.is_v6() ? "v6" : "v4", config::UDP_RECV_BUFFER_BYTES,
            config::UDP_SEND_BUFFER_BYTES);
        const auto bound_endpoint = ::aqua::net::format_host_port(
            state->local_endpoint.address().to_string(), state->local_endpoint.port());
        if (port == 0) {
            log_debug_fmt("event=udp.opened local={} ephemeral=true", bound_endpoint);
        } else {
            log_info_fmt("event=udp.bind local={}", bound_endpoint);
        }
        return { };
    } catch (const std::system_error& e) {
        // 绑定失败（端口被占用、地址非法等）：关闭 socket、复位状态并上报。
        asio::error_code ec;
        state->socket.close(ec);
        state->local_endpoint = { };
        state->open.store(false, std::memory_order_release);
        log_error_fmt("event=udp.bind_failed local={} code={} err=\"{}\"",
            format_host_port(bind_ip, port), e.code().value(), aqua::log_quote(format_system_error_message(e.code())));
        return std::unexpected(NetError::BindFailed);
    } catch (const std::exception& e) {
        asio::error_code ec;
        state->socket.close(ec);
        state->local_endpoint = { };
        state->open.store(false, std::memory_order_release);
        log_error_fmt("event=udp.bind_failed local={} err=\"{}\"", format_host_port(bind_ip, port), aqua::log_quote(format_exception_message(e)));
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
        log_error("event=udp.remote_rejected reason=port_zero");
        return std::unexpected(NetError::InvalidEndpoint);
    }
    // 与 bind 同一条规则：v4-mapped 目标必须在这里被拒绝。它归一化后是 v4，
    // 文本却是 v6，下面"按远端族选 socket"的分支会因此开出一条 AF_INET6 socket，
    // 之后所有基于 `is_v4()` 的一致性判断都会错位。transport 是底层公共 API，
    // 所有 set_remote 调用（包括客户端）都在这里统一校验，不依赖上层先做地址族自证。
    if (!::aqua::net::is_native_family(remote.address(),
            ::aqua::net::effective_family(remote.address()))) {
        log_error_fmt("event=udp.remote_rejected peer=\"{}\" reason=v4_mapped_ipv6_literal",
            aqua::log_quote(::aqua::net::format_host_port(remote.address().to_string(), remote.port())));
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
        log_error("event=udp.remote_rejected reason=address_family_mismatch");
        return std::unexpected(NetError::AddressFamilyMismatch);
    }
    {
        // 加锁写入：send() 线程可能正在 remote_endpoint() 读它。
        std::lock_guard remote_lock(remote_mutex_);
        remote_ = remote;
    }
    log_debug_fmt("event=udp.remote_set peer={}", ::aqua::net::format_host_port(remote.address().to_string(), remote.port()));
    return { };
}

// 设置默认发送目标（字符串版）：解析 IP 字面量（不支持 DNS 主机名）。IPv6
// 地址可带方括号，例如 [2001:db8::1]；本函数会自动选择 IPv6 socket。
std::expected<void, NetError> UdpTransport::set_remote(const std::string& remote_ip, std::uint16_t port)
{
    if (port == 0) {
        log_error_fmt("event=udp.remote_rejected address=\"{}\" reason=port_zero", aqua::log_quote(remote_ip));
        return std::unexpected(NetError::InvalidEndpoint);
    }
    try {
        return set_remote(asio::ip::udp::endpoint(::aqua::net::parse_ip_address(remote_ip), port));
    } catch (const std::exception& e) {
        // make_address 对非法 IP 字面量抛异常，转为返回 false 并记录。
        log_error_fmt("event=udp.remote_set_failed address={} err=\"{}\"",
            format_host_port(remote_ip, port), aqua::log_quote(format_exception_message(e)));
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

// 启动接收循环。先做快速检查（未打开/已停止直接拒绝），然后在**调用方线程**
// 同步完成 handler 赋值、receiving 置位与首次投递——这是刻意的：只有同步投递
// 才能把 async_wait 的启动失败（system_error）返回给调用方，而不是"日志里失败、
// 外层报成功"。
//
// 代价是一条**硬前置条件**：必须在 io_context 开始运行之前调用（见
// start_mutex 的注释与头文件契约）。若在 run() 期间调用，对 State::handler /
// State::receiving 的写会与 strand 上的读（do_receive 的 handler 调用点）竞争，
// 且破坏"同一 socket 的异步操作串行发起"。多个调用线程之间的竞争由 start_mutex
// 串行化。
std::expected<void, NetError> UdpTransport::start_receive(ReceiveHandler handler)
{
    const auto& state = state_;
    std::lock_guard lock(state->start_mutex);
    if (!state->open.load(std::memory_order_acquire)
        || state->stopped.load(std::memory_order_acquire)
        || !state->socket.is_open()) {
        log_debug("event=udp.receive_start_ignored reason=socket_not_open");
        return std::unexpected(NetError::NotOpen);
    }
    if (state->receiving) {
        log_warn("event=udp.receive_start_ignored reason=already_started");
        return { };
    }

    // start_receive() 的契约是 run() 之前调用；配置阶段在调用线程同步完成，
    // 这样 async_receive_from 的真正启动失败可以返回给 UdpServer/ClientRuntime，
    // 而不是只打日志、外层仍报成功。
    state->handler = std::move(handler);
    state->receiving = true;
    try {
        do_receive(state); // 投递第一个 async_receive_from
    } catch (const std::system_error& e) {
        state->handler = { };
        state->receiving = false;
        log_error_fmt("event=udp.receive_start_failed code={} err=\"{}\"",
            e.code().value(), aqua::log_quote(format_system_error_message(e.code())));
        return std::unexpected(NetError::ReceiveStartFailed);
    } catch (const std::exception& e) {
        state->handler = { };
        state->receiving = false;
        log_error_fmt("event=udp.receive_start_failed err=\"{}\"", aqua::log_quote(format_exception_message(e)));
        return std::unexpected(NetError::ReceiveStartFailed);
    } catch (...) {
        state->handler = { };
        state->receiving = false;
        log_error("event=udp.receive_start_failed reason=unknown_exception");
        return std::unexpected(NetError::ReceiveStartFailed);
    }
    log_debug_fmt("event=udp.receive_started local={}", format_host_port(state->local_endpoint.address().to_string(), state->local_endpoint.port()));
    return { };
}

// 向 strand 投递任务（PushGate drain 确认等静止协议）。与 start_receive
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
    return post_on_strand_after_stop(std::move(task));
}

bool UdpTransport::post_on_strand_after_stop(std::function<void()> task)
{
    if (!task) {
        return false;
    }
    const auto& state = state_;
    try {
        asio::post(state->strand, [state, task = std::move(task)]() mutable {
            task();
        });
        return true;
    } catch (const std::exception& e) {
        log_debug_fmt("event=udp.post_failed err=\"{}\"", aqua::log_quote(format_exception_message(e)));
        return false;
    } catch (...) {
        log_debug("event=udp.post_failed reason=unknown_exception");
        return false;
    }
}

// 定向发送（拷贝语义）：把 data 复制进新分配的 shared_ptr 缓冲后走 send_to_shared 入队。
// 异常（bad_alloc 等）不允许传出——调用方可能是 packetizer 或 IO 回调线程，
// 抛出会使其异常退出；统一降级为 debug 日志。
void UdpTransport::send_to(const asio::ip::udp::endpoint& target,
    std::span<const std::byte> data,
    const ReplySource& source)
{
    try {
        auto buf = std::make_shared<std::vector<std::byte>>(data.begin(), data.end());
        send_to_shared(target, std::move(buf), source);
    } catch (const std::system_error& e) {
        state_->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
        log_debug_fmt("event=udp.send_failed code={} err=\"{}\"",
            e.code().value(), aqua::log_quote(format_system_error_message(e.code())));
    } catch (...) {
        state_->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
        log_debug("event=udp.send_failed reason=unknown_exception");
    }
}

// 定向发送（共享缓冲）：路由到目标 endpoint 自己的 lane（per-client 队列）。
// 外部生产者（唯一发送线程）走 SPSC 环；strand 上的调用方（heartbeat ACK）走
// strand 本地 deque。两条路径都不与发送泵共享任何锁：泵与完成回调直接捕获
// lane 的 shared_ptr，从不触碰注册表锁——旧 tx_queue_mutex 的每包
// send 线程↔ioc 泵 rendezvous 就此消除。溢出丢弃只影响本目标（lane）。
void UdpTransport::send_to_shared(
    const asio::ip::udp::endpoint& target,
    std::shared_ptr<const std::vector<std::byte>> data,
    const ReplySource& source)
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
        if (!lane) {
            state->tx_dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        lane->last_used_ns.store(std::chrono::steady_clock::now().time_since_epoch().count(),
            std::memory_order_relaxed);
        if (state->strand.running_in_this_thread()) {
            // strand 本地队列：生产与消费同在 strand 单线程串行，无锁。
            // ACK 类低频小包保持旧 drop-oldest 策略。
            if (lane->local.size() >= config::UDP_MAX_QUEUED_CONTROL_DATAGRAMS) {
                lane->local.pop_front();
                state->tx_dropped.fetch_add(1, std::memory_order_relaxed);
                dropped = true;
            }
            lane->local.push_back(TxItem { std::move(data), source });
            lane->queued.store(
                lane->tail.load(std::memory_order_relaxed)
                    - lane->head.load(std::memory_order_relaxed) + lane->local.size(),
                std::memory_order_relaxed);
        } else {
            // SPSC 环：唯一外部生产者无锁入队。满则 drop-newest——生产者不得
            // 触碰消费者持有的头槽（无锁槽位所有权约束，见头文件 TxLane 注释）。
            const auto tail = lane->tail.load(std::memory_order_relaxed);
            if (tail - lane->head.load(std::memory_order_acquire)
                >= config::UDP_MAX_QUEUED_AUDIO_DATAGRAMS) {
                state->tx_dropped.fetch_add(1, std::memory_order_relaxed);
                dropped = true;
                newest_dropped = true;
            } else {
                lane->ring[tail & (config::UDP_MAX_QUEUED_DATAGRAMS - 1)]
                    = TxItem { std::move(data), source };
                lane->tail.store(tail + 1, std::memory_order_release);
                lane->queued.store(tail + 1 - lane->head.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
            }
        }

        if (dropped) {
            // 节流日志在一切锁外（注册表锁早已释放）：落盘/控制台阻塞不得
            // 拖住 pacing 线程或 strand。
            const auto now_ns = static_cast<std::int64_t>(util::steady_now_ns());
            const auto last = state->tx_drop_log_ns.load(std::memory_order_relaxed);
            if (last == 0 || now_ns - last >= config::LOG_THROTTLE_INTERVAL_NS) {
                state->tx_drop_log_ns.store(now_ns, std::memory_order_relaxed);
                log_warn_fmt(
                    "event=udp.queue_overflow policy={} limit={} audio_limit={} control_limit={} dropped_total={} peer={}",
                    newest_dropped ? "newest" : "oldest",
                    config::UDP_MAX_QUEUED_DATAGRAMS,
                    config::UDP_MAX_QUEUED_AUDIO_DATAGRAMS,
                    config::UDP_MAX_QUEUED_CONTROL_DATAGRAMS,
                    state->tx_dropped.load(std::memory_order_relaxed),
                    format_host_port(target.address().to_string(), target.port()));
            }
        }
        if (log_level_enabled(LogLevel::Trace)) {
            log_trace_fmt("event=udp.send_queued bytes={} peer={} queue_depth={}",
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
        log_debug_fmt("event=udp.send_failed code={} err=\"{}\"",
            e.code().value(), aqua::log_quote(format_system_error_message(e.code())));
    } catch (const std::exception& e) {
        state->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
        if (need_schedule && lane) {
            lane->scheduled.store(false, std::memory_order_release);
        }
        log_debug_fmt("event=udp.send_failed err=\"{}\"", aqua::log_quote(format_exception_message(e)));
    } catch (...) {
        state->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
        if (need_schedule && lane) {
            lane->scheduled.store(false, std::memory_order_release);
        }
        log_debug("event=udp.send_failed reason=unknown_exception");
    }
}

// 便捷发送：先取默认目标快照（锁内拷贝，避免持锁调用定向发送），再走拷贝语义入队。
void UdpTransport::send(std::span<const std::byte> data)
{
    const auto remote = remote_endpoint();
    if (remote.port() == 0) {
        log_debug("event=udp.send_ignored reason=remote_not_set");
        return;
    }
    send_to(remote, data);
}

// 便捷发送（共享缓冲版）：同上，走 send_to_shared 的零拷贝队列路径。
void UdpTransport::send_shared(std::shared_ptr<const std::vector<std::byte>> data)
{
    const auto remote = remote_endpoint();
    if (remote.port() == 0) {
        log_debug("event=udp.send_shared_ignored reason=remote_not_set");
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
    const auto now_ns = std::chrono::steady_clock::now().time_since_epoch().count();
    for (const auto& [ep, lane] : state->lanes) {
        if (ep == target) {
            lane->last_used_ns.store(now_ns, std::memory_order_relaxed);
            return lane;
        }
    }

    // endpoint 漫游会不断产生新 lane。先回收闲置超时的 lane，再在硬上限上
    // 淘汰最老的“无队列、无在途发送”lane；仍有在途/待发的 lane 由 shared_ptr
    // 保活，map 删除不会截断发送。
    const auto idle = [](const std::shared_ptr<TxLane>& lane) {
        return lane->queued.load(std::memory_order_relaxed) == 0
            && lane->inflight.load(std::memory_order_acquire) == 0;
    };
    const auto idle_timeout_ns
        = std::chrono::duration_cast<std::chrono::nanoseconds>(config::UDP_TX_LANE_IDLE_TIMEOUT)
              .count();
    std::erase_if(state->lanes, [&](const auto& entry) {
        const auto& lane = entry.second;
        const auto last = lane->last_used_ns.load(std::memory_order_relaxed);
        return idle(lane) && last != 0 && now_ns - last >= idle_timeout_ns;
    });
    if (state->lanes.size() >= config::UDP_MAX_TX_LANES) {
        // 硬上限：找最老的空闲 lane 淘汰，避免 endpoint 历史无限增长。
        auto victim = state->lanes.end();
        std::int64_t oldest = std::numeric_limits<std::int64_t>::max();
        for (auto it = state->lanes.begin(); it != state->lanes.end(); ++it) {
            if (!idle(it->second)) {
                continue;
            }
            const auto last = it->second->last_used_ns.load(std::memory_order_relaxed);
            if (last < oldest) {
                oldest = last;
                victim = it;
            }
        }
        if (victim == state->lanes.end()) {
            log_debug("event=udp.lane_limit_reached");
            return nullptr;
        }
        state->lanes.erase(victim);
    }

    auto lane = std::make_shared<TxLane>();
    lane->target = target;
    lane->last_used_ns.store(now_ns, std::memory_order_relaxed);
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
        lane->ring[head & kMask] = TxItem { };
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
            TxItem item { };
            // ACK/control 必须先于积压 audio 出队；否则 pacing 突发时 ACK 会被
            // 音频队列持续阻塞，直接放大 heartbeat miss 与误判路径死亡的风险。
            if (!lane->local.empty()) {
                item = std::move(lane->local.front());
                lane->local.pop_front();
            } else {
                const auto head = lane->head.load(std::memory_order_relaxed);
                if (head != lane->tail.load(std::memory_order_acquire)) {
                    item = std::move(lane->ring[head & kMask]);
                    lane->head.store(head + 1, std::memory_order_release);
                }
            }
            if (item.payload) {
                lane->queued.store(
                    lane->tail.load(std::memory_order_relaxed)
                        - lane->head.load(std::memory_order_relaxed) + lane->local.size(),
                    std::memory_order_relaxed);
                if (log_level_enabled(LogLevel::Trace)) {
                    log_trace_fmt("event=udp.send_started bytes={} peer={} pin_source={}",
                        item.payload->size(),
                        format_host_port(lane->target.address().to_string(), lane->target.port()),
                        item.source.valid() ? "yes" : "no");
                }

                if (item.source.valid()) {
                    // PKTINFO 钉源：sendmsg 同步完成；WouldBlock 时挂 wait_write 重试。
                    // 不走 async_send_to——那条路径无法携带 cmsg 源地址。
                    const auto r = send_datagram_with_info(
                        state->socket, lane->target, *item.payload, item.source);
                    if (r.status == PktInfoSend::Status::Ok) {
                        state->tx_packets.fetch_add(1, std::memory_order_relaxed);
                        state->tx_bytes.fetch_add(r.bytes, std::memory_order_relaxed);
                        if (log_level_enabled(LogLevel::Trace)) {
                            log_trace_fmt("event=udp.send_completed bytes={}", r.bytes);
                        }
                        continue;
                    }
                    if (r.status == PktInfoSend::Status::WouldBlock) {
                        lane->sending = true;
                        lane->inflight.fetch_add(1, std::memory_order_acq_rel);
                        auto payload = item.payload;
                        const auto source = item.source;
                        const auto target = lane->target;
                        try {
                            state->socket.async_wait(asio::ip::udp::socket::wait_write,
                                asio::bind_executor(state->strand,
                                    [state, lane, payload, source, target](
                                        const asio::error_code& wait_ec) {
                                        lane->sending = false;
                                        lane->inflight.fetch_sub(1, std::memory_order_acq_rel);
                                        if (wait_ec) {
                                            const bool expected_shutdown
                                                = wait_ec == asio::error::operation_aborted
                                                && state->stopped.load(std::memory_order_acquire);
                                            if (!expected_shutdown) {
                                                state->tx_errors.fetch_add(1, std::memory_order_relaxed);
                                            }
                                        } else {
                                            const auto rr = send_datagram_with_info(
                                                state->socket, target, *payload, source);
                                            if (rr.status == PktInfoSend::Status::Ok) {
                                                state->tx_packets.fetch_add(1, std::memory_order_relaxed);
                                                state->tx_bytes.fetch_add(rr.bytes, std::memory_order_relaxed);
                                            } else if (rr.status == PktInfoSend::Status::Error) {
                                                // 钉源失败：同同步路径退回内核选源，保证包不丢。
                                                const auto fb = send_datagram_with_info(
                                                    state->socket, target, *payload, ReplySource { });
                                                if (fb.status == PktInfoSend::Status::Ok) {
                                                    state->tx_packets.fetch_add(1, std::memory_order_relaxed);
                                                    state->tx_bytes.fetch_add(fb.bytes, std::memory_order_relaxed);
                                                    log_debug_fmt(
                                                        "event=udp.pinned_send_fallback err=\"{}\"",
                                                        aqua::log_quote(format_system_error_message(
                                                            rr.ec ? rr.ec : asio::error::no_buffer_space)));
                                                } else {
                                                    state->tx_errors.fetch_add(1, std::memory_order_relaxed);
                                                    const auto now_ns = static_cast<std::int64_t>(
                                                        util::steady_now_ns());
                                                    auto last = state->tx_error_log_ns.load(
                                                        std::memory_order_relaxed);
                                                    if (last == 0
                                                        || now_ns - last >= config::LOG_THROTTLE_INTERVAL_NS) {
                                                        state->tx_error_log_ns.store(now_ns,
                                                            std::memory_order_relaxed);
                                                        log_debug_fmt(
                                                            "event=udp.send_failed err=\"{}\" errors_total={}",
                                                            aqua::log_quote(format_system_error_message(
                                                                fb.ec ? fb.ec
                                                                      : (rr.ec ? rr.ec : asio::error::no_buffer_space))),
                                                            state->tx_errors.load(std::memory_order_relaxed));
                                                    }
                                                }
                                            } else {
                                                // 重试后仍不可写（极罕见）：计错丢弃。
                                                state->tx_errors.fetch_add(1, std::memory_order_relaxed);
                                                const auto now_ns = static_cast<std::int64_t>(
                                                    util::steady_now_ns());
                                                auto last = state->tx_error_log_ns.load(
                                                    std::memory_order_relaxed);
                                                if (last == 0
                                                    || now_ns - last >= config::LOG_THROTTLE_INTERVAL_NS) {
                                                    state->tx_error_log_ns.store(now_ns,
                                                        std::memory_order_relaxed);
                                                    log_debug_fmt(
                                                        "event=udp.send_failed err=\"{}\" errors_total={}",
                                                        aqua::log_quote(format_system_error_message(
                                                            rr.ec ? rr.ec : asio::error::no_buffer_space)),
                                                        state->tx_errors.load(std::memory_order_relaxed));
                                                }
                                            }
                                        }
                                        pump_lane(state, lane);
                                    }));
                            return;
                        } catch (const std::exception& e) {
                            lane->sending = false;
                            lane->inflight.fetch_sub(1, std::memory_order_acq_rel);
                            state->tx_dropped.fetch_add(1, std::memory_order_relaxed);
                            state->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
                            log_error_fmt("event=udp.send_initiate_failed err=\"{}\"",
                                aqua::log_quote(format_exception_message(e)));
                            initiate_failed = true;
                        } catch (...) {
                            lane->sending = false;
                            lane->inflight.fetch_sub(1, std::memory_order_acq_rel);
                            state->tx_dropped.fetch_add(1, std::memory_order_relaxed);
                            state->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
                            log_error("event=udp.send_initiate_failed reason=unknown_exception");
                            initiate_failed = true;
                        }
                        continue;
                    }
                    // 钉源失败（地址已消失 / 平台拒绝）：退回内核选源再试一次，
                    // 保证包不丢——严格防火墙场景下源不对称会被丢，但比完全不发强。
                    const auto fallback = send_datagram_with_info(
                        state->socket, lane->target, *item.payload, ReplySource { });
                    if (fallback.status == PktInfoSend::Status::Ok) {
                        state->tx_packets.fetch_add(1, std::memory_order_relaxed);
                        state->tx_bytes.fetch_add(fallback.bytes, std::memory_order_relaxed);
                        log_debug_fmt(
                            "event=udp.pinned_send_fallback err=\"{}\"",
                            aqua::log_quote(format_system_error_message(
                                r.ec ? r.ec : asio::error::no_buffer_space)));
                        continue;
                    }
                    state->tx_errors.fetch_add(1, std::memory_order_relaxed);
                    {
                        const auto now_ns = static_cast<std::int64_t>(util::steady_now_ns());
                        auto last = state->tx_error_log_ns.load(std::memory_order_relaxed);
                        if (last == 0 || now_ns - last >= config::LOG_THROTTLE_INTERVAL_NS) {
                            state->tx_error_log_ns.store(now_ns, std::memory_order_relaxed);
                            log_debug_fmt("event=udp.send_failed err=\"{}\" errors_total={}",
                                aqua::log_quote(format_system_error_message(
                                    fallback.ec ? fallback.ec : (r.ec ? r.ec : asio::error::no_buffer_space))),
                                state->tx_errors.load(std::memory_order_relaxed));
                        }
                    }
                    continue;
                }

                // 无 source：async_send_to 快路径（client / 单地址默认）。
                lane->sending = true;
                lane->inflight.fetch_add(1, std::memory_order_acq_rel);
                try {
                    // payload 由完成回调捕获保活：即使 stop() 与在途发送并发，
                    // 缓冲也有效到回调运行结束（in-flight 永不因溢出被移除）。
                    auto payload = item.payload;
                    state->socket.async_send_to(
                        asio::buffer(*payload), lane->target,
                        asio::bind_executor(state->strand,
                            [state, lane, payload](const asio::error_code& ec, std::size_t sent) {
                                lane->sending = false;
                                lane->inflight.fetch_sub(1, std::memory_order_acq_rel);
                                if (ec) {
                                    const bool expected_shutdown = ec == asio::error::operation_aborted
                                        && state->stopped.load(std::memory_order_acquire);
                                    if (!expected_shutdown) {
                                        state->tx_errors.fetch_add(1, std::memory_order_relaxed);
                                    }
                                    if (ec != asio::error::operation_aborted
                                        && !state->stopped.load(std::memory_order_acquire)) {
                                        const auto now_ns
                                            = static_cast<std::int64_t>(util::steady_now_ns());
                                        auto last = state->tx_error_log_ns.load(std::memory_order_relaxed);
                                        if (last == 0 || now_ns - last >= config::LOG_THROTTLE_INTERVAL_NS) {
                                            state->tx_error_log_ns.store(now_ns, std::memory_order_relaxed);
                                            log_debug_fmt(
                                                "event=udp.send_failed err=\"{}\" errors_total={}",
                                                aqua::log_quote(format_system_error_message(ec)),
                                                state->tx_errors.load(std::memory_order_relaxed));
                                        }
                                    }
                                } else {
                                    state->tx_packets.fetch_add(1, std::memory_order_relaxed);
                                    state->tx_bytes.fetch_add(sent, std::memory_order_relaxed);
                                    if (log_level_enabled(LogLevel::Trace)) {
                                        log_trace_fmt("event=udp.send_completed bytes={}", sent);
                                    }
                                }
                                pump_lane(state, lane);
                            }));
                    return; // 完成回调驱动下一项
                } catch (const std::exception& e) {
                    lane->sending = false;
                    lane->inflight.fetch_sub(1, std::memory_order_acq_rel);
                    state->tx_dropped.fetch_add(1, std::memory_order_relaxed);
                    state->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
                    log_error_fmt("event=udp.send_initiate_failed err=\"{}\"", aqua::log_quote(format_exception_message(e)));
                    initiate_failed = true; // 落到下方清空退出（与旧实现"发起失败即清空"同语义）。
                } catch (...) {
                    lane->sending = false;
                    lane->inflight.fetch_sub(1, std::memory_order_acq_rel);
                    state->tx_dropped.fetch_add(1, std::memory_order_relaxed);
                    state->tx_enqueue_failures.fetch_add(1, std::memory_order_relaxed);
                    log_error("event=udp.send_initiate_failed reason=unknown_exception");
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
    log_debug("event=udp.stop_requested component=transport");
    state->open.store(false, std::memory_order_release);

    try {
        // close 必须与 async_send_to / async_receive_from 在同一 strand 串行
        // 执行，这里只 post，不在调用方线程直接碰 socket。
        asio::post(state->strand, [state] { close_state(state); });
    } catch (const std::system_error& e) {
        log_debug_fmt("event=udp.stop_enqueue_failed code={} err=\"{}\"",
            e.code().value(), aqua::log_quote(format_system_error_message(e.code())));
    } catch (const std::exception& e) {
        // post 失败（极少见，如 executor 不再可用）：不跨线程直接操作 socket，
        // 避免破坏 strand 的并发边界；最终由 State 析构关闭底层句柄。此时调用方
        // 应保持 io_context 运行直到关闭任务可执行，或在 stop() 后尽快析构 transport。
        log_debug_fmt("event=udp.stop_enqueue_failed err=\"{}\"", aqua::log_quote(format_exception_message(e)));
    } catch (...) {
        log_debug("event=udp.stop_enqueue_failed reason=unknown_exception");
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
    log_debug("event=udp.socket_closed");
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

ReplySource UdpTransport::current_recv_local() const noexcept
{
    return state_->recv_local;
}

// 聚合统计快照。计数项均为 relaxed 读，多线程下是近似值；tx_queue_depth 是
// 所有 lane 待发深度之和（当前为 per-target 合计口径，仍不含 in-flight）。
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
    //
    // 收包用 async_wait(wait_read) + 非阻塞 recvmsg：只有 recvmsg 能带回
    // PKTINFO「本端目的地址/入接口」，回包源钉扎依赖它。EAGAIN（惊醒）只重投。
    state->socket.async_wait(asio::ip::udp::socket::wait_read,
        asio::bind_executor(state->strand,
            [state](const asio::error_code& wait_ec) {
                if (wait_ec) {
                    const auto& ec = wait_ec;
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
                        log_debug_fmt("event=udp.recv_error err=\"{}\" consecutive=1",
                            aqua::log_quote(format_system_error_message(ec)));
                    } else {
                        log_trace_fmt("event=udp.recv_error err=\"{}\" consecutive={}",
                            aqua::log_quote(format_system_error_message(ec)), consec);
                    }
                    if (state->socket.is_open()) {
                        if (consec >= config::UDP_RX_BACKOFF_THRESHOLD) {
                            const auto shift = std::min<std::uint32_t>(
                                consec - config::UDP_RX_BACKOFF_THRESHOLD, 5u);
                            const auto delay_ms = std::min<std::uint32_t>(
                                config::UDP_RX_BACKOFF_MAX_MS,
                                config::UDP_RX_BACKOFF_BASE_MS << shift);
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

                const bool v6 = state->local_endpoint.address().is_v6();
                const auto rx = recv_datagram_with_info(state->socket, state->recv_buf, v6);
                if (rx.status == PktInfoRecv::Status::WouldBlock) {
                    do_receive(state);
                    return;
                }
                if (rx.status == PktInfoRecv::Status::Error) {
                    const auto& ec = rx.ec;
                    // 与旧 async_receive_from 错误路径同一套退避/分类。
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
                        log_debug_fmt("event=udp.recv_error err=\"{}\" consecutive=1",
                            aqua::log_quote(format_system_error_message(ec)));
                    } else {
                        log_trace_fmt("event=udp.recv_error err=\"{}\" consecutive={}",
                            aqua::log_quote(format_system_error_message(ec)), consec);
                    }
                    if (state->socket.is_open()) {
                        if (consec >= config::UDP_RX_BACKOFF_THRESHOLD) {
                            const auto shift = std::min<std::uint32_t>(
                                consec - config::UDP_RX_BACKOFF_THRESHOLD, 5u);
                            const auto delay_ms = std::min<std::uint32_t>(
                                config::UDP_RX_BACKOFF_MAX_MS,
                                config::UDP_RX_BACKOFF_BASE_MS << shift);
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
                            do_receive(state);
                        }
                    } else {
                        state->receiving = false;
                    }
                    return;
                }

                state->recv_endpoint = rx.sender;
                state->recv_local = rx.local;
                const auto bytes = rx.bytes;

                // 成功收包：更新统计后上交回调。
                if (log_level_enabled(LogLevel::Trace)) {
                    log_trace_fmt("event=udp.datagram bytes={} peer={} local={}", bytes,
                        format_host_port(state->recv_endpoint.address().to_string(), state->recv_endpoint.port()),
                        rx.local.valid()
                            ? format_host_port(rx.local.address.to_string(), 0)
                            : std::string("-"));
                }
                state->rx_packets.fetch_add(1, std::memory_order_relaxed);
                state->rx_bytes.fetch_add(bytes, std::memory_order_relaxed);
                // 成功收包：连续错误计数归零（只有"持续失败"才退避）。若刚从错误态
                // 恢复，记一条 debug 与上面的首错配对，便于排障且不刷屏。
                const auto prev_errors = state->rx_consecutive_errors.exchange(
                    0, std::memory_order_relaxed);
                if (prev_errors > 1) {
                    log_debug_fmt("event=udp.recv_recovered consecutive_errors={}", prev_errors);
                }

                if (state->handler) {
                    try {
                        state->handler(state->recv_endpoint,
                            std::span<const std::byte> { state->recv_buf.data(), bytes });
                    } catch (const std::exception& e) {
                        // 用户回调不能把异常带出 asio handler，否则 IO 线程会
                        // 直接 terminate，表现为"网络突然静默"。继续保活接收循环。
                        log_error_fmt("event=udp.receive_handler_failed err=\"{}\"", aqua::log_quote(format_exception_message(e)));
                    } catch (...) {
                        log_error("event=udp.receive_handler_failed reason=unknown_exception");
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
