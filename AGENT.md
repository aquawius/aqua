# Aqua — 维护者 / Agent 工作契约

本文件只定义**工作边界与不可破坏的约束**，不重复架构细节和默认值。系统结构、线程、
生命周期与完整不变量以 [doc/architecture.md](doc/architecture.md) 为准；文档索引与阅读
路径见 [doc/README.md](doc/README.md)；数值只在 [doc/configuration.md](doc/configuration.md)
维护一份。行为以当前源码与测试为最终真相。

## 1. 真相与文档

- 源码和测试优先于任何文档、issue、旧分支或历史设计。文档与代码冲突时，先改代码或先改
  文档，不允许两边长期并存。
- 正式文档只写 `doc/`。旧文档树与设计草稿已删除，**不得再作为行为依据**；
  不要在两处同时维护同一事实。
- 新行为必须有实现位置、测试边界和文档语义。不要为了“看起来更稳”恢复已删除的旧组件、
  旧 CLI 参数或旧 C API/Android 结构。
- 文档中的状态词只有 `CLOSED` / `OPEN` / `未启动`；`CLOSED` 必须有证据，`OPEN` 必须
  写明是未测、未达标还是用户接受的残余。见 [doc/status.md](doc/status.md)。

## 2. 仓库与提交规则

- 一个主题一次提交。可以 `git add` / `git commit`；**绝不 push**，不要 tag、不要新建分支、
  不要改写历史。只读命令（`status` / `log` / `diff` / `show`）不受限。
- 提交前必须：
  - `git diff --check` 通过；
  - `git status` 确认 index 里没有 `.workbuddy/`、`temp/`、`.idea/`、`cmake_build/`、
    `release/`、构建产物、`keystore.properties`、`*.keystore` / `*.jks`、`local.properties`；
  - 变更只覆盖一个主题，没有顺手改无关模块。
- 上述目录/文件**永不提交**；它们中的任何内容都不是行为依据。
- 文档变更同样适用：`git diff --check`、内部链接可解析、不新增对已删除文档路径的引用。

## 3. 文档授权

- 旧文档树与设计草稿已按用户授权整体删除；不要再创建、恢复或引用它们。
- 行为变更的**文档同步属于授权范围**：改代码时同步更新 `doc/` 中受影响的事实，
  尤其是 `configuration.md`（数值/语义）、`diagnostics.md`（字段/渲染）、
  `known_issues.md`（残余/重开条件）、`decisions.md`（冻结决策）。
- 正式文档不应出现缺陷代号、内部任务编号、评审轮次、commit 史或私有环境信息（实验机 IP、
  SSH、个人目录、临时日志路径）。历史结论压缩进 `status.md` / `decisions.md`。

## 4. 不能破坏的架构边界

完整说明见 [doc/architecture.md](doc/architecture.md)；以下是摘要。

- **控制面 ≠ 数据面**：TCP 只承载 Connect/Disconnect/Keepalive；音频恒走 UDP。控制面死亡
  是终态，core 不重连；重发起 = 新建 runtime，属于 App/GUI 层。
- **一个会话一套几何**：一个会话格式、一个采集时间线、一个 `AudioBlockRing`。每个客户端
  流可以有自己的 codec / 打包时长，但采样率/声道/位深必须与会话一致；PCM 不重采样，
  Opus 只在采集侧做一次 SRC。
- **服务端只有一条媒体分发路径**：采集 RT → 时间线 → 块环 → 每流切分/编码 → 队列 →
  pacing/分片/扇出。不要引入第二个 packetizer producer 或第二套队列源。
- **客户端只有一条播放路径**：PacketStore + PlayoutController。没有第二个 playback
  RingBuffer，没有第二套水位/目标控制器。
- **控制线程拥有设备事务**：设备枚举、stop/start、回滚、resync 编排都在控制线程；网络
  ioc 只做收包/发包/heartbeat/发送泵；RT 线程只做有界工作。
- **C API 只服务 Android/JNI**：桌面 CLI/GUI 直接链 core；C API 是 client 播放侧的薄
  ABI 边界，不是通用 SDK，也不是第二个 runtime。

## 5. RT 与生命周期不变量

- **RT 契约**：capture/playback 回调内禁止 mutex/阻塞锁、动态分配、同步文件/网络 I/O、
  睡眠等待业务条件、依赖另一个 RT producer 的共享可变状态；允许 `memcpy`、原子操作、
  有界计算、一次唤醒提示。
