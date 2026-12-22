# Aqua 架构决策

本文记录 **已经冻结、且仍在指导当前代码**的架构决策，以及被否决/延后的替代方案。它回答“为什么是这样”，不记录开发过程、评审轮次或阶段编号。行为以代码为准；
如果代码已经改变，先改代码或先改决策，不允许两边长期并存。

## 1. 播放只有一条应用层缓冲路径

**决策**：客户端只有一个应用层持时窗口：`PacketStore` + `PlayoutController`。没有第二个 playback
RingBuffer，没有第二套水位/目标控制器，也没有“JitterBuffer 与播放窗口并存”的双水位模型。

**为什么**：两个缓冲就会有两个水位、两套目标、两套丢帧判断，任何抖动都要经过两次解释；实测中双水位会互相掩盖对方的欠载/积压信号。单一窗口让“持着多少、
播放头在哪、下一步补偿什么”只有一个答案。

**当前落点**：`aqua_core/include/aqua/audio/playback/playout/packet_store.h`、
`audio/playback/playout/playout_controller.{h,cpp}`、`playout_store_stage.{h,cpp}`。

**不要重新引入**：独立 playback ring、第二套 FILL/DROP 水位带状态机、按模块各自维护的播放头。“FILL/DROP”现在只是掩盖/跳过的动作，不是第二套控制律。

## 2. 一个会话一套几何、一个块环；多流只在 codec/ptime 上分叉

**决策**：会话只有一套 PCM 格式（采样率/声道/位深）、一个 `effective_format_`、一个 `AudioBlockRing`。每个客户端流可以有自己的
codec、打包时长和 Opus 码率，但采样率/声道/位深必须与会话一致；不同意就在握手期拒绝，不做重协商。

**为什么**：采集端只有一条连续 PCM 帧流；把已切好的包按客户端重新分帧，需要在 packetizer 层再做一次 per-client 重打包，复杂度和
RT 风险都不值得。共享块环 + 每流 `StreamPacketizer` 让“一个采集源服务多种 codec/ptime”成立，同时保持 “一帧 PCM 不被二次切分”的边界。

**当前落点**：`runtime/server_runtime.cpp`（一个 `effective_format_`、一个
`block_ring_`）、`audio/buffer/audio_block_ring.h`、
`audio/buffer/stream_packetizer.h`、`net/control/stream_table.{h,cpp}`。

**不要重新引入**：按采样率分族的第二套缓冲/第二套 packetizer 生产者； “每个客户端任意几何”的协商；对已切帧的二次重打包。

## 3. 三层单位与 u64 精确控制态

**决策**：

- 媒体/控制精确量用 **帧**（u64）：playhead、frontier、target、lead、reserve、漂移地板。
- 策略时间常数用 **毫秒**（double）：评估周期、快攻/快降速率、headroom、stall 帽、 PLC 上限、clean 窗。
- 存储/窗口索引用 **槽**（u32）：容量、PacketStore 索引、槽位游标。
- u64 控制态以 `current_target_frames_` 为唯一真相，槽值 `ceil(frames/F)` 只是派生给读路径/诊断的视图；毫秒只作为策略输入，不保存为控制状态。

**为什么**：帧是整数、可精确累加；毫秒会随 ptime 改变含义；槽是窗口的物理单位，但不能跨 ptime 当策略量。三者混用会产生“2ms
下对、5ms 下错”的静默漂移。 u16 旧路径逐位冻结，是为了防止重构意外改变旧行为，不是产品分支。

**当前落点**：`audio/playback/playout/playout_controller.h`（`current_target_frames_`、
`target_slots()` 派生）、`audio/playback/playout/playout_policy.h`、
`aqua/config/playout_config.h`。

**不要重新引入**：把毫秒存成控制状态；把槽当成跨 ptime 的策略输入；在 u64 路径上恢复 u16 的纯 P/2 票/6 票逻辑。

## 4. 媒体身份 = 时间戳/帧；wire seq 只做排序

**决策**：客户端帧身份来自重组后的媒体 timestamp 除以 F（以本流首帧为基准，保留亚槽余数），不依赖 wire sequence。wire seq
只做排序、丢包/乱序检测，每个内容 datagram 严格 +1；同一帧的各分片共享 timestamp。时钟 marker（PT=98，零负载）
只注解“源时钟走到这里、此处无内容”，不占内容 seq、不进 PacketStore、不喂内容缺口。

