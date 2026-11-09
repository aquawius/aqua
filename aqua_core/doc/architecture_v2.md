# Aqua v2 架构改造大纲（规划文档）

> 本文件是**唯一的规划性文档**：其它 `doc/` 文档只描述已实现的行为，本文件描述正在进行中的重构目标、
> 阶段划分与验收口径。每完成一个阶段，对应阶段的实现细节要回写到相应模块文档，本文件只保留"路线图 +
> 决策记录 + 不变量"。

## 1. 目标与非目标

目标（按优先级）：

1. **codec 可替换**：PCM（passthrough）与 Opus 是同一个会话契约下的两种实现，由控制面协商决定，用户可见的
   二选一开关（`--codec pcm|opus`）。
2. **传输可替换**：UDP/RTP（默认，允许丢包）与 TCP/RTP（可靠有序，可选）实现同一个 transport 契约。
3. **时间线诚实**：媒体时间戳、序列号、源状态三者各自只有一处权威来源，任何一层都不得互相推导。
4. **可构建**：去掉 gRPC / protobuf 依赖（vcpkg 在 30GB 的 GitHub runner 上会爆盘），控制面改为自有
   二进制协议，同时消除 protoc 代码生成与 Android 交叉编译的巨大成本。
5. **配置面诚实**：地址族只有两个（IPv4 / IPv6），控制面与数据面共用；不再有"通告地址"这种第二权威。

非目标（本阶段不做）：

- 运行期热切换 codec / F / transport（一次会话一个 `StreamProfile`，要换就重建会话）。
- per-client 码率自适应（先保持"编码一次、传输层 fan-out"；per-client codec 会消灭广播效率）。
- 跨机时钟同步（NTP/PTP）；只做相对交付延迟估计。
- 多声道 Opus（multistream）；见 §7 待决项。
- 双向传输与回声抑制（未来方向；本阶段只在 S3/S4 预留 reference tap 的位置，不实现）。

## 2. 根因诊断：四个平面被压缩成一个 `seq` 计数器

```text
平面            本应表达                      当前实际表达
样本 plane      设备真实产生了什么              ✅ 已改对（S0）
时间 plane      这些样本在媒体轴的哪一点         ⚠️ 服务端有 ts；客户端丢弃 ts，JB 无时间模型
身份 plane      这是第几个单元                 ❌ seq 同时承担身份与时间
状态 plane      源是 producing / paused / lost  ❌ 只进诊断，数据面靠 seq+ts 反推
传输 plane      字节怎么走                     ❌ 单一实现，语义泄漏进 JB 与网层
```

因此"某个 slot 里没有音频"在模型里**没有合法表达**：源暂停只能伪装成缺槽（与丢包不可分），于是不断
在 estimator / JB / capture 里打补丁。v2 的第一原则就是：**让"没有音频"成为一等数据（`kind`），
让时间与身份各有唯一所有者。**

## 3. 目标架构

```text
                    ┌──────────────── 控制面（自有 TCP 协议）────────────────┐
                    │ Connect / Disconnect / Keepalive + StreamProfile      │
                    │ StreamProfile{format, codec, F, PT, transport, filler}│
                    └───────────────────┬───────────────────────────────────┘
采集侧                                   │（唯一配置源）
  CaptureBackend ──Event{Block(data,dev_pos,qpc,flags) | Paused | Resumed | Lost}
       → FormatStage(identity|SRC)            ← 显式，禁止 backend 隐式转换
       → CaptureClock ★ seq 与 ts 的唯一分配者；重切成 F 帧；gap → ts 跳变
       → TimelineFiller（策略）              ← Paused 期间产出 kind=Silence 单元
       → Encoder(PCM|Opus)                    ← kind=Pcm 才编码
       → RtpFramer（无状态）                  ← seq→u16 / ts / PT / SSRC
       → Transport{caps}                      ← UdpBroadcast | TcpPerSession
接收侧
  Transport → RtpParser → Decoder(PCM|Opus) → MediaUnit{seq,ts,F,kind,pcm}
       → SlotStore（纯存储）→ PlayoutController（唯一策略点）→ RateActuator → PlaybackBackend
       → MediaClock（只读观测：交付延迟 / lead 趋势）
```

契约（每层只做一件事，明确列出"不做什么"）：

| 层 | 输入 | 输出 | 明确不做 |
|---|---|---|---|
| CaptureBackend | OS audio API | 真实 block + 设备位置 + QPC + 状态事件 | 不合成、不重采样、不打包、不懂网络 |
| FormatStage | 设备格式 | 会话格式 | 不做策略决定；identity 时零开销 |
| CaptureClock | block + 状态 | `MediaUnit{seq,ts,F,kind}` | 不懂 codec、不懂 socket |
| TimelineFiller | Paused/Resumed | `kind=Silence` 单元 | 不产生 PCM、不自行分配 seq/ts |
| Encoder | F 帧 PCM | payload | 不懂设备/网络；失败返回空 |
| RtpFramer | payload + 元数据 | 字节 | 不分配 seq、不做流控 |
| Transport | 字节 | 字节 | **不解释媒体几何**（payload 长度校验属 codec/session） |
| Decoder | payload | 恰好 F 帧 PCM | 不碰 JB、不碰时钟 |
| SlotStore | MediaUnit | 槽读写 | 无策略、无时间 |
| PlayoutController | 槽状态 + 网络观测（ms） | 目标深度（ms）+ 速率修正（ppm） | 不直接改样本、不碰 codec |
| RateActuator | PCM + 速率修正 | PCM（`identity` 或 `asrc`） | 不做策略决定；槽级 FILL/DROP 只作兜底 |
| MediaClock | ts + 到达时刻 | 交付延迟 / lead 斜率（只读） | 不参与播放决策 |

