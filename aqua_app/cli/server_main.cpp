// aqua_server_cli：完整 server。参数解析在 cli_parser_server，装配与生命周期在 ServerRuntime。

#include "aqua/config/diagnostics_config.h"
#include "aqua/diagnostics/snapshot_line.h"
#include "aqua/diagnostics/snapshot_view.h"
#include "aqua/logger/logger.h"
#include "aqua/net/address/address_utils.h"
#include "aqua/runtime/server_runtime.h"

#include "cli_parser/cli_parser_server.h"
#include "signal_guard.h"

#include <asio/io_context.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <iostream>
#include <memory>
#include <stop_token>
#include <thread>

int main(int argc, char** argv)
{
    // LogDrain 必须最先声明：按逆序析构，它在所有 worker（diag_thread /
    // signal_guard / runtime）join 之后最后执行同步排空，保证关机尾部不断行。
    // 第二次信号的 ::_Exit 强制路径不经过这里（by design：不做清理，
    // 但强退分支里会显式排空一次）。
    struct LogDrain {
        ~LogDrain() { aqua::shutdown_logger(); }
    };
    const LogDrain log_drain;
    aqua::cli::configure_console_utf8();
    aqua::runtime::ServerRuntimeConfig cfg;
    aqua::LogLevel log_level = aqua::default_log_level();
    std::string log_file; // --log-file：日志 tee 到文件（见 aqua::init_logger）
    if (const auto exit_code = aqua::cli::cli_exit_code(
            aqua::cli::parse_server_cli(argc, argv, cfg, log_level, log_file))) {
        return *exit_code;
    }

    try {
        aqua::init_logger(log_file);
        aqua::set_log_level(log_level);
        if (!log_file.empty()) {
            aqua::log_info_fmt("event=cli.logging file=\"{}\"", aqua::log_quote(log_file));
        }
        aqua::log_debug_fmt("event=cli.config log_level={} bind_v4={} bind_v6={} tcp_port={} udp_port={} channels={} sample_rate_hz={} encoding={} frame_count={} default_codec={} default_pcm_ms={:.3f} default_opus_ms={:.3f} allow_pcm={} allow_opus={} capture_source={} capture_device=\"{}\"",
            aqua::log_level_name(log_level),
            cfg.ipv4.empty() ? std::string { "<none>" } : cfg.ipv4,
            cfg.ipv6.empty() ? std::string { "<none>" } : cfg.ipv6,
            cfg.tcp_port, cfg.udp_port,
            cfg.format ? cfg.format->channels : 0, cfg.format ? cfg.format->sample_rate : 0,
            cfg.format ? static_cast<int>(cfg.format->encoding) : static_cast<int>(aqua::audio::AudioEncoding::INVALID),
            cfg.packet_frames,
            aqua::audio::media_codec_kind_name(cfg.default_codec),
            cfg.default_pcm_packet_duration_ms, cfg.default_opus_packet_duration_ms,
            cfg.allow_pcm_connection, cfg.allow_opus_connection,
            static_cast<int>(cfg.capture.source),
            aqua::log_quote(cfg.capture.route.is_pinned() ? cfg.capture.route.device->value() : std::string("system")));

        asio::io_context ioc;
        auto server = std::make_shared<aqua::runtime::ServerRuntime>(ioc, cfg);
        if (!server->start()) {
            aqua::log_fatal_fmt("event=cli.start_failed err=\"{}\"",
                aqua::log_quote(server->last_start_error()));
            return 1;
        }

        // 启动行：两族各自的绑定地址 + 两条面的端口。控制面与数据面共用地址，
        // 所以没有"两个面族不同"这回事了。
        const auto served_families = server->udp_served_families();
        aqua::log_info_fmt("event=cli.started bind_v4={} bind_v6={} tcp_port={} udp_port={} served={} codec={} channels={} sample_rate_hz={} encoding={} frame_count={} packet_ms={:.3f}",
            cfg.ipv4.empty() ? std::string { "<none>" } : cfg.ipv4,
            cfg.ipv6.empty() ? std::string { "<none>" } : cfg.ipv6, cfg.tcp_port,
            server->udp_port(), served_families.to_string(),
            aqua::audio::media_codec_kind_name(cfg.default_codec), server->audio_format().channels,
            server->audio_format().sample_rate,
            static_cast<int>(server->audio_format().encoding), server->packet_frames(),
            server->audio_format().sample_rate > 0
                ? 1000.0 * static_cast<double>(server->packet_frames())
                    / static_cast<double>(server->audio_format().sample_rate)
                : 0.0);
        // 诊断源统一读聚合快照（aqua::diagnostics::ServerDiagnosticsSnapshot）：diag tick
        // 先刷新一次，保证同一行内各模块块来自同一份近似读值。每个模块由 ServerSnapshotView
        // 渲染成一段紧凑块（audio{...} capture{...} pktz{...} ring{...} dsp{...} net{...}
        // sess{...}）；模块内速率以 T/D/R 缩写（total / 距上次快照增量 / 每秒速率），详见
        // doc/diagnostics.md §3。tick 于 SnapshotLine 求值在专用 diag 线程上顺序执行（不得占用
        // 网络 ioc，见下方 diag_thread 注释），快照内只有该线程一个读写者。
        auto snapshot = std::make_shared<aqua::diagnostics::ServerDiagnosticsSnapshot>(
            server->take_diagnostics_snapshot());
        aqua::diagnostics::ServerSnapshotView snapshot_view(cfg.capture.source);
        aqua::diagnostics::SnapshotLine line("Server");
        line.add_source("state", [&] { return snapshot_view.render_state(*snapshot, server->udp_port()); });
        // 错误名从错误通道取（快照不携带；与 client 的 render_playback 同形）。
        line.add_source("audio", [&] {
            return snapshot_view.render_audio(*snapshot,
                aqua::audio::audio_error_name(server->last_audio_error()));
        });
        line.add_source("capture", [&] { return snapshot_view.render_capture(*snapshot); });
        line.add_source("pktz", [&] { return snapshot_view.render_packetizer(*snapshot); });
        line.add_source("ring", [&] { return snapshot_view.render_ring(*snapshot); });
        line.add_source("dsp", [&] { return snapshot_view.render_dispatcher(*snapshot); });
        line.add_source("net", [&] { return snapshot_view.render_net(*snapshot); });
        line.add_source("sess", [&] { return snapshot_view.render_sessions(*snapshot); });
        line.add_source("led", [&] { return snapshot_view.render_ledger(*snapshot); });
        // 诊断 tick 用独立线程而非 ioc 定时器：即便诊断行已压缩成紧凑块，同步写
        // 控制台（Windows 控制台写可阻塞数 ms ~ 数十 ms）仍会卡住 tx strand 发包泵
        // 与 session/heartbeat 处理，在链路上制造周期性收包空隙。独立线程承担格式化
        // 与写盘，避免该问题。take_diagnostics_snapshot 是 C API 契约、任意线程可调，
        // 无并发问题。
        // std::jthread：析构时自动 request_stop + join，取代原先的
        // atomic<bool> 停止旗 + 手写 DiagThreadJoin RAII。
        // 声明顺序保证 diag_thread 先于其引用的 server / snapshot / diag 析构。
        // 终态与诊断/控制线程异常都置失败；主线程 join 后再读退出码。
        std::atomic<bool> terminal_failure { false };
        std::jthread diag_thread([&](std::stop_token st) {
            // 与 GUI 同构：诊断线程异常不得逃出 jthread（逃出 = std::terminate）。
            // catch 中的诊断日志也允许失败，但 graceful stop 必须始终执行。
            try {
                while (!st.stop_requested()) {
                    *snapshot = server->take_diagnostics_snapshot();
                    // 每秒一行、9 个块：info 级是长跑唯一的观测面（服务端同样要有，
                    // 否则脚本里的 swait / p99 / 队列积压永远是 `--`）。
                    // debug 留给逐包 trace——那类输出会淹掉日志、拖慢收发。
                    line.log_info();
                    // 分片睡眠：停止请求至多晚一个分片（50ms）被观察到。
                    for (int i = 0; i < 20 && !st.stop_requested(); ++i) {
                        std::this_thread::sleep_for(
                            aqua::config::DIAGNOSTICS_SNAPSHOT_INTERVAL / 20);
                    }
                }
            } catch (const std::exception& e) {
                terminal_failure.store(true, std::memory_order_relaxed);
                try {
                    aqua::log_error_fmt("event=cli.diag_thread_failed err=\"{}\"",
                        aqua::log_quote(aqua::format_exception_message(e)));
                } catch (...) {
                }
                server->stop();
                ioc.stop();
            } catch (...) {
                terminal_failure.store(true, std::memory_order_relaxed);
                try {
                    aqua::log_error("event=cli.diag_thread_failed err=unknown_exception");
                } catch (...) {
                }
                server->stop();
                ioc.stop();
            }
        });
        aqua::log_debug_fmt("event=cli.diag_tick interval_ms={} dedicated_thread=true",
            aqua::config::DIAGNOSTICS_SNAPSHOT_INTERVAL.count());

        // 控制 tick 必须**离开主 io_context 线程**（对称 client_main 9739fa4）：
        // service_capture_switching → CaptureManager::tick → DeviceSetPoller::poll
        // 是同步 WASAPI COM 枚举 + 默认设备查询（实测 9~11ms，偶发 >15ms）；
        // 错误驱动的 restart_on_error（stop/join/start 设备事务）更是数百毫秒的
        // 阻塞操作。放在主 ioc 上时，每 500ms 卡停的不只 recv，还有**音频发送泵
        // + 心跳 ACK**——客户端会把这段空档计入 arrival gap，甚至误判 UDP 路径
        // 死亡（测量污染的服务端来源）。专用 jthread 承担枚举与设备事务，
        // 主 ioc 只留 recv / send 泵 / heartbeat / tx。
        // service_capture_switching 经 lifecycle_mutex_ 与 start()/stop()/诊断
        // 快照串行化，内部无 ioc/strand 依赖，任意专用线程可调（客户端
        // poll_control 已验证同构路径）。
        // 声明顺序保证 control_thread 先于其引用的 server / ioc 析构
        // （jthread 析构自动 request_stop + join，分片睡眠 ≤50ms 保证及时退出）。
        // 运行期终态失败（Degraded / capture Fatal）由控制线程置位；主线程正常
        // teardown 后按它返回 1，脚本用 `&&` 才能判出服务端失败（与 client 对齐）。
        std::jthread control_thread([&server, &ioc, &terminal_failure](std::stop_token st) {
            // 与 GUI server 同构：设备事务/日志异常不得逃出 jthread。catch 中的
            // 诊断日志也允许失败，但 graceful stop 必须始终执行。
            try {
                const auto period = aqua::runtime::RUNTIME_CONTROL_POLL_INTERVAL;
                auto next = std::chrono::steady_clock::now() + period;
                while (!st.stop_requested()) {
                    while (!st.stop_requested() && std::chrono::steady_clock::now() < next) {
                        std::this_thread::sleep_for(std::min<std::chrono::milliseconds>(
                            std::chrono::duration_cast<std::chrono::milliseconds>(
                                next - std::chrono::steady_clock::now()),
                            std::chrono::milliseconds { 50 }));
                    }
                    if (st.stop_requested()) {
                        return;
                    }
                    next = std::chrono::steady_clock::now() + period;
                    if (aqua::log_level_enabled(aqua::LogLevel::Trace)) {
                        aqua::log_trace_fmt("event=cli.control_poll_tick state={}",
                            aqua::runtime::runtime_state_name(server->state()));
                    }
                    // 一拍控制事务 + 终态裁决（poll_control，对称 client）：
                    // 设备错误 -> restart 候选链；FollowSystem 轮询默认设备变化并跟随；
                    // Degraded（后端内部错误）与 capture Fatal（链耗尽/预算超限）是终止条件。
                    // 设备枚举/切换事务是同步 WASAPI 调用（实测 9~15ms）。
                    // 它已不在网络线程上，但仍要有可观测的慢拍记录
                    // （与 client 的 cli.control_poll_slow 对称）。
                    const auto poll_started = std::chrono::steady_clock::now();
                    const auto verdict = server->poll_control();
                    if (const auto poll_us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - poll_started)
                            .count();
                        poll_us >= 5000) {
                        aqua::log_debug_fmt("event=cli.control_poll_slow elapsed_us={}", poll_us);
                    }
                    if (verdict != aqua::runtime::ServerRuntime::ControlPoll::Continue) {
                        terminal_failure.store(true, std::memory_order_relaxed);
                        aqua::log_debug_fmt("event=cli.control_poll_terminal state={} reason={}",
                            aqua::runtime::runtime_state_name(server->state()),
                            server->last_terminal_error());
                        if (verdict == aqua::runtime::ServerRuntime::ControlPoll::StopDegraded) {
                            aqua::log_warn_fmt("event=cli.degraded reason=\"{}\"",
                                aqua::log_quote(server->last_terminal_error()));
                        } else {
                            aqua::log_error_fmt("event=cli.capture_fatal reason=\"{}\"",
                                aqua::log_quote(server->last_terminal_error()));
                        }
                        server->stop();
                        ioc.stop();
                        return;
                    }
                }
            } catch (const std::exception& e) {
                terminal_failure.store(true, std::memory_order_relaxed);
                try {
                    aqua::log_error_fmt("event=cli.control_thread_failed err=\"{}\"",
                        aqua::log_quote(aqua::format_exception_message(e)));
                } catch (...) {
                }
                server->stop();
                ioc.stop();
            } catch (...) {
                terminal_failure.store(true, std::memory_order_relaxed);
                try {
                    aqua::log_error("event=cli.control_thread_failed err=unknown_exception");
                } catch (...) {
                }
                server->stop();
                ioc.stop();
            }
        });
        aqua::log_debug_fmt("event=cli.control_poll_config interval_ms={} dedicated_thread=true",
            aqua::runtime::RUNTIME_CONTROL_POLL_INTERVAL.count());

        // 两段式关闭由共享 SignalGuard 处理：第一次 callback 负责 server->stop() + ioc.stop()，
        // 第二次强制退出；独立 signal_ioc 保证主 ioc 停止后仍能收到再次信号。
        aqua::cli::SignalGuard signal_guard([&] {
            server->stop();
            ioc.stop();
        });

        ioc.run();

        // 先请求控制线程退出，再拆 runtime：与 client_main 同一顺序。
        // 反过来的话，正在设备事务里的控制线程会先被 stop() 的 lifecycle 锁挡住，
        // 主线程干等一个几百毫秒的枚举/切换，且期间无法响应第二次 Ctrl+C。
        control_thread.request_stop();
        server->stop();
        // 主 ioc 已停：停掉信号循环（优雅路径必达；强制路径 _Exit 不经过这里）。
        signal_guard.stop();
        // 返回值读取 terminal_failure 前必须 join 所有写线程，否则诊断/控制异常
        // 可能在线程析构阶段才写入，主线程已按 false 返回 0。
        diag_thread.request_stop();
        if (diag_thread.joinable()) {
            diag_thread.join();
        }
        if (control_thread.joinable()) {
            control_thread.join();
        }

        aqua::log_info_fmt("event=cli.stopped frames_encoded={} frames_broadcast={} sessions={}",
            server->frames_encoded(), server->frames_broadcast(),
            server->sessions_snapshot().size());
        return terminal_failure.load(std::memory_order_acquire) ? 1 : 0;
    } catch (const std::exception& e) {
        aqua::log_fatal_fmt("event=cli.fatal err=\"{}\"", aqua::log_quote(aqua::format_exception_message(e)));
        return 1;
    } catch (...) {
        aqua::log_fatal("event=cli.fatal");
        return 1;
    }
}
