# P1 正确性修复设计稿 — C1-C6 + S3（C7 已收口）

状态：**v2.2 用户裁定锁定（重发起=新建对象 / C4 收窄 / 跨格式恢复归 P6 GUI / 优先收尾 core 单会话），待实现指派**。实现前不动代码。
v2.1 附录（§V1-V6）回应同行评审 5 条；**v2.2 §V7 用户裁定**收窄 C4、定重发起方式与优先级（ supersede WP-F 原"最高危"框架）。
基线：design/adaptive_latency_baseline.md §2 缺陷登记册 / §4 P1 验收。
前置：C7 止血已落地（7a78836，ctest 833×3，单机 5 场景 + 双机 WiFi 结构验收 PASS）。
核实：四个只读子 Agent 已逐文件核对，**C1-C6/S3 全部在 C7 后原样存在**，下文 file:line 均为当前代码（HEAD 7a78836）实测，非基线旧行号。

硬约束（AGENT.md）：§4.4 RT 契约（RT 禁 mutex/阻塞锁、动态分配、同步 IO、睡眠等待业务条件、依赖另一 RT producer 的共享可变状态）；§4.2 packetizer 单 producer；§4.3 播放顺序契约（解码/几何→PLC/填充→接缝淡化→重采样→格式映射，不得重排）；§5 时间戳跳变只应来自流身份变化、缺帧不阻塞 RT、重锚只动消费者 floor/playhead 不 reset 存储；§6 INV-A/B 地址族语义、UDP 目的=控制连接对端；§7 设备切换四不变式（Timeline continuous，禁 seq/时间轴重置，SSRC 不变）；§12 不建第二套 runtime / 第二个播放 RingBuffer。

---

## 0. 总览与工作包分解

七个缺陷按"数据结构独立 + 风险分级"拆成 6 个工作包（WP），每包独立实现+独立验收，按风险从低到高 sequencing（phase-by-phase）：

| WP | 缺陷 | 侧 | 风险 | 直接服务 min T？ | 依赖 |
|---|---|---|---|---|---|
| A | C1+C2 | 采集 RT | 低-中 | 是（供给端测量真实化） | 无 |
| B | C6 | 播放 RT | 低-中 | 是（消费端 RT 净化） | 无（注意 C7 槽协议） |
| E | C3 | 发送 wire | 低 | 否（当前被 ts 派生帧身份掩盖，为 P2/P3 铺路） | 无（零 C7 接触） |
| C | C5 | 线程架构 | 中-高 | 是（客户端测量点不再停摆） | 无（是 D/F 的前置） |
| D | S3 | 发送 pacing | 中 | 是（发送端测量真实化） | A（供给）+ C（服务端 ioc） |
| F | C4 | 接收 resync | **高** | 否（韧性，P6 重叠） | C（push 静止机制）+ C7 reset 覆盖 |

**推荐 sequencing：A → B → E → C → D → F**。先做低风险、直接降 T 的测量真实化三包（A/B/E）建立信心与基线，再做架构包 C，再做依赖 C 的 S3（D），最后做最高危、与 C7 状态机交叠的 C4（F），此时 C5 的静止机制与 C7 reset 覆盖均已就位。

**与 C7 的交叠总原则**：C1/C2/C3/C6/S3 不触碰 C7 的 media_frontier/floor/epoch/F2 状态语义（C6 仅拉长/缩短 Reading 窗口，不改状态机）；**唯有 C4 会激活 C7 的 reset/F2 路径，是地雷区**，见 §F.3。

---

## WP-A：C1 + C2 采集 RT 净化

同一根因链：静默期每 20ms 一个 TimelineTick → `push_tick`（C2 写计数器）→ `sink.skip`（C1 锁+分配）→ 编码线程 `poll_skip_markers` 争同一把锁。两缺陷数据结构独立，可分别验收，但宜同包处理。

### A.1 C2 — CaptureTimeline 计数器原子化（机械、低风险）

证据：capture_timeline.h:191-199 成员全非原子；getter :137-145 裸读；server_runtime.cpp:760-761,804-808 诊断线程读。RT 写（push :99-110 / push_tick :156-175），诊断线程读（diag_thread jthread）。`lifecycle_mutex_` 只挡 start/stop/switch，RT push 不拿它 → 竞争成立。

设计：
- 把**诊断可见的 9 个计数器 + last_gap_ns_** 改 `std::atomic<std::uint64_t>`，RT 写用 `fetch_add/store(relaxed)`，getter `load(relaxed)`。名单：discontinuities_、discontinuity_flags_、last_gap_ns_、skip_ticks_、skipped_gaps_、skipped_frames_、input_blocks_、input_frames_、rejected_unaligned_blocks_。
- **last_end_qpc_ns_ / have_last_qpc_ 保持普通成员**：RT 私有锚点，唯一跨线程写是 close_stream（控制线程，在 capture_->stop() join RT 之后，happens-before 已保证），无诊断读者，不需原子。
- reset()（:121-134，生产零调用仅测试）同步改原子 store。
- server_runtime.h:135-150 的 packetizer_* 裸读接口一并覆盖。
- 仓内范式：dispatcher 计数（audio_network_dispatcher.h:84）与 wasapi capture 计数已全部 atomic+relaxed，C2 是链路唯一漏网组。诊断快照契约（server_diagnostics_snapshot.h:10）本就是"任意线程原子近似读"，逐字段 relaxed 符合口径，无需跨字段一致快照。

不变式：精确累计语义不变（relaxed 原子满足）；capture_timeline_test.cpp:85-233 断言不改自通。

### A.2 C1 — skip 历史无锁化（本包核心难点）

证据：audio_block_ring.cpp:96-110 skip()（RT 采集线程，锁 :102 + emplace_back :104 + erase(begin) :108）；:112-125 media_frame_at()（编码线程，锁 :114，upper_bound 二分）；:127-131 total_skipped_frames()（编码线程，锁 :129）。成员 audio_block_ring.h:68-81：skip_mutex_ + vector<pair> skip_history_（kMaxSkipHistory=1024）+ base_offset_ + cumulative_skip_。静默期 50Hz 常态路径（头文件"skip 罕见"注释已过时）。

RT 违约点：emplace_back 扩容=RT 堆分配；erase(begin)=O(n) 搬移；std::mutex=RT 阻塞锁（编码线程持锁二分期间 RT 被挂起，优先级反转无兜底）。

设计：**定长环形历史 + seqlock**（预分配，RT 无锁无分配）：
- 预分配定长环 `std::array<SkipEvent, kMaxSkipHistory>`（SkipEvent={at, cum}），构造期一次性分配；head/tail 用原子索引。
- RT skip()：seqlock 写侧——`seq.fetch_add(1, release)`（奇=写入中）→ 写环槽 head%cap → 满则推进 tail、base_offset_=最旧保留 cum → `seq.fetch_add(1, release)`（偶=稳定）。cumulative_skip_ 独立原子 relaxed fetch_add。**全程无 mutex、无堆分配、无 O(n) 搬移**（环覆盖 O(1)）。
- 编码 media_frame_at(index)：seqlock 读侧——读 seq（偶）→ 在环上直接做两段 upper_bound（处理 wrap，不拷贝不分配）→ 复查 seq 未变则采纳，否则重试（有界重试，编码线程非 WASAPI RT 回调，可容忍重试）。语义保持"index 前累计 skip 偏移 + base_offset_ 兜底"。
- total_skipped_frames()：cumulative_skip_.load(relaxed)，单调。
- **关键不变式（poll_skip_markers 依赖）**：累计计数每 tick 都涨（audio_network_dispatcher.cpp:266-268 靠此探测同下标连续 tick）——skip() 每次 fetch_add 不合并/不丢 tick。
- 裁剪语义保持：>1024 条裁最旧，media_frame_at/total_skipped_frames 结果与旧版一致（audio_block_ring_test.cpp:164-207 钉死）。
- **不改媒体时钟语义**（§5）：虚拟 skip 上线为 ts 跳变 + PT98 marker 是既有设计，本包只换同步原语，不动 skip→ts/marker 的语义。