### 3.1 控制面地址族（S1 起）

控制面与数据面使用**同一套逐族模型**，且**共用同一个地址**：

```text
--ipv4 / --ipv6   控制面 TCP 与数据面 UDP 共用的绑定地址；none = 关闭该族（两条面一起关）
v6 socket 保持 v6_only=true ⇒ v4 监听器永不接受 v6 连接，反之亦然
```

由此得到三条比 gRPC 时代更强的性质：

1. **peer 族 = 监听器族**，在 accept 时即确定；不需要解析对端地址，也不会出现 `::ffff:` 映射或"族未定"的
   pending 桶（旧 `check_udp_receive_health` 的第三个探针可以直接删除）；
2. **"能连上控制面 ⟹ 该族数据面在服务"由构造成立**（两条面同开同关），族准入从运行期判定退化为配置期判定；
3. "控制面可达族 ⊆ 数据面服务族"（INV-B）在**启动期**校验，不再有"pin 到具体地址就失效"的例外。

### 3.2 配置面（S1 起的最终形状）

```text
服务端
  --ipv4 0.0.0.0        控制面 TCP + 数据面 UDP 共用绑定地址（none = 关闭该族）
  --ipv6 ::             同上，socket 保持 v6_only=true
  --tcp-port 50051      控制面端口；TCP 媒体与控制复用同一条连接（D11）
  --udp-port 50000      RTP 媒体 + heartbeat
  --codec pcm|opus      一次运行一个值（D12）

客户端
  --server 192.168.1.10 必填，具体 IP 字面量（不解析 DNS，D13）
  --tcp-port 50051      可选，默认 50051
  （udp 端口不配置：由 ConnectAck 下发；数据面地址由控制连接推导，见 D9）
```

握手响应（ConnectAck）只保留**客户端推不出来的东西**：

```text
session_id | udp_port | format | codec | F | codec 参数 | 服务端裁剪后的 capabilities
```

- **没有** `udp4` / `udp6` 两个槽，也没有 sentinel：客户端用控制连接的 `remote_endpoint().address()`
  作为 UDP 目的地址（这正是 sentinel 想表达的语义，但客户端本来就知道）；
- 数据面不可用（UDP 端口被占 / 该族绑定失败）⇒ **Connect 直接失败**，不下发一个用不了的端点。

### 3.3 codec 在延迟控制中的位置

codec **不在控制律旁边**，只在它下面提供两个量：

```text
             ┌──────── 延迟/水位控制律（唯一，与 codec 无关，口径恒为 ms）────────┐
输入(ms)     │ 抖动分位、丢包/迟到率、lead 误差、漂移速率估计                        │
输出         │ 目标缓冲深度（ms） + 播放速率修正（ppm）                              │
             └───────────────────────────────────────────────────────────────────────┘
                                    ▲                          │
                     codec 只提供两个量                       ▼
             ┌──────────────────────────────┐      ┌──────────────────────────┐
             │ 1) 媒体单元时长 F              │      │ RateActuator: identity|asrc│
             │ 2) 掩盖质量（PLC vs repeat）   │      └──────────────────────────┘
             └──────────────────────────────┘
```

PCM 与 Opus 的真实差异只有三处，其余都是 F 的换算：

| 差异 | 影响 | 处理 |
|---|---|---|
| F 不同（PCM ~3.65ms / Opus 10ms） | 槽的物理意义变 2.7 倍 | 所有阈值用 ms 表达，构造期换算成槽；`min_target` 也从"槽数"改成"≥ X ms" |
| 掩盖质量不同（PLC 好于 repeat-last） | 丢一个槽的听感代价不同 | 控制律不分支；codec 声明 `conceal_quality`，进入"丢包代价"项 |
| Opus lookahead（2.5–6.5ms） | 延迟地板被抬高 | 延迟预算按 codec 重算；Opus 会话的低延迟目标另行标定 |

## 4. 不变量（实现阶段逐条落地，落地后写入 `AGENT.md`）

```text
I1 样本唯一来源：只有 backend 产生真实 PCM；其它产出必须带显式 kind
   （Silence / Conceal / 播放端尾部填充），绝不伪装成 Pcm。
I2 时间唯一来源：ts 只由 CaptureClock 产生；任何层禁止 ts = seq × F。
I3 身份唯一来源：seq 只由 CaptureClock 分配；framer/transport 只做 16 位编码与展开。
I4 传输不解释媒体：transport 只认 {bytes, seq, ts, PT, caps}。
I5 存储与策略分离：SlotStore 无策略；PlayoutController 不存储样本。
I6 源状态是一等公民：Producing | Paused | Lost，由 capture 事件驱动。
I7 F 是媒体量子（一个媒体单元的时长），不是 MTU 包大小；同一会话内固定。
I8 一个会话 = 一个 StreamProfile；设备可换，四元组不变。
I9 conceal 的输入只能是"线上应有但没有"，永远不能是"源没产生"。
I10 延迟/水位控制律的口径恒为 ms；槽只是实现细节，不得出现在任何阈值语义里。
I11 codec 只向下提供"单元时长"与"掩盖质量"，不得向上分叉控制策略或播放路径。
I12 地址族只有两个；控制面与数据面共用绑定地址，地址只在构造期确定一次。
```

## 5. 决策记录

