# P2 WP-1.5 设计稿 v3.1：#27 到达时间戳噪声（asio 早戳机制 + 测量门控）

> 状态：**1.5a-pre rehearsal PASS + 1.5a instrumented 完成（5c1350f）+ 实机三相测量完成 → 门控裁定 arrival_noise p99≈16–22µs ≪0.5ms → 1.5c 降级（peer+用户 2026-11-20 批准）；1.5b 取消；Prime95 不加**。有效性闭环（rehearsal+生产拥塞表征测+queue_only 独立非零分布+零丢包，§8/`temp/p15a_validity_report.md`）。生产宏默认 OFF 逐位等价已就位；剩余=harness 噪声建模（随 harness WP）。下一步序：1.5c → harness → A1/A2/B（不得先开）。
> v3→v3.1 修正：①**rehearsal 前移到 1.5a 之前（1.5a-pre）**——1.5a 测量自身也依赖 completion 绑 io_context 的 asio 语义；若 socket(strand) 强制经 strand 派发，1.5a early_ns 落 strand 内 → queue_only≈0、arrival_noise 漏排队段 → 门控误判 <0.5ms（假 p99）。故先验 executor 再测量；失败换机制/转降级，不采假数据。WP 序：用户批准→1.5a-pre→1.5a→门控→harness→A1/A2/B。②**契约注释同步落代码**：1.5b 改 udp_transport.h:277 recv_endpoint 注释（读允许 io_context completion handler/单 outstanding 不变量，写/re-arm 仍 strand-only），非仅设计稿。
> v2→v3 修正（保留）：①1.5b Option S（单 outstanding，completion 绑 io_context 取 early_ns，re-arm 留 strand 守契约；endpoint off-strand 读单 outstanding 稳定不变量良性）；Option M 明确不选②内核丢弃 API GetUdpStatistics(dwInErrors/dwInDatagrams)+GetIpStatistics(dwInDiscards)，全局计数隔离/基线扣除③1.5a 分片帧 arrival_noise 用末片 early_ns+分片帧测。
> v1→v2 修正（保留）：三戳分离（arrival 仍 :200 原值）/ 宏 AQUA_ARRIVAL_EARLY_MEASURE 门控 / 零丢包证明方向。
> 定位：P2 前置（WP-1.5），独立于 P2 控制本体（A1/A2/B）。**先测量后修，arrival_noise p99 <0.5ms 降级 harness**。**WP 序（对方定）：用户批准→1.5a-pre rehearsal→1.5a 测量→门控→harness→A1/A2/B（A1/A2/B 不得先开）**。
> 权威基线：`design/adaptive_latency_baseline.md`、`design/p2_control_design.md`（v3.2 §5.1/§6 WP-1.5，**v3.2 对方复审已通过，等用户点头**）。
> 旧 doc（`aqua_core/doc/`、`aqua_app/cli/doc/`）禁读。代码行号以 adaptive HEAD（8c6be3a）为准（已源码复核）。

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
- #27 能消除的是 **IOCP dequeue → 当前取戳点（:200）** 的全量自伤 `arrival_noise`（含 strand 排队 + transport 统计处理 + 帧组装）；其中 `queue_only`（strand 排队段）单独归因。早戳把 arrival 提前到 IOCP dequeue，消除 arrival_noise 全量。
- **Windows 无 `SO_TIMESTAMPNS`**（Linux 内核收包时间戳 socket 选项），不假设可用；先用户态早戳。若未来需内核 RX 戳，Windows 走 `SIO_TIMESTAMPING`/`WSAIoctl` 另议（本稿不做）。

---

## §3 测量先行（门控决策，三戳分离，宏门控，表征测先行）

**目的**：量化当前 arrival 自伤噪声分布，决定修代码 vs 降级 harness。**不预设结论**。

