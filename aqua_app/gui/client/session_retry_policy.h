#ifndef AQUA_GUI_CLIENT_SESSION_RETRY_POLICY_H
#define AQUA_GUI_CLIENT_SESSION_RETRY_POLICY_H

// GUI 客户端自动重连策略：纯函数 + 常量，**不依赖 asio/SDL/ImGui**。
//
// 为什么单独成头：这几条规则就是"重连体验"的全部逻辑，而且每条都对应过一次
// 真实事故（下面逐条注释）。独立出来后可以在 host 上直接单测——此前
// client_session.cpp 整文件零测试，而它恰恰是 GUI 里最难靠人点出来的部分。
//
// Android 侧有一份等价实现（AquaController.reconnectBackoffMs / MAX_RECONNECT_ATTEMPTS），
// 两边数值必须同口径；改这里时同步改那边。

#include <algorithm>
#include <chrono>

namespace aqua::gui {

// 重连次数上限：超过就停在 Failed，把决定权交回用户（默认 20 次 ≈ 4 分钟）。
inline constexpr int kMaxReconnectAttempts = 20;

// 退避上限（秒）。指数增长到这里就不再涨。
inline constexpr int kMaxReconnectDelaySeconds = 15;

// 会话跑够这么久才算"健康"，断开时才把重连计数清零。
// **不能一连上就清零**：服务端在连上 1 秒后崩掉会变成"每次都从第 1 次退避重来"，
// 退避不递增（连打 20 次也不给它 4 分钟的机会）；反过来完全不清零，则是
// "二十次各自健康的会话之后，第 21 次断开就永久放弃重连"——两种情况都错。
inline constexpr std::chrono::seconds kStableSessionDuration { 10 };

// 第 attempt 次（从 1 开始）重连前要等多久：base、2×base、4×base… 封顶 15 s。
// base 来自 SessionConfig::reconnect_delay_s（设置 → 连接，1–10 秒，默认 3 秒）；
// 非法 base（<=0）在这里夹到 1，调用方不必再校验。
[[nodiscard]] constexpr int reconnect_backoff_seconds(int base_s, int attempt) noexcept
{
    int delay = std::max(1, base_s);
    for (int i = 1; i < attempt && delay < kMaxReconnectDelaySeconds; ++i) {
        delay *= 2;
    }
    return std::min(delay, kMaxReconnectDelaySeconds);
}

// 一次会话结束后（尚未递增）的重连计数：健康会话清零，瞬时失败保留。
// 调用点在失败分支之前（见 client_session.cpp 的 worker_main），随后失败会 +1。
[[nodiscard]] constexpr int reconnect_attempt_after_disconnect(int attempt,
    std::chrono::milliseconds session_uptime) noexcept
{
    return session_uptime >= kStableSessionDuration ? 0 : attempt;
}

} // namespace aqua::gui

#endif // AQUA_GUI_CLIENT_SESSION_RETRY_POLICY_H