- **回调生命周期**：`start()` 成功后才可能有回调；`stop()` 返回后回调不可能再运行。
  **禁止在 block/event 回调内调用 stop()/start()**（join 自身会死锁）；运行期错误只能经
  event 回调置标志，由控制线程执行事务。
- **runtime 一次性**：`Created → Starting → Running/Degraded → Stopping → Stopped`，
  `Stopped` 后不能再次 `start()`。`Degraded` 是一次性终态；`Fatal` 是音频管理器终态，
  由监督 tick 停 runtime。
- **设备切换不是会话重建**：会话、格式、时间线、seq、块环/窗口内容都保留；允许 packet
  gap，禁止 seq/时间轴重置。采集侧钉住源丢失是严格 `Fatal`；播放侧允许候选链降级，
  不主动静音。
- **单一生产者/消费者**：采集时间线/块环一个 RT 写者；encode/send worker 各单线程；
  PacketStore 一生产者一消费者；每条 TxLane 一个外部生产者。所有队列有界且溢出策略明确，
  不用队列深度换稳定性。
- **媒体身份**：帧身份 = `(wire_ts − base_ts) / F`（u64，含亚槽余数）；wire seq 只做排序，
  每内容 datagram 严格 +1；PT=98 零负载 marker 只注解源时钟，不占内容 seq、不进窗口。
- **目标/速率/掩盖分离**：target 是慢变设定值，速率环只修缓慢漂移，缺口交给掩盖/重锚/
  DropToTarget。loss **绝不**驱动 target 上涨；conceal ≠ recovered audio。
- **护栏**：target 不能顶到 capacity（`T_max = capacity − headroom`）；连续掩盖有毫秒上限；
  播放头只由消费者推进；重锚只动消费者状态；高水位只认 `bl_ewma` + 确认拍。
- **晚到通知**：异步回调/设备事件必须能识别所属 runtime/stream（generation、gate），
  不能触碰已销毁对象；stop 后晚到事件静默丢弃。

## 6. 修改代码的工作顺序

1. 先读 [doc/README.md](doc/README.md) 找到对应领域文档，再读相关头文件/实现/测试。
2. 先补或更新领域/边界测试，再改实现；测试要覆盖失败路径与生命周期，而不只是 happy path。
3. 修改时检查：线程所有权、异常路径、stop/start 生命周期、RT 契约、队列上界与溢出策略。
4. 同步文档：默认值/语义、诊断字段、残余/重开条件、冻结决策；不要留下第二套数值口径。
5. 构建与测试：Windows Debug / Release 两个配置都要过；标准命令见 §7。
6. 一个主题一次提交，提交前跑 §2 的检查。
7. 格式化纪律：**不跑全库 clang-format**；单文件格式化前先确认该文件零残余，配置与理由见
   [doc/build_and_release.md](doc/build_and_release.md) §3。

## 7. 构建与验证

```powershell
cmake --preset windows-x64-debug
cmake --build --preset windows-x64-debug --parallel
ctest --preset windows-x64-debug
```

Release 把 `debug` 换成 `release`。当前基线是 Debug/Release 均全绿、0 disabled（具体用例数随版本变化，以 `ctest` 输出为准）；
完整矩阵、并行运行与过滤见 [doc/testing.md](doc/testing.md)。Android 构建见
[doc/build_and_release.md](doc/build_and_release.md) 与 [doc/android.md](doc/android.md)：
Android preset 关闭 tests/apps，不在 Android 上运行 ctest。

发布/冻结前至少确认：

- 构建无 error、ctest 全绿；
- `--help` / `--version` / `--list-devices` 与 parser 一致；
- 默认值与 [doc/configuration.md](doc/configuration.md) 一致；
- IPv4/IPv6 地址语义未回归；
- Release 不默认打开 RT 调试日志；
- 没有新增 `.workbuddy/` / `temp/` / 构建产物进入 index；
- 文档内部链接可解析，没有新增对已删除文档路径的引用。

## 8. 推荐阅读顺序

```text
doc/README.md
doc/architecture.md
doc/status.md
doc/configuration.md
doc/testing.md
doc/known_issues.md
doc/decisions.md
```

领域细节按需进入 `doc/` 下的对应文档：服务端路径、客户端播放、网络、设备切换、诊断、
CLI、Android、构建发布、运维。不要在 `AGENT.md` 或根 README 里再维护一套架构说明。
