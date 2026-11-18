# Aqua 自适应低延迟战役 — 架构基线与路线图

> **权威声明（2026-11-17）**：本文档是"自适应低延迟"战役的当前权威基线，由指挥 Agent
> 基于 reflect 分支源码完整审查后写成（未参考任何旧 doc）。
> `aqua_core/doc/` 与 `aqua_app/cli/doc/` 下的旧文档**描述过时，本战役期间禁止子 Agent 阅读**
> （用户明确指令，覆盖 AGENT.md §9/§11 的"先查 doc"流程）。
> AGENT.md 的 RT 契约（§4.4）、播放窗口不变量（§5）、地址语义（§6）仍然有效，作为硬约束。
>
> **本战役特别授权（用户 2026-11-17 明确给出，覆盖 AGENT.md §13）**：
> - 可以 `git commit`（一个主题一次提交），**禁止 push**。
> - 范围：**core + CLI 优先**；ImGui GUI 与 Android 暂缓（不改动、不验收，但不得破坏其编译）。
> - 工作模式：指挥 Agent 出设计稿 → 用户评审批准 → 子 Agent 实现 → 指挥 Agent 审核
>   （代码复核 + ctest + 实机 e2e）→ 提交。设计未批准前不动实现代码。

---

## 1. 现状架构（as-is，全部经源码核实）

### 1.1 发送侧（server）

```
WASAPI RT 回调(MMCSS Pro Audio, 事件驱动+20ms 超时排空)
  → on_capture_block [仍在 RT 线程]
      可选 speex SRC(仅 Opus 且设备≠48k, scratch 预分配)
  → CaptureTimeline::push → AudioBlockRing(无锁原子 written_, memcpy①)
      缺口≥1ms → ring.skip() 折虚拟跳变；静默期每 20ms tick 按墙钟推进
  → publish_from_realtime 原子唤醒
编码线程(持 contexts_mutex_)
  → StreamPacketizer 切 F 帧(memcpy②) → Opus/PCM 编码(无分配)
  → EncodedFrameQueue SPSC(memcpy③, 32 槽满丢最新)
pacing 发送线程(MMCSS + 高精度 waitable timer, 按 F/采样率 pacing)
  → NetworkFrame::audio 每 datagram 新分配 vector(memcpy④) + make_shared
  → session 快照扇出(持快照 mutex) → 共享 tx 队列(64 槽 drop-oldest, 持锁)
  → asio strand IO 线程 async_send_to
```

- 采集时间戳 = QPC×100（100ns），**不上线**，只做缺口对账；媒体时钟 = 样本下标 + 累计 skip。
- 线上 ts = media_frame_at(first_frame) 截断 u32 + 随机偏移，**粒度是发送帧 F**（PCM 2ms / Opus 5ms）。
- 线上格式：RTP 样 14B 头（PT 96=PCM / 97=Opus / 98=clock marker，seq u16，ts u32，ssrc u32，大端）
  + frag_index/frag_count；payload ≤1400B，帧 ≤8192B；同帧共享 ts，按 (ssrc,ts) 重组。
- Opus：码率构造期固定（默认 64kbps）、complexity 5、**DTX=0、INBAND_FEC=0**（media_codec.cpp:115-116）。
- 心跳 5B 小端明文 session_id；PT98 marker 零负载、不占内容 seq、周期 100ms。
- loopback 采集拿不到 IAudioClient3 低周期 → **~10ms 引擎周期是采集延迟硬地板**。

### 1.2 接收侧（client）

```
单 ioc 线程收包(预分配 64KB 缓冲, SO_RCVBUF=64KB, handler 同步执行后立即 re-arm)
  → UdpClient: 校验 → learned_mutex 查端点 → SSRC 首包钉扎(不匹配永久丢)
  → seq RFC3550 半窗展开 → FrameAssembler(8 槽, ts base 首帧定死, ext<base 判 stale)
  → arrival_observer[同 ioc 线程]: JitterEstimator + SourceClockTracker
      + PlayoutController::update_target(每包调用)
  → push_received_frame → PacketStore(定容环, 容量连接时定死, 默认 110ms)
RT 音频回调 pull_playback
  → PacketStore::pull(按值返回含 8KB 数组的 StoredPacket)
  → 解码/PLC/PCM 填补 → 接缝淡化 → ±1% Catmull-Rom 分数重采样 → 端点格式映射
  → WASAPI(事件驱动, IAudioClient3 最小周期, 端点维持水位) / AAudio(LOW_LATENCY, 不设 bufferSize)
```

- PacketStore：push 判 Late/OutOfWindow/Duplicate，CAS 占槽、拷后复查 floor；
  **pull 遇空洞也前进 floor（packet_store.cpp:289-294）→ 丢包永久跳过，无等待/重传**。
- 控制面：自有 TCP 二进制协议 v3，Connect/Disconnect/Keepalive/Error；版本硬比 ==3 无协商；
  无认证无加密；客户端判死最坏 ~9s vs 服务端 5s reap 有竞态。
