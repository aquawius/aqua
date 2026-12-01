# Aqua playback 调参指南：从低延迟到高延迟

本文是 **播放调参顺序与取舍**，不是新的控制律。行为以代码和测试为准；默认值/上限以
[configuration.md](configuration.md) 为唯一权威来源，公式与语义见
[client_playback.md](client_playback.md)，诊断字段见 [diagnostics.md](diagnostics.md)。 本文与上述文档冲突时，以代码和
`configuration.md` 为准。

当前默认：`capacity=110ms`，`startup target=11ms`，`floor target=0ms（off）`，
`fixed target=0ms（自适应）`，`stall cap=44ms`，stall 事件触发评估 `30ms/1000ms`， WASAPI endpoint padding `1.5`。

本文的公式与 `T_max` 口径针对 **u64 生产路径**；u16 冻结路径保持旧的 `capacity−2`
几何，不适用本指南，也不得作为产品行为宣传。

## 1. 先理解三个量

```text
capacity C      窗口物理大小；决定 T_max ≈ C - 20ms（headroom 20ms 向上折槽）
target T        实际目标水位；由 tail/stall/block/floor 决定
actual latency  约 T + 输出侧固定成本（WASAPI clean 段实测约 +17ms）
```

- **capacity 不是延迟**；它只是上限。
- LAN/5G clean 的 T 很低，capacity 增大不会自动抬高 T。
- 2.4G 的问题是 stall 深度超过 T_max，所以需要更大 capacity。
- stall cap 是 target 抖动项的上限，不是容量；stall 事件触发阈值是独立的时间量， 也不是容量。

## 2. 调参顺序

1. 选 ptime / codec（2ms PCM、5ms、10ms）。
2. 选 capacity：先按“最坏可接受 stall + 20ms headroom + block”估算。
3. 选 stall cap：要小于 `T_max`（约 `capacity - 20ms`），否则 capacity 会重新成为瓶颈。
4. 选 stall 事件触发阈值：要高于 clean 段最大 stall。
5. startup target：只影响起步，不影响稳态。
6. （可选）floor target：仅在需要固定最低延迟时使用（默认 off），必须 `< T_max`。
7. （可选，A/B）fixed target：把 T 钉死成常量、关闭自适应评估，必须 `< T_max`， 且不能与 floor target 同时给。
8. endpoint padding：只影响输出 headline，不要为了稳定性乱降。

**一次只改一个参数，每次 2–4 分钟，不切歌。**

## 3. Profile 梯度

| Profile             | 适用               |  capacity |    T_max | startup target | stall cap | 事件触发阈值 | 说明                   |
|---------------------|--------------------|----------:|---------:|---------------:|----------:|-------------:|------------------------|
| L0 极限低延迟       | LAN，干净          |      90ms |     70ms |        10–11ms |      44ms |         30ms | 只建议 LAN，不建议弱网 |
| L1 低延迟默认       | LAN / 5G           | **110ms** | **90ms** |       **11ms** |  **44ms** |     **30ms** | 当前默认               |
| L2 5G 稳健          | 5G 有间歇 stall    |     160ms |    140ms |           15ms |      80ms |         30ms | 兼顾延迟与 burst       |
| L3 公网/弱网        | 高抖动、可接受延迟 |     220ms |    200ms |           20ms |     120ms |         30ms | 不建议作为默认         |
| L4 2.4G best-effort | 2.4G               |     260ms |    240ms |           20ms |     120ms |         30ms | PCM10；仍可能有 drop   |

注意：

- L0/L1 的 T_max 只限制 target，不会把 clean target 抬高。
- L2/L3/L4 的 stall cap 必须 `< T_max`。
- **capacity 500ms 不作为默认**；它放宽病理护栏，收益边际。
- 弹性容量未实现（见 [known_issues.md](known_issues.md)）；固定中等容量更简单。

## 4. ptime 对 stall 判定的影响

stall 门的 **权威单位是毫秒**（`--stall-threshold-ms`）：

```text
-1（默认）  => auto = max(5 × packet_ms, 15ms)
 0          => 关检测（裸 RFC 3550）
>0          => 精确物理门；显式就是显式，**不套 15ms 地板**
```

auto 取值：

| ptime | 500pps? | stall 检测阈值（auto） |
|------:|--------:|-----------------------:|
|   2ms |     500 |                   15ms |
|   5ms |     200 |                   25ms |
|  10ms |     100 |                   50ms |

这意味着：

- auto 的 15ms 地板不是随便定的：2ms 槽上 5 个包周期只有 10ms，而一次正常采集块 的串间空档约 7–11ms；没有地板会把稳态发送误判成断流。显式值
  `>0` **不套**这个 地板（`10` 就是 10ms），但会与采集块成串间隔重叠，启动期打一次
  `event=client.stall_gate_below_floor`；除非做 A/B，不建议低于 15ms。
