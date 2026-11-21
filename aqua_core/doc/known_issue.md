# 已知取舍（known issues）

> **当前状态（2026-11-21）**：P1 crash-stopgap **CLOSED**；P2 控制/播放 **CLOSED**；
> P2 产品 miss 预算 **OPEN**（user-accepted residual：采集侧 54%，网络侧 46%，不标
> ≤1/min 技术达标）；P3（网络侧体验优化）、P4（采集加固）、P5（输出侧 headline）均
> **未开始**。不要把"控制/播放 CLOSED"写成"全部 P2 绿"。

本文记录**设计之初有意接受**的取舍：现象、放弃的另一边、接受的理由、重开条件。
行为描述以代码为准；数值以 `buffer_config.h` / `udp_config.h` / 各 manager 头文件为准。
与故障排查手册的关系：`operations_and_troubleshooting.md` 回答"坏了怎么看"，
本文回答"为什么当初这样定"。

## 1. ~~切换链末重试阻塞 ioc 最长 2s~~（已关闭：回滚重试改为 tick pacing）

旧行为：`PlaybackManager::switch_to` 在候选链耗尽且末错误瞬时（`DeviceUnavailable` /
`DeviceDisconnected` / `BackendFailed`）时同步重试上一设备（4 次，退避 200ms×n，累计约 2s），
而错误驱动恢复跑在 ioc 线程，这 2s 内 UDP 心跳停摆。

**现状**：同步重试已删除。链耗尽后只挂起 `PendingRollbackRetry`，由 500ms supervision tick
的 `drive_pending_rollback()` 分次驱动（4 次，退避 200ms×n）；事务期间 state = Switching，
网络 ioc / UDP 心跳 / 发送泵都不被阻塞。剩余代价只是恢复延迟（最坏近似 2s+tick 粒度），
不再是"吃掉 40% 会话预算"。

## 2. ~~跟随与错误共享 10s/3 预算~~（已关闭：默认跟随额度独立）

**现状**：错误驱动 restart 用 `kRetryWindow = 10s / kMaxErrorRestarts = 3`，耗尽落 Fatal；
默认设备跟随用独立的 `kFollowWindow = 10s / kMaxFollows = 3`，耗尽只"本窗口内不再跟随"，
流继续跑在当前设备上，**绝不 Fatal、不碰错误预算**。两条路径互不计数；用户显式
`set_playback_device` 只重置 error / settle 两套窗口，不动跟随额度。另有
`kFollowCoalesce = 200ms` 合并一次用户拨动产生的两次默认变化。

## 3. `AAUDIO_ERROR_UNAVAILABLE` 归入 `BackendFailed`

该码语义含混（设备不可用 vs 请求配置不可用），现判不可恢复（→ `Degraded` 停会话），
而非 `DeviceUnavailable`（→ 恢复）。切换路径不受影响（瞬时重试三码同权），差异只在
error 回调这一条路上。接受理由：若真表示配置不可用，重试只是无谓打转；error 回调日志
已同时打印原始码，可观测。重开条件：实测抓到该码对应可恢复场景。
**补（2026-10-11）**：启动路径已按该重开条件做了一半 —— `openStream` 返回此码且本次请求了低延迟时，
先用 `PERFORMANCE_MODE_NONE` 重开一次，仍失败才照旧判 `BackendFailed`（见 `aaudio_backend_design.md` §2）。
**error 回调那条路（运行期流死）未变**，仍直接判不可恢复。若重试后仍失败，说明该码在这里确实对应
不可恢复场景，本条可以就此收口。

## 4. settle 常量来自单一样本

`kRouteSettleWindow` 400ms / `kSettleRetryInterval` 200ms / `kMaxSettleRestarts` 8 /
`kSettleWindow` 5s 由一份蓝牙切换日志定标。接受理由：有实测总比拍脑袋强，且降级路径
（耗尽转系统默认）兜住了"样本外更长的路由转换"。重开条件：多机型实测中"stream died Nms"
 routinely 超过 400ms——只加宽窗口，其余不动（测试 `SettleExhaustionDegrades…` 锁定形状）。

## 5. Android 全集推送的跟随副作用

`present_ids` 是未过滤 sink 全集（`active_gone` 判断必需），而 Android 的
`default_device` 是合成空 id，于是 `None` 归属下**任何**新 sink 到达即跟随——含 SCO
等通话类型。接受理由：单次多余 restart（预算封顶），远好于子集推送造成的每快照误判
`Fatal` 循环；core 拿不到设备类型（id 是不透明 `android:N`），分不清媒体与通话路由。
重开条件：JNI 透传设备类型（C 边界变更）或系统路由可查询。

## 6. 空集与枚举失败不可分

`DeviceSetPoller` 依据原始项是否含空 id 区分"合成条目（无信息）"与"真零设备（有效空集）"，
但 WASAPI `enumerate()` 以返回值区分不了"真零设备"与"COM/枚举失败"——两者都是空向量。
接受理由：失败连两次才上报（去抖），偶发失败几乎到不了决策；真零设备必须能上报（否则
capture"主动 Fatal"保证失效）。重开条件：`enumerate()` 改 `expected`（动接口与全部 mock）。

## 7. capture 只有 `DeviceDisconnected` 触发切换

运行期 `BackendFailed`（如 `SERVICE_NOT_RUNNING`）走 `Degraded` 停 server，不进
restart。接受理由：后端服务死亡不是换个端点能解决的，重试只会拖长无声。重开条件：出现
可恢复的 `BackendFailed` 实测。

## 8. session_id 不是每会话强随机