| ID | 决策 | 理由 |
|---|---|---|
| D1 | **移除 gRPC / protobuf**，控制面改为自有 TCP 二进制协议（8 字节帧头 + 定长小端字段） | vcpkg 构建 gRPC 在 30GB runner 上爆盘；控制面只有 3 个请求，协议自己写可控且可版本化；顺带消掉 Android 交叉编译成本 |
| D2 | Opus 会话**强制 48k**；设备给不了 48k 就留在 PCM 会话 | 避免 AUTOCONVERTPCM 让"格式不可变"失效，且其 FIFO 会污染 QPC→帧数 1:1 映射 |
| D3 | 源静音用**零负载时间线标记**（RTP PT=98），生成点必须在采集线程 | dispatcher 不拥有媒体时钟；第二个时钟权威必然漂移 |
| D4 | 长停顿/系统睡眠**沿用 ts 跳变**（媒体钟不停），不在 wire 上重锚 | 重锚会重置 seq/SSRC，代价远大于收益；接收端按 >1s 重置 estimator 锚点即可 |
| D5 | F 的语义改为**媒体量子**；MTU 只是 PCM 的上界（`packet budget` 策略） | 固定 F 是 JB 的资产；但常量要用 ms 表达并按 F 换算 |
| D6 | JB **内部拆分**为 SlotStore + PlayoutController + ConcealmentPolicy | 现有 1846 行单类让每个新特性都要动 RT 核心路径 |
| D7 | 控制面**逐族监听**（v4 socket + v6 socket，v6 侧 `v6_only=true`），不再用"通配双栈" | gRPC 绑定 `0.0.0.0` 会顺带收 IPv6 连接，导致"控制面可达族"无法与"数据面服务族"精确对齐（历史遗留的 `::ffff:`/族未定路径） |
| D8 | 配置面收敛为**两个地址 + 两个端口**：`--ipv4` / `--ipv6` 同时是控制面 TCP 与数据面 UDP 的绑定地址；`--tcp-port` / `--udp-port` 区分两条面；`none` 关闭该族（两条面一起关） | 四个地址（rpc-ip / udp-ipv4 / udp-ipv6 / advertise-*）让"族"在两个面上各有一套语义。收敛后"能连上控制面 ⟹ 该族数据面在服务"由构造成立 |
| D9 | **删除数据面地址通告**，只保留 `udp_port`；客户端用控制连接的 `remote_endpoint().address()` 作为 UDP 目的地址 | sentinel 想表达的正是这件事，而客户端本来就知道。地址通告只在"TCP/UDP 被转发到不同主机""必须指定数据面出口网卡"两种病态场景有价值，均不在 LAN 目标内 |
| D10 | 延迟/水位控制律**以 ms 为唯一口径**，执行器可替换（`identity` / `asrc`）；codec 只向下提供 F 与掩盖质量 | 槽级 FILL/DROP 在 4 槽缓冲下是 25% 相位跳变，是极低延迟"喘动"的主要来源；ASRC 把修正变成 ±0.2% 连续速率 |
| D11 | TCP 媒体与控制在**同一条 TCP 连接**上复用（帧头区分类型），不新增端口 | 省端口、省握手、天然按连接区分客户端；代价是同连接的 keepalive 会受媒体 HOL 影响，但 TCP 断连本身即可判死 |
| D12 | codec 由**服务端一次运行决定**（`--codec`）；客户端只声明能力，不支持则 Connect 失败，**不静默降级**；广播模型下所有客户端共享同一 codec/F | 一份编码广播，per-client codec 会消灭广播效率；静默降级违反"不猜、不回落"原则 |
| D13 | 客户端 `--server` 只接受**具体 IP 字面量**（不解析 DNS） | 客户端族在配置期确定，日志/诊断/选槽语义都更干净；需要名字时由用户在 hosts 解决 |

## 6. 阶段划分与验收

| 阶段 | 内容 | 行为变化 | 验收 | 状态 |
|---|---|---|---|---|
| S0 | capture 契约 v2、`CaptureTimeline`、ts 贯通到 wire、estimator 区分源暂停 | 已发生 | 584 测试全绿 | ✅ 已完成 |
| **S1** | **控制面替换 + 配置面收敛**：自有 TCP 协议、逐族监听（`--ipv4`/`--ipv6`/`--tcp-port`/`--udp-port`）、删除地址通告、ConnectAck 瘦身；删除 gRPC/protobuf/proto/`aqua_proto` target；vcpkg 去 grpc | 有（配置面收敛；语义等价） | 控制协议 32 项 + 服务端 CLI 契约 6 项 + 全量 CTest 绿；`vcpkg.json` 不再含 grpc | ✅ 已完成（client CLI 改名 `--server/--tcp-port` 并入 S2） |
| S2 | `StreamProfile` 协商：codec / F / filler 进协议；两端只读 profile；payload 预算按 codec 分支 | 无（仍 PCM） | ✅ 已完成：PCM 行为零变化；非法 profile 在 Connect 期硬失败；`--codec opus` 启动期明确拒绝 | ✅ 已完成 |
| S3 | **可观测性**（已完成）：`lead_trend`（斜率 / 极值 / 去趋势残差）。剩余：客户端 ts 贯通到 playout；`AudioFrame`→`MediaUnit{kind}` | 无 | 零丢包 10 分钟纯音里能区分"漂移"与"丢包" | 🔶 部分完成（ts/kind 并入 S6：它们只有配合标记包才有消费者） |
| S4 | JB 内部拆分：SlotStore / PlayoutController / ConcealmentPolicy；**阈值全部 ms 化**（PCM/Opus 共用一套） | 无 | 现有 JB 全量 + trace replay 保持绿；同一组 ms 参数在 F=175 与 F=480 下行为等价 | 待做 |
| S5 | **执行器可替换**：`RateActuator{identity|asrc}`；FILL/DROP 降级为兜底（大缺口 / reanchor / 预滚） | 有（听感） | ✅ 已完成：PCM/Opus × TCP/UDP 四组 30s，跳槽 0、掩盖 ≤0.033%（UDP/Opus 为 0）；形态与数据见 §7.10 | ✅ 已完成 |
| S6 | 源状态 tick + PT=98 零负载标记 + 客户端静音槽 | 有 | ✅ 已完成（标记包 0 字节；暂停期不再产生 underrun/penalty） | ✅ 已完成 |
| S7 | Opus：encoder/decoder、F=480、vcpkg `opus`、Android triplet；DTX/FEC 先关 | 有 | ✅ 已完成（PLC 仍留待 S4 拆分后接入） | ✅ 已完成 |
| S8 | Transport 抽象 + TCP 媒体（复用控制连接，帧头区分类型）、JB 按 `caps` 选 drop/hold；预留 AEC reference tap | 有 | TCP 下 200ms HOL 尖峰不丢音频且延迟可回落；UDP 不变 | 待做 |
| S9 | FormatStage（SRC）+ 多声道边界 | 有 | 44.1k 设备可跑 48k Opus 会话 | 待做 |

