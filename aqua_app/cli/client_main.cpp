// aqua_client_cli：完整 client。参数解析在 cli_parser_client，装配与生命周期在 ClientRuntime。

#include "aqua/config/diagnostics_config.h"
#include "aqua/diagnostics/snapshot_line.h"
#include "aqua/diagnostics/snapshot_view.h"
#include "aqua/logger/logger.h"
#include "aqua/net/address/address_utils.h"
#include "aqua/runtime/client_runtime.h"

#include "cli_parser/cli_parser_client.h"

#include <asio.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <format>
#include <functional>
#include <iostream>
#include <memory>
#include <stop_token>
#include <thread>

int main(int argc, char** argv)
{
    // LogDrain 必须最先声明：按逆序析构，它在所有 worker（diag_thread /
    // runtime）join 之后最后执行同步排空，保证关机尾部不断行。
    struct LogDrain {
        ~LogDrain() { aqua::shutdown_logger(); }
    };
    const LogDrain log_drain;
    aqua::cli::configure_console_utf8();
    aqua::runtime::ClientRuntimeConfig cfg;
    aqua::LogLevel log_level = aqua::default_log_level();
    std::string log_file; // --log-file：日志 tee 到文件（见 aqua::init_logger）
    if (const auto exit_code = aqua::cli::cli_exit_code(
            aqua::cli::parse_client_cli(argc, argv, cfg, log_level, log_file))) {
        return *exit_code;
    }

    try {
        aqua::init_logger(log_file);
        aqua::set_log_level(log_level);
        if (!log_file.empty()) {
            aqua::log_info_fmt("event=cli.logging file=\"{}\"", aqua::log_quote(log_file));
        }
        // --packet-trace 的行是 trace 级（274 行/s 的 firehose）：级别不够时明确
        // 告知，避免"开了却没有输出"。控制台只会刷屏，务必配 --log-file 落盘。
        if (cfg.playout_packet_trace && !aqua::log_level_enabled(aqua::LogLevel::Trace)) {
            aqua::log_warn("event=cli.trace_filtered flag=\"--packet-trace\" required_level=trace log_file_flag=\"--log-file\"");
        }
        aqua::log_debug_fmt("event=cli.config log_level={} server={} client_name=\"{}\" capacity_ms={:g} startup_target_ms={:g} floor_target_ms={:g} fixed_target_ms={:g} heartbeat_handshake_interval_ms={} udp_port_override={} output_device=\"{}\" device_buffer_frames={} adaptive={} pcm_concealment={} splice={}",
            aqua::log_level_name(log_level), aqua::net::format_host_port(cfg.server_ip, cfg.server_port), aqua::log_quote(cfg.client_name),
            cfg.playout_capacity_ms, cfg.playout_startup_target_ms, cfg.playout_floor_target_ms,
            cfg.playout_fixed_target_ms,
            cfg.heartbeat_handshake_interval.count(),
            cfg.udp_force_port ? std::to_string(*cfg.udp_force_port) : std::string("server-advertised"),
            aqua::log_quote(cfg.playback.route.is_pinned() ? cfg.playback.route.device->value() : std::string("system")),
            cfg.playback.frames_per_buffer, aqua::runtime::playout_target_is_adaptive(cfg),
            cfg.playout_concealment, cfg.playout_splice_enabled);
        // 播放参数的有效取值：一行顶一次"参数到底生效没有"的问答。
        // 有意**不**挂在 AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG 下——它是启动期一次性
        // 诊断，而 Release 现场（两个调试宏都关）恰恰最需要它。
        aqua::log_debug_fmt("event=cli.playback_options capacity_ms={} startup_target_ms={} startup_target_explicit={} floor_target_ms={} fixed_target_ms={} stall_peak_cap_ms={:g} stall_decay_ms_per_sec={:g} stall_threshold_ms={:g} stall_gate_source={} event_eval_threshold_ms={:g} event_eval_interval_ms={:g} adaptive={} concealment={} splice={}",
            cfg.playout_capacity_ms, cfg.playout_startup_target_ms,
            cfg.startup_target_explicit, cfg.playout_floor_target_ms,
            cfg.playout_fixed_target_ms, cfg.playout_stall_peak_cap_ms,
            cfg.estimator_stall_peak_decay_ms_per_sec, cfg.estimator_stall_threshold_ms,
            aqua::audio::estimator_stall_gate_source_name(
                aqua::runtime::resolve_estimator_stall_gate_source(cfg)),
            cfg.event_eval_stall_peak_ms, cfg.playout_event_eval_min_interval_ms,
            aqua::runtime::playout_target_is_adaptive(cfg), cfg.playout_concealment,
            cfg.playout_splice_enabled);

        asio::io_context ioc;
        aqua::runtime::ClientRuntime client(ioc, cfg);
        if (!client.start()) {
            aqua::log_fatal("event=cli.start_failed");
            return 1;
        }

        const auto cr = client.connect_result();
        aqua::log_info_fmt("event=cli.session_ready session=0x{:08X} server={} codec={} channels={} sample_rate_hz={} encoding={} frame_count={} packet_us={}",
            cr.session_id, aqua::net::format_host_port(cr.udp_address, cr.udp_port),
            aqua::audio::media_codec_kind_name(cr.codec), cr.audio_format.channels,
            cr.audio_format.sample_rate, static_cast<int>(cr.audio_format.encoding),
            cr.frame_count, cr.packet_us);

        // 诊断源统一读聚合快照（aqua::diagnostics::ClientDiagnosticsSnapshot）：diag tick
        // 先刷新一次，保证同一行内 state/net/jb/playback 各分组来自同一份近似读值。
        // tick 与 SnapshotLine 求值在专用 diag 线程上顺序执行（不得占用网络 ioc，
        // 见下方 diag_thread 注释），快照内只有该线程一个读写者。
        auto snapshot = std::make_shared<aqua::diagnostics::ClientDiagnosticsSnapshot>(
            client.take_diagnostics_snapshot());
        aqua::diagnostics::ClientSnapshotView snapshot_view;
        aqua::diagnostics::SnapshotLine line("Client");
        // 每拍刷新一次快照（state/net/po/pb/stream 同口径），渲染交给 ClientSnapshotView
        // 的持久 RateCounter——各模块诊断 State 收敛进 SnapshotView，读法见 doc/diagnostics.md §2。
        line.add_source("state", [&] { return snapshot_view.render_state(*snapshot); });
        line.add_source("net", [&] { return snapshot_view.render_net(*snapshot); });
        line.add_source("po", [&] { return snapshot_view.render_playout(*snapshot); });
        line.add_source("pb", [&] { return snapshot_view.render_playback(*snapshot, aqua::audio::audio_error_name(client.last_audio_error())); });
        line.add_source("stream", [&] { return snapshot_view.render_stream(*snapshot); });
        line.add_source("led", [&] { return snapshot_view.render_ledger(*snapshot); });

        // 诊断 tick 用独立线程而非 ioc 定时器：即便诊断行已压缩成紧凑块，同步写
        // 控制台（Windows 控制台写可阻塞数 ms ~ 数十 ms）仍会卡住网络收发
        // （async_receive 派发 / tx strand 泵）。独立线程承担格式化与写盘，避免在
        // 网络链路上制造周期性收包空隙。
        // take_diagnostics_snapshot / last_audio_error 是 C API 契约、任意线程
        // 可调，独立线程调用无并发问题。
        // std::jthread：析构时自动 request_stop + join，取代原先的
        // atomic<bool> 停止旗 + 手写 DiagThreadJoin RAII。
        // 声明顺序保证 diag_thread 先于其引用的 client / snapshot / diag 析构。
        // 终态与诊断/控制线程异常都置失败；主线程 join 后再读退出码。
        std::atomic<bool> exit_failure { false };
        std::jthread diag_thread([&](std::stop_token st) {
            // 与 GUI client 同构：诊断线程异常不得逃出 jthread（逃出 = std::terminate）。
            // catch 中的诊断日志也允许失败，但 graceful stop 必须始终执行。
            try {
                while (!st.stop_requested()) {
                    *snapshot = client.take_diagnostics_snapshot();
                    // 每秒一条的紧凑诊断块：info 级（debug 留给每包 trace，长跑会淹掉日志）。
                    line.log_info();
                    // 分片睡眠：停止请求至多晚一个分片（50ms）被观察到。
                    for (int i = 0; i < 20 && !st.stop_requested(); ++i) {
                        std::this_thread::sleep_for(
                            aqua::config::DIAGNOSTICS_SNAPSHOT_INTERVAL / 20);
                    }
                }
            } catch (const std::exception& e) {
                exit_failure.store(true, std::memory_order_relaxed);
                try {
                    aqua::log_error_fmt("event=cli.diag_thread_failed err=\"{}\"",
                        aqua::log_quote(aqua::format_exception_message(e)));
                } catch (...) {
                }
                client.stop();
                ioc.stop();
            } catch (...) {
                exit_failure.store(true, std::memory_order_relaxed);
                try {
                    aqua::log_error("event=cli.diag_thread_failed err=unknown_exception");
                } catch (...) {
                }
                client.stop();
                ioc.stop();
            }
        });
        aqua::log_debug("event=cli.diag_tick interval_ms=1000 dedicated_thread=true");

        // 控制 tick 必须**离开 io_context 线程**：poll_control 内部的设备集合与
        // 默认设备查询是同步 WASAPI 枚举（实测 9~11ms，偶发 >15ms）。它和 UDP
        // 接收共用一个 ioc 时，每 500ms 就有一次收包空档；长跑中超过 stall 门
        // 还会被当成网络断流。设备打开/切换本来也是数百毫秒的阻塞操作——
        // 放在专用线程上，网络线程只做收发。
        // 错误恢复 / 设备快照决策也归本线程（core 不再 post 到
        // ioc）。等待用 wait_control_wake 分片（≤50ms）：周期 500ms tick 节奏
        // 不变；设备错误/快照通知经 condvar 立即唤醒（恢复延迟不等 tick）；
        // stop 请求至多晚一个分片被观察到。
        std::jthread control_thread([&client, &ioc, &exit_failure](std::stop_token st) {
            // 与 GUI client / server_main 同构：控制线程异常不得逃出 jthread（逃出 =
            // std::terminate）。catch 中的诊断日志也允许失败，但 graceful stop 必须执行。
            try {
                const auto period = aqua::runtime::RUNTIME_CONTROL_POLL_INTERVAL;
                // poll + 终态裁决：周期 tick 与事件唤醒两分支共用。
                // 返回 false = 观察到终态（已 stop，线程应退出）。
                const auto poll_once = [&]() -> bool {
                    if (aqua::log_level_enabled(aqua::LogLevel::Trace)) {
                        aqua::log_trace_fmt("event=cli.control_poll_tick state={} heartbeat_failed={} playback_state={}",
                            aqua::runtime::runtime_state_name(client.state()),
                            client.udp_heartbeat_failed(),
                            aqua::audio::playback_state_name(client.playback_state()));
                    }
                    const auto poll_started = std::chrono::steady_clock::now();
                    const auto verdict = client.poll_control();
                    if (const auto poll_us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - poll_started)
                            .count();
                        poll_us >= 5000) {
                        // 设备枚举本身的耗时（已不在网络线程上，仅作观测）。
                        aqua::log_debug_fmt("event=cli.control_poll_slow elapsed_us={}", poll_us);
                    }
                    if (verdict != aqua::runtime::ClientRuntime::ControlPoll::Continue) {
                        aqua::log_debug_fmt("event=cli.control_poll_terminal state={} heartbeat_failed={} playback_state={}",
                            aqua::runtime::runtime_state_name(client.state()),
                            client.udp_heartbeat_failed(),
                            aqua::audio::playback_state_name(client.playback_state()));
                        exit_failure.store(true, std::memory_order_relaxed);
                        if (verdict == aqua::runtime::ClientRuntime::ControlPoll::StopDegraded) {
                            aqua::log_info("event=cli.network_degraded");
                        } else {
                            aqua::log_info("event=cli.playback_fatal");
                        }
                        client.stop();
                        ioc.stop();
                        return false;
                    }
                    return true;
                };
                auto next = std::chrono::steady_clock::now() + period;
                while (!st.stop_requested()) {
                    const auto remaining = next - std::chrono::steady_clock::now();
                    auto shard = std::min<std::chrono::milliseconds>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(remaining),
                        std::chrono::milliseconds { 50 });
                    if (shard < std::chrono::milliseconds { 0 }) {
                        shard = std::chrono::milliseconds { 0 };
                    }
                    const bool event = client.wait_control_wake(shard);
                    if (st.stop_requested()) {
                        return;
                    }
                    if (std::chrono::steady_clock::now() >= next) {
                        next = std::chrono::steady_clock::now() + period;
                        if (!poll_once()) {
                            return;
                        }
                    } else if (event) {
                        // 事件即时路径（设备错误恢复 / 设备快照唤醒）：立即 poll，
                        // 但**不重置周期锚点**——500ms tick 节奏不受事件风暴影响。
                        if (!poll_once()) {
                            return;
                        }
                    }
                }
            } catch (const std::exception& e) {
                exit_failure.store(true, std::memory_order_relaxed);
                try {
                    aqua::log_error_fmt("event=cli.control_thread_failed err=\"{}\"",
                        aqua::log_quote(aqua::format_exception_message(e)));
                } catch (...) {
                }
                client.stop();
                ioc.stop();
            } catch (...) {
                exit_failure.store(true, std::memory_order_relaxed);
                try {
                    aqua::log_error("event=cli.control_thread_failed err=unknown_exception");
                } catch (...) {
                }
                client.stop();
                ioc.stop();
            }
        });

