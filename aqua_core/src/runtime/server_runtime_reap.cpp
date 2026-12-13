#include "aqua/runtime/server_runtime.h"

#include "aqua/config/runtime_config.h"
#include "aqua/logger/logger.h"

#include <asio.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <format>
#include <memory>
#include <string>

namespace aqua::runtime {

// UDP 收包健康观测（语义告警）。在 reap 周期（默认 200ms）上跑，只在“有人在等我们、
// 却持续零 heartbeat”时告警 —— 这是“socket 开着却收不到包”唯一可观测的信号。
// 与 SessionManager 的超时清理互补：session 会正常过期，但被毒化的 socket 不会自愈，
// 于是表现为“session 正常删除、新 client 却永远握不上手”（见 udp_transport.cpp 里
// SIO_UDP_CONNRESET 的注释）。
void ServerRuntime::check_udp_receive_health(ReapState& reap, std::chrono::milliseconds interval) const
{
    // 告警门限按**时长**表达、再按本次 reap 周期换算成拍数，而不是写死拍数 ——
    // 否则调 SESSION_REAP_INTERVAL 会顺手破坏校准。曾经的坑：这里是"连续 3 拍"，
    // 而 reap 周期由 1000ms 改成 200ms 后，3 拍 = 600ms < HEARTBEAT_INTERVAL(1000ms)，
    // 于是健康链路在每个心跳间隙都误报一次"收包路径已死"、下一拍又"恢复"，每秒抖一次。
    // 3s ≈ 3×心跳周期：容得起身旁两次丢心跳的抖动，又早于 SESSION_TIMEOUT(5s) 预警。
    constexpr auto silent_warn_duration = config::SERVER_SILENT_WARN_DURATION;
    constexpr auto silent_repeat_duration = config::SERVER_SILENT_WARN_REPEAT_INTERVAL;
    const std::int64_t tick_ms = interval.count() > 0 ? static_cast<std::int64_t>(interval.count()) : 1;
    const auto ceil_div = [](std::int64_t num, std::int64_t den) { return (num + den - 1) / den; };
    std::int64_t warn_ticks = ceil_div(silent_warn_duration.count(), tick_ms);
    if (warn_ticks < 1) {
        warn_ticks = 1;
    }
    std::int64_t repeat_ticks = ceil_div(silent_repeat_duration.count(), tick_ms);
    if (repeat_ticks <= warn_ticks) {
        repeat_ticks = warn_ticks + 1;
    }
    const std::uint32_t kSilentWarnTicks = static_cast<std::uint32_t>(warn_ticks);
    const std::uint32_t kSilentRepeatTicks = static_cast<std::uint32_t>(repeat_ticks);

    const auto served = udp_.served_families();
    const auto connected = sessions_->connected_family_counts();
    const auto pending = sessions_->pending_family_counts();
    const auto waiting_v4 = connected.v4 + pending.v4;
    const auto waiting_v6 = connected.v6 + pending.v6;

    // 三个探针：v4 / v6 / "族未定"的 pending 桶。
    //
    // 为什么闸门必须**逐族**：原来的闸门是"合计 heartbeat 冻结"。v4 在滴答时它永远不
    // 满足，于是"v6 收包路径已死"——双栈下最可能的故障形状（该族被防火墙挡住、或客户端
    // 其实从另一族打过来）——没有任何告警（INV-6）。
    //
    // 为什么必须有第三个桶：还没收到首包的 session 在 connected_family_counts 里不属于
    // 任何一族，而它们恰恰是"控制面连上了、UDP 打不通"的那批人。只有 Connect 期记下的
    // expected_family 能把它们归到 v4/v6；peer 族解析失败的那部分（fail-open 路径）只能
    // 整体计一桶，否则这种情形会彻底静默。
    struct Probe {
        net::IpFamily family;
        const char* label;
        bool served;
        std::size_t waiting;
        std::uint64_t heartbeats;
    };
    const Probe probes[3] = {
        { net::IpFamily::V4, "v4", served.v4, waiting_v4, udp_.heartbeat_received(net::IpFamily::V4) },
        { net::IpFamily::V6, "v6", served.v6, waiting_v6, udp_.heartbeat_received(net::IpFamily::V6) },
        { net::IpFamily::Unknown, "family-undetermined", true, pending.unknown,
            udp_.heartbeat_received() },
    };

    const auto v4_stats = udp_.stats(net::IpFamily::V4);
    const auto v6_stats = udp_.stats(net::IpFamily::V6);

    for (std::size_t i = 0; i < 3; ++i) {
        const auto& probe = probes[i];
        auto& last = reap.last_heartbeat[i];
        auto& ticks = reap.silent_ticks[i];

        // 该族没被服务（客户端在 Connect 期就被拒）或没人在等：静默是预期行为，
        // 复位即可，否则 --bind-ipv6 none 会每 10 拍刷一次屏。
        if (!probe.served || probe.waiting == 0) {
            ticks = 0;
            last = probe.heartbeats;
            continue;
        }
        // "族未定"桶只在没有别的族在等时才单独告警：否则它会与 v4/v6 的告警同拍刷屏，
        // 而那两行已经把等待数一并打印出来了。
        if (probe.family == net::IpFamily::Unknown && (waiting_v4 + waiting_v6) > 0) {
            ticks = 0;
            last = probe.heartbeats;
            continue;
        }

        if (probe.heartbeats != last) {
            // 只有"还有人在等、且心跳恢复了"才算恢复：session 散光了属于曲终人散，
            // 报 recovered 会误导（看起来像 socket 自愈了，其实只是没人等了）。
            if (ticks >= kSilentWarnTicks) {
                log_info_fmt("event=server.udp_health state=recovered family={} silent_ticks={} heartbeat_family={} heartbeat_received={}",
                    probe.label, ticks, probe.label, probe.heartbeats);
            }
            ticks = 0;
            last = probe.heartbeats;
            continue;
        }

        ++ticks;
        last = probe.heartbeats;
        if (ticks == kSilentWarnTicks || ticks % kSilentRepeatTicks == 0) {
            log_warn_fmt("event=server.udp_health state=degraded family={} silent_ticks={} waiting_sessions={} heartbeat_family={} heartbeat_received={} served={} rx_packets_v4={} rx_packets_v6={} waiting_v4={} waiting_v6={} detail=\"{}\"",
                probe.label, ticks, probe.waiting, probe.label, probe.heartbeats, served.to_string(),
                v4_stats.rx_packets, v6_stats.rx_packets, waiting_v4, waiting_v6,
                aqua::log_quote(pending.unknown > 0
                        ? std::format(" waiting(family-undetermined)={}", pending.unknown)
                        : std::string { }));
        }
    }
}

void ServerRuntime::schedule_reap(const std::shared_ptr<ReapState>& reap,
    const std::weak_ptr<ServerRuntime>& weak_self,
    std::chrono::milliseconds interval, std::chrono::milliseconds timeout)
{
    if (!reap || !reap->timer) {
        return;
    }
    reap->timer->expires_after(interval);
    reap->timer->async_wait(asio::bind_executor(reap->strand,
        [reap, weak_self, interval, timeout](const asio::error_code& ec) {
            if (ec) {
                return;
            }
            const auto self = weak_self.lock();
            if (!self) {
                return;
            }
            const auto state = self->state_.load(std::memory_order_acquire);
            if (state != RuntimeState::Running && state != RuntimeState::Degraded) {
                return;
            }
            // 生效段整体包异常边界：`remove_expired_sessions()` 的 vector 分配与日志
            // 都可能抛。异常一旦穿出 asio handler，宿主 run() 不捕获就是 terminate；
            // 即便被捕获，不续排会让**会话回收永久停摆**（session 不删、流槽不还，
            // max_streams 用尽后新配置全被拒，表现为"能连上但永远没声音"）。
            // 因此续排放在任何异常路径之后。
            try {
                self->check_udp_receive_health(*reap, interval);
                // 超时 session 必须连同它的流引用一起释放：只删 session 不 leave 流，
                // 每次客户端消失都会永久占掉一个流槽（max_streams 用尽后新配置全部被拒）。
                const auto expired = self->sessions_->remove_expired_sessions(timeout);
                if (self->stream_table_) {
                    for (const auto& info : expired) {
                        if (info.stream_id != 0) {
                            (void)self->stream_table_->leave(info.stream_id);
                        }
                    }
                }
            } catch (const std::exception& e) {
                log_warn_fmt("event=server.reap_failed err=\"{}\"",
                    aqua::log_quote(format_exception_message(e)));
            } catch (...) {
                log_warn("event=server.reap_failed err=unknown_exception");
            }
            schedule_reap(reap, weak_self, interval, timeout);
        }));
}

} // namespace aqua::runtime