**为什么**：sequence 会在丢包/乱序/分片时产生误导；timestamp 才是媒体内容的时间坐标。把 M 位或 marker
当带外信令会让“源断档”与“网络丢失”两类失败混在一起。

**当前落点**：`net/udp/network_frame.h`、`net/udp/frame_assembler.{h,cpp}`、
`client_runtime_setup.cpp` 的 arrival/marker tap、`jitter_estimator.{h,cpp}`。

**不要重新引入**：用 seq 做帧身份；用 M 位做断流/静默信令；把 marker 计入内容缺口或播放窗口。

## 5. 目标与速率分离；loss 不驱动 target

**决策**：三层动作分开，互不替代：

1. **目标 T**（慢变设定值）：每 5s 评估一次，由 tail/stall + block + packet 决定，钳在地板与 T_max 之间。
2. **速率环**（连续执行器）：u64 生产路径为 PI + 漂移前馈，连续权限 ±300ppm；u16 冻结路径仍为 ±1% 纯
   P。它吸收播放时钟与媒体时钟的缓慢漂移，不修缺口/丢包。
3. **掩盖/重锚/DropToTarget**（兜底）：缺失交给 PLC/fill，迟到/越窗交给重锚或 DropToTarget。

**loss 绝不驱动 T 上涨**。`loss_events` 只用于 clean 窗判断（无新 loss_gap），不作为快攻输入。

**为什么**：历史失败链是“乱序被记成丢包 → loss 快攻抬 T → T 顶到窗口边缘 → 播放头冻结 → 越窗自激”。删掉 loss 快攻后，T
的上涨只由“实测抖动 + 地板/block gap”驱动；loss 只影响“是否允许下降”，不再制造延迟棘轮。

**当前落点**：`playout_target.cpp` 的 `update_target()`、
`playout_policy.h` 的 `max_rise_rate_ms_per_s` / `max_fall_step_ms` /
`target_reserve_decay_ms`、`rate_actuator.{h,cpp}`。

**不要重新引入**：`loss → T+1` 快攻；把“丢失的包”当成可以通过抬 T 追回来的东西；把速率环用于补缺口。

## 6. T_max = capacity − headroom，target 不贴窗口边缘

**决策**：u64 路径的 target 上界是
`T_max_slots = capacity_slots − ceil(20ms / packet_ms)`，对应
`T_max_ms = T_max_slots × packet_ms`；20ms 是 **时间量**，按 ptime 折槽，因此各 ptime 的前向余量恒约 20ms。u16 冻结路径保持
`capacity_slots − 2`。地板（几何/漂移）在超过 T_max 时先钳到 T_max，不能让 clamp 反转。

**为什么**：target 顶到 capacity 时 lead 贴着窗口边缘，迟到包直接变成 OutOfWindow，触发重锚/越窗自激；上 1/3
必须留给抖动吸收。headroom 用毫秒而不是固定槽数，是因为同一个“10 槽”在 2ms 与 5ms 下差 2.5 倍。

**当前落点**：`playout_policy.h` `target_headroom_ms`、
`playout_controller.h` `max_target_slots()` / `target_headroom_slots()`、
`playout_target.cpp` 的漂移地板钳制。

**不要重新引入**：固定槽数的 headroom（例如“10 槽 = 20ms”只对 2ms 成立）；让 target 顶到 capacity；把 T_max 当产品常数而不是安全帽。

## 7. 前向重锚与高水位判据

**决策**：窗口锁死时用 **前向重锚**逃生：谓词为 frontier 为空且到达前沿超过窗口，落点取 `max(H, A_frames) − T_frames`
，前跳分支绕过 H clamp，重锚后按当前动态 T 重新 prefill（`started_=false`）。高水位判据用 `bl_ewma + max(10ms, gap_p99)`
，连续两拍才 DropToTarget，避免干净段因采集突发误触发。

**为什么**：当 `A−H > cap` 时，H 冻结、A 继续前进，任何“向后重锚”都落在窗口外；只有向 A 方向前跳才能恢复。高水位用瞬时 BL
会被采集块的成串到达误触发，改用 EWMA 后干净段不再误 drop。

