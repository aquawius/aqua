# Aqua 状态

本文件是产品与工程的**当前状态**，不是路线图愿望清单。阶段只有三种状态：
`CLOSED`（声明的验收项都有证据）、`OPEN`（仍有未达成项，写明性质）、`未启动`（设计/实现/验收均未开始）。

基线：`0.5.0`（`CMakeLists.txt` 的 `AQUA_VERSION`，与 `vcpkg.json` 同步），最新 tag
`0.5.0-alpha5`（毫秒口径收口），自适应分支。控制面协议为 v3。

文档迁移已完成：正式文档集中在仓库根 `doc/`（17 份），旧文档树、根构建指南与设计草稿已删除。

## 1. 产品定义与三条口径

Server 采集一路音频（loopback 或输入），在会话内固定一套会话格式（采样率/声道/位深），
通过 UDP 发给一个或多个 Client；每个客户端流可以有自己的 codec（PCM/Opus）与打包时长，
但采样率与声道跟随会话。播放端用固定容量窗口、目标水位和掩盖/重锚维持连续输出。

三条容易写错、必须一直说清的口径：

1. **播放 chase 的是缓冲水位、目标水位 T 与播放节奏，不是“把丢失的音频追回来”。**
   包一旦丢失或晚于窗口，数据就不可恢复，只能掩盖或静音。
2. **conceal ≠ recovered audio。** 掩盖让听感连续，不产生原始样本；不得写“miss 被播放修好了”。
3. **源断档与网络晚到/丢失是两条不同的失败路径。** 前者在采集侧（P4 范围），后者在网络侧
   估计/跨度（P3 范围）；把两者合成一个“播放问题”会得出错误的修复方向。

## 2. 测试基线

- **当前基线（0.5.0-alpha5 + PCM 掩盖 P0/P1，2026-11-24）**：Debug 与 Release
  各 1091 个用例全绿、0 disabled；串行运行与 `-j6` 并行运行均通过。相对 1073：
  PCM 掩盖质量基线（P0）新增 6 个用例，时间域 PCM 掩盖（P1）新增 4 个
  （帧状态/精确 cap/亚槽洞共用渲染器/全局开关），PCM 历史环按采样率换算新增 3 个
  （48k 逐位 golden、48k/96k/192k 窗口、96k 输出级历史内容），PCM 模板收口
  （最近 10ms 回归改写既有用例、cap 取整策略新增 1 个），PCM 亚槽洞模板顺序修复
  +4（洞前模板/恢复 seam/立体声共享增益/开播短历史与 over-cap）；另有既有断言强化
  （ptime 不变性 1e-6、恢复 crossfade 公式、连续衰减与硬接缝）不改变用例数。此前
  0.5.0-alpha5 的构成：P0 毫秒→微秒共享换算 / finite 校验新增 13 个用例，ms-unit
  清理 P2（客户端 ptime 毫秒口径）新增 4 个、P3（stall 门毫秒权威口径）新增 7 个、
  P4（固定 target 毫秒权威口径）新增 17 个用例，C API v2（`create_ex` / present
  位图 / 毫秒映射）新增 7 个，Android JNI v2 `DoubleArray` 毫秒负载装配新增 4 个。
- **历史基线（Core+CLI 代码整理收尾，2026-11-22）**：964 个。0.5.0 漂移地板修复后
  971；整理期间先 +1（临时 trace 哨兵）= 972，删 `PacketStoreAudit` 簇 −7 = 965，删哨兵
  = 964；随后加入仅测试用的稳定性实验 8 个仿真用例 = 972；stall 事件触发评估生产测试 +9
  （8 个事件评估语义 + 1 个 CLI 契约）= 981；stall cap 120ms 仿真实验 +6 = 987；评估门
  回归 +3 = 990；手工 floor target +8 = 998；u16 floor 冻结回归 +1 = 999；同期 server
  CLI/codec 能力扩展 +11 = 1010；默认流可表达性/协商回退修复 +11 = 1021；P0
  毫秒→微秒共享换算 / finite 校验 +13 = 1034；ms-unit 清理 P2 +4 = 1038；
  ms-unit 清理 P3（stall 门毫秒权威口径）+7 = 1045；ms-unit 清理 P4（固定 target
  毫秒权威口径）+17 = 1062；C API v2（`create_ex` / present 位图 / 毫秒映射）+7 = 1069；
  Android JNI v2 毫秒负载装配 +4 = 1073；PCM 掩盖质量基线（P0）+6 = 1079；
  时间域 PCM 掩盖（P1）+4 = 1083；PCM 历史环按采样率换算（40ms）+3 = 1086；
  PCM 模板收口（最近 10ms）+1 = 1087；PCM 亚槽洞模板顺序修复 +4 = 1091
  （注册数以 2026-11-24 全量 ctest 为准）。历史数字仅作记录，不代表回归。