`thread_local mt19937_64`（`random_device` 播种一次），输出可逆。接受理由：威胁模型只有
局域网被动观察者；注释与协议文档已如实说明，不再声称 CSPRNG。重开条件：威胁模型升级
（公网/主动攻击者）——届时换系统熵源逐 id 生成。

## 9. ~~空/非法 UDP 通告静默回退~~（已关闭：改为硬失败）

**现状**：Connect 选中的槽里，地址为空串 / 非法字面量 / 端口 0 或超 `uint16` 上限，都直接让整笔 Connect
失败并 best-effort Disconnect 回滚；唯一保留的"回退"是通配 sentinel（改用客户端自己的 `rpc_ip`，族必然一致）。

理由：回退只会把 server 侧的错误悄悄变成"发向另一个地址"，故障被推迟到客户端收不到 ACK 才暴露，而且那时
双方都不知道真正原因。现在只保留**有明确语义**的 sentinel 回退，其余一律响亮失败。
（旧行为记录：空串/非法地址回退到 gRPC `rpc_ip` 且不断连。）

## 10. ~~`UdpClient::open` 的 IPv4 死分支~~（已关闭：删除兜底 open）

**现状**：`UdpClient::start_receive` 不再在"remote 已设但 socket 未 open"时兜底调用
`UdpTransport::open()`（它硬编码 `0.0.0.0:0`，会把 v6 客户端锁死在 AF_INET）——该状态视为调用序错误，
返回 `NotOpen` 响亮失败。打开 socket 是 `set_remote()` 的职责（按远端地址族选 IPv4/IPv6）。

残留缺口：`UdpTransport::open()`（无参）仍是 v4 专用（硬编码 `0.0.0.0:0`；需要 IPv6 请直接 `set_remote()`，
它会按远端族选 socket）。**IPv6 的端到端已不再算缺口**：`UdpDualStackTest` 里两条真实 `UdpClient`
（一条 v4、一条 v6）各自建 association 并收广播，跑在 `ctest` 里（只有 *单测* 仍全是 `127.0.0.1`）。
重开条件：需要在没有远端地址的情况下预开 socket 时。

**已加固（2026-10-04）**：`UdpTransport::bind()` / `set_remote()` 现在自己拒绝 `::ffff:a.b.c.d` 形态
（返回 `InvalidEndpoint`）。此前只有上层（`ServerRuntime` / `UdpServer` 单族适配器 / `GrpcClient`）校验，
而本层才是"地址原样交给套接字层"的最后关口 —— 漏在这里就会开出一条 AF_INET6 socket。

## 11. ~~`connected_scratch_` 单调用方假设~~（已关闭：扇出集合改为不可变快照）

原问题：`UdpServer` 复用成员 scratch 做快照，无锁、无断言，仅靠注释约束"同一时刻只有一个
dispatcher/owner"。这条约束在旧实现里是**真实存在的**：scratch 是可变成员，第二个并发
broadcast 调用方会直接踩坏它。

已关闭：`3277ba1` 把扇出集合换成 `SessionManager::connected_snapshot()` —— 读侧只拷一个
`shared_ptr`、无分配、**且不再有单调用方约束**，成员 scratch 也随之删除。真正的收益不是并发
安全，而是每包少一次 `shared_lock` + 一次全 map 遍历（那条锁与 `on_heartbeat` 的写锁
同源，发送线程被它挡住就会变成 pacing 抖动 → 对端 target 抬高）。

**2026-10-10 修正：发布点不再是 `std::atomic<std::shared_ptr<T>>`。** 那个类型在
**libc++（Android NDK）里没有实现**——名字落回 `std::atomic<T>` 主模板，
`static_assert(is_trivially_copyable<T>)` 直接让 Android 编译失败（NDK 30 / LLVM 21，
C++20 与 C++23 皆然，已用 NDK clang++ 单独复现）；MSVC 的 STL 有实现，所以 Windows
双配置一直是绿的，**这个错误只在 Android 出现**。现改为一把**专用**
`published_connected_mutex_` 保护那个 `shared_ptr`：临界区只有一次指针赋值/拷贝
（纳秒级），与 `mutex_` 无嵌套环（写者 `mutex_` → 本锁，读者只取本锁）。要保住的不变量是
"**读侧不碰 session 表的 `mutex_`**"而不是"任何形式的锁"；
`std::atomic_load/atomic_store(shared_ptr*)` 这条替代路已在 C++20 弃用（C++26 移除），
不适合新代码。

仍然成立的部分：`broadcast` 的唯一调用方仍是 AudioNetworkDispatcher 的worker 线程，
而那是**发包时序敏感**的 pacing 线程；它的抖动会经对端 jitter 估计反馈回target。
`udp_server.h` 的注释已按这个口径更正（原文写的"非实时线程调用"是错的）。

## 12. Kotlin 容错优先于排障信号

`AquaRouteMode.fromCode` 等遇未知码回落 benign 默认；C 侧查询入口已加 magic 浅校验，
JNI 非法句柄传 null。接受理由：App 不因诊断抖动断连；野句柄在 C 侧拦，Kotlin 侧显示保守值。
重开条件：排障需要时把回落改成"未知"标签（加枚举值，C/Kotlin/诊断三处同步）。

## 13. 重连固定 3s 退避、无上限

`RECONNECT_DELAY_MS` 统一快/慢失败节奏，保证"已停止"可见；无指数退避、无次数上限。
接受理由：core 契约"终态即停"，重连是 UI 层行为；停止期可见优先于退避优雅性，用户断开即停。
重开条件：自动重连风暴实测（如 server 长时间不可达时的行为投诉）。

## 14. Opus 不做（局域网无意义）