**当前落点**：`playout_controller.{h,cpp}` 的 `ForwardReanchor` /
`drop_beat` / `high_water` 分支；诊断键 `freanc` / `drop_r`。

**不要重新引入**：只改 T 上限来“避免”锁死（那只会推迟）；在 H 冻结时向后重锚；用瞬时 BL 做高水位。

## 8. 有界队列与显式丢包策略

**决策**：所有跨线程/跨模块缓冲都是固定容量 + 明确溢出策略；没有无界队列，也没有 “满了就阻塞 RT 线程”。

- 块环：9600 帧，写满覆盖最旧；落后读者重对齐。
- 编码帧队列：每流 32 槽，满丢最新帧。
- 每目标发送 lane：64 datagram；外部生产者 drop-newest，strand 本地 drop-oldest。
- 发送追赶：一次唤醒最多 5 帧；超过则钉回相位。
- 乱序回填 pending：固定 32；满时强制提交最旧一条。
- 控制面 body：4 KiB；流表：最多 8 条流。

**为什么**：队列深度不是稳定性；把缓冲当“等更多数据”的手段就是往端到端延迟上加时间。固定容量 + 明确丢包策略让“满了会怎样”可预测、可诊断。

**当前落点**：`runtime_config.h`、`audio/buffer/audio_block_ring.h`、
`audio/buffer/encoded_frame_queue.h`、`net/udp/udp_transport.h`、
`net/control/control_protocol.h`。

**不要重新引入**：无界队列；RT 线程阻塞等待；用“加大队列”解决欠载；把队列深度当延迟预算。

## 9. 源断档用时间线跳变表达，不合成样本

**决策**：采集后端只交付真实样本 + 时间线元数据（device position / QPC）；源丢内容（切歌缺口、停采）由 `CaptureTimeline`
以帧为单位报告给块环，媒体时钟向前跳，不写假样本。dispatcher 用节流后的零负载 marker 注解静默期“源时钟走到这里、此处无内容”。

**为什么**：合成静音有三个问题：慢设备会周期性插入静音；服务端补的静音到达时客户端已经
conceal，形成双补偿；合成静音抹掉“源停顿”与“网络丢包”的区别。当前做法让两类失败在客户端可区分，也让“采集侧 54% / 网络侧
46%”的分账成立。

**当前落点**：`audio/capture/capture_timeline.h`、`audio/buffer/audio_block_ring.h`
的 `skip()`、`server_runtime_capture.cpp` 的 `on_capture_block()`、`network_frame.h` 的 PT=98。

**不要重新引入**：用静音样本代替时间线跳变；在服务端补样本；让 marker 不占时钟注解语义。

## 10. 不做隐式格式转换；shared mode；设备事件驱动切换

**决策**：

- 服务端会话格式是契约；客户端后端不支持就拒绝启动，不偷偷转换。
- Linux/PipeWire 采集与 WASAPI 对齐：默认格式取设备节点 `SPA_PARAM_EnumFormat` 默认值（不是固定 F32/2ch/48k），
  采集严格校验请求格式并在不支持时返回 `FormatUnsupported`，设置 `stream.dont-remix=true`；播放按会话格式打开，
  由 PipeWire graph 做必要转换；`--request-audio-*` 仅作显式会话格式覆盖。
- Opus 会话保持原生采集：原生编码非 s16/f32 时，采集线程先位深归一化到 F32，再按需经服务端 SRC 到 48k；
  PCM 会话不做任何格式/采样率转换。
- 不做 WASAPI Exclusive / Android Exclusive；两端都走 shared/non-exclusive 低延迟路径。
- 设备故障只由 `DeviceDisconnected` 与设备集合/默认设备变化触发；禁止用静音、低能量、“长时间无音频”推断设备坏了。
- 切换事务遵守四条不变量：会话存活、格式不可变、端点可替换、时间线连续。
- capture 的 pinned 源丢失是严格 Fatal（不静默换源）；playback 侧才允许候选链降级。

**为什么**：隐式转换会把配置错误伪装成合法音频；独占模式与“稳定系统音频播放” 目标冲突；用静音推断设备故障会在 loopback
合法静默时误杀会话。四条不变量保证切换不会变成“会话重建”。PCM 采集原生格式可把转换限制在客户端一侧（最多一次）；Opus
因编码器输入只接受 s16/f32 且固定 48k，允许采集线程做位深归一化 + 服务端 SRC。

