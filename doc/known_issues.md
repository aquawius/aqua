# Aqua 已知问题

本文记录**当前仍成立**的取舍与残余：现象、证据、为什么接受、什么条件下重开。
已关闭项集中在 §8，不在这里按日记展开。行为以代码为准；数值默认值见
[configuration.md](configuration.md)，阶段状态见 [status.md](status.md)。

状态词只有四种：

| 状态 | 含义 |
|---|---|
| **接受** | 已知且有意保留的残余/取舍；当前没有排期 |
| **未启动** | 是明确的后续工作，但设计/实现/验收都还没开始 |
| **冻结** | 旧路径被逐位冻结，只由回归测试覆盖，不是产品行为 |
| **未上线** | 设计过但从未进入 wire/产品，不写成“待完成” |

## 1. 结论口径

1. **P2 控制/播放 CLOSED**：控制/播放链路的验收项有证据通过。
2. **P2 产品 miss OPEN，且是用户接受的残余**：代表性 WiFi 实测约 26/min，
   远高于 1/min；不写成“技术达标”。
3. **miss 两路分开**：采集侧 `conceal_src` 147（54%）归 P4/采集链路；
   网络侧 `conceal_loss` 124（46%，late=90）归 P3/估计上尾。
4. **播放没有“修好”这些 miss**：播放追的是缓冲水位/T/节奏；丢失或越窗的包
   不可恢复，只能掩盖。
5. **P3/P4/P5 未启动**；P6 可选。P3 即使全修也只覆盖网络侧 46%，不能让总 miss
   回到 1/min——P3 是“网络侧体验优化”，不是本阶段产品 miss 的收口手段。

P2 控制/播放的验收证据（与产品 miss 预算分开）：

| 验收项 | 结果 |
|---|---|
| 0→50ms 阶跃，cur T 进入 desired ±1 槽 | 6s ≤ 10s（帧精确、5ms/s、与 ptime 无关） |
| 干净窗回落 | 从 clean 窗起点约 25s ≤ 30s；20ms/评估的帽只是上限，不是实际回落率 |
| reserve 无永久棘轮 | 14ms → 0ms，独立计数器线性衰减 |
| loss 段 T 不升 | loss 不驱动快攻，T 不变 |
| 越窗自激 | 实网 oow/reanc/freanc 全 0；8 次 drop 全部是高水位修剪 |
| u16 旧路径 | 逐位冻结，未被控制重构改动 |

## 2. P2 产品 miss（OPEN，用户接受的残余）

代表性实网测量：WiFi 自然抖动、无代理无注入、约 10.5 分钟。

| 指标 | 数值 | 说明 |
|---|---:|---|
| miss | 271（按槽计），约 26/min | 整体约 25.8/min；远高于 1/min |
| 其中 `conceal_src` | 147（54%） | 4 次服务端采集停滞簇，各 7–9 次 discontinuity / ~190ms；服务端 net drop = 0 |
| 其中 `conceal_loss` | 124（46%，late=90） | WiFi 抖动上尾 vs 约 12ms 的薄 T（地板主导）；到达跨度 `span_max` 51.1ms |
| 闭合关系 | 271 = 147 + 124 | `miss = conceal_src + conceal_loss`，精确闭合 |
| 网络真实丢包 | 0 | 不是丢包，是晚到/越窗 |
| 其他 | `gap_ev=24`、oow=0、reanc=0、freanc=0、epoch=8、drop=8（高水位） | 越窗自激未复现，控制正常 |

**重开条件**：在代表性网络上实测 ≤1 次/分钟，才允许把该预算改成 CLOSED。
在那之前不得删掉最坏刺激的失败证据来换取“全绿”。

最坏合成刺激（到达延迟 U[0,50]ms）的失败证据保留：爬升期 miss 12252/min、
最安静抖动分钟 156/min。该数据属于 P3 的鲁棒性目标，**不是 P2 通过的证据**；
不删、不改断言、不把它平均掉。

## 3. 当前残余与取舍