已评估：Opus 省带宽，而本项目的瓶颈是抖动/断流不是带宽；最小 2.5–5ms 帧长加前瞻反而给极低延迟目标加负优化。
仅在"空口拥塞被实证为主因"或 WAN 成为真实场景时重开；届时按"边缘编解码、核心 PCM"方案做（JB 不动），
重采样许可是前置范围决策。

## 15. 服务端重传（ARQ）不做

NACK 打来回（约 2–5ms）在 JB 水位内技术上塞得进，内存也只要几十 KB，但治的是随机丢包，
而 WiFi 真实死因是拥塞（重传火上浇油），且广播 + 多 client 有 NACK 风暴风险。顺序是：
先看计数器确认真有随机丢包 → 先试第 16 条奇偶包 → 还不够且确认非拥塞 → 才轮到 ARQ。

## 16. 奇偶包冗余（XOR parity，待讨论）

4 包带 1 校验包思路：无往返、无风暴、恒定约 25% 开销，孤立丢包全恢复，比 ARQ 配广播。
未做：先确认丢包真实存在且是随机的（见第 15 条顺序），再定分组大小与开销比。

## 17. 保留项（非问题，防后人"顺手"删改）

- `PlaybackManager::restart()` 无生产调用者：测试覆盖的挂载点，删了省不下什么，留给将来 GUI 重连。
- `AudioRoute{Application, nullopt}` 构造即静默等价跟随系统：三处边界（C API / 双 CLI）均拒绝空 id，
  构造不出来；`follows_system()` 访问器语义不闭合但零调用，动它不如不动。
- S_FALSE 丢弃 `closest_match`（playback）与 capture 侧 `!= S_OK` 拒绝：差异是刻意的（播放端引擎转换
  不改变会话语义，采集端重采样违反格式不可变），不要"顺手统一"。
- 回调超额返回帧 → `InvalidArgument` → `Degraded`：播放窗口 pull 受 `output.size()/frame_bytes_`
  限死，构造上不可达；响亮失败好过静默 clamp。
- 跟随系统 + 无关设备到达不重开、默认已跟上不再切：`UnrelatedDeviceArrival…` /
  `DefaultFollowAndSetChangeDoNotDoubleSwitch` 锁定，轮询 2Hz 下的必要约束。

## 18. ~~`--rpc-ip` pin 具体地址时不校验"控制面可达族 ⊆ 数据面服务族"~~（已关闭：启动期拒绝 + 逐族 warn/debug）

原问题：`--rpc-ip ::1 --udp-ipv6 none` 会正常启动，但控制面只对 v6 可达、数据面只服务 v4 ⇒ 所有客户端
都在 Connect 期被拒（`FAILED_PRECONDITION`），服务端 100% 不可用。反向组合（`--rpc-ip 127.0.0.1` + 默认
两族）则是 v6 数据面 socket 绑上了却没有任何 v6 客户端能连上控制面，且一行告警都没有。根因是
`network_design.md` 曾称该关系"由构造成立"——那只在通配绑定时成立，pin 具体地址时可达族会收窄。

已实施：`runtime::control_plane_reachable_families()`（通配 = 两族，具体 = 该族）+ 
`runtime::check_control_plane_coverage()`，在 `ServerRuntime::start()` 里判两次：

- **bind 之前**用**请求的**服务族：`可达 ∩ 服务 == ∅` ⇒ 拒绝启动（不碰任何 socket，实测该组合此前能起来）；
- **bind 之后**用**实际**绑定结果（含降级）复核：有可达却未被服务的族 ⇒ warn；有被服务却不可达的族
  （绑上却没人连得上的空转 socket）⇒ debug。

校验落在 Core（server 只有 CLI 一个前端，但 Core 才是公共入口，不依赖 CLI 是否拦过）。
测试：`ServerRuntimeConfigTest.ControlPlaneReachableFamiliesFollowTheBindAddress` /
`ControlPlaneCoverageSeparatesUnservedFromIdle` / `RejectsStartWhenNoReachableFamilyIsServed`。

## 19. ~~收包健康告警是"两族合计"口径，单族静默不告警~~（已关闭：闸门改逐族）

原问题：`check_udp_receive_health` 的 `silent_ticks` 以两族合计的 `heartbeat_received` 是否冻结为闸门，
于是 v4 在滴答时"v6 收包路径已死"永远不告警；`server_diagnostics_snapshot.h` 里"逐族由
check_udp_receive_health 判定"的注释与实现不符，INV-6（诊断逐族并行）在**自动告警**这一层没兑现。

已实施：

- `UdpServer` 的 heartbeat 计数按族拆分（`heartbeat_received(family)` / `heartbeat_rejected(family)`；
  合计与分项在同一处一起加，恒满足 合计 == v4 + v6），诊断行在两族都服务时多渲染 `v4hb` / `v6hb`；
- `SessionManager::create_session(expected_family)` 记下 Connect 期观测到的 peer 族，并新增
  `pending_family_counts()`：**还没收到首包**的 session 也按期望族计入"有人在等"——这是旧口径完全
  看不见的那批人（控制面连上了、UDP 打不通）；
- `check_udp_receive_health` 改成逐族闸门（v4 / v6 / 族未定 三桶），告警消息点名族并带上
  `rx(v4)`/`rx(v6)` 与 `waiting(v4)`/`waiting(v6)`。

残余（已知且可接受）：peer 族解析失败的 session（fail-open 路径）只能归入"族未定"桶，它只在
**没有别的族在等**时单独告警——否则会与 v4/v6 的告警同拍刷屏（那两行已把等待数一并打印）。

## 20. `noexcept` 边界内仍可能抛异常（OOM ⇒ terminate 而非 BackendFailed）