- PCM 掩盖时间域收口（P0/P1，2026-11-24）：P1 只做时间域合成（40ms 历史 +
  **最近 10ms 模板**重复 + 时间包络），没有 WSOLA/FFT/phase vocoder，也没有瞬态检测。
  P0 质量基线覆盖立体声持续和弦/整数 kHz 分音：1ms RMS 包络在 1/ptime 及谐波上的
  调制、首填电平、连续掩盖的时间包络、恢复接缝、2/5/10ms ptime 不变性。历史环不再是
  固定 2048 帧：容量按 `ceil(40ms×rate/1000)` 一次预分配（48k=1920、96k=3840、
  192k=7680，上限 768k）；这次容量改造本身保持 48k 输出逐位不变。随后修正 P1 的
  重播窗口：40ms 历史只做上下文/能量，**模板收敛到最近 10ms**（`ceil(10ms×rate/1000)`），
  20ms 缺口 = 最近 10ms 播两遍，不再从 40ms 前起播；48k golden 因这个有意语义变更
  重录，48k/96k 噪声相关峰用例从输出级证明首填读的是最近 10ms（而不是 40ms 最老段/
  旧 2048 帧）。`pcm_fill_ms` 是真实的帧上限（不再借用 `max_plc_slots`，也不是布尔），
  毫秒→帧统一 `std::llround`（44.1k/15ms = 661.5 → 662，不静默截断，0 仍是关闭）；
  `concealed_frames` 取代按槽的连续掩盖计数，`consecutive_plc()` 仅作派生显示。
  亚槽洞 `P < m` 的模板顺序已收口：带洞的 Valid 包必须等洞补到 `P == m` 才推进历史/
  结束 episode，洞只读洞前真实历史；结算时先结束 episode、再 push 原始真实 PCM、
  最后用洞的实际末样本做唯一一次恢复 crossfade，洞后的槽级缺口从新 episode 开始。
  48k/10ms 与 20ms 的确定性噪声回归锁定洞填充与洞前模板起点相关 >0.99、与未来包起点
  相关 <0.2；立体声用例锁定 L≠R 内容、同一标量增益与比例保持。
  全局开关硬切为 `--disable-concealment`，同时关闭 PCM 渲染器与 Opus `decode_plc`；
  C API `jb_disable_concealment` 映射同一开关，无新增字段。鼓点/瞬态残余见
  [known_issues.md](known_issues.md)。
- stall 事件触发评估的生产测试覆盖 30ms 阈值、1s 限速、相等时间戳合并、时钟回退重置、
  周期网格不重排、阈值/间隔关闭与 u16 冻结边界；真机 5G 已跑通事件路径，但收益未做
  A/B 量化（见 §7）。
- `--floor-target-ms`（高级 opt-in 手工下限，默认 0 = off）已覆盖：CLI 契约
  （默认/正值/负值/非有限/>=T_max）、Core 精确几何校验、controller 的 clean 保持、
  漂移地板/FF 隔离、起步 prefill/reset、floor=0 基线轨迹，以及 **u16 legacy 冻结回归**
  （floor=20ms 与 floor=0 的起步/评估/开播/reset 轨迹逐位相同）。它只作用于 u64
  exact-media 生产路径；u16 忽略本项并打一次稳定诊断。它是手动延迟地板，不做
  自动自适应，也没有真机收益 A/B；文档明确“不是自动 profile、会持续抬高延迟”。
