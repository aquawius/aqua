#ifndef AQUA_NET_UDP_UDP_TRANSPORT_H
#define AQUA_NET_UDP_UDP_TRANSPORT_H

// UdpTransport：UDP 数据面的唯一传输类（server 与 client 共用，无继承层次）。
// 原 UdpSocketBase / UdpServer / UdpClient 三个传输类已合并到此处；
// 协议层（Heartbeat 握手 / 音频编解码）见 udp_server.h / udp_client.h。
//
// server 用法（固定端口）：
//   UdpTransport server(ioc);
//   server.bind("0.0.0.0", 50051);
//   server.start_receive(handler);
//   server.send_to(client_ep, data);          // 定向回复 / 广播
//
// client 用法（临时端口 + 默认发送目标）：
//   UdpTransport client(ioc);
//   client.set_remote(remote_ip, udp_port);   // 内部自动 open，按远端地址族选 IPv4/IPv6
//   client.start_receive(handler);
//   client.send(data);                        // 发给 set_remote 指定的目标
//
// 生命周期模型：
//   所有异步 handler（收包完成、发送完成、stop 的关闭任务）只捕获
//   std::shared_ptr<State>，从不捕获 this。即使 transport 对象在 io_context
//   执行已排队 handler 之前被析构，State 与其内 socket 也由 shared_ptr 保活到
//   最后一个 handler 结束，不存在 use-after-free。
//
// 并发模型：
//   配置阶段（open/bind/set_remote/stop）由 config_mutex_ 串行化；State 内的 socket、
//   接收回调和发送泵只在本类 strand 上执行。用户态发送队列**按目标 endpoint 独立**
// （per-client TxLane）：
//     - SPSC 环：唯一外部生产者线程（server = dispatcher 发送线程；client = ioc 线程）
//       无锁入队，strand 泵是唯一消费者；热路径无 mutex、无 CAS。
//     - strand 本地 deque：strand 上的调用方（如 heartbeat ACK 回包）直接入队，
//       生产与消费同在 strand 单线程，无需任何同步。
//   因此**同一时刻每个 transport 至多一个外部（非 strand）生产者线程**——旧 mutex
//   队列允许任意多生产者，这是契约收窄（生产调用方天然满足：音频广播只跑在
//   dispatcher 单一 send 线程，ACK 只跑在 strand）。
//   lane 注册表（lanes_mutex）只在 endpoint 查找/建 lane/统计快照/关闭时短暂持有
//   （纳秒级指针操作，范式同 SessionManager::published_connected_mutex_）；发送泵与
//   完成回调直接捕获 lane 的 shared_ptr，**从不**取该锁——旧 tx_queue_mutex 的
//   每包 send 线程↔ioc 泵 rendezvous 已消除。
//   stopped / open 与统计计数器用 atomic，供任意线程读取。
//
// 使用约束：
//   停止后的 transport 不可复用（send / start_receive 会因 stopped 静默失败），
//   重连/重启请新建实例。

#include "aqua/net/address/reply_source.h"
#include "aqua/net/net_error.h"
#include "aqua/config/network_config.h"

#include <asio.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace aqua::net {

// 传输层统计快照。
// 由 stats() 采集。计数项均为 atomic 的近似读值（relaxed），多线程并发下
// 各字段之间不保证一致，仅供监控/日志使用，不用于精确计量。
struct UdpTransportStats {
    std::uint64_t rx_packets { 0 }; // 成功收到的 datagram 数
    std::uint64_t rx_bytes { 0 }; // 成功收到的字节总数
    std::uint64_t rx_errors { 0 }; // 接收错误数（真故障；stop 流程的 operation_aborted 不计入）
    // 对端不可达噪声数：内核把上一次 sendto 触发的 ICMP（port/net unreachable）
    // 回送给收包路径产生的伪错误。socket 本身仍然可用，因此不计入 rx_errors。
    std::uint64_t rx_unreachable { 0 };
    std::uint64_t tx_packets { 0 }; // 成功发送的 datagram 数
    std::uint64_t tx_bytes { 0 }; // 成功发送的字节总数
    std::uint64_t tx_errors { 0 }; // 发送失败数（如对端关闭触发的 ICMP 错误）
    std::uint64_t tx_dropped { 0 }; // 发送队列超限或入队失败被丢弃的 datagram 数
    std::uint64_t tx_enqueue_failures { 0 }; // 应用层发送入队/泵调度失败次数
    std::size_t tx_queue_depth { 0 }; // 采集时刻所有目标队列的待发深度合计（近似值，不含 in-flight）
    // ---- 接收路径的退避与错误分类 ----
    // 连续收包错误数（**成功收包时清零，流关闭时也清零**）。它同时是退避阶梯的
    // 控制变量：>0 表示**下一次**收包错误会走退避重武装（≥8 起 5ms 起步）。
    // ⚠️ 它**不是**"此刻正在退避中"：对端消失后再无成功包、也无新错误时，这个
    // 值会一直停在那里（退避只在**下一次**错误时才真正生效）。要判断"正在
    // 退避"，看它是否 ≥8 且刚刚发生过错误。
    std::uint32_t rx_consecutive_errors { 0 };
    std::int32_t rx_last_error_code { 0 }; // 最近一次收包错误的原始错误码
        // （对端发包超大 / 本地收缓冲溢出 / socket 真死，三种处置完全不同）
};