**三戳分离（v2 点 1，口径不漂移）**：
- `early_ns`：完成 handler 挂 io_context executor，**IOCP dequeue 后最早用户态戳**（strand 排队 + transport 处理之前）。
- `strand_start_ns`：post 进 strand 的 lambda **入口**戳。
- `current_arrival_ns`：**udp_client.cpp:200 原 `now()` 逐位不动**（transport 调 handler 之后、帧组装后）——**测量期控制输入仍用它，口径不漂移**。
- 两个诊断差值（只进诊断原子 p50/p99/max + 直方图，**不进控制**）：
  - `queue_only = strand_start_ns − early_ns`（**纯 strand 排队**）。
  - `arrival_noise = current_arrival_ns − early_ns`（**含 transport 统计 :944-952 + 帧组装**，与当前 arrival 同口径 = 早戳可消除的全量自伤）。**分片帧：early_ns 必须用末片戳**（见下点 3）。
- **不能拿一个 strand_ns 同时当"当前 arrival"和"排队终点"**（v1 错）；current_arrival_ns 与 strand_start_ns 必须分开。
- **分片帧 arrival_noise 口径（v3 点 3，1.5a 也要）**：current_arrival_ns 在帧组装后（:200）取，对应**末片到达**；arrival_noise 必须用**末片 early_ns**（同帧语义），不能用首片或逐包戳，否则分片帧 arrival_noise 偏大/偏小、门控失真。**1.5a 组装器须记录每片 early_ns、帧完成取末片戳算 arrival_noise**；queue_only 可逐 datagram 诊断（每片 strand_start − 该片 early）。补分片帧表征测（多片帧 arrival_noise = current − 末片 early）。

**instrumented 重构（WP-1.5a，宏门控，非 test-only；前置 1.5a-pre rehearsal 通过）**：
- **前置（v3.1）**：1.5a 的 early_ns 同样靠 completion 绑 io_context executor 取在 strand 派发前——**必须先过 1.5a-pre rehearsal**（§4.1/§8）确认该语义成立，否则 early_ns 落 strand 内、arrival_noise 漏排队段、门控误判（不采假 p99）。
- 完成 handler 去 `bind_executor(strand)` 改挂 io_context executor，先取 early_ns，再 `asio::post(state->strand, …)` 携 early_ns + bytes + endpoint 副本；strand lambda 入口取 strand_start_ns。
- early_ns 作**额外诊断参数**透传到 UdpClient 回调（与 current_arrival_ns 并存算 arrival_noise）；**:200 的 now() 保留作 arrival_ns**。
- **编译宏 `AQUA_ARRIVAL_EARLY_MEASURE` 门控（v2 点 3）**：默认 **OFF → 生产路径逐位不变**（bind_executor(strand) + :200 取戳原样）；ON 才是 instrumented 构建。**测完必回退（OFF）或推进 1.5b，不留生产默认**。与项目 RT 日志宏门控同模式。

**receive 空窗丢包防护（v2 点 2，测量完整性）**：
- **事实补正**：当前 `bind_executor(strand)` 路径**本就含 strand 排队空窗**（re-arm 在 :969 handler 末尾，strand 忙则排队）；1.5a 的 early handler 只多 O(1) 取戳+post，**不实质加宽空窗**。但空窗（现有+新增）负载下可致内核缓冲溢出丢包 → 污染 arrival_interval p99 → 门控无效。
- **1.5a 取单 buffer + 零丢包证明**（最小改动，Option S 单 outstanding 空窗与当前同）：
  - 采集**内核 UDP 丢弃计数**窗内 delta（**v3 点 2 修正 API**：Windows `GetUdpStatistics`/`MIB_UDPSTATS` 的 `dwInErrors` + `dwInDatagrams`；`GetIpStatistics`/`MIB_IPSTATS` 的 `dwInDiscards`——**MIB_IPSTATS 无 dwInErrors、UDP 无 dwInDiscards，v2 写错**；或 `netstat -s -p udp` Receive Errors）。**两者均全局计数非 per-socket ⇒ 测量环境须隔离无关 UDP 流量 / 基线扣除**（测量前后 delta 扣背景），否则零丢包证明被污染。
  - 核 `SO_RCVBUF` 足够吸收最坏空窗 × 包率（~500 pkt/s × 最坏排队 ms × ~1400B；默认 64KB+ 通常够，须实测确认）；
  - **断言测量期零丢包**；若丢包 → p99 作废，须增大 SO_RCVBUF 重测（Option M buffer 池仅丢包严重时另议，§4.2）。
- 负载采集：干净 LAN + 损伤注入 + Prime95 应力（覆盖 strand 拥塞），≥3min 取 p99/max + 丢弃 delta。