`WasapiAudioPlayback::start()` / `WasapiAudioCapture::start()` 声明为 `noexcept`（`audio_playback.h`
的纯虚接口要求），但函数体内的 `std::make_shared<StreamStartState>()`、两个 manager 的
`CallbackBundle` 拷贝、`std::optional<std::string>` 拷贝都会分配。分配失败抛 `std::bad_alloc`
⇒ 直接 `std::terminate`。

同理，RT 回调签名是 `noexcept` 的 `MoveOnlyFunction`，日志后端在极端情况下抛异常也会打穿。

接受理由：这些是 OOM / 日志后端故障路径，发生时进程本来也活不下去；`noexcept` 是接口契约
（回调不得抛、析构不得抛），改成可抛会把异常传播义务推给每一个调用点，收益远小于复杂度。
重开条件：若要在嵌入式 / 内存受限环境跑，或要求"任何失败都以错误码收敛"。

## 21. AAudio 析构不等待"迟到 error callback 窗口"

`AAudioAudioPlayback::~AAudioAudioPlayback()` 只有 `stop()`，而 `stop()` 结束后成员（含
`retired_slot_`、`event_callback_`）立即析构，没有任何"等迟到回调窗口过去"的机制。设计文档
（`aaudio_backend_design.md` §"退役槽位"）的前提恰恰是"AAudio error callback 不与 close() 同步，
close 返回后仍可能有一次迟到投递"——该前提在**对象存活期内**由 `retired_slot_` 兑现，但析构
路径没有兑现。

暴露面（复核后修正）：不是"仅进程退出那一刻"。Android 侧每次 `connect()` 都先
`releaseClient()`（`nativeDestroy`）再建新句柄，`AquaClient.connect()` 每次 `nativeCreate`
都会新建 `ClientRuntime` → 新建 `PlaybackManager` → **新建 `AAudioAudioPlayback`**，自动重连
走同一路径 ⇒ 析构每个会话发生一次。

实际风险仍然低：NDK 文档明确 error callback **不会因为应用自己的 stop/close 而触发**，要命中
需要一个"close 恰好与真实设备断连竞态"的窄窗口。已复核并**排除**的一个误报：`stop()` 的早退
守卫 `!running_ && stream_ == nullptr` 是正确的——"半死"态（`report_fatal_once` 置
`running_=false` 但不 close）下 `stream_ != nullptr`，不会早退，不会泄漏流。

重开条件：实机抓到退出/重连时的崩溃或 ASan 报告。观察方式应为**触发自动重连**
（播放中断开服务端），而不是只测"连接→播放→退出"。

## 22. Android 前台服务在后台重连时会再次请求启动；且从不降级

- `connect()` 无条件回调 `onConnectRequested`（`AquaController.kt`），该回调里
  `ContextCompat.startForegroundService`。App 退到后台后自动重连会再次请求启动 FGS
  （`targetSdk = 37`，Android 12+ 后台启动 FGS 受限）。
  缓解：服务在 Activity `onCreate` 就已启动，通常命中"已有 FGS"豁免。**未实机证实**，
  需测：切后台 → 停服务端 → 观察是否 FC / 能否恢复。
- `mediaPlayback` FGS 只在 `AquaService.onDestroy` 里 `stopForeground`；会话停止
  （`isRunning=false`）时不降级、不 `stopSelf`，未连接时通知常驻。
- 与 §13（固定 3s 退避）是两件事：那条讲退避策略，这条讲 FGS 合法性 / 类型前提。

接受理由：先实机确认再动，避免为未证实的问题改代码。重开条件：出现 FC 或系统回收。

## 23. server 侧 `UdpTransport` 与其 `State` 存在 shared_ptr 环

`UdpServer::start()` 装的收包回调（`udp_server.cpp`）按值捕获 `shared_ptr<UdpTransport>`
（heartbeat ACK 必须从收到包的同一条 socket 回去），而该回调被存进**这条 transport 自己**的
`state->handler`（`udp_transport.cpp`），transport 又持有 `state_` ⇒ 闭环。

唯一断点是 `close_state()` 里的 `state->handler = {}`，而 `UdpTransport::stop()` 只把关闭任务
**post 到 strand**，`server_main.cpp` 每条关闭路径都是 `server->stop(); ioc.stop();` 连写 ⇒
post 的任务基本永不执行 ⇒ 环不自破，`stop()` 注释里"最终由 State 析构释放句柄"因此自相矛盾。

当前影响：进程即将退出，泄漏由 OS 回收 ⇒ 实际无害。客户端 `UdpClient` 不捕获 transport，**无此环**。
重开条件：出现 server 重启、或 `ServerRuntime` 被嵌进长寿进程。
注意：改法（回调改捕获 `weak_ptr`）会改变 ACK 回包路径（`send_to` 前需 lock，可能失败），
属关闭期语义改动，需独立评审。

## 24. `extend_rtp_sequence` 在"扩展序列仍在首个周期"时的保守误判

见 `network_frame.h` 中该函数的完整注释。要点：单凭 16 位 raw 无法区分"大幅前跳"与"倒退超半窗
的迟到包"（RFC 3550 附录 A 本身的歧义），`base < 0x10000` 时周期数信息不存在，实现选择**按前跳
处理**——把真正的迟到包误判成大 gap，代价只是诊断计数虚高一次；反向误判会丢真实音频，代价不对称。

现实可达性需要"扩展序列尚在首个 65536 周期内 + 收到倒退超 32768 个包的包"，局域网不可达。
已知代价：入会初期可能各出现一次虚假的 gap 计数（`udp_client` 与 `jitter_estimator` 各一对），
JB 按 sanity 拒绝陈旧包，放音不受影响。测试 `network_frame_test.cpp` 锁定该行为。

**不要"顺手修"**：任何修改都会在信息不足时选错方向。排障读数时对照本条。