备选（若 seqlock 环上二分复杂度过高）：RT 侧只维护原子 cumulative_skip_ + 定长环发布事件，编码侧维护自己的历史镜像（单消费者，编码线程内无锁重建）。但此备选需保证编码镜像与 RT 发布一致，复杂度转移而非消除。**推荐 seqlock 环**。

验收（WP-A）：
- ctest：audio_block_ring_test（含裁剪）、capture_timeline_test 全绿，语义不变。
- RT 契约审查：skip() 路径无 mutex/无堆分配/无 O(n)；计数器全 relaxed 原子。
- e2e：长静默段（停采/静音）编码不 stall，gap_p99 不被采集侧自伤垫高；切歌 skip marker 语义不回归。

---

## WP-B：C6 播放 RT 净化

### B.1 pull 零中间拷贝（核心）

证据：packet_store.h:56-83 StoredPacket 含 `array<byte,8192> payload_storage`（≈8.2KB 定长，**无堆分配**）；PacketStorePullResult 按值含 StoredPacket。packet_store.cpp:253-297 pull()：`PacketStorePullResult result;`（:255）每次值初始化=8KB 清零（Missing 也清）→ 命中 copy_packet（:217-233）拷 payload_size → 调用方 playout_controller.cpp:835 `const auto pulled = store_->pull(expected)` 后再 memcpy 进 current_slot_（:851/:869）。每槽=8KB 栈清零+payload 拷+再 memcpy；10ms 回调/2ms 槽=5 槽/拍。

违约性质：违反 RT 重活/栈压（≈8.2KB/调用），**非 §4.4 分配禁令**（定长数组）。

设计：pull 改为**直拷调用方缓冲**——`pull(expected, out_span)` 把 payload 一次 memcpy 直达调用方 current_slot_ 缓冲，返回 kind+size，**消除 8KB 中间结构清零 + 双拷贝**。Missing 路径不再零初始化 8KB。
- 保持 C7 槽协议（packet_store.cpp:268-271 注释）：CAS 占 Reading → 拷贝完成 → advance_play_floor（:270）→ 置 Empty。**拷贝/消费完成前 floor 不前进、槽不释放**；生产者期间见 Reading→SlotConflict 丢重复包。零拷贝改造只是缩短 Reading 窗口，不改状态机语义。
- 空洞前进 floor（:289-294，S2 登记）行为不变。
- reanchor_play_floor_to（:310-314）由 pull 同线程（RT）调用，串行无新竞争。
- StoredPacket 结构若仍被其它路径用则保留；pull 结果结构精简为 kind+size（+必要元数据），不再按值携带 8KB。

### B.2 stream_resampler 预分配（机械）

证据：stream_resampler.cpp:66-69（push_f32）/:83-86（push_s16）`buffer_.resize(need)` RT 堆分配；:163 `float_scratch_.resize(out_count)`（pull_s16）。configure()（:57-62）已为 scratch_ 预分配最坏界，但 resampler_.reset(channels) 只 clear 不 reserve → 首次回调必分配，设备切换后 burst 几何增大再分配。

设计：configure 期按最坏界 `ceil(max_frames×(1+max_ratio))+margin` 对 buffer_/float_scratch_ 一次性 reserve；reset() 保留 capacity；RT 路径永不 resize（need>capacity 属配置错误，RT 上断言/兜底静音而非分配）。调用点 playout_store_stage.cpp:180-205（RT）。

### B.3 AAudio 致命路径（Android 暂缓，仅编译安全的机械最小改）

证据：aaudio_audio_playback.cpp:540-560 dispatch_event RT 拿 event_callback_mutex_（:546）+ 同步回调（:553）；RT 触发 on_data_callback 兜底 :657/:684 → report_fatal_once → 整条同步 spdlog 锁/IO + asio::post 分配在 RT。on_error_callback（:729-752）本就在独立错误线程（非 RT），不违约。WASAPI 侧错误本走独立 event_thread_（:158-165），无此问题。

设计（暂缓深度实现，仅去 RT 违约且保编译）：RT 侧只置原子 fatal 标志 + 返回 STOP；事件投递交错误线程 / stop() 路径（stop() :480-490 已有 pending_error 投递先例）。**不破坏 Android 编译**；GUI/Android 功能实现按约定后置。

验收（WP-B）：
- ctest：packet_store / stream_resampler 全绿；C7 槽协议回归（floor/slot lifecycle、F2/DropToTarget 不回归）。
- RT 审查：pull 无 8KB 清零、单 memcpy；resampler RT 无 resize；AAudio RT 无 mutex/同步回调。
- e2e：播放无回归，arr2spk/miss 不劣化；设备切换后 resampler 无 RT 分配。

---

## WP-E：C3 wire seq 单调（低风险，零 C7 接触）

证据：audio_network_dispatcher.cpp:373-393。单分片重锚 `ctx.next_sequence = frame.sequence & 0xFFFF`（:382-384）；多分片用游标 `ctx.next_sequence++`（:390）。倒退算术：帧 X 有 N≥2 片占 seq X..X+N−1，游标停 X+N；下一帧 X+1 单分片重锚 X+1 → wire seq 倒退 N−2。多分片真实发生：PCM 2ch f32 ≥4ms→2 片、8ch f32 2ms→3 片（payload=ceil/1400，udp_config.h:33）。

当前影响面：**应用层伤害已被 P1.0a 中和**——客户端帧身份 timestamp 派生（frame_assembler.cpp:108-133，重组键 (ssrc,ts) 不用 seq），wire seq 唯一消费者是 udp_client.cpp:286-296 半窗展开，其结果仅在无组装器回退路径（:314）当帧号，而 ClientRuntime 恒配组装器（client_runtime.cpp:385）→ 该路径不走。故 C3 今天是**协议语义缺陷**（RTP seq 非单调，毒害 P2/P3 NACK/RTX、datagram 级丢包/乱序判定、第三方 RTP 工具），非当前播放失真源。

设计（**决策点 D1**）：
- **推荐：纯游标单调递增**——取消单分片重锚，wire seq 每 datagram 严格 +1（RTP 合规），media 身份继续 timestamp 派生。媒体跳变只在 timestamp 表达（符合 §5"时间戳跳变只应来自流身份变化"），不再要求"虚拟跳变在 seq 可见"。
- marker（PT98）seq 口径（:250-252）随之重定义：marker 不占内容 seq 空间，客户端在 ext 展开前分流 marker（udp_client.cpp:269-282），不污染基准。
- 备选：保留 media/F 对齐但重锚只前进不后退（forward-only clamp）。复杂度更高且仍留耦合，不推荐。
- **只动 seq 分配，不动 timestamp**（§5）→ 与 C7 状态（media_frontier/floor/epoch）零接触。
- 若改"seq 递增"口径，同步 AGENT.md §4.2/§7 成文契约（分片≤1400B、单片 seq 递增、同帧共享 ts）。

验收（WP-E）：ctest 多分片 seq 单调（新增 2/3 分片用例）；第三方 RTP 工具 sanity；播放无回归（帧身份 ts 派生不变）。

---

## WP-C：C5 线程边界重划（架构，中-高风险）

现状核实（基线描述需修正）：**CLI 周期控制 tick 已移出 ioc**（9739fa4，专用 control jthread，client_main.cpp:139-187，因同步 WASAPI 枚举 9-11ms 偶发>15ms）。C5 剩余范围收窄为：

1. **客户端三条事件驱动 post 仍在 ioc 就地执行设备事务**：
   - 错误恢复 client_runtime.cpp:993-997 → service_playback_recovery（:1022-1095）持 lifecycle_mutex_（:1046）→ restart_on_error（:1089）→ switch_to。
   - resync :1111-1131 → playback_->stop()（同步 join RT）+ service_resync + restart。**关键依赖**（:1106-1109 注释）：单 ioc.run() 线程任务与 push（UDP strand handler）串行 → 任务执行期间 push 静止。搬离 ioc 破坏此假设，**必须重新提供静止机制**。
   - 设备快照通知 :1248-1269 → service_devices_changed（:1278）→ switch_to/restart_on_error（Windows CLI 无推送者，Android 活跃）。