**门控（v3.2 §5.1，v2 改用 arrival_noise）**：
- `arrival_noise p99 ≥ 0.5ms` → **WP-1.5b 修代码**：arrival_ns 改用 early_ns（§4）。queue_only 归因（多少排队 vs 处理）随报告。
- `arrival_noise p99 < 0.5ms` → **降级**：宏 OFF 回退（生产逐位还原），**harness 参数化建模 arrival_noise**（§6），不改生产代码。

**表征测先行**：钉当前 arrival_interval 口径（:200 取戳）；宏 ON 后断言 **arrival_ns ≡ current_arrival_ns（:200 原值，测量期不漂移）**；early_ns/strand_start_ns/arrival_noise/queue_only 诊断发布正确；**分片帧测：多片帧 arrival_noise = current_arrival_ns − 末片 early_ns（非首片/逐包）**；宏 OFF 后生产路径逐位等价（编译/运行对照）。

---

## §4 修法：asio 早戳机制（WP-1.5b，仅门控通过才做）

**核心（点 9，非简单挪一行）**：`bind_executor(strand)` 使 handler 本就跑在 strand 上，**把 :200 那行往上挪没用**——必须改 completion executor 绑定 + post 携戳。

### §4.1 并发模型：Option S（单 outstanding，re-arm 留 strand）— v3 点 1 写死

**v2 的错误**：把"早戳"与"early re-arm（多 outstanding buffer 池）"绑定。多 outstanding 下 io_context early handler 直接 re-arm + 碰 `recv_endpoint`/`receiving`/`do_receive`，**违反 transport strand-only 契约**（udp_transport.h:277 recv_endpoint"仅 strand"、:292 receiving"仅 strand"、:328 do_receive"仅 strand"、:242 `socket(strand)`），且单 recv_endpoint 被多个并发 async_receive_from 写 → race。

**v3 修正：早戳与 re-arm 解耦，选 Option S（不做 early re-arm）**：
- **completion handler 绑 io_context executor**（去掉 `bind_executor(strand)`）→ 在 IOCP dequeue 线程跑，**只做三件 O(1) 事**：① 取 `early_ns`；② **拷贝** `recv_endpoint`；③ `post(strand, …携 early_ns + endpoint 拷贝 + bytes…)`。
- **re-arm（`do_receive`）仍留在 strand handler 末尾**（处理完才 re-arm）⇒ **do_receive / receiving / recv_endpoint 的写、socket 投递全在 strand，契约守住**。
- **单 outstanding**（同一时刻只一个 async_receive_from 在途）⇒ `recv_buf`/`recv_endpoint` 从本次完成到 strand re-arm 之间**稳定、不被下一次收包覆盖**。early handler 在 io_context 线程**读** recv_endpoint 在此不变量下良性。
- **契约修订（写明）**：`recv_endpoint` 的**读**允许在 io_context completion handler（单 outstanding 稳定性不变量保证）；**写**仍仅由 async_receive_from 完成产生、re-arm 仍在 strand。`recv_buf` 的读仍仅 strand（early handler 不读 buf，只 post bytes + 由 strand handler 读 buf）。`receiving`/`do_receive` 仍 strand-only，**不变**。
- **空窗 = strand 排队 + 处理，与当前完全相同**（re-arm 仍在处理末）⇒ **不增丢包**（无需 buffer 池；§3.1 零丢包证明仍要做，证的是当前固有窗在测量负载下零丢）。
- **早戳效果不变**：early_ns 在 strand 排队**前**取 ⇒ arrival_noise（strand 排队+transport 处理+组装）照样从 arrival 剔除。

```cpp
// do_receive（仍在 strand 调用）：单 outstanding，completion 绑 io_context executor
state->socket.async_receive_from(
    asio::buffer(state->recv_buf), state->recv_endpoint,
    asio::bind_executor(state->strand.get_inner_executor(),   // io_context executor，非 strand
        [state](const asio::error_code& ec, std::size_t bytes) {
            const auto early_ns = …now()…;          // IOCP dequeue 最早用户态戳
            auto endpoint = state->recv_endpoint;   // 单 outstanding 下稳定，off-strand 读（契约修订）
            asio::post(state->strand, [state, ec, bytes, early_ns, endpoint] {
                // strand：错误处理/退避/统计（原样）…
                state->handler(endpoint, span{state->recv_buf.data(), bytes}, early_ns);
                // …re-arm：do_receive(state) 仍在 strand（契约守住）…
            });
        }));
```

