#include "signal_guard.h"

#include "aqua/logger/logger.h"

#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>

#include <atomic>
#include <chrono>
#include <iostream>
#include <stop_token>
#include <string_view>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

bool write_first_signal_marker()
{
    std::cout << "signal-guard-first\n"
              << std::flush;
    return static_cast<bool>(std::cout);
}

#ifdef _WIN32
void run_windows_signal_commands(asio::io_context& main_ioc, std::stop_token stop)
{
    const HANDLE input = ::GetStdHandle(STD_INPUT_HANDLE);
    while (!stop.stop_requested()) {
        DWORD available = 0;
        if (!::PeekNamedPipe(input, nullptr, 0, nullptr, &available, nullptr) || available == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        char command = 0;
        DWORD read = 0;
        if (!::ReadFile(input, &command, 1, &read, nullptr) || read != 1) {
            return;
        }
        if (command != '1' && command != '2') {
            continue;
        }
        aqua::log_info_fmt("event=cli.signal_probe_command command={}", command);
        const BOOL delivered = ::GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, 0);
        const DWORD error = delivered ? ERROR_SUCCESS : ::GetLastError();
        aqua::log_info_fmt("event=cli.signal_probe_ctrl_event delivered={} error={}",
            delivered ? 1 : 0, error);
        if (!delivered) {
            aqua::log_error_fmt("event=cli.signal_probe_ctrl_event_failed error={}", error);
            main_ioc.stop();
            return;
        }
    }
}
#endif

} // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::cerr << "usage: aqua_signal_guard_probe <graceful|forced>\n";
        return 2;
    }
    const std::string_view mode(argv[1]);
    if (mode != "graceful" && mode != "forced") {
        std::cerr << "mode must be graceful or forced\n";
        return 2;
    }

    aqua::init_logger();
    asio::io_context main_ioc;
    const auto work = asio::executor_work_guard<asio::io_context::executor_type>(
        main_ioc.get_executor());
    std::atomic<bool> marker_written { false };
    aqua::cli::SignalGuard guard([&] {
        marker_written = write_first_signal_marker();
        if (!marker_written) {
            main_ioc.stop();
            return;
        }
        if (mode == "graceful") {
            main_ioc.stop();
        }
    });

    // 测试侧就绪握手：SignalGuard 与 Windows 命令线程都已启动后才允许发送信号。
#ifdef _WIN32
    std::jthread command_thread([&](std::stop_token stop) {
        run_windows_signal_commands(main_ioc, stop);
    });
#endif
    std::cout << "signal-guard-ready\n"
              << std::flush;
    main_ioc.run();
    aqua::log_info("event=cli.signal_probe_main_returned");
    guard.stop();
#ifdef _WIN32
    command_thread.request_stop();
    if (command_thread.joinable()) {
        command_thread.join();
    }
#endif
    return marker_written.load() ? 0 : 1;
}