- 2.4G PCM10 的 auto 门是 50ms，35–50ms 延迟可能 **不算 stall**，只进 tail/arrival；
- stall 事件触发的 30ms 阈值与 stall 检测阈值独立；
- 2.4G 需要 capacity 260ms / stall cap 120ms 时，stall 仍可能漏检一部分。
- core 内部 C++ 兼容包周期字段只在毫秒字段为 auto 哨兵时回退（见
  [configuration.md](configuration.md) §7.3）；默认 5.0 与 auto 公式等价，C API 不暴露该字段。

## 5. 每个参数怎么调

### capacity

- OOW 高、target 贴 T_max、drop 大 → 加 capacity；
- 加容量后 clean T 不变，但 burst 峰值会更高；
- 不要为了 clean 高 target 加容量，那不是容量问题。

### startup target

- 只影响第一次开播；
- 11ms 在 5ms 槽会向上取整到 15ms；
- 不要把它当运行期 floor。

### floor target（高级 opt-in）

`--floor-target-ms <ms>` 是 **手工硬下限**，默认 `0` = 关闭（生产默认无行为变化）。

- **仅 u64 exact-media 生产路径**；u16 legacy 是冻结路径，完全忽略本项（配置 >0 时在 确认 u16 会话后只打一次
  `event=playout.floor_target_ignored`，不拒绝该选项）。
- `>0` 时 u64 每次 target 评估取 `effective_floor = max(几何地板, 漂移地板, 本值)`，并且 u64 起步/prefill/reset 的 target
  也抬到本值——不会先低深度开播再等第一次评估补抬。
- 它是“手动延迟地板”， **不是自动 profile**：会持续抬高稳态延迟，不随链路自适应。 不是 `--startup-target-ms`
  的替代（后者只影响起步，不是运行期硬下限）。
- **不**影响 drift 估计/drift 地板诊断/FF、 **不**改速率执行器、 **不**新增评估节拍 （仍是 5s 网格 + stall 事件触发）、
  **不**改 clean/fall/reserve/C2/stall cap/high_water。
- 必须严格小于 `T_max = capacity − 20ms headroom`（默认 110ms 容量 ⇒ 90ms）。
  `>= T_max` 在启动/连接时明确报错拒绝， **绝不静默钳制**；负值/非有限值拒绝。 该约束只作用于 u64 路径。
- 适用场景：已经知道某条 u64 链路需要固定最低延迟余量、又不希望把它做成自动策略； 正常调参优先用 capacity/stall
  cap，不要默认打开它。
- 例：`--floor-target-ms 20` 表示 u64 target 永不低于 20ms；clean 链路上 T 会 稳定保持在 20ms（不再回落到 drift floor 的
  18ms），burst 时仍可被抖动项抬高。

### fixed target（高级 opt-in，A/B 基线）

`--fixed-target-ms <ms>` 把 T 钉成一个 **毫秒常量**，默认 `0` = 自适应（不改变 任何基线行为）。`>0` 时：

- 关闭整个自适应评估：5s 网格、stall 事件触发、涨/跌票、reserve、漂移地板都不运行；
- 起步/prefill/reset target = `slots_for_ms_ceil(fixed_ms)` 槽，只受结构容量
  `capacity−1` 约束（ **不套** `capacity×2/3` 起步比例）；
- 必须严格小于 `T_max`（默认 90ms），否则启动/连接拒绝；负值/非有限值拒绝；
- 与 `--floor-target-ms` **互斥**；`--startup-target-ms` 会被忽略并 warn 一次（test-only 强制槽钩子同理 inert）；
- 低于几何地板只 warn（`event=client.fixed_target_below_floor`），不拒绝、不抬升—— 这种配置下每拍欠载是预期代价，适合 A/B
  对照而不是产品档位。

旧布尔 `--playback-fixed-target` 已硬切移除，它固定是 **4 槽**（与 ptime 无关）。按 ptime 换算成毫秒的等效值（旧 4 槽 →
`--fixed-target-ms`）：

|       ptime（槽宽） | 旧 4 槽等效 | 说明                              |
|--------------------:|------------:|-----------------------------------|
|     2ms（PCM 默认） |         8ms | `--fixed-target-ms 8`             |
|               2.5ms |        10ms | `--fixed-target-ms 10`            |
| 3.65ms（旧 master） |      14.6ms | 旧 4 槽 ≈ 14.58ms，取 15ms 更保守 |
|   10ms（Opus 默认） |        40ms | `--fixed-target-ms 40`            |
|                20ms |        80ms | `--fixed-target-ms 80`            |

GUI 的 `settings_version=1` 只写毫秒固定目标；CLI 与 C API v1 也只有毫秒口径。 做"自适应到底有没有用"的 A/B 时，建议选与当前
clean T 接近的固定值，否则差异会混入延迟档位变化。

### stall 门（`--stall-threshold-ms`）

