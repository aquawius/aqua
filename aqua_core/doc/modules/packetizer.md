# 模块：AudioPacketizer

## 文件

- `aqua_core/include/aqua/audio/packetizer/audio_packetizer.h`
- `aqua_core/src/audio/packetizer/audio_packetizer.cpp`

## 职责

`AudioPacketizer` 位于 Server 的采集 RT 回调与网络发送队列之间：把 **变长、非拥有**的 `AudioBlock` 重切成固定
`frame_count` 的 `AudioFrame`。它只解决分块与序号，不负责 UDP 编码、Session、重传，也不感知 MTU（几何由 Runtime 在启动时 校验）。

## 为什么需要它

采集后端一次回调的块长度不保证等于网络槽尺寸（WASAPI 一次事件可能含多个 packet）。协议要求一个 Audio datagram
恰好承载一个固定几何的 AudioFrame，因此 packetizer 必须留住尚未凑满一帧的尾部。后端只交付真实样本；不存在
"合成静音块"，源停顿由 `CaptureTimeline` 用时间戳跳变表达。

## 输入契约

输入是 `std::span<const std::byte>`（`AudioBlock::data`，仅有 `data` 字段，不带格式信息——格式由 packetizer 构造时确定）
以及可选的媒体时间戳：

1. 字节数必须是 `frame_bytes` 的整数倍，否则整块拒绝；
2. 空输入直接忽略；
3. packetizer 必须已按会话格式与 `frame_count` 构造（`valid()`）；
4. `push(pcm, timestamp, sink)` 的 timestamp 是 pcm 首样本的媒体时间；**仅当 pending 为空时生效**，
   pending 非空表示该块与上一块连续，时间戳由 pending 基准 + 已缓存帧数决定。断流后由
   `CaptureTimeline` 先 `discard_pending()` 再给新基准；
5. 旧的两参 `push(pcm, sink)` 仍可用，时间戳按 `sequence × frame_count` 派生（历史口径）。

## 输出契约

- 每个输出帧恰好 `frame_count` 个 sample frame；
- 每输出一个完整帧 sequence 加一，`timestamp` 是该帧首样本的媒体时间（采样帧）；
- 不足一帧的输入不丢弃，留在内部 pending buffer 等下一次填满；
- sink 在 `push()` 内被同步调用，因此 sink 必须 `noexcept`、非阻塞、不分配（packetizer 用 `static_assert` 强制检查）。

## 数据流

```text
Capture 回调
      │ AudioBlock(span)
      ▼
AudioPacketizer::push
      │
      ├── 拼上 pending 尾部 + 新输入
      │
      ├── 凑满 frame_count ──► sink(AudioFrame) ──► AudioFrameQueue::push
      │                          sequence++
      │
      └── 不足 frame_count ──► 留在 pending
```

一次 `push()` 可以产生 0、1 或多个完整帧；一个完整帧也可以由相邻的多个 block 拼成。

## sequence 语义

sequence 对应 **完整的 PCM sample-frame slot**，不是 datagram 次数，也不是字节偏移。它单调递增，由 packetizer 分配，与
capture 流的生命周期无关——因此采集端点切换不会重置 sequence，client 只看到一次 packet gap。

## 计数器

| 计数器                      | 含义                                                   |
|-----------------------------|--------------------------------------------------------|
| `input_blocks`              | 进入 `push()` 的块数（**含随后被拒的未对齐块**）       |
| `input_bytes`               | 进入 `push()` 的字节数（同上，含被拒块）               |
| `frames_emitted`            | 已输出的完整帧数（= 当前 sequence）                    |
| `rejected_unaligned_blocks` | 因未按 `frame_bytes` 对齐被拒的块数                    |
| `pending_discards`          | 因采集端点切换丢弃的 pending 半帧次数（保留 sequence） |

对账时要注意 `input_bytes` 包含了被拒块的字节，不能直接用它减去"已发送字节"来推算丢失量。

## 并发与 RT

packetizer 属于采集 RT 侧，只允许一个生产者顺序调用 `push()`，内部不加锁；`pending_` 在构造时一次性分配，运行期不分配。

## 切换时的 pending 残留

采集端点切换（`CaptureManager` 的 switch 事务）会 stop 旧流再 start 新流。跨越切换点时 packetizer 里可能残留半个旧设备的帧，
若不清理由新设备的 PCM 补齐会拼出混合两条时间线的一帧。事务空档期（旧流已 stop、新流未 start、无生产者）由 `ServerRuntime`
经 `CaptureManager::set_producer_gap_hook` 挂钩调用 `discard_pending()` 丢弃该残留。

- `discard_pending()`：丢弃未凑满一帧的 pending 尾部， **保留 sequence 与其余计数器**（时间线不变式禁止 seq 重置）， 并递增
  `pending_discards`；只能在生产者停止后调用。
- `reset()`：全部状态归零（含 sequence），仅用于全新会话， **不能用于设备切换**。

## 测试重点

`tests/audio/packetizer/` 覆盖：单 block、多 block 拼帧、一次 push 产生多帧、尾部 pending、未对齐输入、sequence 连续性， 以及
sink 不消费时 packetizer 自身行为保持确定。

## 时间线标记帧（S6）

`emit_silence(timestamp, slots, sink)` 是 packetizer 的第二个出口：从显式时间戳起交付
`slots` 个 `kind=SilenceMarker` 的 F 帧（内部用构造期分配的零缓冲，`PCM_U8` 填 0x80）。
它会先丢弃 pending 尾部——旧时间线的半帧不能和静默拼在一起。

它只被 `CaptureTimeline` 在源静默期调用；sequence 与 `frames_emitted` 照常推进，因此
"标记帧占 slot"这件事对下游完全透明。