**当前落点**：`audio/playback/playback_config.h`、
`audio/capture/capture_config.h`、`audio/devices/route_policy.h`、
`audio/playback/playback_manager.{h,cpp}`、`audio/capture/capture_manager.cpp`、
`audio/devices/pipewire/`、`audio/capture/pipewire/pipewire_audio_capture.cpp`、
`audio/format/pcm_format_converter.{h,cpp}`、`runtime/server_runtime.cpp`。

**不要重新引入**：会话格式热切换；用静音/能量推断设备故障；切换时重置 seq/ 时间线；playback 失败直接 Fatal（候选链应先降级）。

## 11. 控制面自有 TCP v1；无 TCP 媒体

**决策**：控制面是自有二进制 TCP 协议，当前 v1；音频恒走 UDP。没有 gRPC/protobuf，没有 TCP 媒体通道，也没有
`capture_block_frames` 字段。

**为什么**：控制面只有三个请求/响应，gRPC 的构建重量与 Android 交叉编译成本不值得；TCP 媒体会把丢包/重传语义带进实时音频；
`capture_block_frames` 需要协议版本升级，而当前客户端用本地观测的到达 P99 已经能工作。

**当前落点**：`net/control/control_protocol.{h,cpp}`（magic/version/消息类型/ 固定字段）、`net/udp/network_frame.h`（音频
wire）。

**不要重新引入**：gRPC/protobuf；TCP 媒体；把“采集块帧数”写成已上线字段；复用已退休的消息类型编号。

## 12. core 不做重连、重会话、格式热切换

**决策**：`ClientRuntime` / `ServerRuntime` 是一次性对象；`Stopped` 后不能再次
`start()`。会话内不做重连、不做重新会话、不做格式热切换。真实重发起 = 新建 runtime = 新会话；这属于 App/GUI 层的会话编排，不属于
core。

**为什么**：跨格式/重启恢复会把“对象生命周期”与“会话生命周期”绑在一起，产生大量旧状态/旧回调/旧窗口的清理路径；新建对象让状态天然全新。core
内保留的 resync 路径只用于合成回归/身份变化，生产没有触发器。

**当前落点**：`runtime/client_runtime.h` 的生命周期注释、
`client_runtime_control.cpp` 的 resync/PushGate、`server_runtime.cpp` 的一次性启动。

**不要重新引入**：core 内自动重连；`Stopped` 后复用 runtime；会话内格式热切换；把 resync 当生产恢复主路径。

## 13. 不做 FEC/NACK/ARQ/自适应码率；conceal ≠ 恢复

**决策**：当前生产 codec 不做 FEC（Opus LBRR）、NACK/RTX、ARQ、奇偶冗余；不做动态码率切换。丢失/越窗的音频只能被掩盖或静音，不会“追回来”。

**为什么**：局域网/Wi-Fi 的主要死因是抖动/断流，不是随机丢包；广播 + 多 client 的 NACK 风暴风险高；Opus FEC
会增加延迟/复杂度；自适应码率与“用户选 PCM/Opus”的产品模型冲突。掩盖让听感连续，但不产生原始样本。

**当前落点**：`media_codec.cpp`（DTX=0、INBAND_FEC=0）、`playout_policy.h`
（PLC/fill 上限）、`known_issues.md` 的 miss 分账。

**不要重新引入**：把 conceal 写成 recovered audio；在没有实测随机丢包证据时上 FEC/ARQ；把“更大的缓冲”当采集断档的修复。

## 14. C API 只服务 Android；桌面直链 core

**决策**：`aqua_capi` 是 Android/JNI 的 ABI 边界（client 播放侧，opaque handle + 纯 C 类型 + 内部监督线程），不是通用接入层。桌面
CLI/GUI 直接链接
`aqua_client_core` / `aqua_server_core`，用 C++ 头调用 runtime。

**为什么**：同语言同工具链下 C ABI 只有成本没有收益；GUI 需要完整 API 面（设备枚举、server 侧、诊断快照原样），补全 C API 等于把
core 公共头再翻译一遍，还会把猜测冻进 ABI。非 C++ 接入者真实出现时，再按当时的实际 surface 扩展。

