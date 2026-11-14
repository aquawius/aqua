# 安全与部署限制

## 1. 当前威胁模型

当前协议适合可信局域网/实验部署，不是认证后的互联网协议。三个明确的缺口：

1. UDP heartbeat 只携带 session_id：拿到 session_id 的主机可以伪造 heartbeat 覆盖 endpoint（劫持音频流）；
2. Audio datagram 不携带任何身份信息：服务端对音频来源 **不做校验**，任何能到达服务端 UDP 端口的主机都可以注入音频源；
3. 控制面 TCP 是明文私有协议、无鉴权：任何能连上控制端口的主机都可以尝试 Connect。

client 侧唯一的来源约束是"Audio 的 sender 必须等于 `learned_peer_endpoint`"，而 `learned_peer_endpoint` 来自 HeartbeatAck
的 sender， 在威胁模型内等价于"信任首个应答者"。

## 1.1 局域网部署下的严重性定级（2026-09 修订）

本项目只部署在可信局域网，上述缺口按 **接受风险**处理，不安排修复：

- 单包伪造 heartbeat `learned_peer_endpoint` / 伪造 heartbeat 覆盖 server 端 endpoint：需同一 LAN 内的主动攻击者； lambda
  家庭/办公 LAN 内无此动机时不处理。公网暴露前必须先做 token/AEAD（第3节 不变）。
- `Connect` 无界创建 / session 碰撞循环 / `random_device` 跨实例竞争：LAN 内 client 数为个位数， 只修了无竞争的 RNG
  与碰撞重试上限（防测试并行误伤），不做配额/限流/幂等键。
- 功能性修复优先：U8 静音电平、C API/JNI 边界、诊断计数、切换语义——这些在可信 LAN 内 也会天天触发，已在本轮修复。

## 2. 绑定与通告

控制面与数据面**共用同一组绑定地址**：`--ipv4` / `--ipv6`（`none` = 关闭该族）。数据面按族各一条 socket
（v6 那条是 `v6_only`），共用 `--udp-port`；控制面只对实际绑定成功的族开监听。

**通配绑定的安全含义**：`--ipv4 0.0.0.0` / `--ipv6 ::` 会把该族的 TCP 控制面与 UDP 数据面一起开到**本机所有
接口**上——包括 VPN / TUN / 虚拟网卡（多网卡开发机上很常见）。只想在某个网段提供服务时必须显式 pin 具体地址。
默认值就是"两族都开、都通配"。

客户端的数据面目标来自控制连接的远端地址，不存在"通告地址"这一层：能连上控制面的地址，
数据面就发向同一个地址（端口由 `ack.udp_port` 给出）。因此收紧绑定地址同时收紧了两条面。

## 3. 不做的安全功能

当前没有：

- session token
- datagram authentication
- encryption
- replay protection
- rate limiting
- peer identity verification

不要在公网直接暴露 TCP 控制面与 UDP 数据面，并把 session_id 当作认证凭证。

## 4. 运维边界

固定 UDP server 不启用 `SO_REUSEADDR`，采用单 owner 监听模型；内核 UDP buffer 显式增大到 64 KiB，应用层另有有界 datagram
queue。两者分别解决内核突发与应用异步发送积压。