// UDP 传输：server 固定端口（bind）与 client 临时端口（open + set_remote）
// 两种打开方式共用同一套收发机器。不调用 UDP socket::connect()（不建立
// 内核过滤/错误上报语义），peer 的归属由上层协议按收包来源 endpoint 判定。
class UdpTransport {
public:
    // 收包回调。sender 为对端（NAT 映射后的）地址；data 指向内部预分配缓冲，
    // 仅在本次回调内有效（下一次 async_receive_from 会复用同一缓冲），
    // 需要跨回调保活的数据必须自行拷贝。回调在 strand 上触发，禁止阻塞。
    using ReceiveHandler = std::function<void(
        const asio::ip::udp::endpoint& sender,
        std::span<const std::byte> data)>;

    // 创建 transport（仅创建 State：strand + socket），不打开 socket；
    // 打开由 bind()（server 固定端口）或 open()/set_remote()（client）完成。
    explicit UdpTransport(asio::io_context& ioc);
    // 析构时自动 stop()：确保 socket 关闭、发送队列清空，防止异步链残留。
    ~UdpTransport();

    UdpTransport(const UdpTransport&) = delete;
    UdpTransport& operator=(const UdpTransport&) = delete;

    // ---- 打开（两种方式二选一，打开后地址族不可切换）----

    // server：绑定固定端口。bind_ip 为 "0.0.0.0" 表示监听所有接口，
    // 支持 IPv4/IPv6 字面量（IPv6 为 v6-only，双栈请分别创建实例）。
    // 不启用 SO_REUSEADDR；固定 UDP listener 采用单一端口 owner 模型。
    // 失败原因进类型（Stopped / AlreadyBound / BindFailed），修复后可重新调用。
    // 同一 endpoint 重复 bind 幂等成功；不同 endpoint 拒绝。
    [[nodiscard]] std::expected<void, NetError> bind(const std::string& bind_ip,
        std::uint16_t port);

    // client：打开并绑定 OS 分配的临时端口（0.0.0.0:0，IPv4）。
    // 幂等：已打开直接返回 true。需要 IPv6 时请直接 set_remote(ipv6, port)，
    // 它会按远端地址族选择并打开对应 socket。
    [[nodiscard]] std::expected<void, NetError> open();

    // ---- client 默认发送目标 ----

    // 设置默认发送目标（后续 send()/send_shared() 免参发送的对象）。
    // 未打开时自动按远端地址族 open()。远端端口为 0 时拒绝（非法目标）。
    [[nodiscard]] std::expected<void, NetError> set_remote(const asio::ip::udp::endpoint& remote);
    // 字符串版：解析 IP 字面量（不支持 DNS 主机名）；IPv6 可带方括号，如 [::1]。
    [[nodiscard]] std::expected<void, NetError> set_remote(const std::string& remote_ip,
        std::uint16_t port);

    // 是否已设置默认发送目标（线程安全）。
    [[nodiscard]] bool has_remote() const noexcept;
    // 获取默认发送目标（线程安全；未设置时返回端口为 0 的 endpoint）。
    [[nodiscard]] asio::ip::udp::endpoint remote_endpoint() const noexcept;

    // ---- 收发 ----