## 25. ~~服务端每族一条共享发送队列~~（已关闭：per-destination lane）

**现状**：`UdpTransport` 的发送队列已从"每族一条"改为**每个目标 endpoint 一条 lane**
（`state->lanes`；`UDP_MAX_QUEUED_DATAGRAMS = 64` 是**每条 lane** 的上限）。外部发送线程走
SPSC 环、满则 drop-newest；strand 本地队列（heartbeat ACK 等）满则 drop-oldest。溢出只影响
该目标，不波及其它客户端；in-flight datagram 由完成回调独立持有，不会被溢出策略移除。

ACK 与音频也不再耦合：ACK 走 lane 的 strand-local 队列，不再被音频的 drop-newest 挤掉。
`lanes_mutex` 只在查找/建 lane/统计/关闭时短暂持有，发送泵与完成回调捕获 lane 的
`shared_ptr`，每包路径不取该锁。

**当前影响：无。** 重开条件：出现 `tx_dropped` / `heartbeat_ack_misses` 随客户端数上升
（届时先核对是不是单条 lane 的 64 格被打满，而不是回到旧共享队列模型）。

## 26. 默认打包时长不与采集周期对齐 ⇒ packetizer 残留 + 冲发不均匀

`resolve_effective_frame_count`（`server_runtime.cpp`）由打包时长派生 F，
**不参考采集周期**，而 F 必须在 `ServerRuntime` 的成员初始化列表里就确定（那时采集流
尚未打开）。WASAPI 共享引擎 loopback 固定 480 帧 = 10ms（`InitializeSharedAudioStream`
不接受 `LOOPBACK` flag，且被判非法的 flag 会黏在对象上，所以连试都不能试）。

reflect 把默认值改成产品默认（PCM 2 ms = 96 帧 / Opus 5 ms = 240 帧），两者都整除
48kHz 的 10ms 采集块（`480/96=5`、`480/240=2`），**48k 默认格式下残差为 0**；
旧 auto-F 在 stereo F32 上给 175 帧（`480/175=2.743`），残留均值 ≈87 帧 ≈ 1.82ms、
每次回调冲发 2~3 个包。非 48k 采样率（如 44.1k：441/88 = 5.011）仍有 1 帧级残差，
量级远小于旧值，由 pacing 吸收。

**为什么没有直接改**：
- 想让 F 整除采集周期，需要服务端在选 F 之前就知道采集周期。但 `AudioDeviceManager` 只暴露
  `default_format`，**没有周期查询**；而 loopback 的引擎周期在共享模式下必须 `Initialize`
  （即打开流）才能拿到——那是 F 定下来之后才发生的事。
- 另一侧（播放端 callback 尺寸 `cb`）属于**客户端**设备，服务端更无从得知，而
  `floor_latency(F) = (ceil(cb/F)+1)×F` 恰恰主要由 cb 决定。
- 实测两个候选方向相反：F=120 让冲发均匀（`480/120=4`）且把 floor 从 10.94ms 降到 10.0ms；
  F=160 也均匀但 floor 升到 13.3ms。**没有采集周期就选不出对的那个。**

结论：这是一个**需要更多信息的参数决策**，不是能靠改公式解决的 bug。CLI 已有
`--audio-packet-frames` 让高级用户按自己的设备指定；等有实测数据（各设备的采集周期 × 播放
cb）再把它变成一个正式的预设（"低延迟/均衡/吞吐"三档）才有意义。重开条件：拿到 ≥3 台设备的
采集周期与播放 cb 实测值。

## 27. 到达时间戳取自用户态而非内核（已量化：接受现状，不做早戳）

`udp_client.cpp` 的 arrival observer 用 `steady_clock::now()`，且是在
`async_receive_from` 的完成处理里、**strand 派发之后**才取。于是该 strand 上的任何调度抖动
都被直接注入 inter-arrival 统计 → 抬高 JitterEstimator 的尾部 → 播放策略抬 target →
稳态延迟上升。这是自伤式噪声。

**现状（2026-11-20 测量裁定）**：实机三相（干净 LAN / CPU 100% / 应力 + 0–50 ms 抖动）共
293 个 1s 窗，arrival_noise p99 ≈ 16–22 µs、全局 max ≈ 298 µs，**0/293 窗达到 0.5 ms 门控**；
queue_only（strand 排队段）p99 10–16 µs、独立非零分布。噪声比门控低 25–30×，所以：

- **早戳修法取消**：不为 µs 级收益重做 asio completion executor + transport strand 契约；
  `:200` 的 strand 内取戳保持为生产口径。
- **测量脚手架已从生产树移除**（早期 instrumented 路径不再编译/运行）。
- **没有内核时间戳**：Windows 的 `SIO_TIMESTAMPING` 未接，用户态最早点仍是 IOCP dequeue。
- **仿真 harness 保留参数化 arrival_noise 模型**（p50 ≈ 10 µs / p99 ≈ 16–22 µs / 保守
  max ≈ 298 µs，标定自上述实机数据），使仿真到达口径与生产 `:200` 戳一致，不漂移。

重开条件：真机实测发现 target 在空闲机器上仍明显高于几何地板（≈3 槽），或测量口径本身被
证明失真（例如生产改为多 io 线程 / completion 派发路径改变）。

## 28. ~~以"槽"计量、但所建模现象以时间计量的常量~~（已关闭：改为帧/时间常量）

**现状**：旧的槽常量（`DISPATCH_PACING_CATCHUP_DEPTH_SLOTS`、
`DEFAULT_AUDIO_QUEUE_CAPACITY_SLOTS`、`MIN_AUDIO_QUEUE_CAPACITY_SLOTS` 等）已随帧队列
路径删除。当前发送侧常量按帧或时间定义：

