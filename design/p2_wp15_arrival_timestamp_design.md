# P2 WP-1.5 设计稿：#27 到达时间戳噪声（asio 早戳机制 + 测量门控）

> 状态：**mini-design 草稿（与 P2 v3.2 并行起草，对方已批准并行）；实现等 v3.2 复审 + 用户批准**。
> 定位：P2 前置（WP-1.5），独立于 P2 控制本体（A1/A2/B）。**先测量后修，<0.5ms 降级 harness**。
> 权威基线：`design/adaptive_latency_baseline.md`、`design/p2_control_design.md`（v3.2 §5.1/§6 WP-1.5）。
> 旧 doc（`aqua_core/doc/`、`aqua_app/cli/doc/`）禁读。代码行号以 adaptive HEAD（c8a8ab7）为准（已源码复核）。

---

## §0 动机

`arrival_ns`（到达时间戳）是 JitterEstimator 的 `arrival_interval_ms` 输入源头，直接喂 tail/stall/arrival 三个消费者。当前取戳点含 **transport strand 派发排队延迟** → arrival_interval 自伤噪声 → tail_p99/stall_peak 口径污染 → desired 偏高/抖动假象。基线 §V6.4 已证实实机注入淹没小改进，但 **#27 是真实输入口径问题，不是纯仿真问题**：不修则 harness 必须建模该噪声，且实机 desired 永远带自伤底噪。

**与 P2 的关系**：v3.2 §5.1 定"#27 先于 harness（输入口径干净后 harness 才对准实机）**或** harness 显式建模当前噪声（参数化，不口径漂移）"。本稿给出**测量门控**决定走哪条：strand 排队 p99 ≥0.5ms → 修代码（早戳）；<0.5ms → 降级 harness 建模（不改代码，避免无收益改动）。

---

## §1 现状代码事实（已复核）

**取戳点**：`udp_client.cpp:200-203`
```cpp
const auto arrival_ns = static_cast<std::uint64_t>(
    std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
```
位于 UdpClient 注入 transport 的 **on_datagram 回调内**（音频帧组装后、SSRC 校验前）。

**回调执行域**：`udp_transport.cpp:868-871`
```cpp
state->socket.async_receive_from(
    asio::buffer(state->recv_buf), state->recv_endpoint,
    asio::bind_executor(state->strand,
        [state](const asio::error_code& ec, std::size_t bytes) { … }));
```
- `bind_executor(state->strand, …)` ⇒ **完成 handler 经 strand 派发，handler body 跑在 strand 上**。
- 成功路径 :954-957 调 `state->handler(recv_endpoint, span(recv_buf, bytes))`（= UdpClient 回调，**签名无时间戳参数**）。
- re-arm `do_receive(state)` :969 在 handler **之后**、strand 上 ⇒ **单 outstanding receive**（任一时刻只有一个 async_receive_from 在途）。
- `udp_client.cpp:486` 注释明示"收包 handler 运行在 transport strand"。

**因果链**：内核 RX → IOCP 完成端口 dequeue（io_context 线程）→ **asio 派发进 strand（排队）** → strand handler body → on_datagram 回调 :200 取 `now()`。取戳点含 **strand 排队那一段**（io_context dequeue 之后、strand 实际执行之前）。

---

## §2 噪声口径界定（指挥增加 (e)）

- **用户态最早可取戳点 = IOCP 完成 dequeue**（io_context 线程拿到完成通知那一刻），**不是内核 RX 时刻**。
- 内核 RX → IOCP dequeue 的延迟是**用户态不可避免底噪**（无内核时间戳接口时无法消除），**非 #27 能修**。
- #27 能隔离/消除的是 **IOCP dequeue → strand 执行** 的**排队延迟**（早戳 vs strand 内戳之差）。
- **Windows 无 `SO_TIMESTAMPNS`**（Linux 内核收包时间戳 socket 选项），不假设可用；先用户态早戳。若未来需内核 RX 戳，Windows 走 `SIO_TIMESTAMPING`/`WSAIoctl` 另议（本稿不做）。

---

## §3 测量先行（门控决策，表征测先行）

**目的**：量化 strand 排队延迟分布，决定修代码 vs 降级 harness。**不预设结论**。

