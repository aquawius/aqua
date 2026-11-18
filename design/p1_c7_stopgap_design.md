# P1 — C7 止血设计（拆触发器 + 几何兜底 + 观测）

> 状态：**修订稿 v2（按实现 Agent 审核 R1/R2/R3 + C1/C2 修订），待复核 + 用户批准。批准前不动实现代码。**
> 上游：`design/adaptive_latency_baseline.md` §8（e62be91，权威；首轮 20s 勘误已修）、
> `design/c7_root_cause_brief.md`（017ed94）、`temp/rj_*` 测量（77ce1a7）。本稿只覆盖 P1；P2/P3 边界见 §1.3。
> 定位：**P1 = 拆触发器 + 几何兜底 + 观测，不是 WiFi 低延迟方案。**
> 纪律：红→绿、单独提交、全量 ctest ×3、0 disabled、RT 契约、u16 逐字冻结。
> 基线口径：20s/20ms 归 P2；P1 只验结构判据（§10.1）。e62be91 已把首轮 243 行勘误指向
> 第二轮 :251-254/:271-272；本稿以此为准。

## 1. 目标、非目标、边界

### 1.1 目标（P1 出口）

1. 删掉 `loss_events → T+1` 快攻：乱序/丢失不再经控制律把 T 顶到 cap。
2. `T_max = cap − headroom`（10 槽，单点；**仅 u64**）：即使 T 到顶，窗仍有 10 槽前向余量。
3. F2 前向重锚：H 冻结、A 不可达时，落点 `max(H, A_frames) − T`，re-prefill，打破自激。
4. F5 高水位用 `bl_ewma`：干净段 T 阶跃 + 采集突发的误 drop 归零。
5. 观测一次补齐：drop 分支/五量、play floor、A−H、consecutive_oow、T_max/headroom、po state。

### 1.2 非目标（明确不做）

- 不修 P2：late/BL 闭环、−2 槽/s 快降、探底、S10 乱序回填、容量/窗口解耦（F4）、
  直方图 64→256、stall_cap、block/tail 去重、FEC。
- 不改降侧机制（fall 阈值/投票/摆率）——P2。
- 不改 u16 路径任何行为（七条边界 + `RestartUnderrunRecovery`）。
- 不改 P1.1b 状态机语义（除 F2 的 DropToTarget 落点/re-prefill）、P0.6a 分类、PI/FF/地板参数。
- 不新增生产诊断协议；diag 只在现有 po/C API/JNI/Kotlin 链路末尾追加。

### 1.3 P1/P2 分界（写死）

| 项 | P1 | P2 |
|---|---|---|
| 乱序→T | 删快攻（不再触发） | gap 回填/乱序甄别（S10） |
| T 估计 | 现状（被低估） | tail/gap 修正 + 直方图/stall_cap |
| 降侧 | 不动（0.1 槽/s） | −2 槽/s 快降 + 探底，20s/20ms |
| 容量 | ring 55 槽、T_max 45 安全帽 | ring 300ms + 独立接受窗（F4） |
| jitter 质量 | 只验结构（不锁死） | late/BL 闭环，miss 预算 |

## 2. 失效链（一屏，来自 §8 测量）

- 窗几何：`[P, P+cap)`，`P=H−T` → 前向余量 `cap−T`。T=53 时余量 2 槽 < 采集突发 5 槽。
- 触发器：乱序瞬态 seq gap → `gap_events++`（`jitter_estimator.cpp:259-282`，不等待回填、
  永不撤回）→ 快攻 `T+1/事件`（`playout_controller.cpp:511-519`）→ 1.24s T 顶 53
  （实测 U[0,50]、代理 drop_loss=0）。
- 锁死：首个 OOW → H 冻结（`packet_store.cpp:193-198`）→ A 以 500 槽/s 漂
  （`playout_controller.cpp:183-190`）→ DropToTarget 锚 H−T（`:1224`）→ 窗上界 ≤H+55
  → A−H>55 后 100% OOW → 自激（epoch=drop）。