**当前落点**：`aqua_core/include/aqua/c_api/aqua_capi.h`、
`src/c_api/aqua_capi.cpp`、`src/c_api/aqua_capi_config.h`、
`src/c_api/android/jni/aqua_jni.cpp`。

**ABI 代际策略（v1，硬切）**：C API 只有 Android 一个调用方，`libaqua.so` 始终随 APK 一起重建，因此不保留旧结构体或旧入口。当前只有一个
`aqua_client_config_t`
（`struct_size` 必须等于本库 sizeof）+ 一个 `aqua_client_create()`；诊断只保留 5 组有真实来源的快照。`struct_size` 不匹配 =
构建产物错配，直接拒绝。数值的 finite/range 仍由 Core 的 `validate_client_*` 在 `start()` 前统一拒绝，不在 C 边界复制第二套规则。

**不要重新引入**：把 C API 当通用 SDK；为 GUI 预造 C 镜像；在 C API 里新增 server 侧能力而不走独立设计；恢复旧结构体、
`present` 位图或旧 `.so` 回退；恢复无来源的诊断字段；在 C API 复制客户端数值校验。

## 15. 控制线程拥有设备事务；RT 线程无锁/无分配/无日志

**决策**：设备切换事务、错误恢复、resync 编排跑在控制线程；网络 io 线程只做收发与 strand 内状态；音频 RT
线程只做有界工作（拷贝、时间线推进、原子计数、一次唤醒），不打包、不编码、不碰网络、不加锁、不分配、不打无门控日志。

**为什么**：设备事务可能阻塞数百毫秒到数秒；把它放在 ioc 上会直接停掉 UDP 心跳/ 发送泵。RT
线程上的锁/分配/同步日志会造成音频欠载，测量装置会污染测量对象。

**当前落点**：`runtime/client_runtime_control.cpp` 的 `poll_control()`、
`audio/playback/playback_manager.cpp` 的 tick 驱动、`runtime/server_runtime_switching.cpp`
的采集 RT 路径、`runtime/audio_network_dispatcher.cpp` 的两条 worker。

**不要重新引入**：在 ioc/RT 上做设备重启或同步重试；在 RT 上打无门控日志；把“控制面日志”挂到 RT 宏下。

## 16. 控制面请求/响应；存活分层

**决策**：一条 TCP 连接承载一个客户端；请求/响应严格交替，不支持服务端主动推送。控制面应用层 Keepalive（TCP）负责
session/控制面存活；UDP heartbeat 负责 association 建立与 NAT/endpoint 续命；两者独立计数、独立判死。

**为什么**：控制面只有三个请求/响应，消息 id / 推送会引入不必要的状态机；把 UDP heartbeat 混进 `last_seen` 会让 NAT 保活与
session 存活互相污染。

**当前落点**：`net/control/control_protocol.h`、`control_client.{h,cpp}`、
`control_server.cpp`、`net/udp/udp_client.cpp`（握手/稳态两段 heartbeat）、
`network_config.h` 的 session/heartbeat 常量。

**不要重新引入**：服务端主动推送；把 heartbeat 当控制面 Keepalive；用一条 “总超时”同时判两层存活。

## 17. UDP 逐族 socket/健康；v6_only

**决策**：数据面按 IPv4/IPv6 各一条 socket，共用同一端口；v6 socket 保持 v6_only，`::ffff:` 永不进入系统。诊断、绑定、统计、收包健康都逐族；合计只是
渲染/C API 的便捷视图。

**为什么**：双栈下“合计正常”会掩盖单族死亡；v4-mapped 地址会让 socket 族与地址语义不一致。逐族是 INV 级的结构约束，不是可选优化。

**当前落点**：`net/udp/udp_server.{h,cpp}`、`udp_transport.{h,cpp}`、
`server_diagnostics_snapshot.h` 的 `PerFamilyTransport`、
`server_runtime_reap.cpp` 的 `check_udp_receive_health()`。

**不要重新引入**：单 socket 双栈混跑；把 v4-mapped 当地址归一化；只报合计心跳。

## 18. 测试钩子与生产路径隔离