- 生命周期：Created→…→Stopped 一次性，**Degraded 终态无重连**；设备恢复 post 到 ioc 就地执行
  restart_on_error，回滚重试链在 ioc 上 sleep 200ms×n 最长 2s（playback_manager.cpp:372-374）。
- 地址：手动 IP 字面量、拒 DNS、无发现；数据面地址 = 控制连接 remote_endpoint；
  heartbeat 让服务端学习 NAT 映射（同族漫游），换族必须重连。

### 1.3 播放时钟与目标水位环（自适应的核心机制，已存在）

- **速率环**（每音频回调一拍）：BL=H−P 经 75ms EWMA → PI(Kp=1/5000ms, Ki=1e-8, 临界阻尼,
  anti-windup) + 前馈(drift_ppm) → ±1% 限幅、1%/s 斜率 → 分数重采样执行。不插/丢样本。
- **源时钟**：SourceClockTracker 固定锚点长基线 Δmedia/Δarrival 估源率，60s EWMA；
  ≥1s 播种、≥60s+256 样本才 drift_valid；源 gap/静默即重播种。**直接用到达时刻，无 min-delay 滤波**。
- **目标环**（5s 评估，update_target 每包被调）：
  `T = max(tail_p99, min(stall_peak, 44ms)) + block + packet`，钳 [floor, capacity−2pkt]
  （playout_policy.h:190-204）。
  - tail = 2048 包滑窗 |Δarrival−Δsend| 的 P99，**1ms×64 桶，≥64ms 全进溢出桶**；
  - block = max(到达间隔 P99, pull 间隔 EWMA)，未建立时兜底**写死 10ms**（playout_policy.h:122，
    注释自认应由服务端通告采集周期）；
  - floor = max(几何地板, 漂移地板)；漂移地板 = drift_used×10s + packet + block + 2ms；
    收敛档(30s 干净窗)与冷启动档均 400ppm → 收敛地板 ≈18ms（测试自证）；
  - 升：丢包立即 +1 槽（快攻，每包检查）；否则 2 票/10s +1 槽；
  - 降：地板驱动 2 票/10s −1 槽；抖动驱动 6 票/30s −1 槽。**从不探到估计值以下**。
- 本地播放时钟 P 按交付帧数前进；IAudioClock/getTimestamp **仅诊断，未闭环**。
- 切歌：marker 权威分类不抬 T；SourceSilence ratchet；marker >200ms 未到转 Starved hold；
  OOW/卡死/高水位 → DropToTarget；断流 lead>T+15ms 重锚；SSRC 变 → Resync（但上游钉扎使其不可达）。

## 2. 缺陷登记册（指挥 Agent 已逐条源码复核）

### 正确性/实时性（C 级，与网络环境无关，最先修）

| # | 缺陷 | 证据 |
|---|---|---|
| C1 | RT 采集线程持锁+堆分配：skip() 拿 skip_mutex_ + emplace_back/erase(begin)，与编码线程 media_frame_at 争锁；静默期每 20ms 触发。违反 RT 契约 | audio_block_ring.cpp:96-110,114 |
| C2 | CaptureTimeline 普通 uint64 计数器 RT 写、诊断线程读，数据竞争 | capture_timeline.h:191-199; server_runtime.cpp:760,804-808 |
| C3 | 多分片帧 wire seq 倒退：N 分片占 X..X+N-1，下一帧重锚 media/F=X+1 → 非单调，丢包/乱序判定失真。LAN 单分片掩盖 | audio_network_dispatcher.cpp:380-391 |
| C4 | 换流/重启即死：SSRC 首包钉扎永久丢 + ts base 首帧定死 ext<base 丢弃；resync 不复位 → generation 机制不可达 | udp_client.cpp:240-264; frame_assembler.cpp:120-127 |
| C5 | ioc 单线程兼收包+控制+设备事务，回滚重试 sleep 最长 2s → 收包停摆、64KB≈90ms 必溢出；服务端控制 tick 在 ioc 上做同步 WASAPI 枚举 | client_runtime.cpp:990-993,1086; playback_manager.cpp:372-374; server_main.cpp:126-157 |
| C6 | 播放 RT 重活：pull 按值返回 8KB StoredPacket；stream_resampler vector::resize 在音频线程分配；AAudio 致命错误路径 RT 拿 mutex+同步回调 | packet_store.h:56-83; stream_resampler.cpp:66-69,84-86; aaudio_audio_playback.cpp:544-559 |
| C7 | **丢包/乱序触发自激崩溃（根因已锁定=几何锁死，会商稿 design/c7_root_cause_brief.md 017ed94）**：S1 快攻顶 T=cap−2 后，窗余量 4ms<采集块突发 10ms → 头部包 OOW → 内容头 H（media_frontier 仅 Accepted 前进）冻结 → DropToTarget 锚=冻结 H−T（不读到达头 A）→ A−H>cap 后数学不可恢复；epoch=drop 是恒等式（症状非因果），unwrap 不读 epoch（原猜想证伪）。1% 丢包 8s 顶满；**U[0,50] 零丢包乱序 ≤1.24s 顶满、24s 锁死**（temp/rj_client.log）。~100% OOW、~55-60% 静音、clear 后不自愈（实测 >6.5min） | temp/p0_client_full.log 00:33:57–00:36:27; temp/rj_client.log; playout_controller.cpp:1199-1248,1224-1230; packet_store.cpp:193-198,310-314 |