| # | 项 | 状态 | 证据 / 现象 | 重开条件 |
|---:|---|---|---|---|
| 1 | 网络侧估计上尾/跨度覆盖不足（P3） | 未启动 | 网络侧 `conceal_loss` 124/271（46%），late=90，`span_max` 51.1ms；U[0,50] 最坏档仍失败 | P3 开始时；或产品要求 WiFi 强鲁棒/低延迟 |
| 2 | 采集侧源断档（P4） | 接受 | `conceal_src` 147/271（54%）；4 次采集停滞簇，服务端 net drop=0；根因（WiFi 负载/DPC、播放器 glitch、loopback 伪影）未定位 | 更换采集路径/硬件，或 P4 正式启动 |
| 3 | 100ms 级抖动需要弹性容量 | 未启动 | 修正后的 desired 在 100ms 级抖动下可超过窗口容量；当前容量连接时定死、不自动扩容 | 产品要求 100ms 级抖动可用；单独立项 |
| 4 | marker 可靠性假设 | 接受 | marker 周期 100ms；marker 丢失超过 200ms 转 Starved hold，源跳变可能被误判成网络丢失；无冗余 marker 通道 | 现场出现 marker 丢失导致的误判/锁死 |
| 5 | 重 burst 下心跳判死、core 不重连 | 接受（P6 可选） | UDP 稳态 5 个周期无 ACK 判路径死亡；TCP 控制面连续 3 次失败判传输死；客户端优雅退出，恢复靠 App 层新建会话 | 用户把“断开后仍播数秒”当故障；或要求会话韧性 |
| 6 | 生产 codec 不做丢包恢复 | 接受 | 没有 FEC / NACK / RTX；Opus PLC 与 PCM 时间域掩盖只是掩盖，不是恢复原始样本 | 随机丢包被实测为 miss 主因，且确认非拥塞 |
| 7 | 输出侧系统 SRC 不在账本 | 接受 | WASAPI 端点混音格式与会话不同时由引擎重采样，那段延迟账本看不到；输出侧 headline 瓶颈在端点 + callback，不在 T | P5 输出侧专项启动 |
| 8 | u16 旧路径冻结 | 冻结 | 槽状态、纯 P、`cap−2`、2/6 票、无帧控制态/漂移地板/reserve；只有冻结回归覆盖 | u16 legacy 需要再次服务生产（当前无此计划） |
| 9 | 协议 v4 / `capture_block_frames` 未上线 | 未上线 | 控制面仍是 v3，wire 没有该字段；客户端几何地板用观测到达 P99，未建立时 10ms 名义值 | 需要把采集块帧数作为协议能力下发时，单独立项 |
| 10 | 设备切换后 lead 冲高 | 接受 | 切换空档约 70–85ms 的音频堆在 store，只能由 ±1% 速率环吐出；实测 15–25s 回落，期间延迟最多 +135ms，无丢音/跳帧 | “切换后延迟必须不变”成为明确需求 |
| 11 | liveness 检测偏慢、无 transport 快路径 | 接受 | UDP 稳态 5s+reap；TCP 控制面为 3 次失败，最坏约 3×(1s 间隔 + 2s IO 超时)≈9s；拔网线/杀服务端只能等下一轮超时 | 现场把 3–9s 的终止延迟当故障 |
| 12 | session_id 非 CSPRNG | 接受 | `thread_local mt19937_64` 播种一次，输出可逆；威胁模型只有局域网被动观察者 | 公网/主动攻击者进入威胁模型 |
| 13 | OOM / 日志后端故障可打穿 `noexcept` | 接受 | 平台后端 `start()` 与 RT 回调声明 `noexcept`，内部仍可能分配；失败时 terminate 而非错误码 | 嵌入式/内存受限环境，或要求任何失败都收敛为错误码 |
| 14 | server `UdpTransport` 与 `State` 的 shared_ptr 环 | 接受 | 回调捕获 transport，transport 持有 state；`stop()` 只 post 关闭任务，进程退出时由 OS 回收 | server 被嵌入长寿进程，或出现重启泄漏 |
| 15 | 发送线程未提优先级 | 接受 | dispatcher worker 与 strand 全是默认优先级；繁忙宿主上是 pacing 抖动来源 | 确认 pacing 抖动主要来自调度后，评估提优先级收益 |
| 16 | settle 常量来自单一样本 | 接受 | 400ms / 200ms / 8 次 / 5s 由一份蓝牙切换日志定标 | 多机型实测中 “stream died Nms” 常态超过 400ms |
| 17 | Android 全集推送的跟随副作用 | 接受 | `present_ids` 是未过滤 sink 全集（`active_gone` 判断必需），新 sink 到达即可能跟随，含 SCO 等通话类型 | JNI 透传设备类型，或系统路由可查询 |
| 19 | stall 事件触发评估未做真机 5G 收益复测 | 接受（owner 优先稳定性，默认开） | 真机 5G 已跑通事件路径：clean/burst/设备切换会话中都实际触发过（最高评估时 `stall_peak` 约 113ms），这些会话里未观察到 estimator 显式乱序计数；但未做“关闭 vs 开启”的收益 A/B。仿真只证明阈值/限速/网格相位/关闭/u16 边界的确定性语义；真实恢复包乱序仍可能把部分 flush 归为纯 loss，使 stall 分类不触发，收益可能明显小于 in-order 模型 | 代表性 5G 对照实测出现事件触发漏评估/误评估，或开启后恢复仍明显劣化 |
| 20 | `playback_rate_actuator` 无前端写入 | 接受 | `RateActuatorConfig` 7 字段只由 core 默认构造，CLI/GUI/C API 均不写入；当前不是可调项 | 需要现场调速率环参数时（GUI/C API 对齐） |
| 21 | PCM 掩盖第一版没有瞬态处理 | 接受（P2 再评估） | 合成只是"最近 10ms 真实模板循环 + 时间包络"（40ms 历史只做上下文/能量）：持续和弦/稳定音色的调制、电平与 ptime 不变性已按 P0 指标验收；鼓点/瞬态会被重复与涂抹。没有 WSOLA/FFT/phase vocoder，也没有 transient detector | P2 瞬态检测/更优合成立项，或现场把鼓点涂抹当缺陷 |