- P1 拆的是"触发器 + 锚错参考系"；P2 修的是"测量被低估 + 降侧/容量"。

## 3. 改动 1：删 loss 快攻

**文件**：`aqua_core/src/audio/playback/playout_controller.cpp:511-519`；
头文件删除 `last_loss_events_` 成员。

**行为**：

- 删除整段 `if (input.loss_events > last_loss_events_) { ... current+1 ... }`。
- `TargetInput.loss_events` 保留，仅用于 `loss_clean`（`:551`）与诊断；
  `target_eval_loss_events_` 保留。
- `target_changes_` 不再因 loss 增加。

**为什么**：T 是 jitter buffer，不是丢包计数器；1% 随机丢包不抬 tail/gap（差分定义），
加深缓冲救不回已丢包。1.24s 零丢包锁死证明乱序也会触发，必须删。

**RT**：纯删除；无新原子；无分配。

**测试**：`LossEventsDoNotRaiseTarget`（§9.1-6）。

## 4. 改动 2：T_max = cap − headroom（单点）

**文件**：

- `aqua_core/include/aqua/audio/playback/playout_policy.h`：
  `PlayoutPolicyConfig` + `std::uint32_t target_headroom_slots = 10;`；
  `target_ms_for` 第 5 参 `capacity_ms` → `max_target_ms`
  （`hi_ms = std::max(lo_ms, max_target_ms)`）。
- `aqua_core/src/audio/playback/playout_controller.cpp` `update_target`：
  ```cpp
  // R1：u16 冻结——只有 u64 用 cap−headroom；u16 保留旧 hi = cap−2*packet。
  const auto headroom = policy_.config().target_headroom_slots;
  const auto max_target_slots = has_u64_media()
      ? (capacity_slots_ > headroom ? capacity_slots_ - headroom : 1u)
      : (capacity_slots_ > 2 ? capacity_slots_ - 2 : 1u);
  const auto max_target_ms = has_u64_media()
      ? static_cast<double>(max_target_slots) * packet_ms()
      : capacity_ms() - 2.0 * packet_ms();   // u16 原 hi，逐位保留
  ```
  传给 `target_ms_for`；`hold_cap_frames()` 保持用真实 `capacity_ms()`（T≤45 时 hold 预算 18ms）。

**R1 硬约束（审核新增）**：`update_target` 在 `:583-584` 对 **u16/u64 都调** `target_ms_for`；
`has_u64_media()` 分支只影响 `effective_floor_ms`（`:546-579`），公式调用本身**没有 u16 守卫**。
若直接把第 5 参换成 u64 的 45 槽，u16 的 hi 会从 `cap−2=53` 变成 45，违反 u16 冻结。
必须按路径取 `max_target_ms`，并加 `U16TargetHiUnchanged` 边界测试（§9.2）；
diag `tmax/hr` 如实上报路径值（u64 45/10，u16 53/2）。

**语义**：55−10=45 槽=90ms；前向余量 10 槽=20ms（5 槽突发 + 2–3 槽抖动 + 1 槽阶跃）。
T_max=45 是 **P1 安全帽，不是产品常数**；S10 修正后 100ms jitter 需 ~56 槽 > cap 55
→ P2 F4（§8 口径）。

**注意**：`effective_floor` 仍优先于 `max_target_ms`（`target_ms_for` 的 `hi=max(lo,hi)`）；
P1 当前 floor 11ms < 45，安全。P2 修正 block/floor 后必须重新协调 T_max/容量，不在 P1 处理。

**测试**：`TargetMaxClampsToCapacityMinusHeadroom`、`StoreWindowAtTEqualsCapMinusTwoRejectsBurst`。

## 5. 改动 3：F2 前向重锚

**文件**：`playout_controller.cpp:1222-1248`（DropToTarget 动作）；
`playout_controller.h`（reason/计数）；reason 枚举可放 policy/controller 头。