### 结构性（S 级，LAN-only 假设 / 与"自适应最低延迟"目标的偏差）

| # | 缺陷 | 证据 |
|---|---|---|
| S1 | **丢包/乱序→永久延迟棘轮**：update_target 每包调用，loss 快攻 +1 槽/event，降最快 1 槽/10s。**gap_events 对瞬态 seq 缺口立即计数、不等乱序包回填、永不撤回**（jitter_estimator.cpp:259-282）→ **乱序被当丢包**：U[0,50] 纯抖动（代理零丢包）下 est_gap≈109/s → **≤1.24s T 7→53 槽顶满**（2026-11-18 实测，temp/rj_client.log）；1% 真丢包 ≈8s 顶满。真丢包/乱序加深缓冲救不了，方向性错误。**WiFi 微扰（乱序）即触发 C7 的完整通路** | client_runtime.cpp:867; playout_controller.cpp:511-519,598-632; jitter_estimator.cpp:259-282 |
| S2 | 无丢包恢复：FEC 显式关、无 NACK/RTX、pull 空洞永久跳过；上行只有心跳，服务端对丢包/RTT/带宽零感知 | media_codec.cpp:116; packet_store.cpp:289-294 |
| S3 | 测量被自伤抖动污染：pacing 每包 ≥3 次堆分配+2 锁、共享 64 槽 tx 队列（一个慢客户端拖累全族）、C1/C5 → tail_p99/gap_p99 虚高 → T 压不到真最低 | udp_transport.cpp:450-463; network_frame.cpp:130 |
| S4 | 弹性范围被 LAN 常数封顶：直方图 ≥64ms 溢出桶、stall cap 44ms、容量 110ms 连接时定死、±1 槽/5s 摆率 → WAN 尖峰测量饱和、T 追不上、OOW 重锚风暴 | jitter_estimator.cpp:395-424; buffer_config.h:117-131,163; playout_policy.h:127 |
| S5 | 地板保守且从不向下探测：收敛地板 ≈18ms；block 兜底写死 10ms；下降只回落 toward P99 估计，无 miss 反馈、无探底 | playout_policy.h:122,149-162; playout_controller.cpp:565-573 |
| S6 | 漂移估计无时延变化过滤：排队坡道被当源率，FF 误差超 400ppm 假设；60s 连续窗遇暂停作废 | source_clock_tracker.cpp:98-100,163-166 |
| S7 | 设备时钟未闭环：P 按交付帧数前进，OS SRC 在环外；AAudio 不设 bufferSize 输出延迟不受控 | playout_clock.h:94-107; aaudio_audio_playback.cpp:183-193 |
| S8 | marker 可靠性假设：100ms 周期硬编码，丢 marker 误判源 gap/误入 Starved | playout_controller.cpp:30; jitter_estimator.cpp:253 |
| S9 | 会话韧性缺失：Degraded 终态无重连；判死阈值竞态（客户端 ~9s vs 服务端 5s reap，配置写 5 实际用 3）；无认证（heartbeat 凭 id 可劫持，注释自认）；Disconnect 不校验 owner；服务端连接无空闲超时/上限 | client_runtime.cpp:1360-1408; control_client.cpp:18; session_manager.cpp:149-153; control_server.cpp:547-561 |
| S10 | **乱序下 tail/gap 直方图系统性偏低**：乱序/迟到包在 estimator 提前 return、不进尾直方图与到达间隔直方图（jitter_estimator.cpp:384-388,427-429），按序子集偏小 delay → tail_p99/gap_p99 低估真实抖动跨度。实测 U[0,100] 真实尾部 ~98ms、tail 仅 25-28ms、gap_p99=14ms → desired 仅 21-26 槽（42-52ms），**估计驱动的 T 覆盖不了真实乱序跨度 → late/miss**（删快攻后此缺陷暴露，P2 late 闭环+估计修正）。stall_peak 同被乱序大间隔污染（实测 23-36ms） | jitter_estimator.cpp:384-388,427-429; temp/rj_client.log |

## 3. 目标设计（to-be）

**目标函数：min T，约束 miss 率 ≤ 预算。**
端到端延迟 = 采集块 + 编码 + pacing + OWD + T + 设备缓冲；OWD 不可控，自适应对象是 T 与自伤项。
PCM/Opus 是用户选择（PCM=LAN 极致零转换，Opus=公网容错），**不做自适应码率**。

六个机制（按依赖顺序）：