原 #18（GUI 播放参数以槽/包周期覆盖）已在 P6b 关闭，Android 的同类问题已在 P6c
关闭（见 §8）；编号保留不复用。

CLI 退出码契约已统一（server 终态失败返回 1），见 §8。

## 4. 到达时间戳测量

| 项 | 状态 | 结论 |
|---|---|---|
| 三时间戳生产插桩路径 | **已移除** | 测量完成后从生产树删除；生产代码不存在该插桩路径或宏 |
| 把早戳改成协议/代码路径 | **取消** | 排队噪声远低于 0.5ms 门限，改代码没有收益 |
| 仿真 harness 参数化到达噪声 | **保留** | `arrival_noise` 模型（p50≈10µs、p99≈16–22µs、保守 max≈298µs）；clean 开/关轨迹逐位一致 |
| 生产口到达戳 | **保持现状** | 仍在 transport strand 上取 `steady_clock::now()`；噪声口径与仿真噪声模型一致 |

测量结果：293 个 1s 窗，p99≈16–22µs、全局 max≈298µs，0/293 窗达到 0.5ms
门限，零丢包。用户态最早点 = IOCP 完成 dequeue，不是内核 RX；Windows 没有
`SO_TIMESTAMPNS`，剩余噪声是用户态底噪。

**重开条件**：真机实测发现 target 在空闲机器上仍明显高于几何地板（约 3 槽），
或生产取戳路径被证明失真（多 io 线程 / completion 派发改变）。

## 5. u16 旧路径（冻结）

- 生产路径恒为 **u64 精确媒体**：帧身份 = 重组后的 timestamp / F（含亚槽余数），
  不依赖 wire seq 做帧身份。
- u16 分支是旧版数据通路的遗留：槽状态、纯 P 控制、`cap−2` 上界、2/6 票、
  无帧控制态、无漂移地板通道、无 reserve。
- 它被**逐位冻结**，只由冻结回归测试覆盖；存在的唯一理由是防止重构意外改变旧路径。
- u16 行为不得写进配置/诊断的当前口径，也不得作为产品行为宣传。诊断里的
  `reanc_src` / `supp` 只有 u16 侧对账值；u64 的恢复看 `drop` / `drop_fr` / `resync`。

**重开条件**：u16 legacy 路径出现双信号仍漏判的新几何，或 u64 状态机复现同类
锁相杂音。不要为了“统一代码”顺手删除冻结分支。

## 6. 协议 v4 / `capture_block_frames`（未上线）

- 控制面仍是 **v3**；wire 上没有 `capture_block_frames`，也没有 v4 的其他字段。
- 客户端计算几何地板时，`capture_block` 优先用 estimator 的实测到达间隔 P99
  折帧；未建立时退回 10ms 名义值。这是本地观测，不依赖控制面下发。
- 块仍是固定的 10ms 采集块语义，不存在“按会话协商采集块帧数”的能力。

**重开条件**：出现必须把采集块帧数作为协议能力的真实需求（例如 100ms 级抖动
或采集周期差异成为主因），且走独立的协议版本设计；不要把它写成“待完成”。

