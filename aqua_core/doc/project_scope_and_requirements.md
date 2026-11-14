# Aqua 主线（v5）

> 这份文件只回答三个问题：**现在做什么、每个模块为什么存在、做到什么程度算完。**
> 其余文档提供细节；与本文冲突时，以「本文的判据 + 代码 + 测试」为准，并应当修正本文。

## 1. 产品定义（北极星）

**一台机器采集音频，多个客户端按各自的条件接收并播放，局域网内尽可能低的端到端延迟。**

三条不许破的产品事实：

1. Server 只有一路源（本机采集端点）；多客户端是"分发"，不是"多路混音"。
2. 每个客户端可以要不同的 profile（codec / 打包时长 / 码率），服务端裁决并如实回报。
3. 延迟优先于带宽与音质；**任何看不见的转换都不允许**——不支持就明确拒绝，不静默降级。

## 2. 文档权威顺序

| 顺序 | 文件 | 它说什么 |
|---|---|---|
| 1 | 本文 | 阶段、退出判据、全局不变量、模块职责 |
| 2 | `AGENT.md` | Agent 的工作方式、红线、构建验证纪律 |
| 3 | `architecture.md` | reflect 的架构定稿：分层、控制/媒体面、播放链、线程与所有权 |
| 4 | `doc/` 下的专题文档 | 协议、线程、诊断、设备切换等细节 |

> `master` 时代的 JitterBuffer 设计三件套（`buffer_design.md`、
> `jitter_buffer_control_design.md`、`modules/jitter_buffer.md`）已随 JitterBuffer 删除；
> 当前播放链路以 `architecture.md` §8 与 `modules/playback.md` 为准。

发现专题文档与代码不一致时：先记进 `core_review_findings.md`，不要在会话里口头结论。

## 3. 阶段与退出判据

每一阶段只在上一阶段判据全部满足后开始。**阶段内禁止加功能**，只允许修 bug 与补测试。

### P0 契约（当前阶段）

为每个模块写一张卡片（模板见 §6），写明职责、边界、线程、失效模式。

退出判据：
- [ ] 16 张卡片齐全，且每张都写明"不负责什么"
- [ ] 8 条全局不变量（§5）每条都回答"由谁执行"（类型 / 断言 / 测试 / 流程）
- [ ] 旧 JB 的去留、Android 的范围、GUI 冻结三条决策已拍板

### P1 模块测试

按 §7 的顺序逐模块补测试。判据不是覆盖率，而是：**卡片上列出的每一条失效模式都有对应用例**（错误路径优先于 happy path）。

退出判据：
- [ ] 每张卡片的"失效模式"清单全部有测试，且测试名能看出是哪条失效
- [ ] 全量 `ctest` 绿；Android native 构建通过（不要求功能测试）
- [ ] 没有"只测实现细节"的测试（断言的是契约，不是内部字段）

### P2 模块 review

逐模块读代码，产出记进 `core_review_findings.md`。判据：P1 清零，P2 有结论。

### P3 接线 review

模块之间的 12 条契约（§8）逐条核对：谁调用谁、在哪个线程、失败怎么传、生命周期谁负责。每条要么有单测，要么有 e2e。

### P4 CLI 全功能

`aqua_server_cli` / `aqua_client_cli` 的每个 flag 至少被一条 e2e 真实使用；`--help` 与实际行为一致；错误配置给出可读拒绝而不是启动后静默。

### P5 双机实环境

PC ↔ 笔记本互换角色，各自连续运行数小时，覆盖：丢包、延迟抖动、切设备、休眠恢复、客户端异常退出后重连。

### P6 GUI

ImGui（Windows）+ Android。**在 P6 之前，GUI 允许不可用，不允许因此改 core 的契约。**

## 4. 全局不变量

每条都必须能被执行（类型、断言或测试），不允许只写在注释里。

1. **单一时间权威**：server 侧是 `CaptureTimeline`，client 侧是 `PacketStore`。播放头只读时钟与窗口，不自己维护第二套时间。
2. **单一几何来源**：打包时长（ms）是配置真值；`frame_count` 由 server 按采样率派生、
   经握手回执交给客户端，客户端不推导。业务判断里不允许出现 `96`/`97`/`1400` 这类字面量。
3. **会话运行期不可变**：codec、格式、帧长只在握手定一次；设备可以换，profile 不能换。
4. **设备可换，时间线不重置**：序号不归零，空洞用时间戳表达。
5. **RT 路径纪律**：不阻塞、不分配、不加锁、不打日志（预分配缓冲除外）。
6. **跨线程共享只有两种合法形态**：原子游标（SPSC）或 `generation + snapshot`。禁止直接读别人拥有的容器。
7. **失败必须可见**：工厂失败返回 `nullptr`/`unexpected`，不允许"返回对象但内部不可用"。
8. **名字即口径**：frames / datagrams / bytes / ms 必须与统计单位一致；不一致就改名，不改注释。

## 5. 模块地图

"不负责"一列和"职责"同等重要——它是防止模块膨胀的唯一约束。