2. **2s sleep 载体**：playback_manager.cpp:363-399，kSwitchRetryAttempts=4 × backoff 200ms×attempt（200+400+600+800=2s，:373-374），仅显式 target+瞬时错误。期间 recv 停摆→64KB 内核缓冲溢出（≈90ms 即满）；lifecycle_mutex_ 被持→CLI 控制 poll/stop 也卡；heartbeat ACK 停。
3. **C API / GUI tick-on-ioc**：aqua_capi.cpp:131-157 supervision_main ioc steady_timer 每 500ms poll_control + ioc.run() 单线程兼收包+全控制/设备事务（C5 完整形态）；GUI client_session.cpp:508-528 同形态（暂缓但保编译）。
4. **服务端 control_tick 在主 ioc**：server_main.cpp:126-157 steady_timer 每 500ms service_capture_switching → CaptureManager::tick → DeviceSetPoller::poll → 同步 WASAPI COM 枚举 + 默认设备查询；错误 restart_on_error 数百 ms 阻塞。**服务端 ioc 被卡停的不只收包，还有音频发送泵 + 心跳 ACK**→客户端可能误判 UDP 路径死亡。TCP 控制面已自有 ioc+control_thread_（control_server.cpp:602-607），不在主 ioc。CaptureManager 无 sleep 重试（2s sleep 仅播放侧）。

设计（**决策点 D2：改造烈度**）：
- **推荐：目标态线程边界**——网络 ioc（strand）只留 recv/push/estimator/heartbeat/tx 泵；设备事务（含 2s 重试改 tick pacing）归控制线程；服务端 control_tick 仿客户端 9739fa4 搬专用 jthread。
  - 2s sleep 重试 → **tick pacing**：复用同文件 settle Throttled 范式（playback_manager.cpp:504-529 注释"交给 supervision tick 再驱动，无需在 ioc sleep"），回滚重试由控制/supervision tick 分次驱动，ioc 上永不 sleep。
  - 客户端三条 post 的设备事务移控制线程（CLI 已有 control jthread 可复用）；C API supervision poll_control 移离 ioc；GUI 同构改造或至少不回归（暂缓深度，保编译）。
  - **resync push 静止机制（C4 前置）**：以 recv strand 上的原子 gate / pause-push 标志 + strand 同步实现"resync 编排期间 push 静止"，替代单 ioc 串行假设。此机制是 WP-F 的依赖。
- 备选（最小改）：仅把 2s sleep 改 tick pacing + 服务端 control_tick 搬 jthread，客户端三 post 暂留 ioc。降低风险但 recv 仍会被设备事务短暂阻塞，测量真实化不彻底。
- 复用基础设施：CLI control jthread、CallbackGate（detach 防 UAF）、lifecycle_mutex_、settle Throttled、strand。
- 不变式：§6 地址语义/INV-A/B、§7 设备切换四不变式、§12 不建第二套 runtime。

验收（WP-C）：ctest；RT/线程审查（ioc 无 sleep/无同步设备枚举）；e2e 设备切换/错误恢复期间 arrival gap 不停摆（测恢复期收包间隔）；2s 重试不再阻塞 recv；服务端枚举/切换期间发送泵+心跳 ACK 不断。

---

## WP-D：S3 发送侧池化 + per-client 队列（依赖 A/C）

证据（行号已漂移，按当前核实）：
- 每包≥3 堆分配：network_frame.cpp:130 `encode()` 返回新 vector（调用 dispatcher.cpp:392-393/:359）；dispatcher.cpp:402 make_shared 控制块；asio 每 op 堆分配（udp_transport.cpp:605-649 async_send_to IOCP op+handler，:495 post handler）。PCM 2ms stereo f32=1920B>1400→2 分片，上述×2。
- ≥2 锁/包：State::tx_queue_mutex（udp_transport.h:236）入队（send 线程 :450）+ 泵取（ioc :583）+ 完成（ioc :610）→ send 与 ioc 每包同锁 rendezvous 两次。
- 共享 64 槽队列：UDP_MAX_QUEUED_DATAGRAMS=64（udp_config.h:81）；deque<PendingSend> send_queue + 单 in_flight（udp_transport.h:236-242）；**每地址族一条 transport**（v4/v6，udp_server.cpp:20-21），broadcast_to（:232-256）同族全客户端塞同一 64 槽 deque、同一 strand 单泵串行、同时刻仅 1 in_flight。慢客户端拖累：单 in_flight 头端阻塞全族；溢出 drop-oldest 不分归属（:457-461）；积压=全族排队延迟。payload 共享 shared_ptr（广播零拷贝，这点好）。
- 测量污染：发送方不打墙钟发送时间戳（RTP ts=媒体位置，dispatcher.cpp:385，encode 入队即定）；客户端 arrival_ns=steady_clock::now()（udp_client.cpp:200-202，ioc strand）→ estimator 用到达间隔 vs 媒体间隔（jitter_estimator.cpp:226）→ **发送侧任何排队/锁/分配/泵延迟 1:1 进 arrival_interval→tail_p99/gap_p99/stall_peak 虚高**，无机制区分网络抖动 vs 服务端自伤。下游 T/地板全被垫高（playout_controller.cpp:589,536-537,1165；client_runtime.cpp:1201-1203）。
- pacing 本身：send_run（dispatcher.cpp:457-530）next_send+=period，PaceWaiter 高精度可等待定时器（:53-110），晚醒补发上限 5。pacing 只决定何时调 send_to_shared，实发时刻还经分配+锁+strand+单泵串行，这段方差不受 pacing 控制。

设计：
- **wire encode 池化**：NetworkFrame::encode() 输出写入预分配缓冲（照抄 EncodedFrameQueue 模板，encoded_frame_queue.h:35-137，构造期 32 槽×8192B 一次性分配、SPSC 无锁无分配）。消除每包 vector + make_shared 分配。
- **per-client 独立 tx 队列**：UdpServer 层按 session 分队列+泵（或每 session 独立 transport），慢客户端不阻塞他族；溢出 drop 只影响该 session。替换共享 64 槽 per-family deque。
- **降锁**：per-client SPSC（send 线程→ioc 泵）无锁队列，消除 tx_queue_mutex 每包 rendezvous。
- asio 每 op 分配（IOCP）：较难，**决策点 D3**——预分配 op/复用 handler，或专职线程同步 sendto；可本包先做池化+分队列+降锁，asio op 分配若代价过高登记后续。
- 依赖：A（供给端 C1 不修则编码成簇/迟滞→pacing 拍空转→追赶突发）；C（服务端 ioc 控制 tick 不搬则发送泵被枚举阻塞）。**S3 测量污染三段：服务端供给(C1)+服务端发送(S3 本体)+客户端测量(C5)，三者同修才彻底**。

验收（WP-D）：ctest（适配 64 槽断言：udp_loopback_test.cpp:334、udp_edge_cases_test.cpp:239-246 tx_queue_depth==64）；e2e 多客户端慢客户端隔离（一客户端阻塞不拖累他族）；tail/gap_p99 较修前下降（测量真实化量化）；pacing catchup/phase_resets 不劣化。

---

## WP-F：C4 换流/重启 resync（**经 D7/D8 收窄为低-中风险，见 §V7.3**；原"最高危地雷区"框架已 supersede）

> **v2.2 收窄**：重发起=新建对象（D7）→ core 状态天然全新，F.3 旧 A 地雷生产不咬人。C4 = 干净死 + 干净起 + 合成 resync 回归（test-only）；不必打通生产 SSRC/ts-base 放行路径。reset 覆盖（§V2）仅合成回归复用 controller 时需要。跨格式/重启恢复归 P6 GUI（D9）。下文 F.1-F.3 保留作合成回归与 reset 覆盖的技术参考，生产范围以 §V7.3 为准。
>
> **v2.3 吸收（C-2b 收窄决定）**：C-2b 已落地（commit 8dfc474）= 错误恢复/设备通知/C-API 设备事务移离 ioc + condvar 即时唤醒；**PushGate{Running,Quiescing,Quiesced} + resync 编排移离 ioc 移入本 WP-F**（§V6.5）——其唯一真实消费者是本包的合成 resync 回归（生产 resync 为死代码，C4/D8）。GUI 仍 tick-on-ioc 不消费 wake，设备错误恢复延迟即时→≤500ms，为 core 去 ioc post 的必然结果，GUI 深度改造（含 wake 采纳）后置 P6（D10），本包不修。