每个阶段必须：先写/更新单测 → 改实现 → Debug 全量构建 + CTest 全绿 → Release 编译通过 → 更新模块文档
→ 单独提交。**任何阶段结束时不允许构建或测试为红。**

## 7. 待决项

- Opus 声道：mono/stereo 限定（不下混）vs multistream（暂定前者；loopback 多声道会话留在 PCM）。
- S5 之后控制律的最终形态：保留"target 控制器 + 执行器"两级，还是合并成"lead 误差直接驱动速率"的单环
  （暂定先保留两级，等 S3 的指标出来再定）。
- AEC reference tap 的位置（S8 之后；本阶段只留接口位置，不实现）。
- 双向传输是否需要独立的 MediaClock 共享时基（与 AEC 一起定）。

## 7.1 实测依据：为什么 S4/S5 必须做（2026-11-09 本机环回）

同机 server(loopback)+client，`temp/e2e/` 下的 25–30s 日志：

| codec | F | target / lead | 25–30s 内 | 说明 |
|---|---|---|---|---|
| PCM（修正前） | 175（3.65ms） | 5 槽 = 18.2ms / 6–7 槽 = 22–26ms | 9 次欠载、7 次 DROP 共跳过 **95–102 槽**、`span=10.9..36.5ms` | 低 target 下比例带只有 1 槽余量，被 block 级突发反复触发 |
| PCM（高侧绝对余量修正后） | 同上 | 5 槽 / 5 槽 | **2 次 DROP / 18 槽 / 4 次欠载** | 同一测试条件下丢掉音频从 1.3% 降到 0.2% |
| Opus | 480（10ms） | 3 槽 = 30ms / 3 槽 = 30ms | **0 次欠载、0 次 DROP** | 同样的"3 槽 target"给了 3 倍物理缓冲 |

两条结论：

1. **槽不是无量纲的**：同一个 `min_target=3`，PCM 给 10.9ms、Opus 给 30ms。S4 的 ms 化是必须的，
   否则换 codec 等于换了一套调参。
2. **+33ms/min 的 lead 斜率在一个同机环回里不可能是晶振漂移**（那是 550ppm），它来自"发送/播放
   速率差 + 每次 DROP 的阶跃"。S5 的连续速率执行器要解决的就是这条锯齿，而不是等时钟漂移。
### 7.2 pacing 改为媒体时间排程（2026-11-09）

dispatcher 原先在交接队列排空时把 `next_send` 重置为 `now`。队列在每个 capture block
之间必然排空，于是**每个 block 都重新起表**，相位随 block 漂移：接收端看到的到达间隔
在 3~4.5 个包周期之间游走（`arr` 抖动）。

改成按媒体时间排程：`due = 锚点墙钟 + (帧媒体时间 − 锚点媒体时间)`，锚点只在会话起点 /
源断流（时间戳不连续）时更新，排空队列不重置。

```text
实测（同机环回，PCM，25s × 3 次）：
  jitter 估计   1.05ms  →  0.27 / 0.43 / 0.36ms
  arr           3~4.5   →  3.66 / 3.94 / 3.57（稳定）
  欠载事件      4~9     →  2 / 17 / 9（max_und 多为 1 槽）
```

到达规律性明显变好；但欠载没有消失。原因是另一个机制：一次 pull 取 336 帧（1.92 槽），
而 capture 一个 block 是 2.74 槽——当 pull 恰好处在 block 间隙时就会少 1 槽。这不是
排程问题，是**生产粒度 vs 消费粒度**，只能靠 target 抬高（控制器正在做的）或一次 pull
取更大的块来吸收。S5 的连续速率执行器与 S4 的 pull 粒度一起解决。
### 7.3 TCP 媒体的自适应用不了（已修）与剩余问题（2026-11-09）

`JitterEstimator` 只由 `UdpClient` 的 arrival observer 喂。TCP 媒体通道接上后忘了接这条链，
于是 TCP 会话里 `p99=-1 / tsamp=0 / desired=0`：自适应 target 完全没工作，target 冻结在
硬下限 3 槽，12s 内 302 次欠载、**6.2% 的输出采样是掩盖帧**（能听出来）。

修法：`ClientRuntime` 把 observer 存成成员，两条传输各持一份（互斥使用），TCP 的收帧回调
先 `arrival_observer_(seq, ts, ssrc, arrival_ns)` 再入 JB。修完后 `tsamp=2048`、
`p99=2.0ms`、`desired=4`，自适应回路恢复。

**但 TCP 侧的掩盖只降到 4.4%**，且 `push_rej=0`、`gap=0`——**一个包都没丢**。
也就是说这些欠载/跳槽完全是客户端水位管理自身产生的，不是传输问题。
试过把几何地板从 `ceil(pull/F)+1` 抬到 `+2`：掩盖 6.2%→4.4%，但 target 被惩罚推高到
9 槽（32.8ms），得不偿失，已回退（三个 `TargetControllerTest` 用例正确拦住了它）。