- 固定 target（ms-unit 清理 P4）：`--fixed-target-ms`（默认 0 = 自适应）把
  T 钉成毫秒常量并关闭全部自适应评估。CLI 契约覆盖默认 0、2.5/5/10/20/40/80 原样保留、
  负值/非有限值/`>= T_max` 拒绝、旧布尔拼写按未知选项失败、与 floor 互斥；Core 校验
  覆盖解析期与连接期两套 `T_max`；controller 覆盖 `fixed_initial_target_slots` 的
  起步/prefill/reset 播种与 `capacity−1` 结构钳制；真实 ClientRuntime 用例覆盖
  `init_target_ms`/`target_ms` = 固定值、`target_generation`/`target_changes`/
  `event_eval_count` 恒 0、旧 C ABI 布尔仍是 4 槽、低于几何地板不拒绝/不抬升。
  **本项未改 C ABI/JNI/wire**：`jb_fixed_target` 仍表达历史 4 槽，不映射毫秒。
- C API v2（增量毫秒入口）：`aqua_client_ms_config_t` + `aqua_client_create_ex`，
  ABI 版本 2；旧 `aqua_client_config_t` / `aqua_client_create` 零改动
  （create 就是 create_ex(config, NULL)）。覆盖 v1/v2 结构体尺寸与偏移冻结、
  `create_ex(NULL)` 与 legacy 同源、struct_size/abi_version/reserved/未知 present
  位拒绝、present 位语义（未置位忽略、ms 胜出、显式 0 压制 legacy）、七字段映射、
  Core finite/range 与 fixed+floor 互斥。**v2 C API 本身未改 wire/诊断字段**；GUI 已改用
  core 的毫秒字段（P6b）；Android JNI 的 v2 `DoubleArray` 负载是独立的 P6c 变更，
  同样不改 wire/诊断字段。
- GUI 毫秒口径迁移（P6b，2026-11-23）：GUI 直链 core 的 `playout_*_ms` /
  `estimator_stall_*` 字段，预设、默认、标签、校验与 `settings_version=2`
  持久化全部改为毫秒；旧 `jb_*` 只在新键缺失时迁移读取并在文件里保留一版，
  旧 `jb_adaptive=0` 以「固定 4 槽」兼容标志保留。`aqua_client_gui` Debug/Release
  构建通过；GUI 没有 ctest 目标，因此无新增用例（当时基线 1069，现为 1086，见上）。
- Android/JNI 毫秒迁移（P6c，2026-11-23）：新增 `nativeCreateV2`（固定 9 元
  `DoubleArray` → `aqua_client_ms_config_t` → `aqua_client_create_ex`）；旧
  `nativeCreate` / `aqua_client_config_t` 保持冻结，只在 stale `.so` 缺 V2 方法时
  由 Kotlin 回退。App 的预设（按 3.645833 ms/槽换算）、默认值（110/11/44/20 ms/s、
  门槛 auto、固定 0）、`config_version=2` 持久化与旧 `jb_*` 迁移、高级页标签/滑块
  全部毫秒化，并删除已无实现的欠载惩罚项；非自定义模式由预设播种，修掉首启
  “界面说 Wi-Fi、数值是 core 默认”的错位。host 新增 4 个 JNI 负载装配用例
  （Debug/Release 各 1073/1073，当时）；两个 Android native flavor 由
  `build_android.ps1` 重建，`assembleDebug`/`assembleRelease` 通过。**无真机**：
  首启预设、PCM/Opus 播放、重连、旧偏好升级仍待 USER-VERIFIED。
- 文档迁移本身是**纯文档变更**，没有改代码/测试/CMake；本次命名整理已重跑
  Debug/Release ctest 并更新上表。
- 重新验证命令（本机）：`cmake --preset windows-x64-debug`，然后
  `ctest --preset windows-x64-debug`；Release 把 `debug` 换成 `release`；并行可加
  `-j6`。