1. **测量真实化**：修 C1-C6 与 S3（pacing 预分配缓冲池、每客户端独立队列、收包/生命周期分线程）。
2. **miss 率闭环**：pull 侧实际 miss/PLC 事件作为反馈变量。超预算→快升；长干净窗→允许探底。
   丢包与延迟解耦（S1）：loss→+1 槽降级为辅助信号（仅伴随抖动增长才抬 T）。
3. **向下探测**：周期 −1 槽试探，miss 即弹回+冷却。代价至多一次 PLC 事件，换收敛到真最小。
4. **抗丢包（零延迟代价优先）**：Opus inband FEC（LBRR 骑下一包，零额外延迟救前一包）；
   PCM 无 FEC，丢包网仅 PLC（产品定位使然）。NACK/RTX 仅当 RTT<T 预算（LAN），需 pull 空洞有限等待；
   对极限延迟目标 FEC 优先于 RTX。
5. **弹性边界**：容量随 T 动态伸缩（重分配移出 RT）；直方图对数桶/加宽；摆率随容量缩放；
   漂移估计 min-delay 滤波 + 设备时钟闭环（GetPosition/getTimestamp 接入）→ 误差界变小 → 地板降；
   服务端控制面通告采集周期替代写死 10ms。
6. **设备侧收口**：AAudio 按 xrun 自适应 setBufferSizeInFrames；WASAPI 已最小周期；
   （可选深水区）process-loopback 采集破 ~10ms 引擎地板。

## 4. 路线图（core + CLI）

| 阶段 | 内容 | 验收 |
|---|---|---|
| P0 | 恶劣网络试验台 + laptop 重新部署 | 可重复注入丢包/乱序/时延坡道/突发/带宽收缩；e2e 链路恢复 |
| P1 | 正确性修复 C1-C7（C7 最优先，会商收敛：删 loss 快攻 + T_max headroom + F2 前向重锚修正版 + F5 bl_ewma + 观测一次补齐；含 S3 发送侧清理） | ctest 全绿 + RT 契约审查 + LAN e2e 无回归 + 1% 丢包 60s 不崩 + delay 0 50/100 抖动不锁死（media 连续、oow 有界）+ 强制 T=cap−2 单测旧 clamp 下必失败/新代码必恢复 + 干净段零 DropToTarget |
| P2 | 丢包/延迟解耦 + Opus FEC（S1/S2） | 注入丢包下 T 不再棘轮钉死；FEC 救回孤立丢包；听感 |
| P3 | miss 反馈 + 向下探测 + 弹性容量/直方图（S4/S5） | 干净网 T 收敛到真最小；损伤网 T 跟随且可回落；长跑收敛测试 |
| P4 | 漂移加固 + 设备时钟闭环 + 采集周期通告（S6/S7/S8） | 地板下降；排队坡道下 FF 不失真 |
| P5 | AAudio buffer 自适应；（可选）process-loopback | 设备侧延迟受控 |
| P6 | 会话韧性：换流复位/重连/判死口径统一（S9 部分） | 网络波动不以整条重建终结 |

公网安全（认证/加密/NAT/发现）是独立轨道，本战役不含（AGENT.md §12 非目标维持），
但 P2 的 FEC 与 P6 的韧性为其预留协议空间。

## 5. 实验室与工作约定

- 双机：desktop（本机，server 或 client）↔ laptop（SSH `QU@192.168.111.111` LAN /
  `192.168.120.183` WiFi，**必须 `-i ~/.ssh/aqua_lab_ed25519`**，远端 cmd.exe）。
- laptop 工作目录 `C:\aqua`（2026-11-17 晚重新部署完成：Debug CLI + DLL + CRT，防火墙 53160 UDP 已开）。
- 可闻测试前必须预告；用户驱动刺激（切歌/音量/设备），指挥 Agent 报步骤与计时、收两端日志分析；
  异常即停、保全日志。每阶段 120s（手动切歌变体 60s×3）。
- 构建：`cmake --preset windows-x64-debug` + ctest；Release 默认关 RT debug log。
- 提交：一个主题一次提交，commit message 沿用仓库风格（中文、模块前缀）；**禁止 push**。

## 6. 已拍板的决策（用户 2026-11-17 答复）

- [x] 损伤注入方案：**自研 UDP 损伤代理**（repo 内测试工具，设计稿见 `design/udp_impair_proxy_spec.md`）
- [x] LAN 端到端延迟目标：**arr2spk ≤ 25ms**（当前 ~29-30ms；P1-P4 达成，不动采集硬地板）
- [x] 可闻掩盖预算：**≤ 1 次/分钟**（自适应环约束变量，向下探测的 miss 判据）
- [x] 分支策略：**从 reflect 新建 `adaptive` 分支**，完成后合回

## 7. P0 验收记录（2026-11-18）

**试验台本身：PASS。** ctest 823/823（含代理 31 测试）；Release 构建；laptop 非可闻冒烟
ALL PASS；全链路可闻冒烟（laptop 网易云 loopback → 代理 → desktop 扬声器）：