**可行性 rehearsal（1.5a-pre，先于 1.5a 测量与 1.5b，bold-refactor 先验可行性；v3.1 前移）**：`socket(strand)` 的 socket executor 是 strand；须小 spike 确认 completion handler `bind_executor(inner_io_executor)` **真能在 strand 派发前于 io_context 线程跑**（asio completion executor 语义：handler 关联 executor 覆盖 socket 默认 executor）。**1.5a 与 1.5b 同依赖此语义**——若 asio 仍强制经 socket strand 派发 completion，则 1.5a 的 early_ns 实际落在 strand 内（派发排队之后）→ `queue_only≈0`、`arrival_noise` 只剩 transport 处理+组装（漏掉 strand 排队段）→ **真实排队噪声被判小、门控误判 <0.5ms → 采到假 p99**。故 **rehearsal 必须先于 1.5a**（§8 1.5a-pre）；失败则 1.5a 不能按现方案测，须换测量机制（socket 改 io_context executor 构造 + receive 投递串行化）或放弃该口径转降级，**不先采假数据**。spike 结论同时决定 1.5b Option S 形态。

**rehearsal 结论（已执行，PASS，2026-11-20）**：spike = `aqua_core/tests/net/udp/udp_arrival_executor_rehearsal_test.cpp`（raw asio 镜像 Option S，4 线程 io 池，test-only 零生产改动）。
- **断言 A 成立**：completion handler（`bind_executor(strand.get_inner_executor())`，socket 仍 `socket(strand)`）内 `strand.running_in_this_thread() == false`，16+ 轮含拥塞场景无一例外 → asio **不**因 socket executor 是 strand 而强制 completion 经 strand 派发（handler 关联 executor 覆盖 socket 默认）。
- **断言 B 成立**：strand 被阻塞任务占住、hold 80ms 才放行，拥塞 `queue_only = strand_start − early` 实测 **83–95ms**（≈hold+调度开销），基线（无拥塞）**12–32µs**，相差 ~4 数量级 → early_ns 确落在 strand 派发**之前**，queue_only 真实反映排队。
- **裁定**：**Option S 语义成立，1.5a 可按现方案测**（early_ns 不落 strand 内、arrival_noise 不漏排队段、门控不会误判），1.5b Option S 形态同样成立，**无需换 socket executor 机制**。
- **附带硬约束（spike 实证）**：`socket(strand)` 的 **initiation 必须在 strand 上**（asio initiating-thread 契约）——spike 经 `asio::post(strand, …)` 发起 async_receive_from，只有 completion 绑 io_context。1.5a/1.5b 的 `do_receive` 本就在 strand 调用，天然满足；**印证 re-arm 留 strand 不仅是契约偏好更是 asio 硬要求**。
- **多线程池陷阱实证**：单 io 线程会被 strand 阻塞任务卡住无法 dequeue completion → queue_only≈0 假阴性；4 线程池下空闲线程立即 dequeue 取早戳（queue_only≈92ms）。1.5a 实机测量须确认 io_context 跑法（client 单 run vs 池）对 early 戳的影响（§9）。
- 复核：Debug+Release 各 rehearsal 3/3 + 全套 aqua_net_tests 332/332 PASS，重复 5 次零 flake（拥塞阈值 20ms vs 实测 ~92ms，4.6× 裕量）。

### §4.2 Option M（多 outstanding buffer 池）— 明确不选，留作可选

early re-arm 缩空窗（比当前更短）但需：per-buffer endpoint 池（`std::array<endpoint,N>` 配 buffer 池）+ receive 投递串行执行器/锁（io_context 线程 re-arm 不能碰 strand-only 态）+ **socket executor 从 strand 解耦**（`socket(strand)` 把投递绑 strand）+ close/send 与新 receive executor 同步。**大重构，v3 不选**——Option S 已达成早戳目标且不增丢包；仅当 1.5a 实测当前固有窗丢包严重才另议 Option M（届时单独设计 receive 并发模型，不在本 WP 草率带过）。

