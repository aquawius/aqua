#ifndef AQUA_RUNTIME_RUNTIME_CONFIG_H
#define AQUA_RUNTIME_RUNTIME_CONFIG_H

// runtime / CLI 层的默认值与边界。**只放没有别的模块可归的项**：
// server 绑定地址 + 解耦 dispatcher（共享 PCM 环 -> 编码线程 -> 发送线程）的容量与节拍。
//
// 分层约定（**同一个旋钮只有一个名字**）：
//   - 端口 / 协议默认值归各自的传输模块，本文件不再转定义：
//       DEFAULT_TCP_PORT / DEFAULT_CLIENT_NAME  -> net/control/control_config.h
//       DEFAULT_UDP_PORT / MIN_FRAMES_PER_SLOT   -> net/udp/udp_config.h
//   - Buffer 组件（JB_*）的默认值一律在 audio/buffer/buffer_config.h。
//   - 诊断节奏 -> diagnostics/diagnostics_config.h；
//   - control poll 节奏 -> runtime/runtime_state.h。

#include <chrono>
#include <cstdint>

namespace aqua::config {

// server 控制面绑定地址的**历史默认值：当前没有任何引用点**（口径见
// doc/configuration.md 的已知偏差条目）。
// 现行的绑定模型：控制面 TCP 与数据面 UDP **共用** `--ipv4` / `--ipv6` 的逐族绑定
// 地址（CLI 默认取下面的 DEFAULT_UDP_IPV4 / DEFAULT_UDP_IPV6），每一族各一条
// acceptor，v6 侧强制 v6_only——通配绑定**不自带双栈**，一个地址也只服务一族。
inline constexpr char DEFAULT_BIND_IP[] = "0.0.0.0";

// 数据面默认绑定地址：**逐族各一条 socket**，两族共用同一端口。
// 绑定通配时该族只接受**该族原生**来源：v4 socket 用 AF_INET，v6 socket 用
// AF_INET6 + v6_only(true)，因此 0.0.0.0 不会接受来自 IPv6 的连接、:: 不会接受
// v4-mapped 的 IPv4 来源（两者都不会出现 ::ffff: 表示法）。
inline constexpr char DEFAULT_UDP_IPV4[] = "0.0.0.0";
inline constexpr char DEFAULT_UDP_IPV6[] = "::";

// ---- 解耦 dispatcher（编码线程 + 发送线程，共享 PCM 环为唯一数据源）----

// 共享 PCM 块环容量（帧）。200ms @48kHz：环是"已写入但还没被各流取走"的音频
// 积压窗口，正常稳态近空（编码线程数据驱动，采集一推就醒）；容量只需覆盖
// 编码线程被调度延迟的极端情况，落后超过它的读者由切分器 resync 兜底。
inline constexpr std::size_t BLOCK_RING_CAPACITY_FRAMES = 9600;

// 每流编码帧交接队列（编码线程 -> 发送线程）槽数。队列只是预编码帧等候发车，
// 发送时刻由发送线程 pacing 决定，深度不引入稳态延迟；32 槽足以吸收编码线程
// 的成簇产出（WASAPI 每引擎周期交出一串块），满队列丢最新帧。
inline constexpr std::uint32_t ENCODED_FRAME_QUEUE_CAPACITY_SLOTS = 32;

// 发送线程晚醒时的有界追赶上限（帧）：一次唤醒最多补发这么多帧恢复相位，
// 而不是整段丢拍。1ms 流在 Windows 调度抖动下偶尔晚醒数毫秒，补发的小突发
// 由接收端抖动缓冲吸收，远比丢帧可取；晚醒超过上限才钉回相位（phase_reset，
// 真正丢拍的证据，正常应为 0）。取 5：覆盖常见调度抖动，又不至于把大突发
// 打到线上撑大接收端 jitter 估计。
inline constexpr std::uint32_t DISPATCH_MAX_CATCHUP_BURST = 5;

// 发送线程无流可发/全部未到期时的短睡：避免空转，同时保证 stop 请求至多
// 晚这么久被观察到。
inline constexpr std::chrono::milliseconds DISPATCH_IDLE_SLEEP { 1 };

// 时钟 marker 节流：源静默（停采）期间媒体时钟每 20ms tick 推进一次，但不必每 tick
// 都发注解——按墙钟节流到约 100ms 一条，携带最新媒体时钟位置。内容恢复前的待决
// marker 不受此限，立即 flush（保证"跳变注解先于其后音频"）。
inline constexpr std::chrono::milliseconds CLOCK_MARKER_THROTTLE { 100 };

} // namespace aqua::config

#endif // AQUA_RUNTIME_RUNTIME_CONFIG_H