## 7. Android 缺口

| 项 | 现状 | 影响 / 重开 |
|---|---|---|
| 采集 | AAudio 采集未实现；C API 只有 client 播放侧 | Android 不能当 server；需要时单独立项 |
| 设备发现 | 由 Kotlin 推送设备全集，core 不做注册表；`DeviceSetPoller` 在 Android 上因合成空 id 返回“无信息”，轮询是 no-op | 跟随/回退完全依赖推送；重开条件是 JNI 透传更多设备类型/路由信息 |
| 测试 | `app/src/test` 与 `app/src/androidTest` 不存在；预设阶梯与“起步目标 / 容量”联动没有机器守护 | 调参期接受；重开条件是预设稳定一个发布周期，或再次出现靠人工比对才发现的事故 |
| 播放参数迁移（P6c） | JNI v2 毫秒创建、预设/默认/持久化/UI 已迁移，host 覆盖装配；**无真机 smoke**：首启预设、PCM/Opus、重连、旧 `jb_*` 偏好升级、固定目标 / 门槛 auto 的生效情况未验证 | 重开条件是实机出现参数不生效、首启错位或升级后行为异常；验证清单见 [android.md](android.md) §7 |
| 前台服务 | 自动重连会再次请求启动 FGS；会话停止时不降级/不 stopSelf；后台启动限制的豁免未实机证实 | 重开条件是实机 FC 或系统回收 |
| 错误分类 | 运行期 `AAUDIO_ERROR_UNAVAILABLE` 归 `BackendFailed`（不可恢复）；启动路径已加一次 `PERFORMANCE_MODE_NONE` 重开 | 重开条件是抓到该码对应可恢复场景 |
| 析构 | `AAudioAudioPlayback` 析构不等待“迟到 error callback 窗口” | NDK 文档说明 stop/close 不触发 error callback；重开条件是实机崩溃/ASan 报告 |
| 分发 | 明确不上架 Google Play；电池优化白名单用直接授权框 | 重开条件是决定上架/改用 App Bundle |

## 8. 已关闭项（附录）