**instrumented 重构（WP-1.5a，test-only 口径不变）**：
- 完成 handler **改挂 io_context executor**（去 `bind_executor(strand)`），handler 内**先取 `early_ns = steady_clock::now()`**（IOCP dequeue 戳），**再 `asio::post(state->strand, …)` 携带 early_ns + bytes + endpoint 副本**。
- strand lambda 起点取 `strand_ns = steady_clock::now()`，`queue_delay_ns = strand_ns − early_ns`。
- **测量期 arrival_ns 仍用 strand_ns（当前口径逐位不变）**，early_ns/queue_delay 只进诊断（原子 p50/p99/max + 直方图），**不改控制输入**。
- 负载下采集（干净 LAN + 损伤注入 + Prime95 应力，覆盖 strand 拥塞场景），跑 ≥3min 取 p99/max。

**门控（v3.2 §5.1）**：
- `queue_delay p99 ≥ 0.5ms` → **WP-1.5b 修代码**：arrival_ns 改用 early_ns（§4）。
- `queue_delay p99 < 0.5ms` → **降级**：回退 instrumented 重构（恢复 bind_executor(strand)），**harness 参数化建模 strand 排队噪声**（§6），不改生产代码。

**表征测先行**：钉当前 arrival_interval 口径（strand 内取戳）；instrumented 后断言 arrival_ns≡strand_ns（测量期口径不漂移）；queue_delay 诊断字段发布正确。

---

## §4 修法：asio 早戳机制（WP-1.5b，仅门控通过才做）

**核心（点 9，非简单挪一行）**：`bind_executor(strand)` 使 handler 本就跑在 strand 上，**把 :200 那行往上挪没用**——必须改 executor 绑定 + post 携戳。

```cpp
// udp_transport.cpp do_receive：完成 handler 挂 io_context executor（不绑 strand）
state->socket.async_receive_from(
    asio::buffer(state->recv_buf), state->recv_endpoint,
    [state](const asio::error_code& ec, std::size_t bytes) {
        // io_context 线程：IOCP dequeue 后最早用户态戳（strand 排队之前）
        const auto early_ns = static_cast<std::uint64_t>(
            duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
        auto endpoint = state->recv_endpoint; // 拷贝（strand 处理前 recv_endpoint 可能被下轮覆盖？单 outstanding 保证不会，仍拷贝防御）
        asio::post(state->strand, [state, ec, bytes, early_ns, endpoint] {
            // … 现有 strand body（错误处理/退避/统计/handler 调用/re-arm）…
            // 成功路径：handler 携 early_ns
            state->handler(endpoint, span{state->recv_buf.data(), bytes}, early_ns);
            …
            do_receive(state); // re-arm 仍在 strand、handler 之后
        });
    });
```

**跨层传递**：
- `state->handler` 签名扩 `arrival_ns` 参数（`void(endpoint, span, uint64_t arrival_ns)`）。
- UdpClient on_datagram 回调**用传入 early_ns 替代 :200 的 `now()`**（:200-203 删除/改读传入戳）。
- 其余用到 `now()` 的诊断点（如 :177 payload mismatch 节流）**不改**（它们量的是处理时刻，非到达时刻，语义不同）。

**buffer/并发安全（单 outstanding 保证）**：
- 任一时刻只有一个 async_receive_from 在途（re-arm 在 strand handler 末尾）⇒ early handler 与 strand 处理之间**不会有新完成覆盖 recv_buf**。
- recv_buf 是 State 成员，state shared_ptr 保活；strand handler 读 recv_buf 后才 re-arm ⇒ 无 race。
- 多 io_context 线程：单 outstanding ⇒ 完成实质串行，early_ns 反映 dequeue 时刻；strand 串行化处理保顺序。
- **错误路径**（ec）：early_ns 无意义，strand body 错误处理/退避 timer（:920 绑 strand）原样保留。

**RT 契约**：early handler 在 io_context 线程只做 `now()` + post（O(1)，无锁无分配-heavy）；重活仍在 strand。不新增 RT 路径日志（诊断走原子/节流）。

---

## §5 验收