**决策**：`--test-drop-audio-percent`、`--test-force-target-slots`、仿真 harness、 u16 冻结分支都是
test-only/冻结路径；不得成为生产默认，也不得作为产品行为宣传。测试钩子只改被声明的目标（例如只改 T 设定值，不动播放头/窗口/掩盖）。

**为什么**：测试钩子如果进入产品路径，会静默关掉保护机制或制造不存在的故障； u16 路径如果被当成产品行为，会让文档与代码分叉。

**当前落点**：`cli_parser_client.cpp` 的 TEST ONLY 注释、
`client_runtime_config.h` 的 `drop_audio_percent` / `playout_test_force_target_slots`、
`tests/support/runtime_test_access.h`（Runtime 私有注入/访问器）、
`tests/audio/playout/playout_sim_harness.h`。

**不要重新引入**：把测试钩子写进产品默认；用 0 值在 C API 上静默关闭保护机制（C API 的 0 = 默认）；把 u16 行为写成当前产品。

## 19. 被否决/延后的替代方案

| 替代方案                            | 处置           | 原因（仍指导当前代码）                                           |
|-------------------------------------|----------------|------------------------------------------------------------------|
| 第二套 playback RingBuffer / 双水位 | 否决           | 双水位互相掩盖，双目标/双丢帧判断不可维护                        |
| 每客户端任意重打包/任意几何         | 否决           | 需要 per-client packetizer 二次分帧；当前只允许 codec/ptime 分叉 |
| 源断档用合成静音样本                | 否决           | 双补偿、慢设备周期静音、抹掉源/网络区分                          |
| loss 快攻抬 T                       | 否决           | 乱序→gap→T 棘轮→H 冻结→越窗自激                                  |
| target 顶到 capacity                | 否决           | 迟到包直接 OutOfWindow；上 1/3 必须留给抖动                      |
| 无界队列 / 用队列深度换稳定         | 否决           | 队列深度就是延迟；RT 不能阻塞                                    |
| core 内重连/重会话/热切换           | 否决           | 对象一次性；重发起 = 新 runtime                                  |
| gRPC / protobuf 控制面              | 否决           | 构建重量、Android 交叉编译成本；三个请求不值得                   |
| TCP 媒体通道                        | 否决（已退休） | 实时音频不应带 TCP 重传语义                                      |
| WASAPI/AAudio Exclusive             | 否决           | 与稳定系统音频播放目标冲突                                       |
| FEC / NACK / ARQ / 自适应码率       | 延后/否决      | 当前主因是抖动/断流；广播 NACK 风暴；掩盖不是恢复                |
| C API 通用化                        | 否决           | 同语言直链 core 成本更低；完整 API 面不应冻进 C ABI              |
| 槽作为容量/下限的配置权威           | 否决           | 槽跨 ptime 不是同一个毫秒数；毫秒才是权威                        |
| 用“更大缓冲”修采集断档              | 否决           | 只抬高延迟，不恢复样本；采集侧需要单独定位/加固                  |
| 把 marker 从 wire 移除              | 否决           | 源静默/时钟跳变需要零负载注解；当前仍在使用                      |

## 20. 修改决策的门槛

1. 先有 **新证据**（测试/实网/协议约束），不能用“看起来更优雅”推翻已冻结决策。
2. 变更必须同时更新：代码、测试契约、[configuration.md](configuration.md) 的数值/ 语义、[diagnostics.md](diagnostics.md)
   的字段/渲染、[known_issues.md](known_issues.md)
   的残余/重开条件。
3. 不允许“文档先改、代码后改”长期并存；也不允许为了迎合旧设计去改已实现行为。
4. 涉及 u16 冻结分支的改动默认拒绝；除非有独立证据证明旧路径也需要改变。
5. 涉及 wire 的改动必须升级协议版本并保留旧编号/旧字段的拒绝路径。

## 21. 相关文档

- 行为的总装与线程/生命周期：[architecture.md](architecture.md)
- 服务端路径：[server_audio_path.md](server_audio_path.md)
- 客户端播放：[client_playback.md](client_playback.md)
- 控制面与 UDP wire：[network.md](network.md)
- 设备与切换：[devices_and_switching.md](devices_and_switching.md)
- 数值权威：[configuration.md](configuration.md)
- 当前残余与重开条件：[known_issues.md](known_issues.md)
