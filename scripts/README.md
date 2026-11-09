# 实测脚本

## e2e_latency.ps1

端到端延迟实测。延迟是分段的，脚本会把每一段都打出来（定义见
`aqua_core/doc/architecture_v2.md` §7.11）：

| 指标 | 含义 |
|---|---|
| 服务端 `swait` | 入队 → dispatcher 取帧/开始处理（编码与 socket send 之前） |
| 客户端 `age` | 到达 → 开播（抖动缓冲的等待） |
| 客户端 `e2e` | `age` + 端点缓冲（到达 → 出声） |
| 观测片段和 | `swait + e2e`，仅为部分时段之和；不含采集→入队、编码/发送和网络段，不能当作采集→出声 |

### 本机环回

```powershell
.\scripts\e2e_latency.ps1                        # PCM / UDP / 30 秒
.\scripts\e2e_latency.ps1 -Codec opus -Transport tcp -Seconds 60
```

### WiFi 双机

采集的是**服务端那台机器的系统输出**，所以测试音在服务端播（脚本自动播）。

1. **服务器机器**（先记下它的局域网 IP）：

   ```powershell
   .\scripts\e2e_latency.ps1 -Role server -Seconds 300 -Tag wifi
   ```

   首次运行 Windows 防火墙会拦入站，需要允许 `aqua_server_cli.exe`（TCP 50051 +
   UDP 50000）。

2. **客户端机器**（同时或稍后，把 IP 换成服务器的）：

   ```powershell
   .\scripts\e2e_latency.ps1 -Role client -ServerIp 192.168.1.42 -Seconds 300 -Tag wifi
   ```

3. 两边各看自己那份汇总：服务端看 `enq_delay` / `swait` 分段，客户端看 `age` / `e2e`；这些本机指标不能直接相加成跨机 capture→speaker 延迟。
   两边的日志在 `temp/e2e/` 下，标签相同（`-Tag wifi`）便于配对。

### 参数

| 参数 | 默认 | 说明 |
|---|---|---|
| `-Role` | `both` | `both` / `server` / `client` |
| `-ServerIp` | `127.0.0.1` | 客户端要连的服务器地址 |
| `-ServerPort` / `-UdpPort` | `50051` / `50000` | 控制面 TCP / 数据面 UDP |
| `-Codec` | `pcm` | `pcm` / `opus` |
| `-Transport` | `udp` | `udp`（低延迟）/ `tcp`（对比） |
| `-Seconds` | `30` | 采样时长；长跑用 `600` |
| `-SkipStartupSec` | `5` | 汇总时跳过的开头秒数（启动瞬态可达 ~1s） |
| `-PacketFrames` | `0`（服务端默认） | 服务端包长（帧）。**低延迟推荐 PCM 120 / Opus 240**：实测 target 40→25ms、e2e −13ms（Opus） |
| `-Tag` | `<codec>-<transport>` | 输出文件名标签 |
| `-BuildDir` | `cmake_build\windows-x64-debug\aqua_app\Debug` | exe 位置 |
| `-NoAudio` | 关 | 不播测试音（采集源自己提供内容时用） |

### 判读

- **健康**：`swait` 个位数毫秒，`age` 接近 `lead × 包周期`，`e2e − age` ≈ 端点延迟
  （共享模式约 10–20ms），`und_ev` 与 `skip` 在长窗口里接近 0。
- **`age` 大而 `lead` 小**：不是缓冲问题，看 `net{age=}`（距上次收包）与 `gap`。
- **`swait` 大**：服务端排队，看服务端 `backlog_ms`；对照
  `DISPATCH_PACING_CATCHUP_DEPTH_MS`（20ms）判断是否超预算。
- **`skip` 不为 0**：客户端真的跳了音频，先查 `array` 与 `drop_ep` 的成因，
  不要直接调大缓冲。