| 旧问题 | 关闭方式 | 当前行为 |
|---|---|---|
| dispatcher 重建的 generation TOCTOU（新流可能永不出声） | `generation()` 改在 `snapshot()` 之前读并保存（`4cbcb86`） | 拓扑变更不会丢；最坏一次多余重建（幸存 ctx 复用） |
| 12 个 `--jb-*` CLI flag 与内部 `jb_*` 命名 | 内部按职责改名 + CLI 播放旋钮改名；C ABI/持久化键冻结 | 旧 flag 报未知选项；C ABI 与旧 `settings.ini` 不变 |
| 快照行短键双义（`cap`/`miss`/`cb`/`late`/`lead` 与单位混在值里） | 全名 + 单位后缀 + 固定键序（`15f2fd6`） | 键唯一、单位在键上；块名、前缀、T/D/R 形状不变 |
| 自由文本日志 9 种风格、散文漂移 | 统一 `event=<domain>.<action> key=value`（`7219cdf`…`389d431`） | 678 个带字面量调用点全部 `event=`；旧日志仍可分析 |
| 临时 trace 哨兵 | 删除哨兵，基线回到 964 | bit-level 门禁已完成使命；golden 语料留在 `temp/` |
| server 运行期终态失败退出码为 0 | 控制线程观察 Degraded / capture Fatal 时置失败，main 返回 1 | 与 client 对齐：脚本 `aqua_server_cli && ...` 能判出服务端失败 |
| `slots_for_ms` 对下界也四舍五入 | 新增 `slots_for_ms_ceil`，起步 target 用它（容量仍四舍五入） | 11ms 在 5ms 槽上不再落到 10ms；Opus 默认起步 target 10→15ms |
| 自由文本日志值不转义 | 新增 `log_quote()`，所有 `key="..."` 的自由文本值统一转义 | 值内 `"`/`\` 不再破坏 k=v 解析 |
| 重组器丢弃/淘汰/在途计数不可观测 | 计数器改 relaxed 原子，`event=udp.fragment_stats` 在 client teardown 打一行 | 不改 C ABI / 151 字段计数 |
| `event=cli.playback_options` 来源恒 default | parser 显式置位 `prov.capacity` / `prov.startup_target` | 显式传参打印 `cli` |
| 切换链末同步重试阻塞 ioc 最长 2s | 改为 500ms tick 驱动 `drive_pending_rollback()` | 事务期间 state=Switching；UDP/心跳不被阻塞；代价只剩恢复延迟 |
| 跟随与错误恢复共享 10s/3 预算 | 拆成独立 `kFollowWindow/kMaxFollows` 与 `kRetryWindow/kMaxErrorRestarts` | 跟随耗尽只暂停跟随、不 Fatal；显式选择只重置 error/settle |
| 空/非法 UDP 通告静默回退 | 改为硬失败 + best-effort Disconnect | 只有通配 sentinel 保留“复用控制面地址”的回退 |
| `UdpClient::open` 的 IPv4 死分支 | 删除兜底 open，视为调用序错误 | `set_remote()` 按远端族开 socket；`::ffff:` 在 transport 层拒绝 |
| `connected_scratch_` 单调用方假设 | 扇出集合改为不可变快照 | 读侧只拷 shared_ptr；发送 worker 不再取 session 表锁 |
| 服务端每族一条共享发送队列 | 改为每目标 endpoint 一条 lane | 慢客户端不影响其他客户端；ACK 不被音频 drop-newest 挤掉 |
| 以“槽”计量的时间现象常量 | 改为帧/时间常量 | 块环 9600 帧、编码队列 32 槽、追赶 5 帧、idle 1ms、marker 100ms |
| 控制面可达族 ⊄ 数据面服务族 | 启动期拒绝 + bind 后复核 | 可达∩服务=∅ 拒绝启动；单侧空转 socket 有 warn/debug |
| 收包健康告警只有两族合计 | 改逐族闸门与逐族心跳 | `v4hb`/`v6hb` 与 `rx` 对照可定位单族死亡 |
| Opus 未实现（旧记录） | 已实现并按会话/流协商 | PCM 直通与 Opus 转码可并存；40/60ms 只留 codec 能力，不进产品菜单 |
| 切歌锁相杂音（旧 u16 检测器） | u64 采样级播放头 + Recover 状态机接管 | push 侧的 deficit/fraction 投递只保留在 u16 冻结路径 |
| loss 快攻导致 T 棘轮 | 删除 loss 驱动 rise，只保留 clean 窗用途 | loss 不抬 T；快攻由 desired gap 驱动，且有界/衰减/干净门控 |
| `--server-ip` pin 地址时不校验控制面覆盖 | Core 启动期校验 | 不会出现“控制面通、数据面没人服务”的静默全拒 |
| loss → clean 窗 → 漂移地板的间接路径（旧） | 地板只信任 30s 干净收敛档；raw `drift_ppm` 任何情况下不进地板 | valid 未收敛/random delay/reorder 恒用 400ppm 冷启界；loss 只重置收敛票，不再抬高地板 |
| GUI 播放参数以槽/包周期覆盖、固定 target 只有旧布尔（原 §3 #18） | P6b：GUI 直链 core 的毫秒字段（`playout_capacity_ms` / `playout_startup_target_ms` / `playout_stall_peak_cap_ms` / `estimator_stall_peak_decay_ms_per_sec` / `estimator_stall_threshold_ms` / `playout_fixed_target_ms`），不再写 `*_slots` / `*_packets`；预设/默认/标签/校验/`settings_version=2` 持久化全部毫秒 | 旧 `jb_*` 只在新键缺失时迁移读取，并在文件里保留一版；旧 `jb_adaptive=0` 以「固定 4 槽」兼容标志保留，设置固定毫秒目标后消失；C ABI/JNI/wire 未变 |
| Android 以槽/包周期传播放参数、UI 写“默认 30 槽 / 3 槽 / 1 槽≈3.6ms”、欠载滑块无实现（原 android.md §7 #3/#5） | P6c：JNI 新增 `nativeCreateV2`（`DoubleArray` → `aqua_client_ms_config_t` → `aqua_client_create_ex`）；预设按 3.645833 ms/槽换算，默认 110/11/44/20 ms/s + 门槛 auto + 固定 0；持久化 `config_version=2` 并迁移旧 `jb_*`；高级页毫秒化并删除欠载项 | 旧 `nativeCreate`/C ABI 冻结，只在 stale `.so` 缺 V2 方法时回退；旧槽 0 → core 默认、旧包周期 → auto，不把槽当毫秒；非自定义模式由预设播种，首启不再“说 Wi-Fi、值是零” |