下一个要查的是 JB 的 pull 路径：为什么"所有帧都在、lead 还有 6 槽"时一次 pull 仍会短 116 帧。
这属于 S4 的拆分（SlotStore / PlayoutController / ConcealmentPolicy）要动的地方。
### 7.4 结构下限少算了一个采集块（S4-a，已修）

症状：TCP 侧 12s 内 284 次欠载、`uratio=6.2%`，而 `gap=0`、`push_rej=0`——一个包都没丢。
1Hz 快照显示 `lead=6 槽`，看起来"明明有 6 槽却短读"。逐 pull 的 JBP trace 才给出真相：
**掩盖发生的那一拍 lead 是 0–1**，6 槽只是采样瞬间的值。

链条：`geometric_floor = ceil(pull/F)` 只算了"一次 pull 要吃多少槽"（2 槽），
没算"生产端一批到达要多少槽"。10ms 采集块在 F=175 时是 2.74 个包，于是：

```text
地板 2 槽 → 硬下限 max(min_target=3, 2+1) = 3 槽
target=3 → 高侧带 normal_high=5：lead 一到 6 就 DROP（每次 1 槽）
DROP 59 次/s × 175 帧 ⇒ 播放头消费比生产快约 20%
→ 每 ~40ms 把缓冲抽干一次 → 掩盖 116 帧 → 回到循环
```

修法：`geometric_floor_slots(pull_frames, F, rate) = ceil(pull/F) + ceil(10ms 采集块/F) - 1`
（减 1 是因为 `floor_target()` 自己会 +1 作为调度余量）。F=175 时得 4 → 硬下限 5 槽 = 18.2ms。

| 同机环回 12s | 修前 | 修后 |
|---|---|---|
| TCP 欠载 / 掩盖率 | 284 / 6.2% | **0 / 0.000** |
| TCP DROP 次数 / 丢掉槽 | 63 / 546 | 49 / 330（另一次 1 / 7） |
| UDP 欠载 / 掩盖率 | 2 / 0.06% | **0 / 0.000** |
| 顺序缺口 `gap` | 0 | 0（从未丢包） |

代价是硬下限从 10.9ms 抬到 18.2ms——这仍在"极低延迟"区间，且是**结构必需**：
消费粒度（一次 pull 1.92 槽）与生产粒度（一批 2.74 槽）决定了缓冲至少要覆盖两者之和。

剩余的 DROP（约 4.7% 音频被跳槽）是离散执行器的固有问题：到达突发把 lead 顶到 8，
控制器就跳 1 槽把水位拍回 5。S5 的连续速率执行器会把它换成听不见的 ppm 级修正。
### 7.5 水位参数的权威单位改成毫秒（S4-b，已完成）

槽不是无量纲的：F=175 时一槽 3.65ms，Opus F=480 时一槽 10ms。旧口径下同一个
"30 槽容量 / 3 槽下限"在 Opus 会话里变成 **300ms / 30ms**，等于换 codec 就换了一套调参。

现在：

| 参数 | 权威单位 | 默认 | 说明 |
|---|---|---|---|
| 容量 | ms | 110 | `--jb-capacity-ms`；`--jb-capacity` 变成显式槽覆盖（0 = 由 ms 推导） |
| 硬下限 | ms | 11 | `--jb-min-target-ms`；`--jb-min-target` 同理 |
| 高侧带余量 | ms | 7.3 | 以前是"2 槽"，Opus 下会变成 20ms |
| 结构下限 | 帧 | pull + 10ms 采集块 | `ceil((pull_frames + block_frames) / F)` |

换算在连接建立时一次完成（此时 F 与采样率已知），存储仍按槽——环的物理单位不变。
**默认值是按今天的 f32 PCM 反推的**，所以 PCM 侧换算回来仍是 30 槽 / 3 槽（逐值不变）：
110ms / 3.645ms = 30.17 → 30；11ms / 3.645ms = 3.02 → 3。取整必须四舍五入，向上取整会
把 PCM 基线悄悄改成 31 槽 / 4 槽。

实测（同机环回 TCP，10s）：

| | F | 容量 | 硬下限 | 欠载 | 掩盖率 |
|---|---|---|---|---|---|
| PCM | 175 | 30 槽 = 110ms | 6 槽 = 21.9ms | 0 | 0.000 |
| Opus | 480 | 11 槽 = 110ms | 3 槽 = 30ms | 0 | 0.000 |

同一份"容量 110ms、下限 11ms"的策略，两个 codec 得到不同槽数、相同物理含义。

结构下限也从"槽数相加"改成了"帧数相加再除 F"：Opus 的 pull 只有 0.7 槽，按槽相加会把
零头抹掉、给出 2 槽，实测每 ~30ms 饿死一次；按帧数算给出 3 槽，干净。
### 7.6 速率执行器：模块就绪，接入未通过（S5 进行中）

`RateActuator`（ms 误差 → 播放速度倍率，死区 1.5ms、PI、±0.5% 限幅、斜率限幅）与
`StreamResampler`（流式 Catmull-Rom，相位与 3 帧历史跨 pull 保留，f32/s16，ratio=1 逐样本
恒等）已落地并有 12 条单测；JB 也加了 `rate_control_active`：只保留越过 `warning_high` 的
兜底跳槽，其余交给执行器。

**但接入 pull 路径后的实测是变差的**（同机环回 TCP，12s）：

| | 基线（离散） | 接入执行器 |
|---|---|---|
| PCM DROP 次数 | 12 | 60–134 |
| Opus 欠载 | 0 | 136 |

