#pragma once

#include <asio/signal_set.hpp>

#include <atomic>
#include <functional>
#include <thread>

namespace aqua::cli {

// CLI 的两段式信号关闭：第一次请求优雅停止，第二次排空日志后强制退出。
// 独立 io_context 保证主 ioc.stop() 后再次信号仍能被派发。
class SignalGuard {
public:
    explicit SignalGuard(std::function<void()> on_first_signal);
    ~SignalGuard();

    SignalGuard(const SignalGuard&) = delete;
    SignalGuard& operator=(const SignalGuard&) = delete;

    void stop() noexcept;

private:
    // 声明顺序：thread 最后创建、最先析构；join 完成后才销毁 ioc / signal_set。
    asio::io_context signal_ioc_;
    asio::signal_set signals_;
    std::atomic<int> signal_count_ { 0 };
    std::function<void()> on_first_signal_;
    std::function<void(const asio::error_code&, int)> handler_;
    std::jthread signal_thread_;
};

} // namespace aqua::cli
