#include "signal_guard.h"

#include "aqua/logger/logger.h"

#include <csignal>
#include <cstdlib>
#include <stop_token>
#include <utility>

namespace aqua::cli {

SignalGuard::SignalGuard(std::function<void()> on_first_signal)
#ifdef _WIN32
    : signals_(signal_ioc_, SIGINT, SIGTERM, SIGBREAK)
#else
    : signals_(signal_ioc_, SIGINT, SIGTERM)
#endif
    , on_first_signal_(std::move(on_first_signal))
{
    handler_ = [this](const asio::error_code& ec, int signal_number) {
        if (ec) {
            return;
        }
        // 先重挂：主 ioc 停止后，第二次信号仍由独立 signal_ioc 派发。
        signals_.async_wait(handler_);
        const int n = signal_count_.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (n == 1) {
            aqua::log_info_fmt("event=cli.shutdown signal={}", signal_number);
            aqua::log_info("event=cli.shutdown_force_hint");
            on_first_signal_();
            return;
        }
        aqua::log_error_fmt("event=cli.shutdown_forced signal={} cleanup=skipped",
            signal_number);
        // 只排空本地日志 sink，不 join / 清理 runtime，保持 force-quit 语义。
        aqua::shutdown_logger();
        ::_Exit(128 + signal_number);
    };
    signals_.async_wait(handler_);

    signal_thread_ = std::jthread([this](std::stop_token st) {
        std::stop_callback cb(st, [this] { signal_ioc_.stop(); });
        signal_ioc_.run();
    });
}

SignalGuard::~SignalGuard()
{
    stop();
    if (signal_thread_.joinable()) {
        signal_thread_.join();
    }
}

void SignalGuard::stop() noexcept
{
    signal_ioc_.stop();
}

} // namespace aqua::cli