#ifdef _WIN32
        asio::io_context signal_ioc;
        asio::signal_set signals(signal_ioc, SIGINT, SIGTERM, SIGBREAK);
#else
        asio::io_context signal_ioc;
        asio::signal_set signals(signal_ioc, SIGINT, SIGTERM);
#endif
        // 两段式关闭（与 server_main 对称）：第一次优雅停止，第二次强制退出。
        // 此前这里是 one-shot：第二次 Ctrl+C 走默认处置直接杀进程，
        // 正好落在 teardown 的 join 空窗里，关机尾部断行。重挂后第二次信号
        // 可控：先排空日志再 _Exit，不断行。
        //
        // 必须用**独立的 signal_ioc + 专用线程**收信号，不能复用主 ioc：
        // 第一次信号的分支里就调了 ioc.stop()，主 ioc 一停，重挂的
        // async_wait 完成永不被派发，第二个信号到不了 handler —— 强制退出
        // 路径形同虚设。而 asio 已接管 SIGINT 的 OS 处置，也不会回落成
        // “默认杀进程”，对用户表现就是“第二次按了没反应”。
        static std::atomic<int> signal_count { 0 };
        std::function<void(const asio::error_code&, int)> on_signal;
        on_signal = [&](const asio::error_code& ec, int signal_number) {
            if (ec) {
                return;
            }
            signals.async_wait(on_signal);
            const int n = signal_count.fetch_add(1, std::memory_order_acq_rel) + 1;
            if (n == 1) {
                aqua::log_info_fmt("event=cli.shutdown signal={}", signal_number);
                aqua::log_info("event=cli.shutdown_force_hint");
                client.stop();
                ioc.stop();
                return;
            }
            aqua::log_error_fmt("event=cli.shutdown_forced signal={} cleanup=skipped",
                signal_number);
            aqua::shutdown_logger();
            ::_Exit(128 + signal_number);
        };
        signals.async_wait(on_signal);

        // std::jthread + stop_callback：stop 请求自动 signal_ioc.stop()，
        // 析构自动 join（signal_ioc 声明在线程之前，析构顺序安全）。
        std::jthread signal_thread([&](std::stop_token st) {
            std::stop_callback cb(st, [&] { signal_ioc.stop(); });
            signal_ioc.run();
        });

        ioc.run();

        // 控制线程可能正阻塞在一次设备枚举/切换事务里：request_stop 只保证循环退出。
        control_thread.request_stop();
        client.stop();
        // 主 ioc 已停：停掉信号循环（优雅路径必达；强制路径 _Exit 不经过这里）。
        // signal_thread 的 join 由 jthread 析构完成。
        signal_ioc.stop();
        // 返回值读取 exit_failure 前必须 join 所有写线程，否则诊断/控制异常
        // 可能在线程析构阶段才写入，主线程已按 false 返回 0。
        diag_thread.request_stop();
        if (diag_thread.joinable()) {
            diag_thread.join();
        }
        if (control_thread.joinable()) {
            control_thread.join();
        }

        aqua::log_info("event=cli.stopped");
        return exit_failure.load(std::memory_order_acquire) ? 1 : 0;
    } catch (const std::exception& e) {
        aqua::log_fatal_fmt("event=cli.fatal err=\"{}\"", aqua::log_quote(aqua::format_exception_message(e)));
        return 1;
    } catch (...) {
        aqua::log_fatal("event=cli.fatal");
        return 1;
    }
}