    // 启动异步接收循环。必须在 socket 打开（bind/open/set_remote 成功）后调用，
    // 未打开或已停止时返回 false 且不启动。
    // **必须在 io_context::run() 开始之前调用**：handler 赋值与首次投递在调用方
    // 线程同步完成（为了能同步返回启动失败），与 strand 上的收包回调没有同步。
    // handler 在 transport strand 上触发，禁止阻塞；handler 抛出的异常会被
    // 捕获并记录，不会终止接收循环。
    // 重复调用（接收循环已在运行）会被忽略，并记录 warning。
    [[nodiscard]] std::expected<void, NetError> start_receive(ReceiveHandler handler);

    // 向本 transport 的 strand 投递一个任务（与收包 handler / 发送泵同一串行
    // 执行域）。PushGate 静止协议用它投递 drain 确认：strand FIFO 保证
    // 任务执行时，所有先于它入队的收包 handler 都已执行完毕。任务禁止阻塞
    // （strand 契约）；生命周期由调用方自保（内部只捕获 State 保活 strand）。
    // 已 stop / 任务为空 / 调度失败返回 false。
    bool post_on_strand(std::function<void()> task);
    // teardown 专用：即使已 stop 也允许排入 strand，用于等待先于它入队的 close 任务。
    bool post_on_strand_after_stop(std::function<void()> task);

    // 定向发送（拷贝语义）：先把 data 复制进新分配的共享缓冲再入队，
    // 调用方无需保活 data。适合 Heartbeat/ACK 等低频小包；音频广播等高频路径
    // 请用 send_to_shared() 避免逐包拷贝。
    // source 非空时用 IPV6_PKTINFO/IP_PKTINFO 钉住源地址与出接口（回包对称）；
    // 空 = 交给内核源地址选择（client / 单地址主机的默认路径）。
    void send_to(const asio::ip::udp::endpoint& target,
        std::span<const std::byte> data,
        const ReplySource& source = { });
    // 定向发送（共享缓冲）：每个目标 endpoint 一条独立有界队列（TxLane），
    // 队列只持有 shared_ptr，不重复拷贝 payload。同一份缓冲可安全地发给多个
    // endpoint（广播零拷贝扇出：各 lane 持有同一 shared_ptr）。溢出丢弃只影响
    // 该目标，绝不波及其它客户端：SPSC 环 drop-newest（无锁槽位所有权约束，
    // 生产者不能动消费者持有的头槽），strand 本地队列 drop-oldest。
    // 调用方契约：同一时刻至多一个外部（非 strand）生产者线程；strand 内的
    // 调用自动路由到本地队列（见文件头并发模型）。
    // source 语义同 send_to：每条 datagram 自带回包源，队列传输无需再查 lane。
    void send_to_shared(const asio::ip::udp::endpoint& target,
        std::shared_ptr<const std::vector<std::byte>> data,
        const ReplySource& source = { });

    // 便捷发送：发给 set_remote() 指定的默认目标（拷贝语义）。
    // 未设置远端时丢弃并记录 debug（高频音频路径下不应因误用刷 error 日志）。
    void send(std::span<const std::byte> data);
    // 便捷发送（共享缓冲版）：同上，走 send_to_shared 的零拷贝队列路径。
    void send_shared(std::shared_ptr<const std::vector<std::byte>> data);

    // ---- 生命周期 / 状态 ----

    // 停止收发并关闭 socket。幂等：多次调用只生效一次。
    // 停止后不可复用（send/start_receive 会因 stopped 标志静默失败）。
    // 关闭任务被 post 到 strand；异步任务只持有独立 State，不捕获 this，
    // 因此即使析构发生在 io_context handler 执行之前也不会产生 UAF。
    void stop() noexcept;

    // 是否已打开（bind/open 成功且未 stop）。
    [[nodiscard]] bool is_open() const noexcept;

    // 返回 bind 成功后的本地 endpoint 快照，不访问 socket、无异常。
    // 配置阶段由 config_mutex_ 保护，因此可安全地与 bind/open/set_remote 并发调用。
    // 用于 bind 端口=0 后查询 OS 实际分配的端口。
    [[nodiscard]] asio::ip::udp::endpoint local_endpoint() const noexcept;