- `BLOCK_RING_CAPACITY_FRAMES = 9600`（帧；200 ms @48 kHz）；
- `ENCODED_FRAME_QUEUE_CAPACITY_SLOTS = 32`（预编码帧数；队列深度不引入稳态延迟，满队列丢最新帧）；
- `DISPATCH_MAX_CATCHUP_BURST = 5`（帧；晚醒超过它才 phase reset）；
- `DISPATCH_IDLE_SLEEP = 1 ms`、`CLOCK_MARKER_THROTTLE = 100 ms`。

JB 的容量/下限以毫秒配置，connect 时才按会话 F 换算成槽；`UDP_MAX_QUEUED_DATAGRAMS`
已改为每目标 lane（§25），不再有"每族 N 客户端摊薄"的槽口径问题。

重开条件：新增一个"约束时间现象"的常量却仍以槽为单位硬编码。

## 29. liveness 检测偏慢，且没有 transport 层快路径

控制面是自有 TCP 二进制协议（不是 gRPC）。当前检测窗口：

- **UDP association 未建立**（端口打错/防火墙）：handshake heartbeat 1s × 3 个周期
  ⇒ 约 3s 判死。
- **UDP 稳态路径死亡**：1s × 5 = 5s，再加 `SESSION_REAP_INTERVAL`（200ms）的扫描周期
  ⇒ 5.0~5.2s（client / server 两侧各按自己的门限）。
- **TCP 控制面死亡**：keepalive 周期 `interval + RPC`（1s + 最多 `CONTROL_IO_TIMEOUT`
  2s），连续 5 次失败 ⇒ 最坏 **5.0~15.0s**；若对端已 RST、请求立即失败，约 5s。
  `SessionGone`（服务端明确说会话不在）立即上报，不等 5 次。

没有任何 transport 层快路径：`ControlClient` 是同步 request/reply + 独立 keepalive 线程，
没有 socket error 回调 / TCP 状态订阅，所以拔网线或服务端被杀都只能等下一轮超时。
`HEARTBEAT_INTERVAL = 1000ms` 的"公网 NAT 30s+ 超时"理由对纯局域网仍偏保守（250ms 有
120× 余量），但调快只缩短检测、不改正确性。

未做原因：检测慢不是正确性问题；接快路径需要新的失败路径和故障注入测试。重开条件：
实测中"断开服务端 → 客户端仍播 5s 以上"被用户当成故障，或拔网线后控制面拖到 10s+。

## 30. 发送线程没有提优先级

`AudioNetworkDispatcher` 的 encode / send 两个 worker 与各 transport strand 全是默认优先级
（全仓无 `SetThreadPriority` / `SCHED_FIFO`）。在忙的宿主上这是 **pacing 抖动的最大来源**，
而 pacing 抖动会被对端测成 jitter → 抬 target。对一个以延迟为第一目标的产品这是最便宜的一笔，
但提优先级属于"用调度器配额换延迟"的取舍，且在桌面 OS 上可能被电源策略覆盖，收益需要实测。

重开条件：确认 pacing 抖动主要来自调度（而不是测量/网络）后，再评估提优先级的边际收益。

## 31. Android 电池优化白名单：保持现状（明确不上架 Google Play）

`AndroidManifest.xml:8` 声明了 `REQUEST_IGNORE_BATTERY_OPTIMIZATIONS`，`SettingsScreen.kt:262-280`
用 `ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS` + `package:` URI **直接弹系统授权框**。
这套组合在 Google Play 属**受限用法**（需在 Play Console 申报豁免理由，只有"核心功能受电池优化
影响"才批）。

**决定：保持现状。** 产品侧明确**不上架 Google Play**（自用 / 局域网分发）⇒ 该政策不适用；
现在改掉只会白白牺牲 UX（一眼可见的"忽略电池优化"开关变成让用户去系统长列表里自己找本应用）。

若将来上架，二选一：
- 换成 `ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS` 并**删掉该权限**（UX 变差）；
- 或在 Play Console 走豁免申报（可能被拒，届时仍要回退前者）。

重开条件：决定上架 Google Play，或改用 App Bundle 分发。

## 32. Android 侧不做单元测试（JB 数值仍在演进期）

`app/src/test` 与 `app/src/androidTest` 目录**不存在**，而 `app/build.gradle.kts:107-112` 的
`testImplementation(libs.junit)` / `androidTestImplementation(...)` / `testInstrumentationRunner`
**都已声明** —— 是挂着没用的配置。

**决定：不做。** 理由：JB 的预设阶梯与各级常量**仍处于调参期**（2026-10 还在改 stall cap /
decay / 掩盖上限），此时把数值锁进单测，每调一次参都要同步改测试，净收益为负。

**已知代价（要承认，别当它不存在）**：

- **预设阶梯（11 档 × 5 条单调轴）目前没有任何机器守护。** 此前唯一的校验脚本
  `temp/check_preset_ladder.py` 已不在工作副本里（只在 `MEMORY.md` 与旧报告中被提及）⇒
  现在改预设不会被任何东西拦住。2026-10 出现过一次真实事故形状：core 的 `stallPeakCapSlots`
  8→12 会让"跟随 core"的 LAN 档**反超**显式写 10 的 WIFI 档，靠人工比对才发现。
- 同理，"容量 ↔ minTarget 的 1:2 绑定"也没有守护；`jbCapacity` 的**哨兵值 0**
  （= 跟随 core 默认 30 槽）曾被裸 `0` 直接比对、悄悄覆写成 4 槽（2026-10 已修）——
  这类 Bug 正是单测最擅长抓的。