- **表征测**：修后 arrival_interval 口径 = early_ns（IOCP dequeue），不含 strand 排队；钉 queue_delay 已从 arrival 剔除。
- **对比测**：同刺激下修前（strand 戳）vs 修后（early 戳）arrival_interval_p99 / tail_p99 差异 = queue_delay 贡献；修后 tail/stall 自伤底噪下降。
- **harness 口径对齐**：修后 harness arrival 噪声口径 = early 戳（无 strand 排队）；降级路径 harness 建模 queue_delay（§6）。**二选一写明，不漂移**（v3.2 §5.1）。
- **ctest 双配置全绿**；u16/u64 路径均不回归（取戳点与媒体路径无关）。
- **实机**（加分）：干净 LAN queue_delay p99 报告 + 修前后 tail_p99 对比。

---

## §6 降级路径（门控 <0.5ms）

- 回退 WP-1.5a instrumented 重构（恢复 `bind_executor(strand)` + :200 取戳），生产代码逐位还原。
- **harness 参数化建模 strand 排队噪声**：arrival_ns = 理想到达 + queue_delay 分布（用 WP-1.5a 实测 p50/p99/max 标定），使仿真 arrival 口径与实机当前一致。
- queue_delay 诊断字段可保留（纯观测，不进控制）或一并回退（待复审）。
- **理由**：<0.5ms 排队对 tail_p99（ms 级桶）贡献淹没在量化噪声里，修代码收益不抵 asio 重构风险；harness 建模即可对准实机。

---

## §7 边界/风险/残留

- **内核 RX→IOCP dequeue 底噪不可修**（用户态最早点限制，§2）；#27 只消 strand 排队段。
- **handler 签名变更（已核实）**：`UdpTransport::ReceiveHandler = std::function<void(endpoint, span)>`（udp_transport.h:103-105）**server/client 共享**——`udp_server.cpp:151` 与 `udp_client.cpp:101` 都调 `start_receive(handler)`。加 `arrival_ns` 参数须**同时改两侧 lambda 签名**；server 收的是控制/heartbeat（非音频到达观测），**忽略 arrival_ns 即可（良性）**，但签名必须兼容编译。client 侧 UdpClient::start_receive（udp_client.cpp:59/101）包装回调也须透传。
- **asio executor 语义**：去 bind_executor 后完成 handler 跑在 io_context 默认 executor；须确认 io_context 线程模型（单线程 run vs 线程池）不引入额外并发（单 outstanding 已保 buffer 安全）。
- **测量期口径不漂移**：WP-1.5a arrival 仍 strand 戳，early 仅诊断；避免测量本身改控制输入。
- **与 P2 时序**：#27 先于 harness/估计（v3.2 §6）；但**实现等 v3.2 批准**，mini-design 可先行复审。

---

## §8 WP / commit 顺序

| 序 | WP | 内容 | commit | 门控 |
|---|---|---|---|---|
| 1.5a | **测量 instrumented** | §3 早戳重构（arrival 仍 strand 戳）+ queue_delay 诊断 + 表征测 + 负载采集 | test-only/观测 | v3.2 批准后 |
| — | **门控决策** | queue_delay p99 ≥0.5ms? | 数据定 | — |
| 1.5b | **修代码**（≥0.5ms） | §4 arrival 改 early_ns + handler 签名 + 跨层 + 验收 | 独立 commit | 门控通过 |
| 1.5c | **降级**（<0.5ms） | §6 回退重构 + harness 建模 queue_delay | test-only | 门控不通过 |

**禁 push**；一主题一提交；1.5a 与 1.5b/c 分开；不与 P2 控制本体（A1/A2/B）混 commit。

---

## §9 待复审开放问题

1. ~~server 侧 handler 签名影响~~ **已核实**：ReceiveHandler server/client 共享（§7），加 arrival_ns 须改两侧 lambda，server 忽略（良性）；剩余复审点 = 是否给 server 也做早戳（本稿不做，server 无音频到达观测需求）。
2. io_context 线程模型（单 run vs 池）对 early handler 并发的影响（单 outstanding 已保 buffer，但需确认）。
3. queue_delay 诊断字段去留（降级路径保留观测 vs 回退）。
4. 0.5ms 门控阈值是否按 ptime/采样率标定（2ms ptime 下 0.5ms=0.25 槽，tail 桶 1ms 量化；阈值合理性待测数据）。
5. 内核 RX 戳（Windows SIO_TIMESTAMPING）是否值得后续 WP（本稿不做，用户态早戳先行）。