**公式（量纲统一）**：

```text
A_slot   = last_seen_extended_              // 槽
A_frames = A_slot * F
H        = content_head                     // 帧 = media_frontier + F
T_frames = current_target_packets_ * F
forward  = frontier_empty && T_slots < cap
           && A_frames − H > (cap − T_slots) * F
p_target = forward ? A_frames − T_frames : H − T_frames   // clamp 0
```

- **不要**写成 `max(H, A−T)`；正确是 `max(H, A_frames) − T_frames`。
- 实现用**加法**避免下溢：`A_frames > H + (cap − T_slots) * F`（不要先做 `A_frames − H`）。
- `frontier_empty` 已由 `:1149-1150` 计算；只有它成立才前跳，store 有健康内容时不丢。
- 不变式（审核确认）：前跳后 floor=p_target/F=A_slot−T_slot，窗上界
  `floor+cap = A_slot+(cap−T_slot) > A_slot` → **A 及后续包必在窗内，H 必解冻**；
  与 p_target 是否 >H 无关。
- 真断流 A 停 → A≈H → 谓词假 → 退化旧 `H−T`；marker/SourceSilence（`:1166`）优先于
  Starved（`:1199`），F2 不抢跑。

**clamp 顺序（关键）**：

1. `p_target = forward ? A_frames−T_frames : H−T_frames`（clamp 0）。
2. `fam = first_available_media()`；`if (fam && p_target < *fam) p_target = *fam;`（只上抬）。
3. **前跳分支不得执行** `if (p_target > content_head) p_target = content_head;`
   （`:1228-1230`）——锁死时 A−T>H，这一句会把 F2 压回 H，F2 归零。
   正常分支 `p_target=H−T<H`，该 clamp 冗余，可只对非 forward 保留或删除并加断言
   `p_target <= std::max(content_head, A_frames)`。

**前跳后**：

- `started_ = false`（re-prefill，**不 fast_start**）；本拍输出静音（现有 `hold/ss/drop`
  路径）；下一拍 `ready` 要求 BL≥T，新包到达后走 `!started_` 的 `P=H_new−T` 开播。
- `fast_start_ = false`；`drop_frames_ = |p_target−p_entry|`；`epoch++`
  （`reanchor_to_media` 既有）；`consecutive_oow=0`、`consecutive_plc=0`。
- 新增 `DropReason::ForwardReanchor` + `forward_reanchor_count_`；`last_drop_reason_`
  发布给 po。
- `first_available` 为空（锁死期 store 空）→ 不 clamp；新包到达后窗跟随 A。

**DropReason（C1，完整枚举）**：

```cpp
enum class DropReason : std::uint8_t {
    None = 0,
    HighWater = 1,        // :1210-1211
    StarvedOow = 2,       // :1205 的 oow 支
    StarvedStuck = 3,     // :1205 的 stuck 支
    HoldTimeout = 4,      // :1205 的 hold 预算耗尽支
    ForwardReanchor = 5,  // F2
};
```

- **每个 drop_beat 触发源都写 `last_drop_reason_`**：Starved 三支、high_water、F2；
  不能只在 F2 赋值（否则字段 40 永远是 F2/陈旧值）。
- 可合并为 `{None, HighWater, Starved, OutOfWindow, ForwardReanchor}`；P1 保留细分便于归因。
- po `drop_r` / C API `last_drop_reason` / RT 日志同源。

**RT**：`last_seen_extended_` 原子读；`first_available_media()` 已在 DropToTarget 路径
（O(cap)=55）；无分配/锁；日志只在 `AQUA_CLIENT_RT_DEBUG_LOG`。

**测试（硬回归）**：`ForwardReanchorUsesArrivalHeadAndBypassesHClamp`（真 controller+store，
T=cap−2，H 冻结，A−H>cap−T；**旧 clamp 下必失败**：media 不前进/继续 OOW；
新代码 media 前进、epoch 有界、re-prefill 后出声）。