重开条件：调参期结束（预设数值稳定一个发布周期），或再次出现"靠人工比对才发现"的阶梯事故。
届时的正确做法是**先把阶梯约束与 1:2 绑定抽成不依赖 Compose 的纯函数，再对纯函数写 JVM 单测**；
不要直接测 `AquaController`（34 个 `mutableStateOf`、依赖主线程与 Compose 快照，代价高得多）。
## 33. Android release 的宽签名上限：VerifyError（已修，沉淀为规则）

v0.4.0 开发期踩到一次：release 包**点"连接"就闪退**（退出码 `0x80000003`），
原文 `Verifier rejected class bc: mc bc.b() failed to verify: expected 16
argument registers, method signature has 17 or more`。用
`app/build/outputs/mapping/release/mapping.txt` 反混淆：`bc` = `AquaClient`、
`mc` = `AquaDiagnostics`。

**真正的病灶与连接逻辑无关**：`AquaDiagnostics` 当时是 **166 字段的 `data class`**，
Kotlin 生成的 `copy$default(...)` 有 160+ 个参数；`Long`/`Double` 在 DEX 里各占
**2 个寄存器槽**，总宽 270+，DEX/ART 表示不了 ⇒ 该类首次被加载/验证就失败。
先加的 `-keep` 只挡住了 R8 合并，所以崩溃点从"点连接"前移成"启动即崩"
—— 这是"挡板 ≠ 修复"的典型信号。

**修复**：`AquaDiagnostics` 改为 `LongArray` 存储 + 单参数构造 + 166 个只读 getter
（索引序 = `build_diagnostics()` 写入序，逐项对齐），并补 `@Immutable`
（Compose 的稳定性推导不认识数组，不声明会让所有接收它的 composable 失去跳过能力）。
keep 规则随之只剩 `AquaNative`（JNI 动态注册按类全名查找）与 `AquaClient`
（挡住 R8 垂直合并这条历史路径）。

**规则（下次别再交学费）**：

1. **不要把大结构体摊成构造参数**。字段超 ~40 个就改数组/分组持有；`data class`
   的 `copy$default` 会再叠一层 mask/marker，比构造函数更宽。
2. **按"寄存器槽"估算**，不按字段数：`Long`/`Double` = 2 槽，其余引用/标量 = 1 槽。
3. **`-keep` 只是挡板**：它改变的是 R8 的合并/内联决策。如果崩溃点只是"前移"，
   说明类的形状本身有问题。
4. **release 必须真机点一次"连接"**：`VerifyError` 发生在**首次加载该类**时，
   能启动到主页不代表没事（`AquaClient` 只在连接路径上构造）。
5. 排查顺序：`adb logcat -d -b crash` → 找 `VerifyError` 的类名 → `mapping.txt`
   反混淆 → 数该类的构造/`copy$default` 宽度。

这是**形态问题**，不是待办：不再有对应代码改动。若再次出现 `VerifyError`，按第 5 条走。

## 34. 切换输出设备后 lead 冲高，靠速率环缓降（约 15–25 秒）

**现象。** 运行中切换系统默认输出设备后，`lp50` 在切换那一拍冲高 21–37 槽（76–135 ms），
随后以约 0.5%/s 线性回落，15–25 秒回到稳态。实测 `client-1111-200315-devswitch5`：

```text
play 正常推进 338–342 槽/s；切换那秒少推进 19–23 槽（见下）
20:04:07 → 08   lp50 19 → 40    miss 2 → 7
20:04:37 → 38   lp50 24 → 50    miss 7 → 8
20:05:02 → 03   lp50 25 → 62
```

**机制。** 设备 close/open 的空档使播放头少推进约 70–85 ms，这部分音频堆在 store 里成为积压。
积压只能经速率环吐出，而速率环上限是 ±1%（约每秒 1–2 槽）；越接近 target 授权越小，
所以尾段更慢。`miss` / `fwd` / `sil` 全程基本不变 ⇒ 没有丢音、没有跳帧。

**为什么不是缺陷。** 丢掉的只是"设备重开的那 70–85 ms"，播放位置没有被跳过，音频也没有被丢；
代价是切换之后端到端延迟短暂变大（最多 +135 ms，20 秒内自行恢复）。真实用户的操作频率下
（插拔耳机、改默认输出）这是可接受的；如果它变成不可接受，见下。

**两个候选修法与代价**（都需新增策略旋钮，本轮不做）：

| 修法 | 代价 |
| --- | --- |
| 重开成功后直接重锚，跳过积压 | 一次硬切，约 70–85 ms 音频被丢；延迟立刻回到 target |
| 重开后临时放大速率环（例如 5% 持续 2 秒） | 音高短线漂移约 0.85 半音，音乐可闻、语音不明显 |

**触发条件**：只有当"切换设备后延迟必须不变"成为明确需求时才动这两条。
在此之前，本项按已知行为记录，不作为缺陷跟踪。

## 35. 切歌锁相杂音：3:1 late:accepted 盲区 + no_content 落点压制（P0.6c 已修；u64 生产路径已由 P1.1b/P1.2 接管）

**现象（p10a e2e，2026-11-16，有线 PCM 2ms）。** 一次普通切歌瞬间形成持续杂音，
`conceal_loss` 以 ≈360 槽/s 线性涨到 17466（≈45s），`lead=0` 全程；用户不动它，
约 45s 后一次 `late_burst` 后退重锚自愈。极难触发（此前仅见过一次）。

**机制（日志+代码双重测量，两个叠加缺陷）。** 切歌的源跳变（~4–5 槽）+ 一次
16–24ms 到达 stall + transit 台阶 + 薄 T（12ms），把播放头送到领先到达流 ~3 槽。
WASAPI 回调量化消费（每 ~8ms 跳 4 槽）× 平滑 2ms 到达 ⇒ 每周期 4 包落在
P−3…P → **3 Late + 1 Accepted**，播放头消费 3 fill + 1 real 前进 4、流也前进 4，
偏移守恒（`play−frontier` 在 −1…+3 振荡，是快照别名）。于是：