证据：
- SSRC 首包钉扎永久丢：udp_client.cpp:240-264（ssrc_pinned && pkt_ssrc!=expected → return，无解除路径）；状态 udp_client.h:218-221；**UdpClient 无 reset/clear API**，configure_assembly（:43-57）启动后拒再调。
- ts base 定死 + ext<base 丢：frame_assembler.cpp:120-127（base_timestamp_ext_ 首帧定死，ext<base → nullopt）；**FrameAssembler 无 reset**（公开 API 仅 push/expire/诊断，frame_assembler.h:55-69）。
- generation/resync 不可达：source_clock_tracker.cpp:123-128（SSRC 变→generation++/reset）；playout_controller.cpp:1009-1017（generation!=last→resync_pending）；client_runtime.cpp:1097-1140 编排（post ioc→stop join pull→service_resync→reset→restart）。
- 不可达因果链：server 重启→新随机 SSRC+新随机 ts offset（server_runtime.cpp:254-263）→新 SSRC 包在 udp_client.cpp:240 被丢到不了 tracker→generation 永不++→resync 全链路死代码。即使 SSRC 碰巧同，新 ts ext<base 也在 assembler:125 被丢。

### F.1 设计

- **新增复位 API**：UdpClient::reset_stream()（清 SSRC 钉扎 rtp_ssrc_valid/expected_rtp_ssrc + ext 基准 rtp_seq_valid/last_rtp_ext_seq）；FrameAssembler::reset()（清 base_timestamp_ext_/last_timestamp_ext_/槽）。**均在 recv strand 上执行，双方静止**（依赖 WP-C 的 push 静止机制），不引入 RT 锁。
- **触发条件严格 = 流身份变化**：放行新 SSRC 包（不再永久丢）→ 检测 SSRC 变 → generation++ → resync 编排（含 UdpClient/assembler 复位）。**区分三态**：
  - 新 SSRC = 新流 → 合法全量 reset（§5"流身份变化是允许全量 reset 的唯一合法理由"）。
  - 同流扰动（SSRC 不变）→ 走 C7 既有重锚/掩盖，**不 reset**。
  - **设备切换（SSRC 不变）→ 绝不 reset**（§7 Timeline continuous 禁 seq/时间轴重置）。复位触发绝不能挂在设备 restart 上。
- resync 编排复位范围扩到接收侧三层（UdpClient 钉扎/ext + assembler base/槽 + 既有 PlayoutController/PacketStore reset）。SourceClockTracker 靠 observe SSRC 变自复位（既有）。

### F.2 时序瞬态

放行新 SSRC 后、resync 编排完成前，新流包短暂 push 进旧窗口被拒（Late/OOW）属瞬态；OOW 计数会喂 C7 判据，需确认 reset 清零覆盖（consecutive_out_of_window_ 已清，playout_controller.cpp:1610）。

### F.3 **C4×C7 交互地雷（必须钉死，已确认）**

`PlayoutController::reset()`（playout_controller.cpp:1587-1665）**不清 last_seen_extended_（A）**（唯一写点 push_impl :185-189）。C4 修好后新流 frame_index 从 ~0 起算（assembler base 复位），而 A 仍是旧流最大值 → **F2 判据 `a_frames > content_head + (cap−T)×F`（:1247-1248）在新流开播后必然成立** → 误发 ForwardReanchor 把 floor 锚到旧流 A−T → 新流全部 Late → **C4 修好反而触发 C7 机制二次致死**。

**强制设计约束**：
- reset() **必须清 last_seen_extended_**（及 producer_highest_ 等到达头状态），或按 generation 失效。这是 C4 落地的硬前置，缺它则 C4 修复直接引爆 C7。
- reset 覆盖核对清单：**全量见 §V2**（必清增补 last_seen_extended_/arrival_gap_p99_ms_/drift_floor_ms_+converged/votes/last_target_eval_ns_/涨跌票/loss 基线，建议清 published_lead_*/last_pull_ns_，有意保留 target_floor_ms_/test 钩子）。已清确认：media_frontier_/have_u64_media_（packet_store.cpp:382-383）、bl_ewma_ms_/forward_reanchor_count_/epoch/high_water_beats_/producer_highest_/consecutive_out_of_window_（playout_controller.cpp:1613-1691）。**last_seen_extended_ 未清，本包补（最高优先）**。
- **新增硬回归单测**：模拟"旧流高 A → resync → 新流低 frame_index"，断言 reset 后 F2 不误发、新流正常开播不 Late。此测试在旧代码（reset 不清 A）下必失败、新代码必通过（仿 C7 forced-T 回归范式）。

验收（WP-F，**口径见 §V1 决策 D6**）：
- ctest：F.3 硬回归（旧必失败/新必通过，断言口径见 §V2）；resync 复位覆盖单测；UdpClient/FrameAssembler 数据面按流复位单测。
- e2e：**同会话合成 SSRC/ts-base 注入**（损伤代理改写或 test-only 钩子）→ resync_events+1 → reset→Prebuffer→重攒 T→Content，无 drop/reanchor 误计；**切歌**（流身份变→恢复）；**设备切换 NO reset**（§7 不回归）；C7 无假 F2（地雷回归）；1% 丢包/抖动下 resync 路径不引入新锁死。
- **server 进程重启不在 P1 验"恢复出声"**：控制面随之死亡、ClientRuntime 无重连（S9/P6，Degraded 终态），P1 只验"重启→客户端按既有语义 Degraded 干净退出，不挂死不半活"；"重启→重连→恢复"归 P6。
- 结构判据沿用 §10.1：media 前进/oow 有界/T 不棘轮/epoch 有界/恢复≤5s。

---

## 测试适配清单（汇总）

- audio_block_ring_test.cpp:164-207（C1 裁剪语义，保持不改自通）。
- capture_timeline_test.cpp:85-233（C2 精确累计，relaxed 原子满足）。
- packet_store / stream_resampler 测试（C6 pull 签名变更需适配；C7 槽协议回归）。
- udp_loopback_test.cpp:334、udp_edge_cases_test.cpp:239-246（S3 64 槽断言，per-client 队列后适配）。
- 新增：C3 多分片 seq 单调；C4 F.3 硬回归 + resync 复位覆盖；C5 恢复期收包不停摆。

## 暂缓项（按约定）

- Android/AAudio 深度实现暂缓（C6 B.3 仅去 RT 违约的编译安全机械最小改）。
- GUI 功能暂缓（C5 GUI 同构改造或至少不回归，保编译）。
- diag JNI/Kotlin 机械同步：若本批改动 po/诊断字段，按 C7 范式一次改净（po/c_api/JNI/Kotlin）。

## 决策点（已锁定）