### §4.3 跨层传递

- `state->handler` 签名扩 `arrival_ns`（`void(endpoint, span, uint64_t arrival_ns)`）；**server/client 共享 ReceiveHandler（udp_transport.h:103-105），两侧 lambda 同改，server 忽略 arrival_ns（良性）**。
- UdpClient on_datagram 回调**用传入 early_ns 替代 :200 的 `now()`**。
- **分片帧（帧观测单位，:191-199）**：arrival_ns = **末片 early_ns**（组装完成时刻）；组装器记每片 early_ns，帧完成取末片戳，保帧语义（不能用首片戳）。**1.5a 同样须记末片 early_ns 算 arrival_noise（§3 点 3）**。
- 其余 `now()` 诊断点（:177 payload mismatch 节流）**不改**（量处理时刻非到达时刻）。
- **契约注释同步（v3.1 点 2 + 对方非阻塞提醒，1.5a 宏 ON 与 1.5b 均须，不能只写设计稿）**：`udp_transport.h:277` `recv_endpoint` 现注释"仅 strand 上访问"须改为"**读**允许 io_context completion handler（单 outstanding 稳定性不变量：完成→strand re-arm 间不被覆盖）；**写/re-arm 仍 strand-only**"。`do_receive`(:328)/`receiving`(:292) 注释**不变**（仍 strand-only）。**1.5a 宏 ON 时同样 off-strand 读 recv_endpoint**，故该注释须在 1.5a instrumented 代码里就同步（或写成通用契约），避免 1.5a 期间注释与代码不一致；1.5b 沿用。这是契约变更，代码注释须与 Option S 一致，避免后续维护者按旧注释判 off-strand 读为 bug。

**RT 契约**：early handler 在 io_context 线程做 now() + 拷 endpoint + post（O(1)，无锁、无重活）；重活仍在 strand。不新增 RT 路径日志（诊断原子/节流）。

---

## §5 验收

- **表征测**：修后 arrival_interval 口径 = early_ns（IOCP dequeue），不含 arrival_noise（strand 排队+transport 处理+组装）；钉 early 戳已从 :200 替换；**分片帧 arrival = 末片 early_ns**。
- **对比测**：同刺激下修前（:200 戳）vs 修后（early 戳）arrival_interval_p99 / tail_p99 差异 = arrival_noise 贡献；修后 tail/stall 自伤底噪下降。
- **丢包零增（Option S）**：单 outstanding + re-arm 留 strand ⇒ 空窗与当前**相同**，修后内核 UDP 丢弃 delta ≤ 修前（不增）；零丢包证明用 GetUdpStatistics/GetIpStatistics delta + 环境隔离/基线扣除（§3.1）。
- **harness 口径对齐**：修后 harness arrival 噪声口径 = early 戳（无 arrival_noise）；降级路径 harness 建模 arrival_noise（§6）。**二选一写明，不漂移**（v3.2 §5.1）。
- **ctest 双配置全绿**；u16/u64 路径均不回归（取戳点与媒体路径无关）；宏 OFF 生产逐位等价。
- **实机**（加分）：干净 LAN arrival_noise/queue_only p99 报告 + 修前后 tail_p99 对比 + 丢弃 delta。

---

## §6 降级路径（arrival_noise p99 <0.5ms）

- **宏 OFF 回退** WP-1.5a instrumented 重构（恢复 `bind_executor(strand)` + :200 取戳 + 单 recv_buf），生产代码逐位还原。
- **harness 参数化建模 arrival_noise**：arrival_ns = 理想到达 + arrival_noise 分布（用 WP-1.5a 实测 p50/p99/max 标定，含 strand 排队+处理），使仿真 arrival 口径与实机当前一致。
- arrival_noise/queue_only 诊断字段可保留（纯观测，不进控制）或一并回退（待复审）。
- **理由**：<0.5ms 自伤对 tail_p99（ms 级桶）贡献淹没在量化噪声里，修代码收益不抵 asio executor 重构风险（Option S 虽简于 buffer 池，仍动 completion executor + 契约修订）；harness 建模即可对准实机。