- 代理记账精确：down rx=125159 tx=124573 drop_loss=586（≈1%×注入窗）、delayed=24295
  （ramp+保持窗）、up 237/237 零损伤；set/ramp/clear/stats 经 SSH+ctl.ps1 全部 OK。
- 空载代理开销可忽略（tr ~2-3ms vs 直连基线同量级）；ramp 0→50ms 在 tr 上可见（22→75ms）。
- 干净段 T 地板驱动下降 13→8 槽、miss=0、reanc=0。

**被测系统暴露的问题（试验台的价值所在）：**

1. **S1 棘轮实锤**：1% 丢包注入后 8s 内 T 16→106ms（cap−2），loss 快攻 +1 槽/event
   （playout_controller.cpp:511-519，无日志），此后不回落。
2. **C7 自激崩溃（新登记，最优先）**：T 顶 cap 后 ~100% 到达包 OOW、epoch=drop 逐位相等、
   ~55% 输出静音、clear 后 30s+ 不恢复。详见登记册 C7。
3. 冷启动漂移估计 −2500ppm（6× 400ppm 界），>80s 未收敛 → dfloor 起步 31ms、干净段
   arr2spk ~40ms（高于 P1.2f 基线 29-30）；S6 的实证。
4. 干净 LAN 地板下降段出现 6 次 DropToTarget 丢音频事件（drop_fr 累计 ~3137 帧，miss=0、
   conceal=0）——T 下降与 lead 回落不同步时高水位判据误伤；P1 一并查。

日志存档：temp/p0_client_full.log、temp/s_p0.log、temp/impair_e2e.log、
temp/p0_proxy_stats_final.json、temp/p0_phases.txt。

## 8. C7 会商测量记录与收敛（2026-11-18）

根因阐述稿 `design/c7_root_cause_brief.md`（017ed94）经另一 Agent 独立核验（因果链/epoch 证伪
全部成立）+ 指挥复核，收敛出 P1 止血方案。会商中补测 ramp vs jitter（单机三进程、seed=42、
一次连续 462s，资产 temp/rj_client.log / rj_server.log / rj_impair.log / rj_timeline.log /
rj_parse.py 可复用解析器），关键数据：

**ramp（`ramp down delay 0 50 10`，单向时延坡道）——"坡道≠jitter"证实：**
- T 零净变化（基线 6 槽缓降至地板 5 槽），desired 恒 5，tail_p99 恒 1.0ms，gap_p99 恒 2.0；
  **tr −8.16→+42.27ms（+50.4）**。
- **口径修正：arr2spk 不随 ramp +50ms**（实测恒 27-30ms）。arr2spk = play_age + 端点自报延迟
  = **到达→扬声器**（snapshot_view.cpp:377-381），网络 OWD 在到达之前，体现在 tr 与
  capture→speaker 全链路。战役目标 arr2spk≤25ms 口径不变（T+端点）。
- **坡道不是零代价**：10s 斜坡期一次性 miss+48 / late+26 / fill+48 槽 / sil+~28ms
  （T=12ms 吃不下渐增 OWD，lead 亏空）；坡道结束 19s 后一次 DropToTarget（epoch 0→1，
  触发分支待 P1 观测补齐后归因）；保持期 miss 慢渗 ~0.16/s（待验证）。
  **这是 P2 "late/BL 亏空驱动升 T" 的实证需求**——当前 T 环对 lead 亏空盲（late_deficit
  不在 T 评估输入，playout_controller.cpp:583-584）。
- drift_ppm +11→−227（坡道被当时钟漂移，S6 实证，P4）。

**jitter（`set down delay 0 50` / `0 100`，每包独立 U[0,jitter]，代理 drop_loss=0）：**
- **重磅：乱序被当丢包 → 快攻 ≤1.24s 顶满 T**。U[0,50] 下 est_gap≈109/s、10s reord+3431，
  T 7→53 槽仅 1.24s（≥37 槽/s，非投票 0.2 槽/s）；**注入 +23.6s media 冻结、C7 完整锁死**，
  跨两次 clear 干净窗自持 >6.5min 至杀进程，T 缓降不解锁。机制：gap_events 对瞬态 seq 缺口
  立即计数、不等回填、永不撤回（jitter_estimator.cpp:259-282）→ S1 登记更新。
- **desired 路径 headroom 充足**：delay 0 50 → desired 18 槽（36ms，tail 17-19 / gap 14 /
  stall 17-18）；delay 0 100 → desired 21-26 槽（42-52ms），远未触 cap−2=53 clamp。
  **F1 headroom=10 槽（T_max=45）确认够用；F4 弹性容量留 P2**。
- **S10 新登记**：tail/gap 直方图乱序系统性偏低（U[0,100] 真实尾部 ~98ms，tail 仅 25-28ms）
  → 删快攻后估计驱动的 T 覆盖不了真实乱序跨度 → late/miss 暴露，**jitter 下 miss 预算属 P2**
  （late 闭环 + 估计修正），P1 jitter 验收只要求不锁死/oow 有界/T≤T_max/clear 恢复。