## 3. 阶段表

| 阶段 | 范围 | 状态 | 判定依据 / 说明 |
|---|---|---|---|
| P0 | 恶劣网络试验台、损伤注入代理、可重复端到端链路 | CLOSED | 损伤代理与端到端流程可用；仅测试工具，不进产品 |
| P1 | 正确性收口：删 loss 快攻、T_max 前向余量、前向重锚、高水位用 EWMA、观测补齐、发送/采集 RT 契约 | CLOSED | 结构判据（媒体前进、epoch 有界、恢复出声）+ 硬回归 |
| P1 | 地板去保守与降档收敛 | CLOSED | 地板/降档测试与端到端轨迹 |
| P1 | PCM 掩盖时间域（P0 指标 → P1 实现） | **CLOSED** | 1/ptime 调制 ≤ -10dB（实测 -18.8…-26.5dB）、首填 ±3dB、时间包络 ±4dB、恢复阶跃 ≤0.15（实测 0.0022）、2/5/10ms 掩盖输出逐样本一致；全局开关与 PCM/Opus 互斥有测试 |
| 到达时间戳测量 | 到达时间戳口径是否值得改代码 | 收口 | 生产插桩已移除、早戳改路径已取消、仿真噪声模型保留；见 §5 |
| P2 | 估计地基：stall/丢包/时间线六分类、乱序回填、clean 窗接线 | CLOSED | 分类边界、分账闭合、回填窗口契约测试 |
| P2 | 控制动力学：有界快攻、干净门控快降、独立 reserve、帧精确控制态、单位契约 | CLOSED | 轨迹验收 + 硬回归 + u16 逐位冻结 |
| P2 | 控制/播放验收 | **CLOSED** | 见 §4.1 |
| P2 | 产品 miss 预算 | **OPEN（用户接受的残余）** | 约 26/min，远高于 1/min；见 §4.2。不写成技术达标 |
| P3 | 网络侧估计：上尾/跨度覆盖、miss 反馈、向下探测、弹性容量 | 未启动 | 只覆盖网络侧 46%；即使全修也不足以让总 miss 回到 1/min |
| P4 | 采集侧稳定化：源断档加固、采集路径/伪影定位 | 未启动（接受残余） | 采集侧 54%；不换采集路径/硬件的投入产出比低 |
| P5 | 输出侧 headline（clean 段 arr2spk ≤25ms） | 未启动 | 与 miss 无关；瓶颈在端点与 callback，不在 T |
| P6 | 会话韧性（重连、换流、判死口径） | 可选，未启动 | GUI/App 层会话编排，不进 core |

阶段编号只用于标记**产品路线图的位置**；缺陷代号、内部任务编号、评审轮次不进入正式文档。
已经关闭的缺陷与决策理由记录在 [decisions.md](decisions.md)，仍存在的残余记录在
[known_issues.md](known_issues.md)。

## 4. P2 双结论

### 4.1 控制/播放 CLOSED

控制/播放链路的验收项全部有证据，结论与产品 miss 预算分开：

| 验收项 | 结果 |
|---|---|
| 0→50ms 阶跃，cur T 进入 desired ±1 槽 | 6s ≤ 10s（帧精确累加，5ms/s；与 ptime 无关） |
| 干净窗回落 | 从 clean 窗起点约 25s ≤ 30s；由 reserve 衰减限速，20ms/评估的帽只是上限（4ms/s），不是实际回落率 |
| reserve 无永久棘轮 | 14ms → 0ms，独立计数器线性衰减 |
| loss 段 T 不升 | loss 不驱动快攻，T 不变 |
| 越窗自激 | 实网运行 oow/reanc/freanc 全 0；8 次 drop 全部是高水位修剪，不是失稳 |
| 反棘轮护栏 | 有界（cur ≤ T_max）、衰减、干净门控、非 loss 驱动、高水位用 bl_ewma，全部保持；漂移地板只信任 30s 干净收敛档，raw drift/random delay/reorder 不进地板；地板项钳到 T_max，不会反转上界 clamp |
| 漂移地板抗污染 | valid 未收敛 + 2%/5% raw drift 仍用 400ppm 冷启界（18ms，不顶 T_max）；`drift_valid` 只作收敛门，不再授权 raw 进地板 |
| u16 旧路径 | 逐位冻结，未被控制重构改动 |
| stall 事件触发评估 | u64 路径默认开：`stall_peak_ms > 30ms` 时提前一次常规评估（≥1s 限速、相等时间戳合并、与 5s 评估同拍合并、不重排网格）；25ms/eval 涨帽、clean 门控、reserve、high_water 不变；u16 冻结路径不参与。真机 5G 已跑通事件路径，收益未做 A/B 量化（§7） |

