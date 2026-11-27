#ifndef AQUA_CONFIG_NETWORK_CONFIG_H
#define AQUA_CONFIG_NETWORK_CONFIG_H

// UDP 数据面的默认值、wire 常量与传输调优值。
// 运行期使用方直接 include 本文件；旧的 net/udp/udp_config.h 已移除。

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace aqua::config {

// 数据面默认监听端口（server 绑定；实际值由控制面下发给 client）。
inline constexpr std::uint16_t DEFAULT_UDP_PORT = 50051;

// 打包时长的产品默认值：服务端未显式配置 per-codec 默认时长时按 codec 取默认。
// PCM 2 ms（低延迟优先），Opus 5 ms（低延迟与包率/丢包韧性的折中）。
inline constexpr double DEFAULT_PCM_PACKET_MS = 2.0;
inline constexpr double DEFAULT_OPUS_PACKET_MS = 5.0;

// UDP 内核接收缓冲区大小（SO_RCVBUF，单位字节）。
// 同时作为用户态预分配接收缓冲大小。Aqua 音频 datagram 本身远小于该值；
// 较大的内核队列用于吸收短时间 scheduler/network burst，降低高负载下的 kernel drop。
inline constexpr std::size_t UDP_RECV_BUFFER_BYTES = 64 * 1024;

// UDP 内核发送缓冲区大小（SO_SNDBUF，单位字节）。
// 用于吸收短时间发送突发；应用层仍有独立的有界 datagram queue（见
// UDP_MAX_QUEUED_DATAGRAMS），两者职责不同，互不替代。
inline constexpr std::size_t UDP_SEND_BUFFER_BYTES = 64 * 1024;

// 单个 Audio payload 的字节上限。IPv6 不分片预算为
// 1500 - 40(IPv6 头) - 8(UDP 头) - 12(RTP 头) = 1440；在此之上主动让出 40 字节
// 给隧道/额外封装（GRE/IPIP 20B、PPPoE 8B、VPN/WireGuard 等）：走这类链路时 1440
// 仍可能越界分片，1400 是兼顾常见封装的保守取值。IPv4 预算（1460）自然同时满足。
inline constexpr std::size_t UDP_AUDIO_PAYLOAD_BYTES = 1400;

// 一个**音频帧**的 payload 上限（一帧可跨多个 datagram，分片规则见 network_frame.h）。
// 它约束的是"打包时长 × 声道 × 位深"的乘积，而不是网络包大小——分片让这两件事解耦。
//
// 8100 覆盖本项目的档位包络：8ch / f32 / 5 ms @48k = 7680 B，再加上余量；
// 2ch / f32 / 5 ms 只有 1920 B。Store 的每槽缓冲按它分配（30 槽 ≈ 240 KB），
// 所以这个值不能随手调大：它是"内存 × 可表达的打包时长"之间的取舍点。
inline constexpr std::size_t UDP_AUDIO_MAX_FRAME_BYTES = 8192;

// 协议允许的**最大单个 datagram**（RTP 头 + 满payload），也就是 decode 侧认可
// 的音频上界。超过它一律判 malformed。
//
// 为什么独立于 UDP_RECV_BUFFER_BYTES：后者是**内核队列容量**（一批 datagram 的
// 排队空间），前者是**单个 datagram 的协议上界**。两者是不同的关注点，所以解码侧
// 与静态断言引用这一个。
//
// **注意别把它当成接收缓冲的尺寸**：接收缓冲必须覆盖"对端可能发来的最大值"
// （UDP 最大载荷 65507），否则 Windows 的 WSARecvFrom 会回WSAEMSGSIZE，而那会
// 计入 rx_errors 并驱动按族共享的接收退避。理由见 udp_transport.h 的 RECV_BUF_SIZE。
inline constexpr std::size_t RTP_HEADER_BYTES = 12;
// 分片头（V4）：2 字节，位于 RTP 头之后、payload 之前。**接收缓冲必须算上它**，
// 否则 1400 B 的分片会变成 1414 B 的 datagram 而被 transport 按"超长"丢弃——
// 症状是分片包全部消失、客户端一直播静音，而服务端看起来一切正常。
inline constexpr std::size_t AUDIO_FRAGMENT_HEADER_BYTES = 2;
inline constexpr std::size_t UDP_MAX_DATAGRAM_BYTES
    = RTP_HEADER_BYTES + AUDIO_FRAGMENT_HEADER_BYTES + UDP_AUDIO_PAYLOAD_BYTES;

// 打包时长配置的合法区间（毫秒，两端开/闭：0 < ms <= 100）。
// 上界是产品承诺（CLI 的 per-codec 默认时长同样只开放到 100 ms）；非有限值
// （NaN/±inf）由比较自然判为非法——不要用 std::isfinite 另写一份口径。
inline constexpr double UDP_AUDIO_MAX_PACKET_MS = 100.0;

// 包时长下限（ms）：包时长 = F / sample_rate。显式 F 可以小到让包率超出
// pacing 的实现精度（等效退化成突发），交接队列也会按槽迅速溢出——例如
// 7.1ch F32 @192kHz 取 F=43 → 0.224ms/包 ≈ 4464 包/s，而"交接队列 32 槽"
// 只等于约 7.2ms 音频。这类配置启动期直接拒绝，而不是静默跑起来疯狂丢帧。
// 0.5ms（≤2000 包/s）允许到 8ch F32 @48kHz（0.896ms）与 stereo F32
// @192kHz（0.91ms）。
inline constexpr double UDP_AUDIO_MIN_PACKET_MS = 0.5;

// 显式指定 F（每包 sample frame 数）时的下限：再小则 RTP 头开销占比过高。
inline constexpr std::uint32_t MIN_FRAMES_PER_SLOT = 16;

// 用户态 transport pending 发送队列上限（按 datagram 个数，**每目标 endpoint
// 独立**）。每条 lane 只有这一个合计上界：外部发送线程→strand 泵的 audio SPSC 环
// 与 strand 本地 control deque（ACK 等）相加不得超过它。control 容量被预留，audio
// 不能占满；pump 优先取 control，避免持续音频流量饿死 ACK。
// audio 环满时 drop-newest（无锁槽位所有权约束：生产者不能动消费者持有的头槽）；
// control 满时 drop-oldest。溢出只影响该目标，不波及其它客户端。in-flight datagram
// 由完成回调独立持有，永不被溢出策略移除。
// audio 环的物理槽位数等于合计上界，必须是 2 的幂（环掩码定槽，
// udp_transport.h 有 static_assert）；逻辑 audio 容量小于槽位数，为 control 留位。
inline constexpr std::size_t UDP_MAX_QUEUED_CONTROL_DATAGRAMS = 8;
inline constexpr std::size_t UDP_MAX_QUEUED_AUDIO_DATAGRAMS = 56;
inline constexpr std::size_t UDP_MAX_QUEUED_DATAGRAMS
    = UDP_MAX_QUEUED_CONTROL_DATAGRAMS + UDP_MAX_QUEUED_AUDIO_DATAGRAMS;
static_assert(UDP_MAX_QUEUED_CONTROL_DATAGRAMS > 0
        && UDP_MAX_QUEUED_AUDIO_DATAGRAMS > 0,
    "lane control/audio capacities must be non-zero");

// 发送 lane 注册表边界：endpoint 漫游不得让 lane 无限增长。
inline constexpr std::size_t UDP_MAX_TX_LANES = 64;
inline constexpr std::chrono::seconds UDP_TX_LANE_IDLE_TIMEOUT { 30 };

// 收包错误退避：连续错误达到阈值后延迟重新武装接收。
// 阈值取得较高（8）——偶发的单包错误（正常的 ICMP port unreachable）不受
// 影响，仍立即重新武装；只有"每次收包都失败"的病态循环才退避。
inline constexpr std::uint32_t UDP_RX_BACKOFF_THRESHOLD = 8;
inline constexpr std::uint32_t UDP_RX_BACKOFF_BASE_MS = 5;
inline constexpr std::uint32_t UDP_RX_BACKOFF_MAX_MS = 250;

// ---- session 存活（UDP heartbeat 建连续命）与超时 ----
// 存活模型（分层）：
//   控制面 Keepalive 负责 session 存活（刷 last_seen，reaper 只看它）；
//   UDP heartbeat 负责 association 建立（首包）与 UDP 路径存活
//   （NAT 映射 + server 端 endpoint 续命；不碰 last_seen）。
// client→server 只有一种包；server 对每个合法 heartbeat 都回 ACK
// （首包建连，之后是路径探活回执），client 两阶段都做 ACK 跟踪。
// 本值是 reaper 的**判定**门限，必须 >= 客户端判死所需时间，否则会出现
// "服务端先把还活着的 session 摘掉、客户端随后拿到 session_valid=false"。
//
// 推导：keepalive 线程**先睡满 interval 再发控制请求**（control_client.cpp 的
// start_keepalive 循环），所以真实周期 = interval + 控制请求耗时，控制请求最坏挂满 socket
// 超时；连续 miss 满 config::CONTROL_KEEPALIVE_MISS_THRESHOLD = 3 次才判 TransportDead：
//     最坏 (1000 + 2000) × 3 = 9000 ms 最快 1000 × 3 = 3000 ms
// interval = config::CONTROL_KEEPALIVE_INTERVAL = 1000 ms（config/control_config.h），
// 控制请求上界 = config::CONTROL_IO_TIMEOUT = 2000 ms（同一头文件，control_client.cpp 使用）。
// 也就是说本值 5000 小于客户端判死所需的最坏窗口。这**不会**误杀健康客户端：
// 服务端摘 session 的前提是"5s 内没成功处理任何 Keepalive"，此时客户端的控制请求同样
// 必然失败、也会独立判死，两边只是**检测时刻不同**（server 5.0~5.2s / client 3.0~9.0s），
// 不存在"只有服务端判死"的单边误杀。真风险是检测慢，不是误杀。
// 若要收紧检测速度：调小控制面同步请求的 socket 超时（config::CONTROL_IO_TIMEOUT，
// 它就是上面式子里"控制请求耗时"的上界；LAN RTT ~0.2ms，它买到的
// 主要是检测延迟而不是容错余量），或让控制面在心跳失败时主动拆除连接。
inline constexpr std::chrono::milliseconds SESSION_TIMEOUT { 5000 };
// reaper 扫描周期。它直接叠加在上面的判定门限之上（最坏多等这么久才真正删除），
// 所以它纯粹是拆除延迟：扫描是 O(sessions) 持锁，200ms 与 1000ms 的CPU 成本都
// 可忽略，但能把"客户端被杀 → 服务端停止向它单播"的窗口从 5.0~6.0s 压到 5.0~5.2s。
inline constexpr std::chrono::milliseconds SESSION_REAP_INTERVAL { 200 };
// 握手期节奏（association 未建立前；建立后同一包型转 HEARTBEAT_INTERVAL 节奏）。
inline constexpr std::chrono::milliseconds HEARTBEAT_HANDSHAKE_INTERVAL { 1000 };
// 握手期失败阈值：连续 3 个周期无 ACK 即建连失败（fail-fast，约 3s）。
inline constexpr std::uint32_t HEARTBEAT_HANDSHAKE_ACK_MISS_THRESHOLD = 3;
// 稳态节奏（1s：NAT 锥形映射通常 30s+ 超时，余量充足）与失败阈值
// （连续 5 个周期无 ACK 即 UDP 路径死亡，约 5s，与 SESSION_TIMEOUT 对齐，
// 双向死亡检测对称：server 5s 摘 session，client 5s 判路径死亡）。
// activity-aware：距上次 client→server 发包不足一周期则跳过（下游音频不抑制——
// 下行包维持不了上行 NAT 映射；跳过的周期不计 miss）。
inline constexpr std::chrono::milliseconds HEARTBEAT_INTERVAL { 1000 };
inline constexpr std::uint32_t HEARTBEAT_ACK_MISS_THRESHOLD = 5;

} // namespace aqua::config

#endif // AQUA_CONFIG_NETWORK_CONFIG_H