- clear 本身是扰动：delay 队列 flush 突发乱序 → 快攻 +1 槽 + epoch+1（clear1 实测）；
  恢复计时从 flush  settled 起算。
- 降侧速率实测：抖动驱动 0.033 槽/s ✓；地板驱动标称 0.1、锁死期实测 0.078（周期事件重置票，
  待验证；P1 后无锁死应恢复 0.1）。**P2 降侧 = 干净窗估计跟踪快摆率（−2 槽/s）为主 +
  辅助探底**（35 槽/20s 需 1.75 槽/s，纯探底与 miss 预算冲突）。
- **C7 回归手段**：删快攻后**任何损伤注入都无法经控制律把 T 顶到 cap**（desired max ~26 槽）
  → 回归以**强制 T=cap−2 单测为主**（旧 H clamp 下必失败、F2 新代码必恢复，硬验收）；
  e2e delay 0 50/100 验"不锁死"，不验 F2 触发。

**收敛后的 P1 止血（一个小提交，对方 Agent 出设计稿、指挥审核、用户批准）**：
① 删 loss_events 快攻（保留输入：诊断 + drift 地板 clean 门控 :551）；
② T_max = cap − headroom（10 槽，单点参数，policy hi / hold 共用）；
③ F2 修正版：`p_target = max(H, A_frames) − T_frames`、前跳分支移除 H clamp（:1228-1230）、
   谓词 `frontier_empty && A−H > (cap−T)×F`、re-prefill（started_=false）、epoch++ 保留 +
   ForwardReanchor reason；fam clamp（只上抬）保留；真断流退化 H−T、marker 优先；
④ F5 high_water 改 bl_ewma（τ=75ms，rate_actuator.h:55）+ 2 拍；
⑤ 观测一次补齐（drop 分支+五量、floor、ah、consecutive_oow、T_max/headroom、po state）。
验收：Q6①-④⑦⑧ + ctest + RT 契约。
> **勘误（P1 设计稿评审）**：本行原写"恢复口径 T ≤ max(20ms, effective_floor) 于 20s 内"，
> 与下方第二轮"验收口径钉死"冲突。**以第二轮为准**：20s/20ms 快降归 **P2**；
> P1 恢复判据 = flush settled 后 ≤5s 出声 + T 单调回落无回升 + T ≤ max(20ms, effective_floor)
> （不承诺绝对 20ms、不设紧时限），见 :251-254 / :271-272。
P2：late/BL 亏空 + tail/stall 驱动升（OOW 不作升 T 信号——upper=H+(cap−T)，升 T 反收窄余量）；
快摆率降 + 探底（20s/20ms）；容量/窗口解耦（ring 300ms + 独立接受窗，resize 移出 RT）；
直方图 64→256/对数桶、stall_cap 参数化、block/tail 去重、gap_events 乱序甄别（S10）。
P3：FEC/设备时钟/S6/S9。

**验收口径钉死（第二轮会商，双方一致）**：
- **P1 只做"不锁死"，不做"WiFi 低延迟"**。20s/20ms 恢复 = **P2 验收**：评估周期 5s，
  −2 槽/s = 10 槽/评估，不是投票阈值小改，需多槽摆率 + 干净窗门控 + 损伤即停 = P2 控制律工作。
  **P1 降侧机制不动**（最小改动面、归因干净）。P1 jitter 恢复验收 = flush settled 后 ≤5s 出声 +
  T 单调回落无回升 + 120s 观测窗内持续向 floor 回落（不设紧时限）。
- **T_max=45 = P1 安全帽（当前被低估的估计器口径），不是产品常数**。S10 修正后
  desired ≈ jitter_span + block + packet：delay 0 50 → ~62ms=31 槽 < 45 ✓；
  delay 0 100 → ~112ms=56 槽 > cap 55 → **P2 必须 F4 弹性接受窗 + ring 300ms（resize 移出 RT）**，
  T_max 由 burst + 修正 p99 + margin 重新推导。
- **delay 0 100 "有界"定义（删快攻后几何推导）**：H 跟随最小 delay 到达 ≈ 发送前沿，
  floor ≈ sf−T，late 截止 ≈ 2T ms → T≈26 槽(52ms) 时 U[0,100] 约 48% 包 late；
  delay 0 50 T≈18 槽(36ms) 约 28% late；OOW（早到越上界）在此几何下少见。
  **数值质量上限在 P1 必然不达标 → P1 门槛只设结构判据**：media 无 >1s 冻结（有到达即前进）、
  epoch 无周期自增（drop 仅真损伤）、oow ≠ ≈100% 到达率、clear ≤5s 出声；
  **late%/oow%/PLC% 记录为 P2 基线数据，不设 P1 阈值**（质量达标 = P2 S10+late 闭环）。