## 6. 改动 4：F5 高水位用 bl_ewma

**文件**：

- `playout_controller.h/.cpp`：`std::atomic<double> bl_ewma_ms_{0.0}` +
  `void note_bl_ewma_ms(double)`；`pull` 的 `high_water`（`:1156-1161`）改用该值。
- `playout_store_stage.cpp`：`actuator_.update(...)` 之后
  `controller_->note_bl_ewma_ms(actuator_.bl_ewma());`（u64；u16 分支 high_water 不生效，
  调用无害）。
- `snapshot_view` 已有 `bl_ewma`；po 不重复加。

**判据**：

```cpp
const auto target_ms = current_target_packets_ * packet_ms();
const auto high_water = u64_media && started_
    && bl_ewma_ms_.load(relaxed) > target_ms + high_water_ms; // max(10, gap_p99)
high_water_beats_ = high_water ? high_water_beats_ + 1 : 0;
// 2 拍保持
```

- 75ms EWMA 滤掉 5 槽突发；T 阶跃 2ms 的 PI 滞后被平滑；持续 20ms 积压仍在 ~2 拍内检出。
- `bl_ewma` 在 hold/ratchet 冻结、Reset 重播种为 T（`rate_actuator.h:28-30`）→ 锁死/静默期
  不会误火。
- `high_water_ms` 仍 `max(10ms, arrival_gap_p99)`；不把 `gap_p99` 当 burst。

**测试**：`HighWaterUsesBlEwmaAndIgnoresBurst`（T 阶跃 + 5 槽突发→不 drop；持续 20ms→drop）；
干净 10min 零 drop。

## 7. 改动 5：观测一次改净

### 7.1 po 新增字段（末尾追加，C API 32→40）

| # | 字段 | 类型 | 语义 |
|---|---|---|---|
| 33 | `playout_state` | u32 | PlayoutState 0–6 |
| 34 | `play_floor_slot` | u64 | `PacketStore::play_floor()`（非几何 floor；与 play_sequence 同宽） |
| 35 | `arrival_ahead_slots` | i64 | `frontier − media/F`（A−H；锁死最早期指标） |
| 36 | `consecutive_oow` | u32 | `consecutive_out_of_window_` 瞬时 |
| 37 | `max_target_slots` | u32 | T_max（u64 45 / u16 53，见 §4 R1） |
| 38 | `target_headroom_slots` | u32 | headroom（u64 10 / u16 2） |
| 39 | `forward_reanchors` | u64 | F2 计数 |
| 40 | `last_drop_reason` | u32 | DropReason（§5 C1） |

- 命名避冲突：po 现有 `floor` 是**几何地板**（`snapshot_view.cpp:367`），新的 play floor
  用 `pfloor`（C API `play_floor_slot`）。
- **R2**：`PacketStore` 目前**没有**公开 `play_floor()` 读取器（只有 `media_frontier()`、
  私有 `play_floor_`/`have_play_floor_`、advance/reanchor）。需显式新增：
  ```cpp
  [[nodiscard]] std::uint64_t play_floor() const noexcept { return play_floor_.load(relaxed); }
  [[nodiscard]] bool have_play_floor() const noexcept { return have_play_floor_.load(relaxed); }
  ```
  diag 取值 `have_play_floor() ? play_floor() : 0`；§9.1-8 覆盖。
- `ah` 可由现有 `frontier/media` 算，但落地 floor 不可见，故加 `play_floor_slot` +
  `arrival_ahead_slots`。
- `state`/`drop_r` 映射：`PlayoutState`/`DropReason` 枚举值；Kotlin 用 Int；渲染用名字。

### 7.2 链路（一次改净）

- `client_diagnostics_snapshot.h` `PlayoutWindow` +8；`client_runtime.cpp` 快照填充
  （`po.*`，`:1660-1690`）。