---

## §7 边界/风险/残留

- **内核 RX→IOCP dequeue 底噪不可修**（用户态最早点限制，§2）；#27 消 arrival_noise 全量（strand 排队+transport 处理+组装），不含内核→IOCP 段。
- **handler 签名变更（已核实）**：`UdpTransport::ReceiveHandler = std::function<void(endpoint, span)>`（udp_transport.h:103-105）**server/client 共享**——`udp_server.cpp:151` 与 `udp_client.cpp:101` 都调 `start_receive(handler)`。加 `arrival_ns` 参数须**同时改两侧 lambda 签名**；server 收的是控制/heartbeat（非音频到达观测），**忽略 arrival_ns 即可（良性）**，但签名必须兼容编译。client 侧 UdpClient::start_receive（udp_client.cpp:59/101）包装回调也须透传。
- **strand 契约（v3 点 1，Option S）**：re-arm/do_receive/receiving/recv_endpoint **写**仍 strand-only（守住）；唯一修订 = recv_endpoint **读**允许 io_context completion handler（**单 outstanding 稳定性不变量**：完成到 strand re-arm 间不被覆盖）。**若改多 outstanding（Option M）此不变量失效**，须 per-buffer endpoint + receive 串行化 + socket executor 解耦——v3 不选（§4.2）。
- **asio completion executor 可行性（v3.1，1.5a-pre rehearsal 先于测量）**：`socket(strand)` 下 completion handler `bind_executor(inner_io_executor)` 是否真在 strand 派发前跑，须小 spike 验证（§4.1）。**1.5a 测量与 1.5b 同依赖**：若强制经 socket strand 派发，1.5a early_ns 落 strand 内 → arrival_noise 漏排队段 → 门控误判 <0.5ms（假 p99）。故 rehearsal 前移到 1.5a 之前；失败须换测量机制（socket 改 io_context executor + receive 串行化）或转降级，不采假数据。
- **契约注释同步（v3.1 点 2）**：1.5b 须改 udp_transport.h:277 recv_endpoint 注释（读允许 io_context completion handler/单 outstanding 不变量，写/re-arm 仍 strand-only）；do_receive/receiving 注释不变。契约变更落代码非仅设计稿（§4.3）。
- **receive 空窗丢包（v2 点 2 / v3）**：Option S 单 outstanding 空窗与当前同（re-arm 仍在处理末）⇒ 不增丢包；1.5a 仍须**零丢包证明**（内核丢弃 delta + SO_RCVBUF 足够 + 环境隔离/基线扣除），否则 p99 作废。
- **内核丢弃 API（v3 点 2）**：GetUdpStatistics(dwInErrors/dwInDatagrams) + GetIpStatistics(dwInDiscards)；全局计数须隔离/基线扣除（§3.1）。
- **分片帧 arrival_noise（v3 点 3）**：1.5a/1.5b 均用末片 early_ns（组装器记录），补分片帧测（§3）。
- **测量期口径不漂移（v2 点 1）**：WP-1.5a arrival_ns 仍 :200 原 now()，early_ns/strand_start_ns 仅诊断；arrival_noise/queue_only 分开，不拿 strand_ns 冒充当前 arrival。
- **宏门控（v2 点 3）**：AQUA_ARRIVAL_EARLY_MEASURE 默认 OFF 生产逐位不变；1.5a 非 test-only（改生产 executor/签名），测完必回退/推进。
- **与 P2 时序**：#27 先于 harness/估计（v3.2 §6）；**实现等 v3.2 用户批准**，mini-design 可先行复审。

---

## §8 WP / commit 顺序

