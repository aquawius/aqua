# aqua_client

> **v2 说明**：控制面已换成自有 TCP 二进制协议（无 gRPC/protobuf），服务端地址模型收敛为"每族一个地址、两条面各一个端口"。本文中若出现 `gRPC` / `--rpc-ip` / `--udp-ipv4` / `--udp-advertise-*` / "按族分槽通告"，以 `network_design.md`、`protocol.md`、`modules/control.md` 为准。

## 最简启动

Client 最少只需要 Server IP：

```text
./aqua_client_cli --rpc-ip 192.168.1.10
```

默认配置为：

```text
Server gRPC：<rpc-ip>:50051
UDP：从 gRPC Connect 响应获取
回放设备：系统默认 OUTPUT 设备
回放格式：使用 Server 返回的音频格式
JitterBuffer：30 slots
Client 名称：aqua-client
```

Client 不需要手动指定 UDP 端口；Server 会在 gRPC Connect 响应中提供 UDP endpoint。Server 默认**逐族**监听数据面
（`--udp-ipv4 0.0.0.0` 与 `--udp-ipv6 ::` 各一条 socket，共用 `--udp-port` 50051），控制面是自研 TCP 协议，也在 50051；
因此正常部署时 Client 只需要知道 Server 在**自己这一族**上的可达 IP。

## 参数

```text
--rpc-ip            必填，Server 的可达 IPv4/IPv6 地址（不解析 DNS 主机名）
--rpc-port             Server gRPC 端口（Connect/Disconnect/Keepalive），默认 50051
--udp-force-port       覆盖 Server 下发的 UDP 端口；省略=使用 Server 通告的端口
--client-name          Client 名称，默认 aqua-client（1..128 字节）
--jb-capacity          JitterBuffer 容量（slots），默认 30，范围 4..512。
                       1 slot = 1 个 UDP 音频包（默认档 175 帧/48k 下 3.646ms），30 slots ≈ 109ms。
                       自适应 target 上限 = 2/3×N，超出部分买到的是抖动余量而非延迟；
                       512 是 reanchor O(N) 扫描的 RT 护栏
--jb-min-target        target 硬下限（slots），默认 3。有效下限 =
                        max(本值, 几何地板 + 1)：地板无条件托底，只能抬高；
                        高于 capacity 时会被钳到容量（CLI 打 soft warning 提醒）。
                        WiFi 建议 6~7（见 core 的 jitter_buffer_control_design.md
                        选档方法：用 p99 定值，不要用 max）。
--jb-stall-peak-cap    stall 峰值项上限（slots），默认 12。决定一次孤立大 stall 最多
                       把 target 推多高（12 槽 ≈ 44ms @3.646ms 包）。
                       0 = 关闭 stall 峰值项（margin 只剩尾部分位数）；负值 = 默认
--jb-stall-decay       stall 峰值衰减速度（ms/s），默认 5.0。"峰值记多久"：
                       调小 = 稀疏 stall 也记得住但大事故挂更久；调大 = 更快遗忘。
                       0 = 峰值永久保持（"历史最坏间隙"，极值实验）；负值 = 默认
--jb-stall-threshold   stall 门阈值（包周期倍数），默认 5。到达间隔超过它即判
                       断流、不计入 J。≤ 0 = 关检测（每个间隔都进 J，裸 RFC 3550，
                       验证 stall 剔除效果的唯一 A/B 手段）
--jb-underrun-penalty  每次可闻欠载抬升 target 下限的槽数，默认 1
                       （累计上限 6 槽，0.5 槽/s 回落；只有掩盖不住的缺损才计，
                       被盖住的孤立短缺口不买延迟）。0 = 关闭整条欠载反馈闭环
                       （分离预测项/反馈项贡献的关键对照）；负值 = 默认
--jb-fixed-target      关闭自适应 target，回固定 target=0.60N / startup=0.50N
--jb-no-conceal        关闭 PCM concealment：缺帧直接静音（v1 行为；同时把
                       penalty 口径切回逐事件——每个缺口都是可闻的）
--jb-no-splice         关闭 splice crossfade：回到整包硬拼接（v1 行为）。
                       默认开（1.33ms 淡入淡出，只改输出样本、不动时间轴与控制）。
                       关掉可做"crossfade 是否涂抹瞬态"的 A/B
--playback-buffer-frames
                       回放设备 I/O 粒度（采样帧），默认 0 = 取**设备允许的最小周期**，
                       也就是本选项能达到的最低延迟（WASAPI 走 IAudioClient3 的
                       minimum_period）。注意它是**音频层**缓冲，不是链路层每包帧数 F：
                       F 由 MTU 预算（1400B payload、上限 5ms）决定并由 Server 下发。
                       两者只在几何地板 ceil(本值 / F) + 1（= 一次回调用掉几个网络包）
                       处交汇，而那是自适应 target 的硬下限（ADR-3）—— 调小本值会同时
                       降低设备项与这个地板，但不会改变一个槽值多少毫秒（那是 F）。
                       WASAPI 会把请求折算到最接近的 fundamental 倍数并钳到 [min, max]；
                       引擎默认周期（shared 引擎 10ms ≈ 480 帧 @48k）**不再是默认值**，
                       要退回它请显式传该帧数。代价是实时调度裕度：CPU 跟不上时的
                       丢帧发生在设备层，jitter buffer 既看不到也掩盖不了。
--playback-device-id   OUTPUT 回放设备 ID；省略=系统默认 OUTPUT 设备
--log-level            trace|debug|info|warn|error|fatal
--log-file <path>      日志同时写入文件（启动即截断，一次运行一个文件；与控制台同一
                       条流，每条即刻落盘，进程被硬杀也不丢尾部）。
--jb-trace             每收到一个音频包打一行（到达 / 观测 / 决策，trace 级），
                       默认关；约 274 行/s，需配合 --log-level trace 与 --log-file
                       使用（控制台看 firehose 没有意义，重定向 stdout 或只看文件）。
--list-devices         列出 OUTPUT 设备后退出
--version              显示版本后退出
--help                 显示帮助
```