- 默认 `-1` = auto（`max(5 × ptime, 15ms)`），与旧默认逐位一致，不要随手改；
- `0` 只用于 A/B“stall 剔除到底有没有用”（所有间隙进 J，回到裸 RFC 3550）；
- 精确 `>0` 只在明确知道该链路的物理到达间隙时使用；`10` 这类低于 15ms 的值 会按原值生效，但会与正常采集块成串间隔重叠，启动期有
  `event=client.stall_gate_below_floor` 警告，稳态发送可能被误判成 stall；
- C API 只暴露毫秒门；GUI 已改用毫秒门，CLI 没有包周期入口。Core 仅接受解析后的 毫秒值，不再保留包周期兼容字段。

### stall cap

- target 在 burst 中贴 T_max、drop 但 OOW=0 → 可适度加 cap；
- cap 必须 < T_max；
- cap 太高会把 burst 延迟拖长；
- 单次 111ms stall 下，stall cap 44ms 与 120ms 的 drop 可能相同，因为 high_water 先触发。

### stall 事件触发评估

- 默认 30ms / 1000ms（`--stall-event-eval-threshold-ms` /
  `--stall-event-eval-interval-ms`）；
- 阈值要高于 clean 段最大 stall（当前 clean 5G max 18.9ms，留裕量）；
- 不要给事件触发加一次性锁；电平 + 1s 限速 + 无效评估不改变 target，就是正确语义；
- 事件触发只提前评估，不绕过 25ms/eval 涨帽，也不推进或重排 5s 网格相位；
- 阈值 0 关闭；启用事件触发时最小间隔必须 >0。

### endpoint padding

- 只影响输出 headline，不影响 target；
- 默认 1.5（`--endpoint-padding-periods`）；降到 1.0 只有约 3.5ms 收益， 且零 endpoint 余量；
- 不为稳定性调 padding。

### rate control / conceal / high_water

- 保持默认；
- 不要为了 2.4G 关闭 high_water；
- 不要用更大缓冲去“修复”采集侧源断档；那只会抬高延迟，不恢复样本 （见 [known_issues.md](known_issues.md) 第 2 项）。

## 6. 怎么看日志决定下一步

| 现象                              | 结论                | 动作                                             |
|-----------------------------------|---------------------|--------------------------------------------------|
| target 贴 T_max，OOW 高           | capacity 不够       | 升 L2/L3/L4                                      |
| target 贴 T_max，OOW=0，drop 大   | rise/stall 覆盖     | 看 stall cap/事件触发，不要只加 capacity         |
| target 不高但 drop 大             | high_water/瞬态     | 先看 drop_frames 和 timestamp，不要乱加 capacity |
| clean target 高                   | floor/block/arrival | 查端点/capture，不要调 capacity                  |
| 切歌 source gap                   | capture 时间线断层  | 采集侧问题，不是 target 调参                     |
| `event_eval_count` 很多但 rise 少 | 事件触发多为 no-op  | 正常，不要加锁                                   |
| 2.4G OOW=0 但 drop 仍多           | 深 stall 覆盖残差   | 接受 best-effort，或升 stall cap（边际递减）     |

## 7. 推荐命令

以下参数追加到 `aqua_client_cli` 命令行。完整参数语义见 [cli.md](cli.md)，默认值见
[configuration.md](configuration.md)。

### L1 默认（LAN/5G）

```powershell
--capacity-ms 110
--startup-target-ms 11
--stall-peak-cap-ms 44
--stall-event-eval-threshold-ms 30
--stall-event-eval-interval-ms 1000
```

### L2 5G 稳健

```powershell
--capacity-ms 160
--startup-target-ms 15
--stall-peak-cap-ms 80
--stall-event-eval-threshold-ms 30
--stall-event-eval-interval-ms 1000
```

### L4 2.4G best-effort（PCM10）

```powershell
--capacity-ms 260
--startup-target-ms 20
--stall-peak-cap-ms 120
--stall-event-eval-threshold-ms 30
--stall-event-eval-interval-ms 1000
```

## 8. 不要做的事

- 不要把 capacity 500ms 设成全局默认；
- 不要把 stall cap 120ms 设成所有链路默认；
- 不要做弹性容量（当前收益不足）；
- 不要给事件触发加一次性锁；
- 不要改 clean/fall/high_water/floor；
- 不要把 `--floor-target-ms` 当自动 profile 或默认打开；它只服务 u64“必须固定 最低延迟”的高级场景，会永久抬高延迟；u16
  冻结路径配置它不会生效（只有一次性诊断）；
- 不要把 `--fixed-target-ms` 当产品档位：它关闭全部自适应评估，只用于 A/B 基线； 与 floor target 同时给会被拒绝；
- 不要用 per-packet 高分位替换 tail；
- 不要把 2.4G 的 drop 追到 0；
- 不要用加大缓冲去修采集侧源断档。

## 9. 一句话

```text
先 capacity，再 stall cap，再事件触发评估；
clean 目标不动，burst 才加延迟；
2.4G 接受 best-effort，LAN/5G 保持低延迟。
```