| 序 | WP | 内容 | commit | 门控 |
|---|---|---|---|---|
| **1.5a-pre** | **可行性 rehearsal（v3.1 前移，先于一切测量）— ✅ PASS（已执行，§4.1 结论入档）** | spike 验 `socket(strand)`+completion `bind_executor(inner_io_executor)` **真在 strand 派发前于 io_context 线程跑**（§4.1）。**1.5a 与 1.5b 同依赖此语义**：若 completion 仍经 socket strand 派发，1.5a 的 early_ns 落 strand 内 → queue_only≈0、arrival_noise 只剩 transport 处理 → **真实排队噪声被判小、门控误判 <0.5ms**。故 rehearsal 必须先于 1.5a。**结论：Option S 成立，1.5a 可测；initiation 须 strand（asio 硬约束）** | spike `udp_arrival_executor_rehearsal_test.cpp`，332/332×2 | **v3.2 用户批准后第一步（已完成）** |
| — | **rehearsal 失败处置** | 若 asio 强制经 socket strand：1.5a **不能按现方案测**（会采假 p99）→ 换测量机制（如 socket 改 io_context executor 构造 + receive 投递串行化后再测）或放弃该口径转降级；**不先花 3min 采假数据** | 结论定路径 | rehearsal 失败 |
| 1.5a | **测量 instrumented（宏门控）— ✅ 代码完成（独立验证：OFF Debug/Release 919×2 全绿、ON Debug 926 全绿、表征 8/8×4 零 flake）** | §3 三戳分离（arrival 仍 :200 原值）+ early/strand_start/arrival_noise/queue_only 诊断 + 分片末片戳 + 内核丢弃计数代码支持 + 表征测。**实机负载采集（零丢包证明 + p99/max）待与用户协调，尚未执行** | **宏 AQUA_ARRIVAL_EARLY_MEASURE 门控（PUBLIC，改公共头类型/布局），非 test-only**；默认 OFF 生产逐位不变 | **1.5a-pre 通过** |
| — | **1.5a 实机负载采集 — ✅ 完成（2026-11-20，双机 LAN+代理，三相各 120s）** | A 干净 LAN / B cpuburner+prime95 CPU100% / C 应力+down delay 0–50ms 抖动；ON 构建（5c1350f）--log-level debug，net{} qonly/anoise 1s 窗。**io_context 跑法已确认=单线程 `ioc.run()`（client_main.cpp:258）**：early handler+strand 任务同 io 线程背靠背，CPU 抢占落在 early_ns **之前**（io dequeue 调度，内核 RX→dequeue 底噪，非 arrival_noise 捕获段） | 数据见 `temp/arrival_phases.txt` + 保全日志 `temp/p15a_final_{client,client_stdout,server,impair}.log` | 代码完成（已就绪） |
| — | **门控决策 — ✅ 裁定 <0.5ms → 1.5c 降级** | **arrival_noise p99（293 窗）：A 中位 22µs/峰 58µs、B 16µs/42µs、C 22µs/62µs；≥500µs 门控窗=0/293；全局 max=298µs（B）仍 <500µs**。queue_only p99 中位 10–16µs（p50 6µs、全局 max 294µs、**293/293 窗 p99>0 独立非零分布**）。**有效性确认（真低非假低，详见 `temp/p15a_validity_report.md`）**：①1.5a-pre rehearsal 断言 A off-strand+断言 B 拥塞 queue_only 83–95ms vs 基线 12–32µs；②表征 1/2 用**生产** transport/client+4 线程池+60ms strand 阻塞断言 queue_only/arrival_noise≥20ms PASS（若 early 被 strand 吃掉则拥塞 queue_only≈0 必 FAIL）→ 生产 early 确 off-strand；③arrival_noise=queue_only+transport/组装残差(4–8µs)，尾巴由 queue_only 主导；④生产单线程 ioc.run()+单 outstanding re-arm 末尾→**receive 自身不制造排队（排除 receive-vs-receive 争用）；send pump/timer/stop 等其它 strand 任务占用已被实测 queue_only p99 覆盖**（非绝对无争用，peer 措辞收敛），CPU 抢占落 early_ns 前（抬 max 非 p99）。**零丢包证明三相全 PASS**（netstat UDP rxerr delta=0 / IP InDiscards delta=0，~502 pkt/s）。p99 比门控低 25–30× → **不做 1.5b 早戳修代码，走 1.5c**（宏 OFF 逐位回退 + harness 参数化建模 arrival_noise，保守长尾上界可用 B max=298µs）。Prime95 专项未插（机理：更重应力抬 max+播放 RT 延迟=P4，抬不动 p99；与 #27 正交，用户认同停止） | 数据定 | — |
| 1.5b | **修代码 Option S（≥0.5ms）— ✗ 取消（门控 <0.5ms，peer+用户 2026-11-20）** | §4.1 单 outstanding + completion 绑 io_context 取 early_ns + re-arm 留 strand + handler 签名 + 分片末片戳 + 跨层 + 契约注释同步 + 验收。**不做**：收益 ~µs 不抵 asio completion executor 重构 + 契约修订风险 | — | 门控未通过 → 取消 |
| 1.5c | **降级（<0.5ms）— ✅ peer+用户批准（2026-11-20）** | §6 宏 OFF 回退 + harness 建模 arrival_noise。**生产侧已就位**：宏 AQUA_ARRIVAL_EARLY_MEASURE 根 CMake 默认 OFF（CMakeLists.txt:69），OFF 路径逐位等价已验证（919×2），instrumented 留树但门控 OFF 生产不激活，**无需回退代码**。剩余新工作=harness 参数化建模 arrival_noise（test-only，标定 p50≈10µs/p99≈16–22µs/保守 max≈298µs B 相），随 harness WP 做 | 生产 OFF 已就位 + harness test-only | 门控不通过（已裁定+批准） |