同时 `pull/fill` 记账对不上：客户端拉走 48.05k 帧/s，而到达只有 47.7k 帧/s（-0.7%），
水位却停在 target 之下不再下降。这说明问题在**记账**而不是控制律，但环回噪声（设备时钟、
监听批次）不足以定位。

因此 `jb_rate_control` **默认关**（模块保留、单测保留）。下一步用确定性 harness：
`tests/audio/jitter_control_replay_test.cpp` 已有"模拟时钟 + 固定包序列"的基础设施，
把同一条 trace 喂给"直通 pull"与"执行器 pull"，逐帧比对
`consumed == k/ratio`、`lead(t)` 与 `und_ev`，再把差异缩到具体的那一拍。
### 7.7 水位带的宽度必须跟得上到达抖动（S4/S5，已修）

比例带（`normal_high ≈ 1.33×target`）在高 target 下够用，但在实际运行的低 target 下会
**比到达抖动还窄**。Opus 的逐拍 trace 给出了证据：target=3 时 `normal=[2,4]`，而 lead 在
**1..5** 之间摆动（10ms 到达块 + 7ms pull 的量化），于是 FILL 与 DROP 同时开火，而
`conc>0` 的行数为 **0**——缓冲从来没见底，纯粹是控制系统自己在抖。

修法：水位带两侧都取 **15ms 绝对余量**（比例带更宽时仍用比例带），低侧再夹两道：

| 约束 | 值 | 理由 |
|---|---|---|
| 低侧绝对下限 | **2 槽** | 一次 pull 的最小安全水位。Opus pull 只占 0.7 槽，lead=1 时下一次 pull 必落在两个 10ms 到达之间——trace 里正是它造成 **314 次欠载 / 3.7% 掩盖** |
| 低侧上界 | `target - 1` | 保证带序严格（否则 FILL 不收敛，一个不变量用例死循环到超时） |

余量是**显式开启**的（`JitterBufferConfig::band_margin_ms`），由 Runtime 在自适应会话里设；
显式配带的调用方/单测保持自己的几何。

实测（TCP，12s，两种 codec）：

| | 欠载 | 掩盖率 | DROP | FILL |
|---|---|---|---|---|
| PCM | 3–6（原 12–35） | 0.04–0.07% | 2 | 1 |
| Opus | **0**（原 314） | **0.000** | 14 | 54 |

PCM 已经干净；Opus 不再饥饿，但仍有约 1 次/秒的离散修正（10ms 粒度的 FILL/DROP 是可闻的
量级），下一步要解决的是"Opus 的 2 槽摆动 vs 3 槽 target"这个几何问题，而不是控制律。

**速率执行器在 12 秒尺度上没有可测差别**——这段时间里全部收益都来自带宽几何。它是否值得
保留，需要用分钟级的长跑（晶振漂移）来回答。
### 7.8 次槽修正的"决策/执行分离"，与 Opus 仍未解的问题（S5）

一槽的修正在 Opus（10ms）上占 40ms 缓冲的四分之一，瞬时跳变大于一次 pull（7ms）。本轮把
它拆成"决策"与"执行"：

- `decide()` 不再推进播放头，而是把"要多消耗/少消耗多少源帧"记成预算
  （`defer_step_corrections`）；
- 运行时每拍从预算里取至多 `k/64`（≈1.5% 速率），把一槽摊到 0.5–1s 执行；
- 预算只排一步、排后冷却 64 拍，避免每拍都排（实测每拍排会 0.3s 抽干缓冲）。

**PCM 上这条路径完全成功**：15s 会话 `und_ev=0`、`drop_ep=0`、`fill_ep=0`、`skip=0`。

**Opus 上仍然抖动，而且与缓冲深度无关**：

| Opus 配置 | 欠载 | 跳槽 |
|---|---|---|
| 30ms + 连续 | 0.9%/s | 0（延迟执行） |
| 40ms + 离散 | 0/s | 8.5/s |
| 60ms + 离散 | 0/s | 8.5/s |

60ms 缓冲（6 槽）时 lead 稳定在 9 槽、target 6，控制器每秒仍要跳 8.5 次——**缓冲越大，
它堆得越高**。这个"越给越多、永远在跳"的形态说明 Opus 路径上的**水位测量与真实消费量
不一致**（而不是带宽/深度不够）：seq 连续、`gap=0`、`push_rej=0`，但水位持续上涨。
下一个要查的是 Opus 解码/入队路径（例如解码产出的帧数与槽几何的对应、或 `play_seq` 在
Opus 下的推进节奏），而不是继续调缓冲参数。
### 7.9 低侧兜底不能延迟执行（S5 收口，2026-11）

延迟修正（把"跳/重一槽"换成源帧预算）在**高侧**是对的：跳过音频可以摊平；但把它同样用在
**低侧**是错的——低侧要解决的是"马上要饿死"，摊平只会让缺口发生。

逐拍 trace 给出了证据：Opus 发生掩盖的那一拍 `lead=0`（66 次）或 `1`（325 次），
水位真的贴在地板上，而延迟预算每拍只补 `k/64` 帧。

改成**不对称**：低侧恢复即时 FILL（重复一槽，立刻把水位抬起来），高侧仍走延迟预算。

实测（TCP，45s）：

| | 欠载 | 掩盖率 | DROP（延迟执行） | FILL | SKIP |
|---|---|---|---|---|---|
| PCM | 1 | **0.038%** | 28 | 4 | **0** |
| Opus | **0** | **0.000%** | 83 | 34 | **0** |