- `snapshot_view.cpp` po 组：`state=`、`pfloor=`、`ah=`、`oow_now=`、`tmax=`、`hr=`、
  **`freanc=`**、`drop_r=`。
  - **R3**：`snapshot_view.cpp:375` 已有 `.field("fwd", po.forward_jumps)`（稳态前推），
    F2 计数不能再用 `fwd`；文本键改 `freanc`（C API 成员 `forward_reanchors` 不变）。
  - 其余新键（`state/pfloor/ah/oow_now/tmax/hr/drop_r`）实现时 grep 确认无重名；
    `state` 在其他组出现，po 组内是独立 FieldBlock，无冲突。
- `aqua_capi.h` struct +8、`AQUA_STORE_DIAG_FIELD_COUNT 40`；`aqua_capi.cpp` 映射。
- JNI `aqua_jni.cpp` `static_assert(AQUA_STORE_DIAG_FIELD_COUNT == 40)` + values
  （顺序对齐 `aqua_store_diag_t`）。
- Kotlin `AquaStoreDiag.kt` `EXPECTED_FIELD_COUNT = 40` + 8 字段（ms 量 µs 规则不变；
  slot/u32 原样）。
- Android 构建用户侧验证；本仓 `static_assert` 编译期守护。

### 7.3 RT 日志（debug-only）

在 `drop_beat` 分支加 `#if AQUA_CLIENT_RT_DEBUG_LOG` 一行：

```text
playout drop: reason={} H={} P={} fam={} p_target={} A={} T={} epoch={}
```

（五量：H/P/fam/p_target/A；T/epoch 辅助）。生产宏关闭，不违反 RT 契约。

**测试**：C API/JNI static_assert 编译；`PlayFloorAccessorMatchesReanchor`；po 字段渲染 40；
Kotlin 构建用户侧。

## 8. 测试钩子（可选，test-only）：强制 T

**目的**：删快攻后任何注入都无法经控制律把 T 顶到 cap（desired max ~26 槽）；
F2 的 e2e 需要确定性 T=cap−2。

**改动**：

- CLI `--jb-test-force-target-slots <n>`（0=off，默认 0，help 标 **test only**）。
- `ClientRuntimeConfig::jb_test_force_target_slots`；`setup_playback` 调
  `playout_store_->set_test_forced_target_slots(n)`；`update_target` 在发布
  `arrival_gap_p99_` 后：
  ```cpp
  if (const auto forced = test_forced_target_slots_.load(relaxed); forced != 0) {
      const auto cap = capacity_slots_ > 2 ? capacity_slots_ - 2 : 1u;
      current_target_packets_.store(std::min(forced, cap), relaxed);
      ++target_changes_;
      return; // 绕过 eval/快攻/降侧
  }
  ```
- 只影响 T 设定值；播放头/窗/掩盖不变；RT 安全（push strand 原子读）。
- 测试：`ForcedTargetTestHookCapsToOldGeometry`（n=53 → T=53；set 0 → 恢复正常）。
- e2e：`forced=53` + 干净 LAN 60s → 复现 C7（帧冻结/epoch=drop）→ F2 恢复
  （media 前进、epoch 停、clear 后出声）。

**注**：若评审认为 P1 不宜加 CLI，可删本项，硬回归保留 §9.1 的 controller+store
集成单测；e2e F2 覆盖降级为附加场景。

## 9. 单测清单（先红后绿）

### 9.1 硬回归（P1 必须）

1. `ForwardReanchorUsesArrivalHeadAndBypassesHClamp`：真 controller+store，T=cap−2
   （policy `initial_target_ms=106` 或 forced hook），H 冻结、A−H>cap−T；
   旧 clamp 下 media 不前进/继续 OOW → 失败；
   新代码 p_target=A−T、started_=false、media 前进、re-prefill 后出声。
2. `StoreWindowAtTEqualsCapMinusTwoRejectsBurst`：真 store，T=53，5 包突发；
   第 3+ 包 OOW；H 冻结；A 前进。