| 模块 | 职责（一句话） | 不负责 | 线程 / 所有权 | 主要失效模式 | 测试 |
|---|---|---|---|---|---|
| `audio/format` | 采样率归一（设备率 → 会话率，仅 Opus 48k） | 位深/声道映射、PCM 转换 | 采集线程独占 | 创建失败、输出不足、输入未吃完 | 有（6） |
| `audio/codec` | PCM 直通 / Opus 编解码 + PLC | 打包、分片、时间线 | 编码在 worker，解码在播放头 | 几何不符、创建失败、payload 越界 | 有 |
| `audio/packetizer` | 变长采集块 → 定长帧 | 感知 codec / MTU / 网络 | 采集线程 | 未对齐块、pending 半帧、跨块时间戳 | 有 |
| `audio/queue` | SPSC 帧队列、共享 PCM 环、每流切分 | 编码、重采样 | 采集写 / worker 读 | 满队列丢新、掉队撕读、重对齐 | 有 |
| `audio/buffer` | 旧 JB、抖动估计、速率执行、target 控制 | 新 store 链路不依赖它 | 播放线程 | prefill、PLC 上限、late burst、reanchor | 多（7 文件） |
| `audio/capture` | 设备生命周期、候选链、时间线 | 合成样本、重采样决策 | 采集线程 + 控制 | 断流、切设备、格式不符、预算耗尽 | 有 |
| `audio/playback` | 设备回调驱动、PLC/fill、速率环、格式映射 | 采样率转换（交给引擎） | 设备线程 | 欠载、时间戳跳变、重启、槽几何 | 多（20+） |
| `audio/devices` | 枚举、默认设备、变化轮询 | 流控制、格式协商 | 控制线程 | 设备消失、默认变化、重复事件 | 有 |
| `net/address` | IPv4/IPv6 literal 与通配回退 | DNS、NAT 穿透 | 无状态 | family 混用、wildcard 通告 | 有 |
| `net/udp` | RTP-like 帧、分片重组、收发传输 | 编码、播放 | 收包 strand | PT/SSRC/长度错、分片丢、乱序 | 有 |
| `net/control` | 握手、能力/偏好裁决、流表、会话 | 媒体数据 | 控制线程（流表用快照） | 版本/能力不符、流上限、**异常断开** | 有，生命周期有缺口 |
| `net/session` | session 生命周期与 UDP endpoint | 媒体、流表 | 控制线程（锁） | 超时回收、重复 id、endpoint 学习 | 有 |
| `runtime` | 编排：capture→encode→send、recv→store→play、诊断快照 | 不实现 DSP 与协议细节 | 多线程编排 | 启动顺序、状态机、锁、回调生命周期 | **只有 config/diagnostics** |
| `diagnostics` | 快照字段与渲染契约 | 采集数据 | 冷路径 | 字段口径、跨字段一致性 | 有（5） |
| `c_api` | 稳定 C 边界 + JNI | 业务逻辑 | 调用方线程 | 生命周期、空指针、跨语言 | 有（1） |
| `logger` | 异步日志 | RT 路径禁用 | 全局 | 缓冲满、退出顺序 | 有 |

## 6. 模块卡片模板

每张卡片不超过 30 行，放在 `doc/modules/<模块>.md`：

```
# <模块>
一句话职责：
不负责：            # 列出最容易被误塞进来的 2-3 件事
输入 / 输出：
线程与所有权：      # 谁创建、谁调用、谁释放
失效模式：          # 每一条都必须能在测试里找到同名用例
现有测试：          # 文件 + 覆盖到哪条失效
已知缺口：
```

## 7. P1 执行顺序（自底向上）

`logger → audio/format → audio/codec → audio/packetizer → audio/queue → audio/buffer → audio/capture → audio/playback → audio/devices → net/address → net/session → net/udp → net/control → runtime → diagnostics → c_api`

顺序理由：上层测试要依赖下层的契约；反过来会写出"用错误假设验证正确行为"的测试。

## 8. P3 的 12 条接线契约

1. 采集格式 → `StreamProfile` 派生（谁决定 48k）
2. `CaptureTimeline` 的帧数口径 = packetizer 的 F
3. `AudioFrame` → queue/ring 的所有权转移
4. 每流切分器 → 编码器的帧长一致性
5. 编码器 → 分片器的 payload 边界
6. 分片器 seq/timestamp → 组装器的重组键
7. 组装器 frame_index → `PacketStore` 的序号语义
8. `PacketStore` 几何 ↔ 播放头槽几何
9. 解码器 ↔ PLC 的帧长与上限
10. 速率环 ↔ 格式映射 ↔ 设备回调的缓冲长度
11. 握手回执 ↔ 客户端建链的全部参数（一个都不能少）
12. 断连 / 重连 / 会话回收 ↔ 流表引用计数

## 9. 当前状态（2026-11-13）

- 构建：Windows Debug/Release 干净；`ctest` 787 项全绿（2 项既有 skip）
- CLI：两条链路（server/client）可跑，Opus/UDP 与 PCM/UDP 通过
- 已知未修：客户端异常断开时流引用不释放（`control_server.cpp` 的 `close()` 不 `leave`）
- 已知文档债：本文件之外的专题文档仍有 v2/v3 时代的描述，逐模块 review 时顺手修正