两边都不再有可闻的缺帧或跳切。**剩下的问题是延迟波动**（PCM 11–69ms、Opus 10–70ms）：
水位跟着 target 走，而 target 仍会被主机的 20–55ms 调度抖动推高（stall peak），
衰减虽已 4 倍但仍会看到 15–20 秒周期的漂移。这是下一步：让 target 在"低延迟"与
"抗抖动"之间更平滑地取舍，而不是在 4–19 槽之间来回。
### 7.10 S5 收口：最终形态与验收数据（2026-11）

三步计划（毫秒口径 → 连续执行器 → 决策/执行分离）落地后的最终形态：

| 机制 | 默认 | 作用 |
|---|---|---|
| 水位带 | target ± 15ms，低侧 ≥2 槽、≤ target−1 | 带比"一批到达 + 一次 pull"的摆动更宽，避免 FILL/DROP 自激 |
| 结构下限 | `ceil((pull+10ms)/F)+1`；粗槽（≥9ms/包）再 +1 | Opus 40ms、PCM 21.9ms |
| 速率执行器 | 开；纯比例 `1+clamp(误差/5s, ±1%)` | 吃掉时钟差；无积分、无饱和 |
| 低侧修正 | **即时** FILL | 饿死比重复一槽更糟（实测 lead=0 时每 40ms 饿死一次） |
| 高侧修正 | 延迟成源帧预算（溢出 <4 槽用 k/64，≥4 槽用 k/16） | 跳过音频摊到几百毫秒，听不出台阶 |
| stall 显著性 | ≥100ms 才抬高 target | 20–55ms 的主机调度抖动靠现有缓冲吸收，不买延迟 |
| 峰值衰减 | 20ms/s | 一次 40ms 间隙 2 秒内消掉，不留"延迟棘轮" |

验收（本机环回，各 30 秒）：

| 会话 | 欠载 | 掩盖率 | 跳槽 | lead 范围 |
|---|---|---|---|---|
| PCM / TCP | 1 | 0.015% | **0** | 3–18 槽（11–66ms） |
| PCM / UDP | 1 | 0.009% | **0** | 0–9 槽（0–33ms） |
| Opus / TCP | 1 | 0.033% | **0** | 2–8 槽（20–80ms） |
| Opus / UDP | **0** | **0.000%** | **0** | 0–6 槽（0–60ms） |

四组都不再有可闻缺帧或跳切。**未做（可选）**：Opus FEC/PLC——它要等下一个包到达才能重建上一帧，
等于主动加一个包的延迟，与本项目"极低延迟"的目标直接冲突，且掩盖率已在 0.03% 量级。

剩余问题是延迟**波动**（不是水平、也不是音质）：源头是主机的 20–80ms 调度抖动（服务端采集突发 +
客户端 WASAPI 调度），客户端能在一两秒内吸收；要再压小得改发送侧或 OS 调度，属部署话题，
不是抖动缓冲本身的设计缺口。
### 7.11 端到端延迟的测量（2026-11，进行中）

在此之前所有"延迟"数字都是**缓冲占用（lead）**，不是嘴到耳。lead 还是按槽量化的
（PCM 3.65ms/槽），而执行器死区只有 3ms——控制环看不到比一槽更细的东西。

现在分成两段测，各自用本地时钟，可相加：

| 段 | 打点 | 诊断字段 |
|---|---|---|
| 到达 → 开播 | JB 在 push 时记 `arrival_ns`（`steady_clock`），pull 时算 `now - arrival` | `age` / `age_p99` / `age_max` |
| 端点缓冲 | `GetStreamLatency`；共享模式下不少驱动返回 0 → 退化为"已压帧 + 一个引擎周期" | 计入 `e2e` |

`e2e = age + 端点`。**网络传输段不在内**（那需要跨机时钟同步，留给 WiFi 实测时补 RTT/2 估计）。

**服务端段（capture → send）**：`AudioFrameQueue::push(frame, enqueue_ns)` 记入队时刻，
dispatcher 在 `send_one()` 里算 `now - enqueue_ns`，进 `dsp{swait=}`（1ms 桶直方图，均值/p99/max）。
采集回调本身是即时的，所以这就是服务端可控的那段。

首次完整分段（本机环回，TCP，各 20 秒）：

| codec | 服务端 capture→send | 客户端 缓冲等待 | 客户端 e2e（到达→出声） | **合计（采集→出声）** |
|---|---|---|---|---|
| PCM | 16.5ms（p99 25.5） | 28.5ms | 43.8ms | **≈60ms** |
| Opus | **40.0ms**（p99 67.5） | 44.9ms | 60.3ms | **≈100ms** |

**服务端那一段是 Opus 最大的单项，且不是采集周期造成的**：采集是 7ms 一次
（`buffer_frames=1056`、`cbk=142.5/s`），但 `HandoffQueue` 的 `backlog_ms` 稳定在
**20–70ms**、`hwm=8`。这是 pacing 的追赶迟滞（`CATCHUP_DEPTH_SLOTS=8`、
`CATCHUP_LOW_WATER_SLOTS=2`）留下的**常驻积压**：队列涨到 8 才加速排空、掉到 2 才停，
于是稳态就在 2–8 个包之间，正是 20–80ms。Opus 的包周期 10ms 把这段放大成 40ms 均值。

PCM 的 16.5ms ≈ 4.5 个 3.65ms 包，来源相同，只是包更小。

**修正（同轮）：追赶水位改成毫秒口径。** 那两个常量是"槽"——8 槽在 PCM 是 29ms，
在 Opus 是 **80ms**。和 JB 的 ms/槽问题是同一类错误。改成
`DISPATCH_PACING_CATCHUP_DEPTH_MS = 20` / `LOW_WATER_MS = 6`，由 ServerRuntime 按会话
包周期换算（PCM → 5/1 槽，Opus → 2/1 槽）。实测（TCP，各 20 秒）：