“控制/播放 CLOSED”**不等于**“P2 产品 miss 达标”。两者不可互相替代。

### 4.2 产品 miss OPEN（用户接受的残余）

代表性实网测量：WiFi 自然抖动、无代理无注入、约 10.5 分钟。结果：

| 指标 | 数值 | 说明 |
|---|---|---|
| miss | 271（按槽计），约 26/min | 整体约 25.8/min；远高于 1/min 预算 |
| 其中采集侧 `conceal_src` | 147（54%） | 4 次服务端采集停滞簇，各 7–9 次 discontinuity / ~190ms；服务端 net drop = 0 |
| 其中网络侧 `conceal_loss` | 124（46%，late=90） | WiFi 抖动上尾 vs 约 12ms 的薄 T（地板主导）；到达跨度 `span_max` 51.1ms |
| 闭合关系 | 271 = 147 + 124 | `miss = conceal_src + conceal_loss`，精确闭合 |
| 网络真实丢包 | 0 | 不是丢包，是晚到/越窗 |
| 其他 | gap_ev=24、oow=0、reanc=0、freanc=0、epoch=8、drop=8（高水位） | 越窗自激未复现，控制正常 |

另有最坏合成刺激（到达延迟 U[0,50]ms）的失败证据保留：爬升期 miss 12252/min、
最安静抖动分钟 156/min。该数据属于 P3 的鲁棒性目标，**不是 P2 通过的证据**；
不删、不改断言、不把它平均掉。

结论必须同时写出这四句：

1. 控制/播放 CLOSED；
2. 产品 miss 预算 OPEN，且是**用户接受的残余**，不标“≤1/min 技术达标”；
3. 采集侧 54% 与网络侧 46% 分开归属（P4 / P3）；
4. 播放没有“修好”这些 miss，只是用掩盖接住了听感。

### 4.3 残余归属

- **网络侧 46%（P3）**：估计上尾/跨度覆盖不足是主因。即使把这一半全部修掉，总 miss 仍被
  采集侧 54% 压住，不可能回到 1/min；因此 P3 是“网络侧体验优化”，不是本阶段产品 miss 的
  收口手段。
- **采集侧 54%（P4）**：服务端采集断档，net drop=0，属采集链路。接受为残余，先不做；
  除非更换采集路径/硬件，否则不投入。
- **输出侧（P5）**：clean 段 arr2spk 约 29.5ms，瓶颈是端点 + callback，不是 T。P5 是唯一
  还能由软件控制、且不影响采集的 headline 杠杆，与 miss 无关。
- **会话韧性（P6）**：可选；重 burst 下心跳 ACK 丢失会导致客户端优雅退出（设计内行为，
  不是崩溃），恢复要靠 App 层新建会话。

## 5. 到达时间戳测量

背景：客户端到达时间戳在 UDP 接收 strand 的 handler 内取 `steady_clock::now()`，包含 strand
派发排队延迟，会污染到达间隔/tail/stall 输入。测量与处置：

| 项 | 状态 | 结论 |
|---|---|---|
| 带三时间戳的生产插桩路径 | **已移除** | 测量完成后从生产树删除；生产代码不存在该插桩路径或宏 |
| 把早戳改成协议/代码路径 | **取消** | 排队噪声远低于 0.5ms 门限，改代码没有收益 |
| 在仿真 harness 中参数化到达噪声 | **保留** | `arrival_noise` 模型（p50≈10µs、p99≈20µs、max≈294µs）；clean 开/关轨迹逐位一致 |
| 生产口的到达戳 | 保持现状 | 仍在 transport strand 上取 `steady_clock::now()`；噪声口径与仿真噪声模型一致 |