    // 仅在 ReceiveHandler 调用期间（strand 上）有效：本包的目的地址与入接口
    // （IPV6_PKTINFO / IP_PKTINFO）。回包源钉扎用它——「从哪来的包就从哪个地址回」。
    // 平台未启用 PKTINFO 时返回空 ReplySource，发送端退回内核源地址选择。
    [[nodiscard]] ReplySource current_recv_local() const noexcept;

    // 采集统计快照（字段含义见 UdpTransportStats）。
    [[nodiscard]] UdpTransportStats stats() const noexcept;

private:
    // 每目标独立的发送队列（per-client lane）。
    //
    // SPSC 环：生产者 = 唯一外部发送线程；消费者 = strand 泵。head 消费者所有
    // （生产者只 acquire 读它判满），tail 生产者所有（消费者只 acquire 读它判空）；
    // 自由运行计数 + 2 幂掩码定槽，槽位所有权经 release/acquire 交接，热路径
    // 无 mutex、无 CAS（shared_ptr 引用计数原子是唯一的共享写，契约允许）。
    // 环满 ⇒ drop-newest：无锁 SPSC 下生产者不得触碰消费者持有的头槽（否则与
    // 消费者的 move-out 竞争同一 shared_ptr），因此无法替消费者淘汰最旧项。
    // 溢出只发生在 ioc 病态停摆（audio 环积压满）时，正常 pacing 下环近乎恒空。
    //
    // local：strand 私有 deque。strand 上的调用方（heartbeat ACK）入队走这里，
    // 与泵同线程串行，drop-oldest 可直接做。两条队列共用 lane 总上界，local 容量
    // 被预留且优先于 audio 出队，持续音频流量不能饿死 ACK/control。
    // 一条待发 datagram：payload + 本包回包源。source 随包走（不放 lane），
    // 天然无「lane 上的 source 被并发更新」竞态；空 source = 内核选源。
    struct TxItem {
        std::shared_ptr<const std::vector<std::byte>> payload;
        ReplySource source { };
    };

    struct TxLane {
        asio::ip::udp::endpoint target { };
        std::array<TxItem, config::UDP_MAX_QUEUED_DATAGRAMS> ring { };
        // head/tail 各占一条缓存行，避免生产者/消费者伪共享。
        alignas(64) std::atomic<std::size_t> head { 0 };
        alignas(64) std::atomic<std::size_t> tail { 0 };
        std::deque<TxItem> local; // 仅 strand
        bool sending { false }; // 仅 strand：本 lane 有在途 async_send_to
        // 跨线程泵调度标志：false→true 的赢家负责 post 泵任务；泵空退时
        // store(false) 后必须复查队列（防丢唤醒，见 pump_lane）。
        std::atomic<bool> scheduled { false };
        // 近似待发深度（环 + local，不含 in-flight），relaxed 写/读，仅供 stats。
        std::atomic<std::size_t> queued { 0 };
        // 注册表清理用：在途 async_send_to 数 + 最近使用时刻。
        std::atomic<std::uint32_t> inflight { 0 };
        std::atomic<std::int64_t> last_used_ns { 0 };
    };
    static_assert(config::UDP_MAX_QUEUED_AUDIO_DATAGRAMS > 0
            && config::UDP_MAX_QUEUED_AUDIO_DATAGRAMS <= config::UDP_MAX_QUEUED_DATAGRAMS
            && (config::UDP_MAX_QUEUED_DATAGRAMS
                   & (config::UDP_MAX_QUEUED_DATAGRAMS - 1))
                == 0,
        "tx ring slots must be a power of two and cover the logical audio capacity");

    // transport 的全部可变状态。独立于 UdpTransport 持有（shared_ptr），
    // 供异步 handler 捕获保活；strand 串行化内部访问，普通成员无需 atomic。
    struct State {
        // strand 即本 transport 的"单线程"边界：socket 以 strand 构造，
        // 所有 async 操作经 bind_executor 绑定到 strand。
        using Strand = asio::strand<asio::io_context::executor_type>;

        explicit State(asio::io_context& ioc)
            : strand(asio::make_strand(ioc))
            , socket(strand)
        {
        }

        Strand strand;
        asio::ip::udp::socket socket;
        ReceiveHandler handler; // 收包回调（仅 strand 上访问）