**WP 序（对方定，v3.1）**：用户批准 → **1.5a-pre rehearsal → 1.5a 测量 → 门控 → harness → A1/A2/B**（A1/A2/B 不得先开）。
**禁 push**；一主题一提交；1.5a-pre/1.5a/1.5b/c 分开；不与 P2 控制本体（A1/A2/B）混 commit。**1.5a 测完必回退（OFF）或推进 1.5b，instrumented 路径不留生产默认**（已 OFF 默认满足）。

**C 相慢 target 归属（peer 2026-11-20 收敛，非 1.5a 回归）**：1.5a 只改到达时间戳测量、**完全没动控制律**。C 相 target 仍按旧 `+1 槽/10s` 慢爬、arr2spk 30→40ms/drop14 是**延迟注入下旧 P2 控制行为**（与 P2pre D 段同源）。**C 的 arrival_noise p99=22µs 是 #27 结论；C 的 target 慢是 P2 WP-B 快攻击要解决的，记为 P2 验收基线**（0→50ms 轨迹，harness 须先复现 C 旧慢爬作 baseline 再验快攻击，§5.2）。1.5a 实验不含控制调整是预期非漏做，**不得拿 C 慢 target 否定 1.5a**。

---

## §9 待复审开放问题

1. ~~server 侧 handler 签名影响~~ **已核实**：ReceiveHandler server/client 共享（§7），加 arrival_ns 须改两侧 lambda，server 忽略（良性）；剩余复审点 = 是否给 server 也做早戳（本稿不做，server 无音频到达观测需求）。
2. **asio completion executor 语义（v3.1，1.5a-pre rehearsal 先于测量）**：`socket(strand)` + completion `bind_executor(inner_io_executor)` 是否真在 strand 派发前于 io_context 线程跑（§4.1 spike）。**1.5a 与 1.5b 同依赖**——失败则 1.5a early_ns 落 strand 内、arrival_noise 漏排队段、门控误判（假 p99），须换测量机制（socket 改 io_context executor + receive 投递串行化）或转降级。io_context 单 run vs 池影响 early handler 线程，但 Option S 单 outstanding 下 recv_endpoint 读稳定性不变量与线程数无关（只一个在途）。
3. **内核丢弃计数隔离/基线（v3 点 2）— ✅ 实测解决**：GetUdpStatistics/GetIpStatistics 全局计数；实机用 `netstat -s -p udp`（rxerr）+`-p ip`（InDiscards）测量前后 delta 基线扣除。三相 delta 均 0（背景 UDP 流量未污染零丢包证明，~502 pkt/s 音频流主导）。
4. arrival_noise/queue_only 诊断字段去留（降级路径保留观测 vs 回退）。
5. 0.5ms 门控阈值是否按 ptime/采样率标定（2ms ptime 下 0.5ms=0.25 槽，tail 桶 1ms 量化；阈值合理性待测数据）。
6. 内核 RX 戳（Windows SIO_TIMESTAMPING）是否值得后续 WP（本稿不做，用户态早戳先行）。
7. **分片帧末片 early_ns 追踪**：组装器记每片戳、帧完成取末片（§4），实现细节待复审。