插桩测量结果（作为取消早戳改路径的依据保留）：p99≈16–22µs、全局 max≈298µs、0/293 个窗口
达到 0.5ms 门限、零丢包。测量同时确认了“用户态最早点 = IOCP 完成 dequeue，不是内核 RX”，
剩余噪声是用户态不可避免的底噪，不是本次能修的部分。

## 6. u16 旧路径（冻结）

- 生产路径恒为 **u64 精确媒体**：帧身份 = 重组后的 timestamp / F（含亚槽余数），
  不依赖 wire seq 做帧身份。
- u16 分支是旧版数据通路的遗留：槽状态、纯 P 控制、`cap−2` 上界、2/6 票、无帧控制态、
  无漂移地板通道。它被**逐位冻结**，只由冻结回归测试覆盖。
- u16 行为不得写进配置/诊断的当前口径，也不得作为产品行为宣传；它存在的唯一理由是
  防止重构意外改变旧路径。

## 7. 当前残余与已知缺口

完整清单与重开条件在 [known_issues.md](known_issues.md)；这里只列影响状态判断的项：

1. **P2 产品 miss（OPEN）**：约 26/min，用户接受；不是 ≤1/min 达标。
2. **采集侧源断档（54%）**：P4 接受残余；根因（WiFi 负载/DPC、播放器 glitch、loopback
   伪影）未定位，需在开启 P4 时再查。
3. **网络侧估计上尾（46%）**：P3 未启动；最坏合成刺激的失败证据保留。
4. **100ms 级抖动**：修正后的 desired 会超过窗口容量，需要弹性容量；未实现，不声称可用。
5. **重 burst 下心跳判死**：UDP 稳态连续 5 个周期无 ACK、控制面 keepalive 连续 3 次失败
   （最坏约 3–9s）会导致客户端按设计优雅退出；会话韧性归 P6。
6. **Android 只有播放**：AAudio 采集未实现；设备跟随由推送驱动，轮询在 Android 上是 no-op。
7. **u16 路径冻结**：见 §6。
8. **stall 事件触发评估的真机 5G WIFI 收益验证（OPEN，未量化）**：仿真覆盖阈值/限速/网格相位/
   关闭/u16 边界；真机 5G WIFI 已跑通事件路径（clean/burst/切换会话均触发，最高评估时
   `stall_peak` 约 113ms，未观察到显式乱序计数），但没有做开/关收益 A/B。恢复包乱序
   会削弱 stall 分类，仿真里事件收益随乱序显著缩小；默认开是 owner 对“稳定性优先于
   低延迟招牌”的取舍，不写成实网达标。

## 8. 明确非目标

以下不是“以后再说”的功能，而是当前产品**不做**的决定；不要把它们写成待办：

- 自适应码率（PCM/Opus 是用户选择，不做动态切换）。
- FEC（Opus LBRR）与 NACK/RTX：当前不做；没有排期。
- core 内重连、重新会话、会话内格式热切换：重发起 = 新建 runtime，归 App/GUI 层。
- 公网认证、加密、NAT 穿透、服务发现：独立轨道，不在本项目当前范围。
- 多服务端发现/负载均衡；core 内 GUI；Android 采集。
- 用“更大的缓冲”解决采集断档：那只会抬高延迟，不恢复数据。

## 9. 开放工作

| 工作 | 状态 | 备注 |
|---|---|---|
| P3 网络侧估计 | 未启动 | 只承诺“网络侧体验优化”，不承诺总 miss 回到 1/min |
| P4 采集侧稳定化 | 未启动（接受残余） | 需先定位根因，换路径/硬件前不投入 |
| P5 输出侧 headline | 未启动 | 与 miss 无关；clean 段 arr2spk ≤25ms |
| P6 会话韧性 | 可选，未启动 | App/GUI 层新建会话 + 重连编排 |
| 文档迁移 | 已完成 | 本目录 17 份文档；旧文档树、根构建指南与设计草稿已删除 |
| 根文档收薄 | 已完成 | 根 README/README_zh 收薄为入口页，AGENT.md 指向本目录 |