        // 预分配接收缓冲，避免收包路径堆分配。
        //
        // 尺寸必须按"对端**可能发来**多少"定，不能按"我们**接受**多少"定——这两个是不同
        // 的关注点：UDP_MAX_DATAGRAM_BYTES(1414) 是 decode 侧的上限，超过就判 malformed；
        // 而这个缓冲只要小于某个对端真发过来的 datagram，Windows 的 WSARecvFrom 就会
        // **返回 WSAEMSGSIZE**（UDP 不可靠、不支持 MSG_PARTIAL，多余数据直接丢弃）。
        // 那个错误不是"对端不可达"伪错误，会计入 rx_errors 并驱动 rx_consecutive_errors，
        // 连续 8 次后按 5→250ms 退避重武装——而退避粒度是**每族一条 transport**，也就是
        // 一个发超长包的对端能让同一族的所有客户端一起被拖慢最多 250ms。
        //
        // 所以这里必须覆盖 UDP 最大载荷（65507），与 UDP_RECV_BUFFER_BYTES 同量级。
        // 曾经的"协议上限 = 缓冲尺寸"是一个真实的回归：它把一个只会让malformed_datagrams++
        // 的良性输入，变成了全体共享 socket 的接收退避。（另一个方向是给错误路径加一条
        // message_size 特判当作 malformed 处理，那样缓冲可以调小——但那要跨平台验证
        // asio 的错误映射，收益仅是每 socket 几十 KB，故不做。）
        static constexpr std::size_t RECV_BUF_SIZE = aqua::config::UDP_RECV_BUFFER_BYTES;
        // 收包缓冲必须覆盖 decode 认可的最大 datagram……
        static_assert(RECV_BUF_SIZE >= aqua::config::UDP_MAX_DATAGRAM_BYTES,
            "receive buffer must cover the largest datagram decode can accept");
        // ……而且必须覆盖 **UDP 载荷的理论最大值**。这一条才是真正防回归的那条：
        // 上一条挡不住"把缓冲缩到刚好装下协议上限"这种改法（1414 ≥ 1414 通过），
        // 而那恰恰是有害的那种 —— 见上面关于 WSAEMSGSIZE 的说明。UDP 最大载荷
        // 65507 是 IPv4 下 65535 减去 20B 头再减去 8B UDP 头的协议上界。
        static_assert(RECV_BUF_SIZE >= 65507,
            "receive buffer below the maximum UDP payload: an oversized datagram would fail "
            "the receive with WSAEMSGSIZE and drive the shared per-transport backoff");
        std::array<std::byte, RECV_BUF_SIZE> recv_buf { };
        asio::ip::udp::endpoint recv_endpoint { }; // 当前收包来源（仅 strand 上访问）
        // 当前收包的本端目的地址/入接口（仅 strand 上访问，handler 内经
        // current_recv_local() 读取）。
        ReplySource recv_local { };
        // PKTINFO 是否已启用（收包能拿到目的地址、发包能钉源）。
        bool pktinfo_enabled { false };
        asio::ip::udp::endpoint local_endpoint { }; // bind 成功时的本地地址快照

        // ---- 每目标发送队列注册表（per-client lanes）----
        // lanes_mutex 只保护"按 endpoint 找 lane / 建 lane / stats 遍历 / close
        // 清空"这类纳秒级指针操作（范式同 SessionManager::published_connected_mutex_，
        // 不用 std::atomic<shared_ptr>：libc++/Android 无该特化）。发送泵与完成
        // 回调直接捕获 lane 的 shared_ptr，从不取这把锁——每包路径上发送线程与
        // ioc 泵之间不存在锁 rendezvous。
        // lane 按 endpoint 复用：发送完成/失败都只转空闲，同端点续用同一条（漫游/
        // 重连才会新增）；空闲超时/超上限的空闲 lane 在 find_or_create_lane 回收，
        // close_state / State 析构兜底释放。
        std::mutex lanes_mutex;
        std::vector<std::pair<asio::ip::udp::endpoint, std::shared_ptr<TxLane>>> lanes;
        // start_receive 的配置阶段串行化（契约：run() 之前调用）。
        std::mutex start_mutex;

        // 接收循环是否在运行（仅 strand 上访问；普通 bool 即可，无需 atomic）
        bool receiving { false };

