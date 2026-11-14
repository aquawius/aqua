# 模块：Address

`parse_ip_address()` 只接受 IP literal，不解析 DNS hostname；可接受带 `[]` 的 IPv6 文本并先去括号。

`format_host_port()` 输出稳定格式：

```text
IPv4: 1.2.3.4:9999
IPv6: [2001:db8::1]:9999
```

这样日志和地址展示不会把 IPv6 的冒号与 port 冒号混在一起。

非 IP 输入（主机名）不抛异常，`format_host_port()` 退化为原始 `host:port`（供日志等容错场景）；功能性调用方应先经
`parse_ip_address()` 校验。

## 地址族判定（`ip_family.h`）

族判定的唯一入口。两个函数**不能混用**，这是本模块最容易踩的地方：

```text
effective_family(addr)      归一化后的族：::ffff:a.b.c.d → V4（它服务的是 IPv4 客户端）
                            用途：会话/诊断的族标签、客户端族判定、数据面远端地址
is_native_family(addr, f)   文本形态是否该族的**原生**形态（v4-mapped 两种槽都不算）
                            用途：**任何会把地址原样交给套接字层的地方** ——
                              服务端：控制面/数据面共用的绑定地址（--ipv4/--ipv6）
                              客户端：拨号目标（--rpc-ip）、UDP 数据面目标（控制连接远端地址）
                              最底层：UdpTransport::bind() / set_remote()（地址交给套接字层的最后关口）
                            —— 用错（拿 effective_family 当它用）会让 ::ffff: 字面量
                            通过校验、随后开出 AF_INET6 socket（"文本是 v6、语义是 v4"）。
```

`FamilySet{v4, v6}` 表达"一个实例服务了哪些族"，`to_string()` 给日志用的稳定短名
（`v4+v6` / `v4` / `v6` / `none`）；`FamilySet::contains()` 对 `IpFamily::Unknown` 恒为假
（Unknown 只表示"尚未观测到族"，永不参与路由）；`is_native_family(addr, Unknown)` 同样恒为假 ——
与 `contains` 是同一条约定：把"族未知"当成"v6"会让调用方漏判时静默放行一个未校验的地址。

`normalize_for_display()` 把 `::ffff:1.2.3.4` 还原成 `1.2.3.4`——**只用于日志/诊断/UI**。
绝不能用它的返回值替换"用于发送的存储 endpoint"：在 AF_INET6 socket 上用 AF_INET 目标 `send_to`
会直接 `EAFNOSUPPORT`。

控制面换成自有 TCP 协议后，**不再解析对端文本**：数据面地址直接取控制连接的
`remote_endpoint().address()`，族由该地址的 `effective_family()` 得出。因此本模块没有 peer URI
解析器，也就没有 percent-decode 与"真实形态"那一类坑。

### zone / scope id

带 zone 的 IPv6 文本（`fe80::1%24`）是**逐主机本地**的接口索引，跨主机传递没有意义，因此：

```text
zone 只在本地使用，不上 wire：client 的 --rpc-ip / server 的 --ipv4/--ipv6 是唯一来源；
二者都是 link-local 时各自带自己的 zone（**Windows 上必须是数字 ifIndex**，asio 的解析器
只接受十进制）。缺 zone 在配置期就拒绝——连控制面都发不出去，也没有可借的参照地址。
server 绑 link-local 缺 zone 会让内核 EINVAL，配置期先给可读错误。
```

单机回环测试时 zone 天然一致，所以"怎么试都通"不能证明跨机可用；功能测试优先用 ULA（`fd00::/8`）。