- **F2 回归**：硬回归 = controller+store **集成单测**（真类真 push/pull、构造 T=cap−2 与 A/H 几何，
  旧 clamp 必失败/新代码必恢复）。delay step 100→0 的 e2e 分析：step 瞬间 seq 跳 ~50 槽、
  新包落窗上界外 → 瞬态 A−H>cap−T，F2 谓词**可能**成立，但在途包 100ms 内回填解冻 H →
  概率性、时序敏感，列为附加场景（断言恢复）不作硬回归。建议 P1 观测批加 **debug-only
  强制 T CLI 旋钮**（config 覆盖、绕过 eval、RT 安全）→ e2e 确定性复现锁死→F2 恢复。
- **gap_events 乱序甄别+回填 = P2**（P1 保留语义：诊断 + drift 地板 clean 门控 :551）。
  jitter 下 loss_clean=false → dfloor 偏高（实测 21-22ms）→ **P1 恢复判据
  T ≤ max(20ms, effective_floor)，不承诺绝对 20ms**（绝对值待 P4 漂移加固）。
  P2 回填设计抓手：window_bits_ 已维护乱序窗状态（jitter_estimator.cpp:173-197），
  gap 延迟到缺口滑出乱序窗未回填再计 loss、回填即撤回；保留 marker 权威（S8）。
- **定位共识**：P1 = 拆触发器 + 几何兜底 + 观测，**不宣传为 WiFi 低延迟方案**；
  WiFi 低延迟 = P2（S10 测量修正 + late/BL 闭环 + 容量/窗口解耦）。

## 9. P1 合并 e2e 验收记录（2026-11-19，post ah-fix 65b39dd，指挥审核）

用户批准顺序 **A→D→B→C**（手动优先）。四部分全部完成，日志 temp/p1final_{a,d,b,c}_* +
s_p1final_{a,b}.log + p1final_phases.txt；分析器 temp/analyze_p1final.py（windows/stats）+
scan_impair_modes.py（代理 stats 增量重建注入窗）。

**Part A 双机 LAN 直连（laptop loopback→desktop，PCM 2ch/48k F=96 cap55）PASS：**
- A1 normal 120s：T=6 槽(12ms)/arr2spk 28.44→29.82/dfloor 11/drift +45ppm valid/gap_p99 3.0/
  epoch=drop=reanc=resync=freanc=oow=late=plc=0/0 warn。**纯干净段零 DropToTarget ✓**。
- A2 切歌 ABC 60s×3：epoch=1/drop=1（high_water，842 帧，切歌刺激合法回落）/T≡12ms 无棘轮/
  oow=reanc=freanc=resync=0。**单次 drop 恢复 ≤3s**（04:17:28.784 drop→04:17:31 miss 率回 0、
  state=content、T 仍 12ms）。miss 累计 425 率 0。

**Part D 双机 WiFi（laptop 192.168.120.183 server+proxy→desktop）§10.1 PASS：**
- D1 normal 120s：T 24→20ms（12→10 槽）/gap_p99 8-10ms（WiFi 天然抖动）/dfloor 17/arr2spk 40-44。
- D2 1% loss 60s：**T 不棘轮**（9 槽 18ms 稳定，min 8 max 10）/miss Δ587（≈1%×500/s×96 帧）/
  oow=epoch 增量 0/drift_ok=false（loss_clean=false）。
- D3 recovery 60s：**T≡18ms 无回升**（n_chg=0）/dfloor 17 地板驱动/miss Δ3 率 0/arr2spk 35.3。
- 全程 epoch 无周期自增、oow=0、media 无冻结、0 warn。**WiFi 地板保守（dfloor 17）属 P4，非棘轮**。

**Part B 单机损伤批（desktop loopback:53150→proxy:53160 seed42→client，trace）§10.1 PASS：**
- B0 clean warmup：冷启动 drift 2213ppm 瞬态（T 15→17 过充，S6 冷启动 P4 范畴）。
- B1 1% loss 60s：**T 17→11 槽下降（删快攻决定性证明，旧 8s 棘轮顶 cap）**/miss Δ656/oow=0/epoch Δ0。
- B1r clean：T 11→5 槽回落/dfloor 10/arr2spk 27.7/0 drop。
- B2 delay050 60s：T 5→11 槽慢升（desired 驱动，**非旧 1.24s 顶 53**）/**oow=0**/late Δ12299/
  drop Δ10（high_water+starved_stuck 真损伤）/tail 19/stall 20.2/gap_p99 14。
- B2r clean：T 11→6 回落/0 drop。
- B3 delay100 60s：T 6→12 槽/**oow=0**/late Δ17462/drop Δ111（真损伤）/tail 26/stall 29.7/gap_p99 14。
- B3r clean tail 120s：T 12→5 槽/**仅 1 drop@04:36:56（clear flush+1.1s 瞬态）其后 0 drop**/
  arr2spk 27.8/gap_p99 2/dfloor 10/drift −3ppm valid/ah=−1。
- **干净段（B0/B1r/B2r/B3r 稳态）零 DropToTarget ✓**；epoch=drop=124 全部损伤窗驱动（B2+10/B3+111/
  B3r flush+1），无干净段周期自增；oow 全程 0；freanc=reanc=resync=0；0 warn。

