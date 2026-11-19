// WP-1.5a（#27）零丢包证明：内核 UDP 丢弃计数采集（见头文件契约）。
// 宏 OFF 时本 TU 为空（生产无副作用）；非 Windows 平台返回 available=false。

#ifndef AQUA_ARRIVAL_EARLY_MEASURE
#define AQUA_ARRIVAL_EARLY_MEASURE 0
#endif

#if AQUA_ARRIVAL_EARLY_MEASURE

#include "aqua/diagnostics/kernel_udp_counters.h"

#ifdef _WIN32

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

namespace aqua::diagnostics {

KernelUdpCounters read_kernel_udp_counters() noexcept
{
    KernelUdpCounters out;
    MIB_UDPSTATS udp { };
    MIB_IPSTATS ip { };
    // 两个调用都成功才算可用：任一失败都会让零丢包证明缺一条证据链。
    if (::GetUdpStatistics(&udp) != NO_ERROR || ::GetIpStatistics(&ip) != NO_ERROR) {
        return out;
    }
    out.available = true;
    out.udp_in_errors = udp.dwInErrors;
    out.udp_in_datagrams = udp.dwInDatagrams;
    out.ip_in_discards = ip.dwInDiscards;
    return out;
}

} // namespace aqua::diagnostics

#else // !_WIN32（Android/Linux：无此内核 API，返回不可用）

namespace aqua::diagnostics {

KernelUdpCounters read_kernel_udp_counters() noexcept
{
    return { };
}

} // namespace aqua::diagnostics

#endif // _WIN32

namespace aqua::diagnostics {

KernelUdpCountersDelta kernel_udp_counters_delta(
    const KernelUdpCounters& before, const KernelUdpCounters& after) noexcept
{
    KernelUdpCountersDelta out;
    if (!before.available || !after.available) {
        return out;
    }
    out.available = true;
    // MIB 字段是 DWORD（u32）自由运行计数：按 u32 模减法处理回绕。
    out.udp_in_errors = static_cast<std::uint32_t>(after.udp_in_errors - before.udp_in_errors);
    out.udp_in_datagrams
        = static_cast<std::uint32_t>(after.udp_in_datagrams - before.udp_in_datagrams);
    out.ip_in_discards = static_cast<std::uint32_t>(after.ip_in_discards - before.ip_in_discards);
    return out;
}

} // namespace aqua::diagnostics

#endif // AQUA_ARRIVAL_EARLY_MEASURE