## 10. 状态维护规则

1. 一个阶段从 `OPEN`/`未启动` 变成 `CLOSED`，必须有该阶段声明的验收证据（测试/轨迹/实网），
   不能因为“看起来稳定了”改状态。
2. **产品 miss 只有在代表性网络上实测 ≤1 次/分钟才允许写 CLOSED**；不得删掉最坏刺激的
   失败证据来换取“全绿”。
3. 新增残余先写 [known_issues.md](known_issues.md)（含重开条件），再由本文件引用；
   不要把残余写成“后续优化”这种无状态词。
4. 历史证据只保留结论与关键数字（如 271=147+124）；运行日志、临时路径、实验机信息不进入文档。
5. 状态与代码冲突时，先改代码或先改状态，不能让两者长期并存。

## 11. 2026-11 Core+CLI 代码整理（已收口）

范围仅 `aqua_core` + `aqua_app/cli` + core/CLI 测试与文档；`aqua_app/aqua_android/`、
JNI 契约、C ABI、wire v3 与 u16 冻结路径零改动。硬约束是**行为/控制律/语义零改动**，
每片用 Debug/Release 964/964 + 逐字节搬运证明或注册用例名集合 diff 做门禁。

- **提交**：31 个（`8e98394`…`16a06d1`）+ 3 个收口（两个审计修复与本节记录）。
- **目录**：新建 `audio/playback/playout/`、`runtime/gating/`、`audio/buffer/`；测试树
  与源码模块同构；`playout_types.h` / `client_runtime_config.h` / `playout_config.h`
  从大文件抽出。`client_runtime.h` 695 → 约 400 行。
- **删除**：24 个 runtime 转发壳、6 个孤儿符号、`PacketStoreAudit` 整簇 427 行、
  `AQUA_DEBUG` 死开关、与 `audio/buffer/` 撞名的 `buffer_config.h`、临时 trace 哨兵。
- **命名**：内部 `jb_*` → `playout_*` / `estimator_*`；CLI 12 个 `--jb-*` 硬切为
  无别名的播放旋钮（P5 再整理为 `--capacity-ms` / `--stall-threshold-ms` 等短名）；
  测试文件按被测类归位。核心/CLI 的 `jb` 已归零，仅
  C ABI、JNI、GUI 持久化键（冻结）保留。
- **常量**：21 个常量去 JB 化并分层（`ESTIMATOR_*` / `PLAYOUT_*`），日志节奏归
  `diagnostics_config.h`；三份帧→微秒算式、两个死控制面常量、`steady_now_ns`
  与 CLI log-level 解析收编。
- **日志**：自由文本统一 `event=<domain>.<action> key=value`（678 个带字面量调用点，
  0 例外）；1Hz 快照 15 个块的键名规范化并固定键序；`analyze_cli_log.py` 兼容新旧
  两代日志（旧语料输出逐字节不变）。
- **风格**：`.clang-format` 改为如实描述既有风格（残余 628→364 处，明确不做全库
  重排）；补 20 个缺失的 IWYU include；`#pragma once` 归零。
- **测试**：971 → 964（删 PacketStoreAudit −7、删临时哨兵 −1）；0 disabled；
  Debug/Release 各 964/964。
- **审计**：独立审计 16 条结论；已修复 dispatcher 重建 TOCTOU、起步 target 下界取整、
  日志值转义、重组器计数可观测、provenance、server 终态退出码，以及一批零行为问题。
  GUI 槽口径已在 P6b 迁到毫秒；剩余：速率执行器配置（保留为后续入口）；
  明细见 [known_issues.md](known_issues.md) §3/§8。

门禁命令见 [testing.md](testing.md)；日志 schema 与事件词汇表见
[diagnostics.md](diagnostics.md) §8.3/§8.4。