- **D1（C3 seq 语义）✓ 纯游标单调递增**（RTP 合规，media 身份 ts 派生；marker 不占内容 seq 空间；同步 AGENT.md §4.2/§7 口径）。
- **D2（C5 烈度）✓ 目标态线程边界**（设备事务全归控制线程 + 服务端 tick 搬 jthread + 2s sleep 改 tick pacing + 重建 resync push 静止机制；C API 同构、GUI 保编译不回归）。
- **D3（S3 asio op 分配）✓ 本包先做池化+分队列+降锁**，asio IOCP 每 op 分配登记后续（代价过高时单独评估）。
- **D4（C4 归属）✓ 留 P1，sequencing 最后**（待 C5 静止机制 + C7 reset 覆盖就位，F.3 硬回归前置）。
- **D5（sequencing）✓ A→B→E→C→D→F**（低风险测量包先行，架构包居中，高危 C4 收尾）。
- **D6（C4 触发源/e2e 口径）✓ 见 §V1**：P1 验"同会话合成流身份变化→数据面 resync"，server 进程重启→恢复归 P6；**经 D7/D8 进一步收窄：合成回归 test-only，不必打通生产身份变化路径**。
- **D7（重发起方式）✓ 新建 ClientRuntime**（§V7.2，用户裁定）：core 状态天然全新，F.3 地雷生产不咬人；core 不做 reconnect/re-session/format-hot-switch。
- **D8（C4 收窄）✓ 干净死 + 干净起 + 合成 resync 回归**（§V7.3）：WP-F 风险高→低-中，reset 覆盖仅合成回归复用 controller 时需要。
- **D9（跨格式/重启恢复归属）✓ P6 GUI 会话编排**（§V7.4）：出 P1 core；core 侧跨格式不停机增强明确不做（§12）。
- **D10（优先级）✓ 先收尾 P1 core 单会话 A→B→E→C→D→收窄 F**（§V7.5，用户裁定）；P6 GUI 编排后置。

## 验收总口径（P1 收口）

ctest 全绿（0 disabled）+ RT 契约审查（采集/播放 RT 无锁无分配无 sleep）+ LAN e2e 无回归 + 1% 丢包 60s 不崩 + delay 0 50/100 不锁死 + C7 forced-T 回归仍 PASS + **C4 F.3 硬回归** + 干净段零 DropToTarget + 测量真实化（tail/gap_p99 较修前下降，T 收敛更低）。双机 WiFi 复验沿用本轮 §10.1 结构判据。

---

# v2.1 附录 — 同行评审收敛（不改代码）

来源：用户亲自核 wifi_p1_acceptance_client.log（drop 26 = high_water 20 + hold_timeout 5 + forward_reanchor 1；F2 p_target=A−T 正确；0.1% tgt 7-8 稳定；干净段零 drop）+ 逐节对当前代码，**认可 P1 C7 验收与 6 包/sequencing**，提出 5 条待确认/要改 + 改进项。两个只读子 Agent 已逐行核实，下文 file:line 均当前代码实测。**唯一不认可项 = C4 "server 重启" e2e 在当前控制面生命周期下的可达性**，§V1 闭环。

## §V1 C4 触发源与 e2e 口径（评审第 1 条 — 成立，且比评审更严）

### V1.1 评审论点核实：server-restart→resync→recover 在 P1 结构不可达
- **Degraded 是终态，无任何重连**：控制连接一生只建一次（client_runtime.cpp:263/273 connect_to_server+connect）；ControlClient 公共 API 只有 connect_to_server/connect/disconnect，无 reconnect/retry（control_client.h:105-134）。控制面死亡回调 on_control_plane_dead（client_runtime.cpp:1391-1404）幂等 latch 置 Degraded，注释明示"TCP 断了 ping 救不回来，会话没了重 ping 也没用，不重试"；UDP 判死同终态（:1363-1368）。裁决 StopDegraded（:1230-1231）→ client_main.cpp:177-184 `client.stop(); ioc.stop(); return`。GUI 同语义（client_session.cpp:545）。
- **server 进程重启必然先杀控制面**：keepalive 1000ms 间隔、连续 3 次失败→TransportDead（control_client.cpp:18/253-272，control_config.h:31）；即使 TCP 假活，新进程无此 session→首次 Keepalive 即 SessionGone。服务端 SESSION_TIMEOUT=5000ms/REAP=200ms（udp_config.h:103/107），reap 同时 leave 流（server_runtime.cpp:1318-1326）。客户端拿不到新 ConnectAck（connect 只在 start 路径）。**结论：不加 P6 控制面重连，server-restart→恢复出声 e2e 不可达。**

### V1.2 活会话内产生新 SSRC 的全部路径（逐条排查 = 今天无现实触发器）
SSRC 唯一分配点 StreamTable::join 新建条目（stream_table.cpp:269-275 `entry.ssrc = next_ssrc_++`）：
1. 同配置 re-join **不换 SSRC**（:251-252 注释"不新建编码器、不换 SSRC，只多一个订阅者"）。
2. leave 后 re-add 才新 SSRC（:300），但 join 只从 Connect 协商调用（control_server.cpp:377），客户端一生 Connect 一次；leave 只在 Disconnect/reap；协议无"换流"消息（control_protocol.h:49-65 仅 Connect/Disconnect/Keepalive/Error）。
3. **采集设备切换不换 SSRC**：service_capture_switching（server_runtime.cpp:1098-1182）只走 capture_manager restart/tick，不触 stream_table/dispatcher；rebuild_contexts 的 SSRC 取自 entry.ssrc（audio_network_dispatcher.cpp:200-202/215）。符合 §7 Timeline continuous。
4. 进程重启换 SSRC（rtp_ssrc_ 每 run 随机，server_runtime.cpp:252-261/619-640）——但控制面一起死（V1.1）。
5. **无 SSRC 测试钩子**：全库只有 test_forced_target_slots（T 钩子，client_runtime.cpp:784），无 force_ssrc/rekey。

### V1.3 新事实（评审未列，改变 WP-F 范围）：generation→Resync 今天在生产是死代码
C4 数据面修复尚未落地，新 SSRC 包在 UDP 层就被丢，到不了 tracker：
- SSRC 首包钉扎仍在（udp_client.cpp:240-259 `ssrc_pinned && pkt_ssrc!=expected → return`，无解除路径，已亲自复核）。
- ts-base 首帧定死仍在（frame_assembler.cpp:120-127，ext<base→nullopt）；**FrameAssembler 无 reset 方法**；生产无任何 estimator->reset()/tracker->reset() 调用。
- 故新 SSRC 包永远到不了 tracker->observe（client_runtime.cpp:864），generation_++（source_clock_tracker.cpp:124-128）不发生，pull 的 Resync 判定（playout_controller.cpp:1035-1044）永不触发。现有 Resync 测试（playout_controller_test.cpp:1844 ResyncOnGenerationChangeRebuffersToTarget）**绕过 UDP 层直接驱动 controller+tracker**。

### V1.4 决策 D6（C4 口径闭环）
- **WP-F 范围修正**：C4 修复必须**先打通"会话内流身份变化"数据面路径**——UdpClient SSRC 钉扎按流复位/放行 + FrameAssembler ts-base 按流复位 + estimator/tracker 按流复位——否则 generation→Resync 永远是生产死代码。F.1 的"新增复位 API"是必要非充分，触发链（放行新 SSRC→检测变→generation++→编排复位）必须端到端打通。
- **P1 e2e 口径**：改为"**同一控制会话内合成 SSRC/ts-base 变化**"（损伤代理改写 SSRC/ts，或 test-only 注入钩子）。判据 = resync_events+1、reset→Prebuffer→重攒 T→Content、无 drop/reanchor 误计、C7 无假 F2。
- **server 进程重启归 P6**（S9 控制面重连）：P1 只验"重启→客户端按既有语义 Degraded 干净退出，不挂死不半活"；"重启→重连→恢复出声"在 P6 验。
- **硬回归分层**：controller+tracker 层（沿用现有绕过 UDP 的测试模式）+ UdpClient/FrameAssembler 数据面按流复位单测 + 合成注入 e2e。
- 验收矩阵已据此改写（见 WP-F 验收节），**不再写"server 重启→恢复出声"**。

## §V2 C4 reset 覆盖清单（评审第 2 条 — 方向成立，机制需修正）