3. `ForwardReanchorOnlyWhenFrontierEmptyAndUnreachable`：H>P 有内容→不前跳；
   A≈H（真断流）→H−T。
4. `ForwardReanchorRePrefillsBeforePlaying`：前跳后第一拍静音/holding，新包到达后
   P=H_new−T 开播，不 fast_start。
5. `TargetMaxClampsToCapacityMinusHeadroom`：tail/stall/block 高 → T≤45；floor 11<45；
   `target_ms_for` max。
6. `LossEventsDoNotRaiseTarget`：loss_events++ → T 不变；tail 涨 → T 涨。
7. `HighWaterUsesBlEwmaAndIgnoresBurst`：T 阶跃+5 槽突发→不 drop；持续 20ms→2 拍 drop。
8. `PlayFloorAccessorMatchesReanchor`：store play_floor 与 reanchor 同步；po 可读。

### 9.2 回归（必须仍绿）

- P1.2d/f 的 11 个地板/降档测试（期望值不变；T_max 45 不触及）。
- P1.1b 状态机、P0.6b/c 边界、`RestartUnderrunRecovery`、u16 七条边界。
- **`U16TargetHiUnchanged`（R1）**：u16 路径 `target_ms_for` 的 hi 仍 `cap−2`（53 槽），
  与改动前逐位一致；`has_u64_media()==false` 时不走 45 槽。
- **`target_ms_for` 测试迁移（C2）**：第 5 参语义 `capacity_ms → max_target_ms`，
  以下三处必须重算并显式传旧 hi（或更新期望），不能静默漂移：
  - `playout_clock_policy_test.cpp:158-171`（如 `:165` cap=100/packet=5 的旧 hi=90，
    改后传 90；`:171` cap=30 传 20）；
  - `playout_target_test.cpp:278-281`（cap=110/packet=2 旧 hi=106，传 106）；
  - `playout_stall_term_test.cpp:30-66`（Opus/PCM 各自 `cap−2×packet`）。
- P1.2f `FloorDrivenDescent` 等；T=12；arr2spk。
- 全量 ctest 823+（P1 新增）；×3；0 disabled。

## 10. 验收矩阵

### 10.1 P1 结构判据（jitter/丢包注入；不设质量阈值）

- media 无 >1s 冻结（有到达即前进）。
- epoch 无周期性自增（drop 仅真损伤/真积压）。
- oow ≠ ≈100% 到达率（删快攻后 late 为主，OOW 少见）。
- clear 后 ≤5s 出声（flush settled 2s 起算）。
- T ≤ T_max（u64 45 / u16 旧 53；forced-T 测试场景除外，test-only）；T 单调回落无回升
  （120s 观测窗内持续向 floor 回落）。
- **late%/oow%/PLC% 记录为 P2 基线，不设 P1 阈值**（S10 质量必然不达标）。

### 10.2 场景

| 场景 | 配置 | P1 通过（结构） |
|---|---|---|
| 正常 LAN 120s + 快切 ABC 60s | 无损伤 | P1.2f 无回归：T 12–13、arr2spk ≤30、dfloor 11、reanc/resync 0、无 latch、0 warn/error |
| 1% loss 60s | proxy | 不锁死；media 前进；epoch 不周期；clear ≤5s 出声；T 单调；late/oow/PLC 记录 |
| `delay 0 50` 60s | proxy | 同上；late ~28% 记录（P2） |
| `delay 0 100` 60s | proxy | 同上；late ~48% 记录（P2） |
| forced T=53 + 干净 LAN 60s | test hook | 复现 C7 → F2 恢复：media 前进、epoch 停、clear 后出声 |
| 0.1% / 0.02% 10min | proxy | 不锁死；T ≤ T_max；clear 结构 |
| 干净 10min | 无损伤 | 零 drop；T 稳定；arr2spk 基线；0 warn/error |
| ramp 0→50 10s + 保持 | proxy | 不锁死；T 零净变化；miss/fill 记录（P2） |
| ctest 全量 ×3 | — | 823+ 全绿、0 disabled |
| RT 契约 | — | pull/push 新增无分配/无锁；debug 日志在宏内 |
| diag 链路 | — | C API/JNI static_assert/Kotlin 40；Android 用户侧 |

