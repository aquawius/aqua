#include "aqua/net/udp/udp_server.h"

#include "aqua/config/diagnostics_config.h"
#include "aqua/logger/logger.h"
#include "aqua/net/address/address_utils.h"
#include "aqua/net/udp/network_frame.h"
#include "aqua/util/steady_time.h"

#include <algorithm>
#include <chrono>
#include <utility>

// Server 音频实时链诊断开关：broadcast 跑在 paced dispatcher worker 线程上。
#ifndef AQUA_SERVER_RT_DEBUG_LOG
#define AQUA_SERVER_RT_DEBUG_LOG 0
#endif

namespace aqua::net {

UdpServer::State::State(std::shared_ptr<session::SessionManager> sess)
    : sessions(std::move(sess))
{
}

UdpServer::UdpServer(asio::io_context& ioc, std::shared_ptr<session::SessionManager> sessions)
    : v4_transport_(std::make_shared<UdpTransport>(ioc))
    , v6_transport_(std::make_shared<UdpTransport>(ioc))
    , state_(std::make_shared<State>(std::move(sessions)))
{
    state_->v4_transport = v4_transport_;
    state_->v6_transport = v6_transport_;
    log_debug("event=udp.server_created");
}

UdpServer::~UdpServer()
{
    stop();
}

UdpBindOutcome UdpServer::bind(const UdpBindPlan& plan)
{
    UdpBindOutcome outcome;
    log_debug_fmt("event=udp.bind_requested v4={} v6={} port={}",
        plan.v4 ? plan.v4->address : std::string("<disabled>"),
        plan.v6 ? plan.v6->address : std::string("<disabled>"), plan.port);

    // 端口 0 = 让 OS 选**一次**，两族共用同一个 —— plan 的契约就是"两族同端口"，
    // 所以 v6 必须跟随 v4 实际拿到的端口，而不是各自要一个临时端口。
    std::uint16_t v6_port = plan.port;

    if (plan.v4) {
        if (const auto bound = v4_transport_->bind(plan.v4->address, plan.port); !bound) {
            outcome.v4_error = bound.error();
            log_error_fmt("event=udp.bind_failed family=v4 local={} err={}",
                format_host_port(plan.v4->address, plan.port), net_error_name(bound.error()));
        } else {
            state_->v4_bound.store(true, std::memory_order_release);
            outcome.served.v4 = true;
            if (plan.port == 0) {
                v6_port = v4_transport_->local_endpoint().port();
            }
            // 打印**实际**端口而不是请求值：port==0 时 v4 拿到的是 OS 分配值，
            // 而日志里写 0 会让排查者以为绑定到了端口 0（也会掩盖"两族是否真的同端口"）。
            log_info_fmt("event=udp.bind family=v4 local={}",
                format_host_port(plan.v4->address, v4_transport_->local_endpoint().port()));
        }
    }
    if (plan.v6) {
        if (const auto bound = v6_transport_->bind(plan.v6->address, v6_port); !bound) {
            outcome.v6_error = bound.error();
            log_error_fmt("event=udp.bind_failed family=v6 local={} err={}",
                format_host_port(plan.v6->address, v6_port), net_error_name(bound.error()));
        } else {
            state_->v6_bound.store(true, std::memory_order_release);
            outcome.served.v6 = true;
            // v6_only=true 由 UdpTransport 保证：这是"两族同端口共存"的前提，
            // 也是"原生 v6 与 ::ffff: 两种表示不混入系统"的前提。
            // 端口同理用实际值（v6 跟随 v4 时 v6_port 就是那个值）。
            log_info_fmt("event=udp.bind family=v6 local={} v6_only=true",
                format_host_port(plan.v6->address, v6_transport_->local_endpoint().port()));
        }
    }

    log_info_fmt("event=udp.bind_outcome served={} v4_failed={} v6_failed={}",
        outcome.served.to_string(), outcome.v4_error.has_value() ? "yes" : "no",
        outcome.v6_error.has_value() ? "yes" : "no");
    return outcome;
}

std::expected<void, NetError> UdpServer::bind(const std::string& bind_ip, std::uint16_t port)
{
    asio::ip::address address { };
    try {
        address = ::aqua::net::parse_ip_address(bind_ip);
    } catch (const std::exception& e) {
        log_error_fmt("event=udp.bind_rejected address=\"{}\" err=\"{}\"", aqua::log_quote(bind_ip),
            aqua::log_quote(format_exception_message(e)));
        return std::unexpected(NetError::InvalidEndpoint);
    }

    UdpBindTarget target { bind_ip, true };
    UdpBindPlan plan;
    plan.port = port;
    // 族判定用**原生形态**（不是 effective_family）：::ffff:a.b.c.d 归一化后算 v4，
    // 但它的文本形态会让 UdpTransport 开出 AF_INET6 socket —— 那与"放进 v4 槽"矛盾。
    // 这类地址没有自洽的归宿，直接拒绝：本适配器只服务"写清楚是哪一族"的调用方。
    if (is_native_family(address, IpFamily::V6)) {
        plan.v6 = std::move(target);
    } else if (is_native_family(address, IpFamily::V4)) {
        plan.v4 = std::move(target);
    } else {
        log_error_fmt("event=udp.bind_rejected address=\"{}\" reason=v4_mapped_ipv6_literal",
            aqua::log_quote(bind_ip));
        return std::unexpected(NetError::InvalidEndpoint);
    }

    const auto outcome = bind(plan);
    if (plan.v4 && outcome.v4_error) {
        return std::unexpected(*outcome.v4_error);
    }
    if (plan.v6 && outcome.v6_error) {
        return std::unexpected(*outcome.v6_error);
    }
    if (outcome.served.empty()) {
        return std::unexpected(NetError::BindFailed);
    }
    return { };
}

std::expected<void, NetError> UdpServer::start()
{
    const auto st = state_;
    if (st->served().empty()) {
        log_error("event=udp.start_rejected reason=no_family_bound");
        return std::unexpected(NetError::NotOpen);
    }

    for (const auto family : { IpFamily::V4, IpFamily::V6 }) {
        const auto transport = st->transport_for(family);
        if (!transport) {
            continue;
        }
        const auto local = transport->local_endpoint();
        log_debug_fmt("event=udp.receive_config family={} local={}",
            ip_family_name(family),
            format_host_port(local.address().to_string(), local.port()));

        // handler 捕获"它自己那条 transport"与自己的族：ACK 必须从收到包的同一条
        // socket 回去。NAT 映射绑定在 (本地端口, 远端, 协议族) 上，换一条 socket
        // 回包会直接丢；族则显式下传（不从地址反推），供 SessionManager 做族粘性判断。
        const std::weak_ptr<State> weak_st = st;
        const std::weak_ptr<UdpTransport> weak_transport = transport;
        const auto started = transport->start_receive(
            [weak_st, weak_transport, family](const asio::ip::udp::endpoint& sender, std::span<const std::byte> data) {
                // handler 处于 transport→State→handler 的所有权链内，绝不能强捕获
                // transport；server 析构后晚到回调直接失效。ACK 仍从锁定到的同一条
                // transport/socket 回包，保持 NAT endpoint 的 socket 归属。
                const auto transport = weak_transport.lock();
                const auto st = weak_st.lock();
                if (!transport || !st) {
                    return;
                }
                const auto frame = NetworkFrame::decode(data);
                if (!frame) {
                    st->malformed_datagrams.fetch_add(1, std::memory_order_relaxed);
                    log_trace_fmt("event=udp.malformed_dropped bytes={}", data.size());
                    return;
                }
                if (frame->type() == PacketType::Heartbeat) {
                    // client→server 唯一包型：首包建立 association（Created→Connected），
                    // 之后只刷新 endpoint（NAT 重绑/漫游时静默跟随，不碰 last_seen）。
                    // 每个合法 heartbeat 都回 HeartbeatAck：首包是建连确认，之后是
                    // 路径探活回执（client 两阶段都做 ACK 跟踪，无 ACK 即路径死亡）。
                    // 未知 session 一律拒绝（不回 ACK）。
                    st->heartbeat_received.fetch_add(1, std::memory_order_relaxed);
                    st->heartbeat_received_for(family).fetch_add(1, std::memory_order_relaxed);
                    if (aqua::log_level_enabled(aqua::LogLevel::Trace)) {
                        log_trace_fmt("event=udp.heartbeat session=0x{:08X} sender={} bytes={}",
                            frame->session_id(), sender.address().to_string(), data.size());
                    }
                    using aqua::session::SessionManager;
                    switch (st->sessions->on_heartbeat(frame->session_id(), sender, family,
                        transport->current_recv_local())) {
                    case SessionManager::HeartbeatOutcome::Rejected:
                        st->heartbeat_rejected.fetch_add(1, std::memory_order_relaxed);
                        st->heartbeat_rejected_for(family).fetch_add(1, std::memory_order_relaxed);
                        if (aqua::log_level_enabled(aqua::LogLevel::Debug)) {
                            log_debug_fmt("event=udp.heartbeat_rejected session=0x{:08X} sender={}",
                                frame->session_id(), sender.address().to_string());
                        }
                        return;
                    case SessionManager::HeartbeatOutcome::Refreshed:
                        if (aqua::log_level_enabled(aqua::LogLevel::Trace)) {
                            log_trace_fmt("event=udp.heartbeat_refreshed session=0x{:08X} sender={}",
                                frame->session_id(), sender.address().to_string());
                        }
                        break; // 落到下方统一回 ACK（路径探活回执）
                    case SessionManager::HeartbeatOutcome::Established:
                        log_info_fmt(
                            "event=udp.session_established session=0x{:08X} sender={} family={}",
                            frame->session_id(),
                            format_host_port(sender.address().to_string(), sender.port()),
                            ip_family_name(sender.address().is_v6() ? IpFamily::V6
                                                                    : IpFamily::V4));
                        break;
                    }
                    const auto ack = NetworkFrame::heartbeat_ack(frame->session_id()).encode();
                    // 回包源 = 本包目的地址（PKTINFO）：「从哪来的包就从哪个地址回」。
                    // 多 IPv6 地址主机上否则内核选源漂移，严格 SPI 会丢回程。
                    transport->send_to(sender, ack, transport->current_recv_local());
                    st->heartbeat_ack_attempts.fetch_add(1, std::memory_order_relaxed);
                    log_trace_fmt("event=udp.heartbeat_ack_queued session=0x{:08X}", frame->session_id());
                    return;
                }
                st->non_heartbeat_datagrams.fetch_add(1, std::memory_order_relaxed);
                log_trace_fmt("event=udp.non_heartbeat_ignored bytes={}", data.size());
                return;
            });
        if (!started) {
            // 留下"绑定了但收不到"的半个数据面是最难诊断的状态（客户端会一直
            // 收不到 ACK 而服务端毫无察觉），因此整体回滚并让上层启动失败。
            log_error_fmt("event=udp.receive_start_failed family={} err={}", ip_family_name(family),
                net_error_name(started.error()));
            stop();
            return started;
        }
    }

    log_debug_fmt("event=udp.receive_loops_started served={}", st->served().to_string());
    return { };
}

void UdpServer::stop() noexcept
{
    log_debug("event=udp.stop_requested component=server");
    v4_transport_->stop();
    v6_transport_->stop();
}

std::optional<std::size_t> UdpServer::broadcast_to(std::uint32_t stream_id,
    std::shared_ptr<const std::vector<std::byte>> datagram) noexcept
{
    if (!datagram || datagram->empty()) {
        return std::nullopt;
    }
    try {
        const auto st = state_;
        const auto recipients = st->sessions->connected_snapshot();
        std::size_t delivered = 0;
        for (const auto& session : *recipients) {
            // 精确匹配：stream_id 0 的会话是"尚未完成协商"的会话，它不属于任何
            // 一条流，不能把每条流的音频都发一份（否则它绑定后会重复收到音频，
            // 而未绑定的窗口里也听到了不属于它的编码）。
            if (session.stream_id != stream_id) {
                continue;
            }
            const auto transport = st->transport_for(session.family);
            if (!transport) {
                continue;
            }
            transport->send_to_shared(session.endpoint, datagram, session.reply_source);
            ++delivered;
        }
        return delivered;
    } catch (const std::exception& e) {
        const auto now_ns = static_cast<std::int64_t>(util::steady_now_ns());
        const auto last = state_->broadcast_error_log_ns.load(std::memory_order_relaxed);
        if (last == 0 || now_ns - last >= config::LOG_THROTTLE_INTERVAL_NS) {
            state_->broadcast_error_log_ns.store(now_ns, std::memory_order_relaxed);
            log_warn_fmt("event=udp.broadcast_to_failed err=\"{}\" throttle=\"{}\"", aqua::log_quote(format_exception_message(e)),
                aqua::log_quote(last == 0 ? "first" : "throttled 1/s"));
        }
        return std::nullopt;
    } catch (...) {
        log_warn("event=udp.broadcast_to_failed reason=unknown_exception");
        return std::nullopt;
    }
}

std::optional<std::size_t> UdpServer::broadcast(std::shared_ptr<const std::vector<std::byte>> datagram) noexcept
{
    if (!datagram || datagram->empty()) {
        return std::nullopt;
    }

    try {
        const auto st = state_;
        // 不可变快照：读侧只做一次 shared_ptr 拷贝，不碰 SessionManager 的 mutex
        // （旧写法每包取shared_lock 并遍历整张 map，会被同锁上的 on_heartbeat /
        // remove_expired 写者挡住——发送线程被推迟即 pacing 抖动，抖动会被对端
        // 测成 jitter → 抬 target → 延迟上升）。
        // 允许陈旧：快照只在建连/断开/漫游时重建，刚断开的 session 可能多收一包。
        const auto recipients = st->sessions->connected_snapshot();
#if AQUA_SERVER_RT_DEBUG_LOG
        std::vector<asio::ip::udp::endpoint> delivered_endpoints;
        delivered_endpoints.reserve(recipients->size());
#endif
        std::size_t delivered = 0;
        for (const auto& session : *recipients) {
            // 路由键 = 会话记录的族。它与 endpoint 由同一条 socket 在同一把锁内
            // 一起写入（INV-2），因此永不发散；换 socket 发既会打破 NAT 映射，
            // 也可能直接 EAFNOSUPPORT。
            const auto transport = st->transport_for(session.family);
            if (!transport) {
                // 该族数据面未服务（理论上不该存在这样的 session）；跳过而不是
                // 硬发，否则会在 AF_INET6 socket 上用 AF_INET 目标抛 EAFNOSUPPORT。
                log_trace_fmt("event=udp.broadcast_skipped session=0x{:08X} reason=family_not_served",
                    session.session_id);
                continue;
            }
            transport->send_to_shared(session.endpoint, datagram, session.reply_source);
            ++delivered;
#if AQUA_SERVER_RT_DEBUG_LOG
            delivered_endpoints.push_back(session.endpoint);
#endif
        }
#if AQUA_SERVER_RT_DEBUG_LOG
        // 接收端集合变化才打（首播 + 成员增减/漫游）：逐包打地址 274Hz×N 没人看，
        // 逐包计数由 dispatcher 的 sent 行覆盖。
        {
            bool changed = delivered_endpoints.size() != last_broadcast_endpoints_.size();
            if (!changed) {
                for (std::size_t i = 0; i < delivered_endpoints.size(); ++i) {
                    if (delivered_endpoints[i] != last_broadcast_endpoints_[i]) {
                        changed = true;
                        break;
                    }
                }
            }
            if (changed) {
                last_broadcast_endpoints_ = delivered_endpoints;
                std::string endpoints;
                for (const auto& ep : delivered_endpoints) {
                    if (!endpoints.empty()) {
                        endpoints += ',';
                    }
                    endpoints += format_host_port(ep.address().to_string(), ep.port());
                }
                log_debug_fmt("event=udp.broadcast_recipients_changed n={} peers=\"{}\"",
                    delivered_endpoints.size(), aqua::log_quote(endpoints));
            }
        }
#endif
        return delivered;
    } catch (const std::exception& e) {
        const auto now_ns = static_cast<std::int64_t>(util::steady_now_ns());
        const auto last = state_->broadcast_error_log_ns.load(std::memory_order_relaxed);
        if (last == 0 || now_ns - last >= config::LOG_THROTTLE_INTERVAL_NS) {
            state_->broadcast_error_log_ns.store(now_ns, std::memory_order_relaxed);
            log_warn_fmt("event=udp.broadcast_failed err=\"{}\" throttle=\"{}\"", aqua::log_quote(format_exception_message(e)),
                aqua::log_quote(last == 0 ? "first" : "throttled 1/s"));
        }
        return std::nullopt;
    } catch (...) {
        log_warn("event=udp.broadcast_failed reason=unknown_exception");
        return std::nullopt;
    }
}

UdpTransportStats UdpServer::stats(IpFamily family) const noexcept
{
    const auto st = state_;
    const auto transport = st->transport_for(family);
    return transport ? transport->stats() : UdpTransportStats { };
}

UdpTransportStats UdpServer::stats() const noexcept
{
    // 两族合计：计数逐项相加；tx_queue_depth 是瞬时量，取较大者（相加无意义）。
    auto total = stats(IpFamily::V4);
    const auto v6 = stats(IpFamily::V6);
    total.rx_packets += v6.rx_packets;
    total.rx_bytes += v6.rx_bytes;
    total.rx_errors += v6.rx_errors;
    total.rx_unreachable += v6.rx_unreachable;
    total.tx_packets += v6.tx_packets;
    total.tx_bytes += v6.tx_bytes;
    total.tx_errors += v6.tx_errors;
    total.tx_dropped += v6.tx_dropped;
    total.tx_enqueue_failures += v6.tx_enqueue_failures;
    total.tx_queue_depth = std::max(total.tx_queue_depth, v6.tx_queue_depth);
    // 退避状态与错误码是"状态量/最近一次"，不是可累加的计数：取较大者
    // （"正在退避"）/ 取非零的那个（错误码）。与 server_diagnostics_snapshot.h 里
    // 那份合并口径保持一致——**两份实现必须同口径**，否则同一份数据在 CLI 与
    // C API 两侧会读出不同的结论（v6 才是出问题的族时尤其明显）。
    total.rx_consecutive_errors = std::max(total.rx_consecutive_errors, v6.rx_consecutive_errors);
    if (total.rx_last_error_code == 0) {
        total.rx_last_error_code = v6.rx_last_error_code;
    }
    return total;
}

asio::ip::udp::endpoint UdpServer::local_endpoint(IpFamily family) const noexcept
{
    const auto st = state_;
    const auto transport = st->transport_for(family);
    return transport ? transport->local_endpoint() : asio::ip::udp::endpoint { };
}

asio::ip::udp::endpoint UdpServer::local_endpoint() const noexcept
{
    const auto st = state_;
    if (st->v4_bound.load(std::memory_order_acquire)) {
        return v4_transport_->local_endpoint();
    }
    if (st->v6_bound.load(std::memory_order_acquire)) {
        return v6_transport_->local_endpoint();
    }
    return { };
}

FamilySet UdpServer::served_families() const noexcept
{
    return state_->served();
}

std::uint64_t UdpServer::heartbeat_received() const noexcept { return state_->heartbeat_received.load(std::memory_order_relaxed); }
std::uint64_t UdpServer::heartbeat_rejected() const noexcept { return state_->heartbeat_rejected.load(std::memory_order_relaxed); }
std::uint64_t UdpServer::heartbeat_received(IpFamily family) const noexcept
{
    return state_->heartbeat_received_for(family).load(std::memory_order_relaxed);
}
std::uint64_t UdpServer::heartbeat_rejected(IpFamily family) const noexcept
{
    return state_->heartbeat_rejected_for(family).load(std::memory_order_relaxed);
}
std::uint64_t UdpServer::sessions_established() const noexcept { return state_->sessions->stats().connected; }
std::uint64_t UdpServer::sessions_refreshed() const noexcept { return state_->sessions->stats().refreshed; }
std::uint64_t UdpServer::heartbeat_ack_attempts() const noexcept { return state_->heartbeat_ack_attempts.load(std::memory_order_relaxed); }
std::uint64_t UdpServer::malformed_datagrams() const noexcept { return state_->malformed_datagrams.load(std::memory_order_relaxed); }
std::uint64_t UdpServer::non_heartbeat_datagrams() const noexcept { return state_->non_heartbeat_datagrams.load(std::memory_order_relaxed); }

} // namespace aqua::net