1. **盲区（~30s）**：P0.6b 的 signed deficit = Late − 3×Accepted = 360 − 3×140 ≈ **−60/s**，
   恒 0，检测器静默；旧 consecutive-Late 也被 140/s 的 Accepted 不断清零。
2. **压制区（~15s）**：transit 继续爬 → 偏移漂出 3:1 → acc 跌破 120/s → deficit 转正、
   以 ~4 次/s 投递后退请求；但 `apply_pending_reanchor` 的 `first_available` clamp 在
   **lead=0（store 后方无存货）** 时把落点 `seen−T` 抬到 ≥playhead → `target>=playhead`
   闸门压制，实测 `reanchor_suppressed` 15s 内 0→42。直到某一拍 store 全空
   （`first_available=nullopt`）才放行 → 后退 12 槽痊愈。

**口径教训。** diag 的 `T/D/R` 渲染中 D 是每拍（~1.24s）增量、R 才是速率；
对账混用 D/R 会算出假的 acc（曾误得 acc=50/s、deficit +300/s）。store 的
Accepted/Late 计数（`af_R − late_R`）才是检测器实际看到的量。

**修复（P0.6c `3052618` + Step A 收尾修正，单独提交）。**
- 治盲区（**双信号**，谁先满足谁触发，不固定归因）：
  - `Accepted −3` 衰减只在 `lead>=target`（健康）时生效；starving 态不衰减 → deficit 按
    late 率累积。
  - 300ms 滑动窗 `late/(late+accepted)>0.5` + `lead<target` + **窗内 loss 掩盖增量** → 后退。
    窗内累积 ≥50 样本即评估，不必等满 300ms。
  - 谁先到取决于几何：**持续 3:1@500pps → fraction 先**（50 样本=100ms < deficit 50 late=133ms，
    单测 A 实测 `fraction=1/deficit=0`）；**短暂 stall burst → deficit 先**（300ms 窗被健康
    Accepted 稀释到 <50%，deficit 数 50 late 不受窗稀释）。p06c e2e（fill 守卫修复前）两次
    自愈都是 deficit（`reanc_src=2/0/0`）；fill 修好后以 `reanc_src` 实测为准。
- 治压制区：`no_content`（lead==0/prefill）时跳过 `first_available` clamp，允许落在
  `seen−T` 空洞（到达流在 seen 持续，T ms 内接上真实内容）；保留 `target<playhead`，
  经典有货路径不动。
- 诊断：触发源计数 deficit/consecutive/fraction（`reanc_src`）+ 压制原因 cooldown/gate
  （`supp`），进 po{} 快照。
- **Step A 修正**：① `fill_growing` 原 base 陈旧（连续流里窗不清空 → base 停在启动值），
  改为 ring 存每样本 `conceal_loss_slots_` 快照、`fill_growing=当前−窗内最老`（真窗内增量）；
  计数用 `conceal_loss_slots_`（PCM=fill / Opus=PLC 都覆盖）而非 `fill_slots_`（Opus 恒 0）。
  ② 测试 A 补 source 断言（不写死 deficit）；新增强制 fraction 用例（200pps、55% late、
  lead<target、窗内掩盖增长 → fraction 250ms 先于 deficit 454ms，断言 fraction>0/deficit==0）。
- 验证：A/A2 红→绿、B/C 绿、6 边界 + SwitchStallStuck 全绿；全量 ctest 721/721（0 disabled）。
  带 trace 重跑三阶段：两次真实切歌 stall→自愈 **128ms / 153ms**（原 45s），`supp=0/0`，
  高速切歌段 conceal_loss 小步递增无持续 fill。

**证据边界（别说过头）。** 3:1 锁相的确定性证据是**单测 A**（fill 修后 fraction 触发）；
p06c e2e 两次事件是 **stall+deficit**，**3:1 未在实机复现**（罕见，需 stall+跳变+薄 T 精确配合）。
e2e 证明的是"压制区已治 + 真实切歌快自愈 + 无 latch"，不是"3:1 实机验证"。
Step A 后短 e2e（p06c2，75 次慢+快切歌）：全部源跳变吸收，**0 重锚 / 0 误触发 / supp 0/0 /
closs 44**——本轮调度干净无 stall，检测器未上场，fraction 实机翻转待有 stall 的 run（单测已证）。

**残留取舍（已随 P1.1a/P1.1b/P1.2 收口）。**
- **u64 生产路径已不依赖 P0.6b/c 检测器**：采样级播放头 + Recover 状态机（hold/ratchet/
  DropToTarget/Resync）+ PI/FF 速率环已接管恢复；push-strand 的 deficit/fraction 投递只保留在
  **u16 legacy 冻结路径**，`po.reanc_src` / `po.supp` 也只有 u16 侧对账值。u64 的恢复计数看
  `drop` / `drop_fr` / `resync`。
- **`no_content` 豁免偏宽（仅 u16 legacy）**：`lead==0 || !started_` 在健康薄 buffer 的瞬时 dip
  也成立；C 测试（20% late）与 e2e 均未误触发，但"瞬时 lead0 + 一次真实 late burst"理论上仍可
  触发后退。u64 由正式状态区分"卡死空 buffer"与"瞬时 dip"。
- P2 控制/播放已收口，但**产品 miss 预算仍 OPEN**（见文首状态）；本条不再作为该缺口的跟踪项。
- 重开条件：u16 legacy 路径出现双信号仍漏判的新几何；或 u64 状态机复现同类锁相杂音。