### 10.3 不承诺

- P1 不承诺 WiFi jitter 的 miss/PLC 预算（P2 S10+late 闭环）；不承诺 20s/20ms（P2 快降）。
- P1 不承诺 delay 0 100 的音质（late ~48% 是几何必然）。

## 11. 风险与回退

- F2 re-prefill 实测预计 **~1–2 拍**（新包到达即 BL≥T；`~T` 是保守上界）；测试覆盖；
  若实际过长，P2 调落点/预填充。
- H clamp 改动的正常路径：p_target=H−T<H，无行为变化；断言守护。
- T_max 45 与 floor：P1 floor 11<45；P2 修正后必须重协调（设计已标）。
- 强制 T 钩子：默认 0；help 标 test only；不写文档/Android；可删。
- diag 40 字段：C API/JNI/Kotlin 同批；static_assert；Android 用户侧。
- 高水位 EWMA：1 拍滞后（stage 更新顺序）；2 拍判据覆盖；hold/Reset 冻结。
- 删快攻后 1% loss T 不升：C7 触发器消失；质量（PLC）由 P2。
- 回退：五项一个提交；出问题整笔 revert；u16 未动。

## 12. 实施顺序（红→绿，一个提交）

1. 加失败单测（§9.1 1–8、§9.2 关键）。
2. 改动 1（删快攻）+ 改动 2（T_max）→ 绿。
3. 改动 3（F2）→ 绿（硬回归）。
4. 改动 4（F5）→ 绿。
5. 改动 5（diag/C API/JNI/Kotlin）+ 强制 T 钩子 → 编译/单测。
6. 全量 ctest ×3；proxy e2e（§10.2）；LAN 无回归；RT review。
7. 单独提交；用户批准后 push（由用户）。

## 13. 审核结论与闭合（实现 Agent 复核 v2 用）

**R1（u16 冻结）**：已按 §4 守卫修订——`max_target_ms` 按 `has_u64_media()` 分路径，
u16 保留 `capacity_ms()−2×packet`；`U16TargetHiUnchanged` 进 §9.2。

**R2（`play_floor()` 不存在）**：§7.1 显式新增 `PacketStore::play_floor()` +
`have_play_floor()`；diag 未设时取 0；§9.1-8 覆盖。

**R3（`fwd` 重名）**：§7.2 文本键改 `freanc`（`snapshot_view.cpp:375` 的 `fwd` 是
`forward_jumps`）；C API 成员 `forward_reanchors` 不变。

**C1（DropReason）**：§5 完整枚举（None/HighWater/StarvedOow/StarvedStuck/HoldTimeout/
ForwardReanchor），每个 drop 触发源都赋值；字段 40 不再是 F2/陈旧值。

**C2（测试迁移）**：§9.2 列明 `playout_clock_policy_test:158-171`、
`playout_target_test:278-281`、`playout_stall_term_test:30-66` 三处；第 5 参按旧 hi
显式传入或更新期望。

**Q1–Q5 答复**：

1. 替换 `max_target_ms`（同意）+ R1 守卫 + C2 迁移清单。
2. `pfloor` 接受；带 R2 访问器 + R3 `freanc`。
3. 强制 T 钩子进 P1；钳到 **cap−2=53**（C7 复现必需，不是 T_max 45）；test-only 默认 0、
   help 标注、可删。
4. `effective_floor` 优先 T_max（P1 11<45）；P2 修正 block/floor 后重协调。
5. `hold_cap` 保持真实 `capacity_ms()`；T=45→18ms，forced 53→2ms（复现几何不变）。
