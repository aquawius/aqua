# 模块：MediaEncoder / MediaDecoder（编解码边界）

## 职责

把"媒体编码"从时间轴、传输、抖动缓冲里隔离出来的唯一一层：

```text
CaptureTimeline ── F 帧 PCM + timestamp ──► MediaEncoder ── 编码 payload ──► Dispatcher
UdpClient ── 编码 payload + seq ──► MediaDecoder ── F 帧 PCM ──► JitterBuffer
```

- 服务端：`AudioNetworkDispatcher` 在 wire 打包前调用 `MediaEncoder::encode()`；
- 客户端：`ClientRuntime` 的 UDP receive 回调里先 `MediaDecoder::decode()`，再 `JitterBuffer::push()`；
- `JitterBuffer`、`TargetController`、concealment **始终只见 PCM 槽**，不感知 codec。

## 契约（不变量）

| 项 | 约定 |
|---|---|
| 媒体时长 | 每个 payload 恒对应 **F 个 sample frame**；只有 payload 字节数随 codec 变化 |
| encode 输入 | `AudioFrame`，`data` 必须恰为 `F × frame_bytes` |
| decode 输出 | 恰好 `F × frame_bytes` 字节；否则返回空 span（失败） |
| 失败语义 | 空 span = 失败；调用方丢弃并计数，**不得**回退到另一种 codec |
| span 生命周期 | 只在下一次 `encode()` / `decode()` 或对象析构前有效 |
| 线程 | encode 在 dispatcher worker；decode 在 UDP receive strand。均非音频 RT 线程 |
| 构造 | 工厂只接受合法几何；不支持的 codec 返回 `nullptr` |

PCM passthrough 实现是**零拷贝**的：返回的 span 直接指向输入 payload/PCM。

## 几何与 F

`MediaCodecKind` 目前只有 `Pcm`（passthrough）与预留的 `Opus`。`F` 由会话协商，编解码器不自行改变媒体时长：

- PCM：`F` 由单包字节预算/时长上限推导（见 `packetizer.md` 的 auto-F）；
- Opus（规划）：`F = 480`（48k 下 10ms），编码器输出变长包，但媒体时长仍是 F；
  设备非 48k 时在采集后端用 `AUTOCONVERTPCM` 转成 48k，确保 QPC 缺口 1:1 映射到会话帧。

## 服务端接线

`ServerRuntime` 构造 `audio::make_media_encoder(Pcm, effective_format, effective_frame_count)` 并把所有权交给
`AudioNetworkDispatcher`。dispatcher 的队列里始终是定长 PCM；`encode()` 失败计入 `encode_failures`，
该帧不上线。RTP 头仍只携带 `seq` 与时间轴 `timestamp`，payload 长度由编码器决定（PCM 定长）。

## 客户端接线

`ClientRuntime::setup_playback` 用 ConnectResponse 的格式构造 `MediaDecoder`。UDP receive 回调：

```text
payload → decoder->decode(payload, F)
  ├─ 空 span → 丢弃（不进 JB）
  └─ F 帧 PCM → AudioFrame{seq, F, pcm} → JitterBuffer::push()
```

PCM 阶段 `UdpClient` 仍按 `expected_payload_bytes`（= F × frame_bytes）校验数据报尺寸；接入 Opus 后该校验
需要放宽为"编码包上限"，由 codec 决定（届时改 `start_receive` 的尺寸口径，JB 侧不变）。

## 诊断

- `dispatcher.encode_failures`：编码失败（含几何不符）累计；
- decoder 失败目前只表现为该包未进入 JB（PCM passthrough 下结构性不可达）；Opus 接入时补计数器。

## 测试

`tests/audio/media_codec_test.cpp`：PCM 零拷贝 passthrough、几何拒绝、工厂拒绝非法几何与未实现的 Opus。
`tests/net/runtime/audio_network_dispatcher_test.cpp`：经由 encoder 的线上 payload 与 seq/timestamp 断言。
## 会话级协商：StreamProfile（S2）

codec 不是"客户端自己猜"的东西，也不是"dispatcher 自己决定"的东西。一次会话的
全部媒体形状由 `session::StreamProfile` 表达，控制面握手把它下发到客户端：

```cpp
struct StreamProfile {
    audio::AudioFormat format;      // PCM 几何；Opus 会话恒 48k
    audio::MediaCodecKind codec;    // Pcm | Opus
    std::uint32_t frame_count;      // 媒体量子 F（一个媒体单元的 PCM 帧数）
    bool timeline_filler;           // 源静默用零负载标记（S6）
};
```

**合法性只有一个判定点**（`StreamProfile::is_valid`）：

| codec | 约束 |
|---|---|
| PCM | `F × frame_bytes ≤ UDP_AUDIO_PAYLOAD_BYTES`（1400） |
| Opus | 采样率必须 48k（不做隐式重采样）；F ∈ {120,240,480,960,1920,2880}；**不受 MTU 约束** |

服务端在 `start()` 里构造 profile 并校验一次，之后 dispatcher、控制面握手、客户端都读它；
客户端的控制面客户端在 `connect()` 里用同一个函数校验，所以"服务端能发、客户端能收"是
同一条判定。

**不做静默降级**（D12）：服务端用 `--codec` 一次运行定一个值，客户端声明能力但必须能解；
服务端选定的 codec 客户端不支持 ⇒ Connect 失败。S7 之前只有 PCM 实现，`--codec opus`
在启动期明确报错而不是回落到 PCM。

握手字段：`ConnectAck` 新增 `codec(u8)` 与 `timeline_filler(u8)`；`ConnectAck` 的
`format` / `frame_count` 就是 profile 的对应字段。