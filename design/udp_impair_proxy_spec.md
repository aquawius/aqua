# UDP 损伤代理（aqua_udp_impair）设计稿 — P0 试验台

> 状态：**方案已获用户批准（2026-11-17，自研 UDP 损伤代理）**；本稿是实现规格，
> 子 Agent 按此实现，指挥 Agent 审核。测试工具，不属于 core 音频路径，RT 契约不适用，
> 但不得成为链路瓶颈（单线程、预分配收包缓冲）。
> 禁读 `aqua_core/doc/` 旧文档；架构背景见 `design/adaptive_latency_baseline.md`。

## 1. 拓扑与接线

代理与 **server 同机**部署（利用现有 `--udp-force-port`，不改 core 任何代码）：

```
client ──TCP 控制面(直连)──────────────► server:tcp-port
client ──UDP 心跳/上行──► proxy:listen-port ──► server:udp-port (upstream)
client ◄──UDP 音频/下行── proxy:listen-port ◄── server:udp-port (downstream)
```

- client 启动：`--rpc-ip <server_ip> --udp-force-port <proxy_listen_port>`。
  数据面目的地址恒为控制连接对端地址（AGENT.md §6），所以代理必须监听在 server 主机上。
- 代理从**第一个上行包的源地址**学习真实 client endpoint（实验室单 client 假设；
  多 client 不在本期范围），下行包转发回该 endpoint。
- server 视角：session endpoint = 代理的转发源地址（稳定 socket → 稳定端口，
  不触发 roaming 重建快照）。族与 server 一致（IPv4 优先，IPv6 可选）。
- 损伤**按方向独立配置**：down（server→client，音频主方向）与 up（client→server，心跳）。
  默认 up 无损（心跳丢了会误判死，干扰实验），除非显式配置。

## 2. 损伤模型（每方向独立）

| 模型 | 参数 | 语义 |
|---|---|---|
| 丢包 | `loss <p>` | Bernoulli(p)，PRNG 可播种复现 |
| 突发丢包 | `burst <p> <mean_ms>` | Gilbert-Elliott 两态（good/bad），bad 态丢包率 p、平均持续 mean_ms |
| 时延 | `delay <base_ms> [jitter_ms]` | base + U[0,jitter]；每包独立采样，asio steady_timer 调度发出 |
| 时延坡道 | `ramp <from_ms> <to_ms> <dur_s>` | 线性坡道（拥塞排队仿真，P4 漂移滤波验收用）；到期停在 to_ms |
| 乱序 | `reorder <every_nth> <hold_ms>` | 每第 N 包扣住 hold_ms，让后续包超越 |
| 重复 | `dup <p>` | Bernoulli(p) 复制一份（延迟同正常包） |
| 限速 | `rate <bytes_per_sec>` | 令牌桶，超发包排队（桶深=1s 量），溢出丢最旧 |

- 组合顺序：dup → loss/burst → rate → delay/reorder（调度器统一按 due_time 发出）。
- `--seed <u64>`：全模型 PRNG 确定性复现。
- 时延调度：单 io_context + 每包 steady_timer 可接受（测试工具）；收包缓冲预分配 64KB，
  转发路径不做每包堆分配以外的重活；上限吞吐需 ≥ 50 Mbps（PCM 3Mbps 的 15 倍余量）。

## 3. 运行期控制（脚本化核心）

localhost-only TCP 控制端口（默认 listen_port+1），**行文本协议**，每行一条命令、回一行结果：

```
set down loss 0.01            → OK
set down delay 20 5           → OK
ramp down delay 0 50 10       → OK
set down burst 0.3 200        → OK
set down reorder 10 15        → OK
set down rate 400000          → OK
clear down                    → OK（清全部损伤）
stats                         → JSON 一行（见 §4）
reset                         → OK（清损伤+清计数+重播种）
```

- 只绑 127.0.0.1；无认证（实验室工具）。
- 命令解析失败回 `ERR <reason>`，不断连接。
- 脚本化示例（bash/SSH 均可）：`printf 'set down loss 0.01\n' | nc 127.0.0.1 <ctl>`。

## 4. 统计与日志

- 每方向计数：rx_packets/tx_packets/dropped_loss/dropped_rate/duplicated/delayed/reordered。
- `stats` 命令与每 1s 周期输出 JSON 行到 stdout（`--log-file` 时写文件）：
  `{"dir":"down","rx":...,"tx":...,"drop_loss":...,"delay_cur_ms":...,...}`。
- 启动横幅打印全部配置（含 seed），保证实验记录可复现。

## 5. CLI

```
aqua_udp_impair --listen-port 53160 --upstream-host 127.0.0.1 --upstream-port 53150
                [--ctl-port 53161] [--seed 42] [--log-file path]
                [--down-loss p] [--down-delay base jitter] [--up-loss p] ...（初始损伤，可选）
```

## 6. 工程位置与构建

- 代码：`aqua_app/tools/udp_impair/`（main.cpp + impair_engine.h/.cpp + 控制协议）。
- target：`aqua_udp_impair`（host-only，**不进 Android 交叉编译**；依赖仅 asio/spdlog，
  不链接 aqua_core_*，保持工具独立）。
- 测试：`aqua_udp_impair_test`（GoogleTest）：
  - 丢包模型：播种确定性、p=0/1 边界、大数定律容差（10 万包 ±3σ）；
  - GE 突发：bad 态平均持续时长容差；
  - 时延调度：due 顺序、坡道端点值；乱序：第 N 包确实被超越；
  - 令牌桶：速率容差、溢出丢最旧；
  - 控制协议：set/clear/stats/reset 往返、ERR 路径；
  - 集成冒烟：两个本地 UDP 端点穿代理，配置损伤后统计与配置一致。
- CMake 挂接与现有 tools/tests 风格一致；`--help` 完整。

## 7. 验收（P0 出口）

1. ctest 全绿（含新单测）；Release 也编译。
2. 实机冒烟：laptop server ↔ desktop client 穿代理（代理在 laptop），
   `set down loss 0.01` 持续 60s → client diag 出现 loss events、播放可闻掩盖偶发；
   `clear down` 后恢复干净。脚本可重复执行。
3. 坡道冒烟：`ramp down delay 0 50 10` → client transit/drift 诊断可见坡道（P4 的验收基础）。
4. 代理自身不引入可测额外延迟（空载 down delay 读数 <1ms）。

## 8. 明确非目标

多 client 扇出、TCP 控制面损伤、IPv6 优先、GUI、持久化配置、公网安全。