**Part C 单机 forced-T=53 干净网（test-only 旋钮）C7 回归 PASS：**
- tgt≡53(106ms) 钉死；60s 窗 freanc=5/epoch=5/drop=5 **全 forward_reanchor**；
  p_target=A−T 精确（A=784512 T=5088→p_target=779424>H=778661 绕过 clamp，fam=−1 不 clamp）。
- **media 单调前进 0→890789→…→5355077 无冻结**（旧 C7 永久冻结 >6.5min 的对照）；每次恢复 state=content；
  ~10s 周期是 forced 应力预期（lead  recharge→采集突发 OOW→F2 恢复→repeat）。
- forced 产物 arr2spk~97/miss3075/oow2374 不计质量。与 p1c7_forcedT 基线（freanc=25 同周期）一致。

**§V6.4 测量真实化同刺激对比（修前锚=p1clean_client.log Nov18 debug，修后=B Nov19 trace，
同 seed42 proxy/同 60s/同 PCM 2ch/48k F=96 cap55；注入窗经代理 stats 重建：修前 delay050
14:01:20/delay100 14:03:44/loss 14:05:03）：**

| 窗 | 量 | 修前 | 修后 | 判读 |
|---|---|---|---|---|
| delay050 | gap_p99 | 14.0 | 14.0 | 注入主导，恒等 |
| | tail(obs) med | 18.5 | 19.0 | ±1ms，无系统下降 |
| | stall(obs) med | 17.1 | 20.2 | 注入主导 |
| | stall_peak max | 49.4 | 33.1 | 修后低 |
| | T 首→末 | 6→12 | 5→11 | 同向慢升 |
| delay100 | gap_p99 | 14.0 | 14.0 | 恒等 |
| | tail(obs) med | 25.0 | 26.0 | ±1ms |
| | T 首→末 | 14→19 | 6→12 | 初值不同（窗序异）|
| | drop Δ | 2 | 111 | 初值 confound（修前 T14 起 vs 修后 T6 起，低 T 余量小→high_water 多）|
| loss1% | gap_p99 | 3.0 | 3.0 | 恒等 |
| | tail(obs) med | 1.0 | 0.0 | 修后低 |
| | T 首→末 | 21→15 | 17→11 | 同向下降（无棘轮）|
| clean 稳态 | tail(obs) | 1.0 | 0.0 | 自伤抖动去除 |
| | gap_p99 | 2.0 | 2.0 | 恒等 |
| | T | 5–7 槽(10–14ms) | 5 槽(10ms) | 修后略低 |

**诚实结论（不夸大）**：损伤窗下 tail/gap/stall **估计值基本不变**——注入抖动 U[0,50]/U[0,100]
远大于自伤抖动，估计被刺激主导，测量真实化 WP 在损伤下不产生显著 tail 下降。干净窗 tail(obs)
1.0→0.0ms、稳态 T 10ms（修前 10–14ms）**小幅改善、无回归**。**修前锚（p1clean，Nov18）已含
C7 止血+P1.2f 地板去保守，干净 T 本就低**，故 WP-A/B/C/D/E 的边际延迟收益小；其价值在
**RT 正确性 + 结构鲁棒（无棘轮/无锁死/线程边界）而非估计值大幅下降**。主导剩余延迟项 =
采集块 10ms + 端点 ~10.5ms + 回调 ~7ms（与 P1.2f "LAN floor 28-30ms output-side" 一致），非自伤抖动。
口径注：修后 trace（修前 debug）逐包日志开销是修后的 handicap，干净 tail 仍更低→保守可信；
窗序异（修前 050→100→loss，修后 loss→050→100）使各窗 T 初值不同，跨窗 T 首末比有 confound，
窗内轨迹方向/单调性才是有效对比。

**D-ii/D3 判定（用户 "留测量后"）**：干净 tail_p99 ~0–1ms、gap_p99 2–3ms，**无值得追的余量**
→ encode 池化 / asio 每 op IOCP 分配优化**当前数字不支持**，留 P3+ 若 WAN 尖峰暴露再议。

**收口判定（design :239 逐项）**：ctest 882/882×2 0 disabled ✓｜RT 契约审查 ✓｜LAN 无回归 ✓｜
1% loss 60s 不崩 ✓（B1/D2）｜delay050/100 不锁死 ✓（B2/B3 oow=0 media 前进）｜C7 forced-T 回归 ✓
（C freanc=5 + 单测）｜C4 F.3 硬回归 ✓（882 内）｜干净段零 DropToTarget ✓｜测量真实化 §V6.4
同口径对比 ✓（方法满足/无回归/干净小幅改善，损伤下估计刺激主导如实记录）｜双机 WiFi §10.1 ✓。
**P1 结构/正确性判据全部 PASS。** 残留信心项（非阻塞）：0.1%/0.02% 10min + clean 10min endurance、
ramp 未跑（1% 已 50× 于 C7 最小触发阈 0.02% 且 PASS）；WiFi 绝对低延迟 = P2。