已无 CLI 入口的 JB 参数（起步 target / 回落限速 / 涨后锁跌 / 反馈累计 上限与回落速率 / conceal
连续上限）：它们只有一个很窄的合理区间，暴露出去只会 制造误调。默认值与取值理由集中在
`aqua_core/include/aqua/audio/buffer/buffer_config.h`，改那里重编译即可 （候选清单见 configuration_reference.md 第5.2节）。

参数原理、控制律推导与调参 playbook 详见
`aqua_core/doc/jitter_buffer_control_design.md`（第8节 参数手册 / 第9节 playbook / 第10节 实验复现矩阵）；日志点位见
`aqua_core/doc/modules/observability.md`。

## 设备语义

Client 的 `--playback-device-id` 始终表示 OUTPUT 回放 endpoint。显式指定时，CLI 会尽早检查该 ID 是否能够解析为 OUTPUT
设备；不要传入 INPUT 设备 ID。

## 音频格式

Client 不在 CLI 中指定采样率、声道数和编码。gRPC Connect 返回的 Server AudioFormat 是整个会话的权威格式，Client 使用该格式创建
JitterBuffer 和回放流。

因此 Client 使用系统默认回放设备时，也必须保证该设备能够播放 Server 提供的格式。

## Server 地址与 UDP

Client 只负责提供 Server IP 和可选的 gRPC 端口。UDP 默认完全采用 Server 通过 gRPC 下发的地址端口；`--udp-force-port`
仅覆盖端口，不覆盖地址，主要用于 NAT/端口映射等场景。

连接成功后：

```text
Server gRPC
→ Connect
→ 获取 session_id / UDP endpoint / AudioFormat / F
→ 选择 UDP endpoint（默认 Server 通告端口；指定 `--udp-force-port` 时仅替换端口）
→ 接收 AudioFrame
```

Client 按自己的族选通告槽（IPv4 读 `udp`、IPv6 读 `udp6`）；槽不存在、端口为 0、地址为空或地址族与自己不符都
**直接失败**（不做候选回退、不静默换地址——那只会把故障推迟成"连上了但收不到音频"）。

当槽内是 `0.0.0.0` / `::`（sentinel）时，Client 使用 `--rpc-ip` 作为 UDP 目标 IP。Client 不提供 `force IP` 覆盖项；
Server 应通过 `--udp-advertise-ipv4` / `--udp-advertise-ipv6` 正确提供客户端实际可达的 UDP 地址。

## 退出

```text
停止回放
→ 停止 UDP
→ 最佳努力发送 Disconnect
→ Runtime 停止
→ 进程退出
```

## `--media-transport udp|tcp`（S8）

音频走哪条通道。控制面恒为 TCP，与这个开关无关。

- `udp`（默认）：低延迟、无头阻塞，丢包由 jitter buffer 掩盖。
- `tcp`：与控制面共用 `--rpc-port`，在第二条连接上收同一批帧（`MediaSubscribe` →
  `MediaReady` → `Media`）。逐字节相同的 RTP 帧，可靠但**有头阻塞**：丢一个段会卡住
  后续所有帧。UDP 被网络拦掉时用它，不要指望它更低延迟。

服务端无需配置：两条通道始终同时可用，客户端选哪条就往哪条送。