### V2.1 reset() 已清/重播种（确认，评审对这些无异议是对的）
playout_controller.cpp:1613-1691 全文核对：store_->reset()、clock_.clear/reset_epoch（epoch=0）、started_=false、state_=Prebuffer、hold_frames_=0、resync_pending_=false、have_generation_/last_generation_、current_slot_*、pending_reanchor_/last_reanchor_ns_、**current_target_packets_ 重播种为 policy 默认**、has_first_accepted_/first_accepted_、**producer_highest_=0**、consecutive_out_of_window_/consecutive_late_=0、rejected_*、reanchor_* 全组、source_gap_*、accepted_slots_、late_* 全组、conceal_*、**bl_ewma_ms_=0（F5 快照已清）**、last_drop_reason_、**forward_reanchor_count_=0（F2 计数已清）**、previous_slot_valid_/continuity_pending_、last_samples_ 清零、start_*、forward_jumps_/drop_*、**high_water_beats_=0**、fast_start_、late_fraction_pct_/fill_growing_、lead_*、plc_*/consecutive_plc_、lead_hist_ 全桶、published_play_sequence_/published_epoch_/published_seeded_/**published_state_**。
PacketStore::reset（packet_store.cpp:362-384）**完整**：全槽字段 + have_max_sequence_/max_extended_sequence_/preplayout_* + play_floor_=0/have_play_floor_=false + **media_frontier_=0/have_u64_media_=false**。

### V2.2 必清增补（C4×C7 硬回归前置，双方静止契约下 push-strand 独占字段可安全清）
| 字段 | 写者/读者 | 不清的危害 | 增补 |
|---|---|---|---|
| **last_seen_extended_**（h:717） | push_impl:185-189（**含被拒包**）；F2:1271 a_frames=A×F、restart:1067-1068 | **最危险**：新流 media 从小值起、旧 A 巨大→F2 判据恒真→首拍伪 ForwardReanchor 跳旧 A−T→新包全 Late/OOW（C7 自激形态） | =0 |
| **arrival_gap_p99_ms_**（h:705，初值−1） | update_target:507 **逐包写**（5s 门之前）；pull:1191 high_water=max(10,此值) | 旧 p99 偏大掩盖真 HighWater/偏小伪 HighWater drop | =−1.0（回未建立，high_water 退 10ms 下限） |
| **drift_floor_ms_**（h:702） | 仅 5s eval:572/576；**仅诊断 accessor 读**（client_runtime.cpp:1665） | stale 只误导诊断/断言（T 公式用每次 eval 现算的局部 effective_floor_ms，不回读此原子） | =0.0 |
| **drift_floor_converged_/drift_floor_clean_votes_**（h:730-731） | eval:556-563/577-578；eval:566-568 收敛档用小界 | 新流首 eval 被 5s 门推迟期间状态旧，回归确定性差 | =false / =0 |
| **last_target_eval_ns_**（h:722） | eval:526；5s 门:522-525 | **新流首评估最多推迟 5s**，T 停默认种子、drift floor/measured block 不重算（评审"继承旧地板直到 5s eval"的实际机制主要是它） | =0（新流首包立即评估） |
| **target_rise_votes_/target_fall_votes_**（h:725-726） | eval:615-654 | 旧票带进新流首 eval（可致首 eval 即±1 槽） | =0 |
| **target_eval_loss_events_**（h:733） | eval:580 | loss 基线 stale；与 estimator 复位策略配套 | 复位 estimator 则=0，否则保留并注明 |

### V2.3 建议一并清
- published_lead_frames_/published_lead_slots_（h:696/714，pull:1540-1541 写、update_late_deficit:308/no_content 读）：与其余四个 published 对齐（Resync 等待拍已逐拍置 0，影响小，直接 reset() 调用方有 stale 窗口）。
- last_pull_ns_（h:719，pull:1105 写、中断检测:1061-1065/EWMA:1095-1105 读）：resync stop→restart 空档后首拍间隔跨空档，与 stale last_seen_extended_ 组合可误触 stream_restart_reanchor；清 0 防首拍误判断流、EWMA 不吃空档样本。

### V2.4 机制修正（评审两处不准确）
1. **arrival_gap_p99_ms_ 是逐包刷新，不是 5s**：stale 窗口 = prebuffer 静默期 + estimator 污染（estimator 本身不被 reset，新包到达后旧新混合），不是"直到下次 5s eval"。
2. **drift_floor_ms_ 原子只供诊断**：真正影响 T 地板的残留来自 drift_floor_converged_/clean_votes_ + last_target_eval_ns_ 的 5s 相位继承，不是该原子本身。

### V2.5 有意保留（不进 reset 清单）
- **target_floor_ms_**（端点几何，control 写）：sync_geometric_floor（client_runtime.cpp:1162-1219）每次 poll_control 调但**值相等短路**（:1208-1211）；同设备几何不变，reset 不清合理。**但注意**其 capture_block_frames 取自 estimator arrival_gap_p99（:1201-1204）——estimator 不复位则几何地板也被旧流节奏污染（V2.6 前置）。
- render_gap_threshold_ns_（几何配置）、pull_interval_ewma_ms_（设备节奏）、累计诊断 resync_events_/target_changes_/stream_restart_reanchor_/render_gap_events_（注释明示保留）。
- **test_forced_target_slots_**（注释:1662-1663"test 钩子不清，由测试显式 set 0 关闭"）：**C4×C7 回归必须显式 set 0**。

### V2.6 reset() 之外的同回归前置
UdpClient SSRC 钉扎、FrameAssembler ts-base、estimator_ 必须按流身份复位/放行（§V1.3）——否则新流 TargetInput 仍旧新混合，且 generation 根本不可达。

### V2.7 硬回归断言口径
模拟"旧流高 A + 旧 gap_p99 + 旧 drift floor + 旧 eval 相位 → resync → 新流低 frame_index"，断言 **reset 后旧 A/旧 gap/旧 floor/旧 eval 相位均不参与新流首拍**：F2 不误发、high_water 用 10ms 下限、新流首包立即评估、新流正常开播不 Late。旧代码（reset 不清这些）必失败、新代码必通过（仿 C7 forced-T 回归范式）。

## §V3 C1/C6 调用点全量清单（评审第 3 条 — 补全 + 措辞更正）

### V3.1 C1 AudioBlockRing
**media_frame_at() 读者（生产仅 2 处，均 encode jthread）**：
- audio_network_dispatcher.cpp:273（poll_skip_markers，encode_run:428 调）`block_ring_->media_frame_at(written_frames())`。
- audio_network_dispatcher.cpp:299（encode_one，encode_run:429 调）`media_frame_at(slice->first_frame)`。
- 线程归属：encode_worker_ jthread（:147-153）。**send/诊断/控制线程均不调用**（全仓 grep 仅上述）。→ 单读者=encode 成立，seqlock 读侧重试预算只需考虑 encode（非 WASAPI RT，可容忍重试）。
- **措辞更正**：设计稿 A.2 "StreamPacketizer::next 是读者"**有误**——next()（stream_packetizer.cpp:14-46）只调 readable_from_frame/available/read（原子 written_ 路径，无锁）；真正读者是 dispatcher 的 encode_one/poll_skip_markers。
- 测试（单线程）：audio_block_ring_test.cpp:164/168/178/182/183/187/191/207（**:207 PrunedHistoryStillServesMediaClock 是裁剪语义钉死点，C1 环必过**）。

**total_skipped_frames() 读者（生产 2 处，多线程！）**：
- audio_network_dispatcher.cpp:269（encode，poll_skip_markers）。
- audio_network_dispatcher.cpp:234（**rebuild_contexts，encode 或 send**）：rebuild_contexts 由 acquire_contexts（:196-205 持 contexts_mutex_）在流表 generation 变时调，acquire_contexts 被 **encode_run:424 与 send_run:474 两个线程**调。→ **send jthread 在流加入/离开时也读 skip 历史**（与 encode 被 contexts_mutex_ 串行，但仍与采集 RT skip_mutex_ 争用）。设计稿"单读者=encode"对 total_skipped_frames **不完整**；改 cumulative_skip_.load(relaxed) 后天然安全（若走 seqlock 则 send 重试预算一并考虑，低频持 contexts_mutex_ 影响小）。
- 测试：audio_block_ring_test.cpp:188/192/206。

**skip() 写者（仅采集 RT 一条路径）**：
- capture_timeline.h:88（push QPC 缺口）/ :166（push_tick 静默 20ms）→ 唯一 Sink 实例化 server_runtime.cpp:1019 `timeline_.push(converted, *block_ring_)`，位于 on_capture_block（:936，WASAPI 采集 RT 回调，注册:546-549）。
- close_stream/reset **不调 skip**。测试：audio_block_ring_test.cpp:180/190/204（单线程）；**audio_network_dispatcher_test.cpp:430/496 跨线程 skip 回归**（测试主线程写、dispatcher encode/send jthread 在跑，:413/:481 start 之后）——现成跨线程回归。jitter_estimator_test 的 feeder.skip 是测试本地 struct，与 C1 无关。

**静止期核查（新事实，C1 设计必须处理）**：
- AudioBlockRing **本身无 reset()/close_stream()**。close_stream/reset 是 CaptureTimeline 方法（capture_timeline.h:115-119 close_stream 只清 QPC 锚点、:121-134 reset 只清诊断计数，均不触环）。close_stream 由 producer_gap_hook（server_runtime.cpp:489-491）在 capture_->stop() 后触发（控制线程，静止），只动 timeline 不动环，对 C1 无影响。
- **环重建点 server_runtime.cpp:636 `block_ring_.emplace(...)` 非完全静止**：dispatcher_.start()（:527）+ 采集启动（:546）**早于** :636 emplace。
  - 首启：on_capture_block 接受 Starting 态（:942）且 :1019 直接解引用 *block_ring_ 无空检查→:546-:636 间采集回调到达则解引用空 optional（UB 窗口）。
  - 重启：旧 block_ring_ 仍在、dispatcher 的 block_ring_ 指针 + stream_context_valid_ 从不清（audio_network_dispatcher.h:56-62 只在 set 时赋值）→:527 起 encode/send 可能读旧环，:636 emplace 原地销毁重建（数据竞争窗口）。
  - **C1 设计附带**：把 emplace 挪到两线程启动之前（或加空指针/世代守卫），至少在设计稿记明此窗口；seqlock 环的构造/重建不能假设"RT 已 join"。

### V3.2 C6 PacketStore::pull / PacketStorePullResult / StoredPacket
**pull() 调用点**：
- 生产热路径：playout_controller.cpp:861（load_next_slot，**播放 RT 设备回调**，唯一热路径）`store_->pull(expected)`。
- playout_controller.h:202-205 pull_sequence（消费者线程对账，**生产无调用方，仅测试**，按值返回 PacketStorePullResult）。
- packet_store_audit.cpp:46/56（编译进生产库，但**全仓只有测试实例化**，无生产引用）。
- 测试直调：packet_store_test.cpp 23 处（:68/91/103/104/120-123/134/154/156/170/174/179/193/200/212/214/220/245/285/303/352）；packet_store_concurrency_test.cpp:119/186/238（**消费者 std::thread 内**，槽复用/串包协议核心）。
- 经 pull_sequence：playout_controller_test.cpp:810/821、playout_repro_test.cpp:140。
- **务必区分（grep 大量命中但不受 C6 影响）**：PlayoutController::pull(span,now) 与 StorePlaybackStage::pull(span,now)（client_runtime.cpp:1496、playout_store_stage.cpp:69/166、约 200 测试点）**已是 caller-buffer 形态**。

**StoredPacket/PacketStorePullResult 使用方与字段依赖**：
- 定义：packet_store.h:56-73 StoredPacket（元数据 + array<byte,8192> payload_storage，UDP_AUDIO_MAX_FRAME_BYTES=8192，udp_config.h:41）；:80-83 PacketStorePullResult{kind; StoredPacket packet}。copy_packet（packet_store.cpp:217-233）逐字段拷 + payload copy；pull:267 result=copy_packet 后按值返回。
- load_next_slot（playout_controller.cpp:862-871）：用 kind/media_frame（喂 clock_.set_packet_start）/**直摸 payload_storage.data() + payload_size**（:870-871）/arrival_ns（:879/897），随后 :877/895 再 memcpy 进 current_slot_——**当前双拷**（slot→StoredPacket→current_slot_）。
- packet_store_audit.cpp:47/58 kind、:63 extended_sequence、:68 payload()。
- 测试直摸 payload_storage 成员：packet_store_test.cpp:48（expect_same_packet 读全元数据 + std::equal payload_storage）、packet_store_concurrency_test.cpp:56（payload_matches 逐字节 payload_storage[i]）。

**签名变更/StoredPacket 瘦身破坏面（C7 槽协议回归必须全覆盖）**：
1. pull(expected,out_span) **不能只给 payload**：load_next_slot 还要 media_frame/arrival_ns；audit 还要 extended_sequence/payload()；测试还要 timestamp/ssrc/raw_sequence/payload_type。新接口须保留元数据出参（瘦 result + out_span payload）。
2. **3 处直摸 payload_storage 编译失败**：playout_controller.cpp:871、packet_store_test.cpp:48、packet_store_concurrency_test.cpp:56。
3. pull_sequence 按值返回（h:202）+ 3 测试调用点（playout_controller_test:810/821、playout_repro_test:140）需同步改。
4. 回归覆盖：packet_store_test（23 pull 点含 media_frame 存取/reset 清零:276-306）、packet_store_concurrency_test（3 并发测试）、packet_store_audit_test（经 audit 间接）、playout_controller_test:802-825、playout_repro_test:131-144。

## §V4 b3f77b4 scope（评审第 4 条 — 澄清：属已批直接工单，非孤儿）

- b3f77b4（target 决策日志）是**用户本会话亲自下的工单**："你能不能替我去办一件事情……把这四个检测器得到的 target 值，不变的也打一下日志……你可以安排子 Agent 去做"。属用户已批范围内的**直接指令**，独立于 P1 design v2 缺陷修复批，不是未经批准的孤儿 commit。
- 内容纯日志：update_target 内 `#if AQUA_CLIENT_RT_DEBUG_LOG` 一段 log_debug_fmt（评估输入 tail/stall/loss/arrgap + block/floor/max/target_ms/desired/cur + rise/fall 票/floor_driven/decision），不动控制律。ctest 833×3 绿、Debug+Release 编译过、已 commit 未 push。
- **scope note（记此归档）**：b3f77b4 = 用户直接工单的观测辅助，归入"观测批"口径，与 §V5 ah 修正同批处理。不 amend、不改代码（commit 已落，按 git 卫生新建而非改写）。

## §V5 ah（arrival_ahead_slots）1 槽偏移（评审第 5 条 — 成立）

- 计算（client_runtime.cpp:1670-1672，已亲自复核）：`po.arrival_ahead_slots = frontier() − media_frontier()/F`。
- H 定义（playout_controller.cpp:1112-1115）：`content_head = media_frontier + F`（u64，帧单位含亚槽余数）。
- frontier()=last_seen_extended_（**槽下标，不乘 F**，h:486-489；push_impl:185-189 CAS 取最大，**含被拒 OOW 包**）；media_frontier()=已接受 u64 最大 media_frame（packet_store.cpp:193-196 仅 Accepted 推进）。
- 算术：设前沿已接受槽 k、精确媒体 m∈[kF,(k+1)F)，media_frontier=m、H=m+F。ah=A−floor(m/F)=A−k≈(A−H_slot)+1。**正常态 A=k→ah=0**（设计口径 A−H=−1）；锁死态 A=k+j→ah=j，真实 A−H_slot=j−1（ah>0 比文档语义早一槽触发）。**偏移成立**。
- **只影响诊断不影响控制**：消费点仅 snapshot_view.cpp:427、aqua_capi.cpp:422、aqua_jni.cpp:517、client_diagnostics_snapshot.h:171。F2 用独立帧算术（playout_controller.cpp:1271 a_frames=last_seen_extended_×F vs :1274 content_head，帧单位无 /F 截断无偏移）。
- **决策：减 1 对齐设计口径**（C7 分析已按 A−H=−1 为正常解读日志）。改 client_runtime.cpp:1670-1672 末尾 −1（frontier−media_frontier/F−1）+ 四处注释同步（client_diagnostics_snapshot.h:171、aqua_capi.h:620、aqua_jni.cpp:517、snapshot_view.cpp:423）。附加：① u16 路径 media_frontier≡0、ah 无意义，用 has_u64_media() 门控或注明"仅 u64 有效"；② H 含亚槽余数，槽化有 <1 槽量化误差，注释写明"槽单位、向下取整"。snapshot_view_test.cpp:180 透传断言（−3）两方案均不破。
- **归入 WP-A 观测批**（与 §V4 scope note 同批），本附录不改代码；diag JNI/Kotlin 按 C7 范式一次改净（po/c_api/JNI/Kotlin）。

## §V6 改进项落实

1. **WP-A 可开**（5 条已回完）；**WP-F 挂起**待用户确认 D6 口径闭环后再排（标注"数据面 resync + 合成 SSRC 回归；进程重启 e2e→P6"）。
2. ah 1 槽（§V5）+ b3f77b4 scope（§V4）在 WP-A 观测/文档批一并清。
3. **design doc 提交**：本 v2.1 附录写完即作单独 doc commit（仿 C7 设计稿 961deb4 范式），不留 worktree。
4. **测量真实化量化口径**（写进验收矩阵）：必须**同刺激/同周期/修前后对比**——同一 arrival-gap 注入 profile、同 60s 周期、同设备/codec，比 tail_p99/gap_p99/stall_peak 与 T 收敛值；不接受"修后绝对值看起来低"作证据（无修前同口径基线则量化无效）。WP-A/B/D 各自验收均挂此口径。
5. **C5 resync push 静止机制具体状态机**（WP-C 设计补，评审要求）：
   - **gate**：recv strand 上原子 PushGate{Running, Quiescing, Quiesced}。
   - **置 gate/等**：resync 编排（控制线程）置 Quiescing → post strand 任务确认在途 push handler 排空 → strand 置 Quiesced（无 push handler 在跑）→ 控制线程才执行 playback_->stop()（join RT）/reset/restart → 完成后置 Running。
   - **push handler（strand）**：见 Quiescing/Quiesced 则不 push 进 store（瞬态包丢弃/缓冲，属 §F.2 瞬态），保证编排期间 store 静止。
   - **超时/失败**：Quiesced 在 X ms 内未达成→resync 失败（log + 重试/放弃，不半活）；X 取值 WP-C 实现定（须 > 单 push handler 最坏执行时间）。
   - **playback_->stop() join 期间**：push 已 gated（Quiesced），RT pull 正在 join，无 push  reach store——替代旧"单 ioc.run() 串行→push 静止"假设（client_runtime.cpp:1106-1109）。
   - 此机制是 WP-F 依赖；WP-C 实现时细化为可测状态机（含超时分支单测）。

## §V7 用户裁定（v2.2 — 重发起方式 / C4 收窄 / 格式问题归档 / 优先级）

来源：用户澄清"core 不该承担 restart，应由 GUI 判定后重新发起会话，core 只做 core"，并追问跨格式设备切换（48K↔44.1K，PCM 致命）是否 C4 要解决。子 Agent 核实格式路径后，用户裁定：**重发起=新建对象；同意跨格式恢复归 P6 GUI；优先收尾 core 单会话**。

### V7.1 格式问题核实归档（C4 ≠ 格式变化；正确性已挡死，缺口是可用性）
- **C4 复位流身份（SSRC/ts），与格式（采样率/声道/位深）无关**，两回事。
- **格式漂移正确性已被 §7 "Format immutable" + §12 "format hot switching 非目标" 挡死**：会话格式 start() 一次钉死（server_runtime.cpp:243-244 effective_format_）；切换候选必须原生支持钉死格式（capture_manager.cpp:180-183 钉给候选、:135-148 FormatUnsupported 复核）；WASAPI 采集连 S_FALSE 都拒（wasapi_audio_capture.cpp:538-548，不做重采样）。**48K→44.1K-only 设备 → FormatUnsupported → 候选链耗尽 → Fatal → 服务端停机 → 客户端 Degraded 退出。wire 格式永不漂移，不存在"播错格式"路径。**
- **PCM/Opus 行为一致**：Opus 48K 归一化只吸收启动时首设备差异（resampler start() 建一次、切换不重建），钉给候选的是 capture_format_（设备原生）非会话 48K → Opus 跨格式切换同样 Fatal。无"PCM 致命/Opus 吸收"分野。
- **真正缺口 = 可用性**：跨格式切换 = 会话终止（§4.2 已知缺陷"健康会话被一次插拔耳机带走"）。播放端设备切换则格式透明（WASAPI playback 接受 S_FALSE 由 OS 混音转换，client_runtime.cpp:639）。
- **无会话内重协商/格式通知/自动重连**：协议严格请求/响应无推送（control_protocol.h:18-20），无 FormatChange 消息；重协商只有断开后重新 Connect。

### V7.2 决策 D7 — 重发起方式 = 新建 ClientRuntime（用户裁定）
- GUI 观察到 Degraded/Fatal/需换流 → **销毁旧 ClientRuntime、新建一个、重新 Connect**（重新协商格式、core 全新状态）。
- **推论：core 状态天然全新，旧流 A/gap/floor 无机会带入 → F.3 reset 地雷（reset 不清 last_seen_extended_ 引爆 C7）在生产不咬人。**
- core 职责边界纯化为：① 活会话内数据面正确性；② 控制面死 → 可靠 Degraded/Fatal + 干净 teardown；③ 全新 start 状态干净。**core 不长 reconnect/re-session/format-hot-switch 代码**（§7/§12）。

### V7.3 决策 D8 — C4 收窄（ supersede WP-F 原"最高危地雷区"框架）
会话内既不变格式（Format immutable）也无变 SSRC 的生产触发器（§V1.2），任何真实换流/换格式/重启 = 新会话 = GUI 新建对象。故 C4 收窄为三条：
1. **干净死**：Degraded/Fatal 信号可靠、teardown 干净（不挂死不半活）。现状基本已有（client_runtime.cpp:1391-1404），核实+补强即可。
2. **干净起**：新建对象全新状态（D7 天然满足）；核实 start() 路径无残留即可。
3. **合成会话内 resync 回归（test-only）**：现有 generation→Resync 路径（绕过 UDP 直驱 controller+tracker，playout_controller_test.cpp:1844 范式）作为韧性回归保留。**F.3 reset 覆盖（§V2 清单）仅在此合成回归复用同一 controller 跨 generation 时需要**；生产新建对象不需要。
- **不再需要打通 SSRC 钉扎/ts-base 的生产放行路径**（无生产触发器，§V1.3 的"generation 生产死代码"不再是必修项，合成回归直驱即可）。WP-F 风险从"高"降为"低-中"，sequencing 仍最后但不再是地雷区。
- WP-F 验收据此收窄：合成 resync 回归（含 reset 覆盖断言，若复用 controller）+ 干净死/起核实 + 设备切换 NO reset（§7 不回归）；**删去"打通生产数据面身份变化路径"与"server 重启→恢复出声"**。

### V7.4 决策 D9 — 跨格式切换可用性 + server 重启恢复 → P6 GUI 会话编排（出 P1 core）
- "插不同采样率耳机致 Fatal 后恢复""server 重启后恢复"= **GUI 观察 Degraded/Fatal → 新建对象重发起**（D7），属 P6 会话韧性的 **app 层编排**，非 core 功能。
- 今天 GUI 也仅 Degraded 即停（client_session.cpp:545），"GUI 自动重发起"是 P6 待做 app 功能。
- 可选的 core 侧增强（跨格式切换不停机：切换时按新设备重建 resampler 到钉死会话格式）违反"PCM 零转换/采集不重采样"原则，**明确不做**（§12）；跨格式恢复一律走 GUI 新会话。

### V7.5 决策 D10 — 优先级：先收尾 P1 core 单会话（用户裁定）
- **先把 core 单会话内的工作收尾**：WP-A（C1+C2）→ WP-B（C6）→ WP-E（C3）→ WP-C（C5）→ WP-D（S3）→ WP-F（收窄 C4）。用户判断完成度已高。
- P6 GUI 会话编排（跨格式/重启恢复、自动重发起）**后置**，不在本轮。
- 本轮收口口径 = §验收总口径（P1 收口）+ C4 按 D8 收窄；测量真实化按 §V6.4 同刺激/同周期/修前后口径。