        // ---- 跨线程原子标志 / 统计 ----
        std::atomic<bool> stopped { false }; // stop() 已调用（幂等标志）
        std::atomic<bool> open { false }; // 打开成功快照，供任意线程 is_open() 读取

        std::atomic<std::uint64_t> rx_packets { 0 };
        std::atomic<std::uint64_t> rx_bytes { 0 };
        std::atomic<std::uint64_t> rx_errors { 0 };
        // ICMP 不可达伪错误（不计入 rx_errors，只单独计数供排障）。
        std::atomic<std::uint64_t> rx_unreachable { 0 };
        // **连续**收包错误计数（成功收包即清零，与累计的 rx_errors 区分）。
        // 用途：某些平台（Windows 的 WSAECONNRESET）在对端端口关闭后会对后续
        // 每次收包持续报错；若每次都立即重新武装接收，会形成无间隔的空转忙
        // 循环打满一个核。超过阈值后改为延迟重武装。
        std::atomic<std::uint32_t> rx_consecutive_errors { 0 };
        std::atomic<std::uint32_t> rx_last_error_code { 0 }; // 最近一次收包错误的原始码
        std::atomic<std::uint64_t> tx_packets { 0 };
        std::atomic<std::uint64_t> tx_bytes { 0 };
        std::atomic<std::uint64_t> tx_errors { 0 };
        std::atomic<std::uint64_t> tx_dropped { 0 };
        std::atomic<std::uint64_t> tx_enqueue_failures { 0 };
        // 发送侧异常日志的节流时间戳（ns）：溢出丢弃与 send 失败都可能按
        // 包频率持续发生，未节流的日志会把锁竞争带进 pacing 线程。
        std::atomic<std::int64_t> tx_drop_log_ns { 0 };
        std::atomic<std::int64_t> tx_error_log_ns { 0 };
    };

    // 根据 bind_ip 的地址族打开 IPv4/IPv6 socket，配置内核缓冲（SO_RCVBUF/SO_SNDBUF），
    // 并绑定 bind_ip:port。Aqua 不启用 SO_REUSEADDR。
    // 已 stop 的 transport 拒绝再次打开（Stopped）；open/bind 失败返回 BindFailed，此时 socket 已关闭。
    // 调用方必须已持有 config_mutex_；内部直接操作 socket，只用于配置阶段。
    std::expected<void, NetError> open_and_bind_locked(const std::string& bind_ip,
        std::uint16_t port);

    // 接收循环：投递下一个 async_receive_from（仅 strand 上调用）。
    static void do_receive(const std::shared_ptr<State>& state);
    // 查找/创建 target 的 lane（短暂持 lanes_mutex，只拷贝 shared_ptr；
    // 泵与完成回调不调用它）。
    static std::shared_ptr<TxLane> find_or_create_lane(const std::shared_ptr<State>& state,
        const asio::ip::udp::endpoint& target);
    // 发送泵（仅 strand）：逐 lane 独立驱动，一个 lane 的在途发送不阻塞其它
    // lane 的泵——慢客户端只拖延自己。空退前 store(false) + 复查防丢唤醒。
    static void pump_lane(const std::shared_ptr<State>& state,
        const std::shared_ptr<TxLane>& lane);
    // strand 侧清空 lane 的全部待发项并计入 tx_dropped（仅 stop/close/发起失败
    // 路径；活流空退不得清空，见 pump_lane 退出路径注释）。
    static void drain_lane(const std::shared_ptr<State>& state,
        const std::shared_ptr<TxLane>& lane) noexcept;
    // 关闭 socket、清空队列与回调（stop 流程使用，noexcept）。
    static void close_state(const std::shared_ptr<State>& state) noexcept;

    std::shared_ptr<State> state_;

    // 配置阶段锁：串行化 open/bind/set_remote/stop 与 local_endpoint 快照访问。
    // 不进入收发数据面；strand 继续负责所有异步 socket 操作。
    mutable std::mutex config_mutex_;

    // 默认发送目标（client 语义）。可被任意线程读写：set_remote() 在控制线程写，
    // send() 在音频/业务线程读，用互斥保护；与 strand 上的发送队列解耦。
    mutable std::mutex remote_mutex_;
    asio::ip::udp::endpoint remote_ { };
};

} // namespace aqua::net

#endif // AQUA_UDP_TRANSPORT_H