| codec | swait 均值 | backlog | 客户端 e2e | 合计 | 欠载/跳槽 |
|---|---|---|---|---|---|
| PCM | 16.5 → **9.9ms** | 20–70 → **18.5ms** | 43.8 → **35.1ms** | 60 → **45ms** | 0 / 0 |
| Opus | 40.0 → **4.6ms** | 20–70 → **10.5ms** | 60.3 → **49.9ms** | 100 → **55ms** | 0 / 0 |

Opus 的服务端段降了 **8.7 倍**，客户端指标没有任何恶化（`und_ev=0`、`skip=0`）。

### 7.13 实测脚本（scripts/e2e_latency.ps1）

把上面这些指标做成了一次可复用的测量：`-Role both|server|client`，
`-ServerIp` 直接指向另一台机器即可做 WiFi 实测。三种角色都在本机验证过：

| 角色 | 实测 |
|---|---|
| `both`（环回，PCM/UDP） | capture→send 3.6ms、age 24.6ms、e2e 40.0ms、合计 **43.6ms**、跳槽 0 |
| `client -ServerIp <本机局域网 IP>` | e2e 41.3ms、跳槽 0 —— 证明客户端模式、LAN 绑定与防火墙路径均可走通 |
| `server` 单独 | 汇总正常（无客户端时 capture→send 10.5ms） |

**两个坑记在这里**，因为都真实踩过：

1. 日志里 `net{...}` 与 `jb{...}` **各有一个 `age=`**，含义完全不同（"距上次收包"
   vs "到达→开播"）。脚本必须先切出 `jb{...}` 块再解析，否则读到 0..990ms 的
   网络包龄，会被误认为播放延迟。
2. 启动阶段（设备打开 + pre-roll）首个样本的 `age` 可达 ~1 秒，是瞬态。脚本默认
   跳过前 5 秒（`-SkipStartupSec`）。
### 7.12 "0.3% 速率差"是个测量伪影（2026-11，已查清）

设计文档里长期挂着一条假设：环回上采集 48,000/s、消费 48,05x/s，差 ~0.3%，
所以执行器需要 0.5–1% 的量程。**实测否定了这个前提。**

对账方法（关键：必须用**同一侧、同一窗口**的累计计数器相减，不能用每秒瞬时速率）：

- 客户端自己对齐：`pf`（拉出帧）vs `push_ok × F`（推入帧），60 秒窗口；
- 服务端：`cf`（采集帧）vs `paced × F`（发出帧）。

结果（本机环回，PCM，60 秒）：

| 位置 | 速率 |
|---|---|
| 服务端采集 `cf` | 47,981.4 帧/s |
| 服务端发出 `paced × 175` | 47,973 帧/s |
| 客户端推入 `push_ok × 175` | 48,004 帧/s |
| 客户端拉出 `pf` | 48,023.7 帧/s |

- 采集 ≈ 发出（差 0.02%，在窗口对齐误差内）；
- **客户端拉出比推入快 410 ppm（0.04%）**——这是回放设备比到达快的那 0.04%，
  由低侧 FILL 每十几秒补一次（实测 45 秒 1–4 次），执行器工作在 0.04% 量级，**远未饱和**；
- 之前算出 0.3% 是因为用不同窗口的瞬时速率相减，把窗口边界误差当成了物理差。

两个直接后果：

1. **执行器不需要 ±1% 的量程来"追时钟"**，它的真实工作区间是 0.04%，音高偏移约 0.7 音分（不可闻）。
   1% 的量程仍然值得保留（双机 WiFi 时两台晶振确实可能差几十 ppm 到几百 ppm），但不再是常态。
2. 环回上**没有可修的 0.3% 缺陷**。真正的时钟差要等双机实测：把服务端 `cf` 与客户端 `pf`
   放在**对齐的时间窗**里比，差值才是两台机器的晶振差。




首次实测（本机环回，TCP，PCM 24 秒）：

- `age` 均值 **21.8ms**，p99 **31.5ms**，max 33ms
- 端点：`GetStreamLatency` 返回 **0**（驱动行为），用 padding 402 帧 + 周期 336 帧估得 **15.4ms**
- **`e2e` ≈ 37.7ms**（到达 → 出声）

这比过去引用的"22ms"更接近真实听感，也说明**缓冲只占六成**——剩下四成在端点。
Opus 同条件 `age` 均值 49.7ms、p99 78.5ms（lead 50ms 时）。

实现要点：`SlotHeader.arrival_ns` 在 `state.store(Ready, release)` **之前**写入，与 payload
同一套顺序保证；统计用 1ms 桶的 128 格无锁直方图（RT 线程 fetch_add，诊断线程读后清零），
不排序、不分配。
## 8. 风险与对策

| 风险 | 对策 |
|---|---|
| S4 拆 JB 时 RT 路径回归 | 先"同文件内拆类、接口不变"，靠现有 trace replay 兜底；行为变化只允许发生在 S5 |
| S5 引入 ASRC 后与其他控制环自激（与 jitter estimator 抢频段） | 控制环带宽钉在 0.1–0.5Hz、速率上限 ±0.5%，先用离线 trace 回放验证再上真机 |
| S1 换控制面时 IPv4/IPv6 槽语义回归 | 把 `grpc_server_test` / `grpc_edge_cases_test` 的用例逐条移植到新协议测试，覆盖族准入、数据面不可用、地址推导 |
| S6 标记包与老客户端不兼容 | 标记由 `capabilities` 控制；服务端一次性运行内全有或全无，不按客户端分叉 |
| S7 引入 opus 后 CI 变慢 | opus 是纯 C 小 port；同时已删 grpc，总构建时间应显著下降 |
| 大改期间分支漂移 | 每个阶段独立可回退；阶段之间保持"可运行 + 可测" |
