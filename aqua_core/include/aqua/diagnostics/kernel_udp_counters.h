#ifndef AQUA_DIAGNOSTICS_KERNEL_UDP_COUNTERS_H
#define AQUA_DIAGNOSTICS_KERNEL_UDP_COUNTERS_H

// WP-1.5a（#27）零丢包证明的内核 UDP 丢弃计数采集支持（宏
// AQUA_ARRIVAL_EARLY_MEASURE 门控；设计稿 §3"receive 空窗丢包防护"）。
//
// Windows：GetUdpStatistics/MIB_UDPSTATS 的 dwInErrors + dwInDatagrams，
// GetIpStatistics/MIB_IPSTATS 的 dwInDiscards（注意：MIB_IPSTATS 无 dwInErrors、
// MIB_UDPSTATS 无 dwInDiscards，两者互补）。
//
// **全部是全局计数，非 per-socket**：测量环境须隔离无关 UDP 流量，或由测量
// 脚本/调用方做测量前后 delta 基线扣除（本 helper 提供 wrap-safe delta）。
// 实机采集另行协调；这里只提供代码支持。
//
// 非 Windows（Android/Linux）：available=false，计数恒 0（不编译内核 API 段）。

#ifndef AQUA_ARRIVAL_EARLY_MEASURE
#define AQUA_ARRIVAL_EARLY_MEASURE 0
#endif

#if AQUA_ARRIVAL_EARLY_MEASURE

#include <cstdint>

namespace aqua::diagnostics {

// 一次采样的内核全局计数快照。字段为原始 DWORD 值（零扩展为 u64）。
struct KernelUdpCounters {
    bool available = false; // 平台支持且本次系统调用成功
    std::uint64_t udp_in_errors = 0; // MIB_UDPSTATS.dwInErrors（UDP 接收错误，含缓冲溢出）
    std::uint64_t udp_in_datagrams = 0; // MIB_UDPSTATS.dwInDatagrams（UDP 成功交付 datagram）
    std::uint64_t ip_in_discards = 0; // MIB_IPSTATS.dwInDiscards（IP 层入站丢弃，含缓冲不足）
};

// 任意线程可调用（诊断/测量脚本线程，不在收包 RT 路径）。
// Windows 失败或非 Windows 平台返回 available=false。
[[nodiscard]] KernelUdpCounters read_kernel_udp_counters() noexcept;

// 窗内 delta（after − before）。MIB 计数是 32 位自由运行计数器，会回绕：
// 差值按 u32 模运算计算（回绕一次内正确），再零扩展为 u64。
// 任一侧 available=false 时 delta.available=false。
struct KernelUdpCountersDelta {
    bool available = false;
    std::uint64_t udp_in_errors = 0;
    std::uint64_t udp_in_datagrams = 0;
    std::uint64_t ip_in_discards = 0;
};

[[nodiscard]] KernelUdpCountersDelta kernel_udp_counters_delta(
    const KernelUdpCounters& before, const KernelUdpCounters& after) noexcept;

} // namespace aqua::diagnostics

#endif // AQUA_ARRIVAL_EARLY_MEASURE

#endif // AQUA_DIAGNOSTICS_KERNEL_UDP_COUNTERS_H