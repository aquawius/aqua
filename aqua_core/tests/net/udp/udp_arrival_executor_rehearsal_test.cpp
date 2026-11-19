// WP-1.5a-pre 可行性 rehearsal（#27，design/p2_wp15_arrival_timestamp_design.md §4.1/§8）。
// test-only spike：raw asio 镜像 Option S，不经 UdpTransport，不改任何生产代码。
//
// 验证对象：生产 transport 的 socket 以 strand 构造（udp_transport.h:242 socket(strand)）。
// Option S 把 completion handler 改绑 asio::bind_executor(strand.get_inner_executor(), …)
// （io_context executor）。本 spike 验证该 handler 是否真在 io_context 线程直接跑
// （strand 派发之前），而非仍被 asio 强制经 socket 的 strand 派发：
//   断言 A（off-strand 执行）：completion 内 strand.running_in_this_thread() == false。
//   断言 B（拥塞下早戳先于派发）：strand 被阻塞任务占住时，
//     queue_only = strand_start_ns − early_ns 反映已知拥塞时长（hold 80ms → 断言 >20ms）。
//     strand_start_ns 在 completion 里 asio::post(strand, …) 投递的 lambda 入口取。
//
// 关键陷阱：必须用多线程 io 池（这里 4 线程）。单 io 线程会被 strand 阻塞任务卡住，
// IOCP completion 根本无法 dequeue → early_ns 落在拥塞之后 → queue_only≈0 假阴性。
// 多线程池让一个线程 dequeue completion（取 early_ns）的同时另一线程卡在 strand 里，
// 真正分离 "IOCP dequeue" 与 "strand 派发"。
//
// initiation 语义说明：socket(strand) 要求 async_receive_from 的**发起**在 strand 上
// （asio  initiating-thread 契约），故经 asio::post(strand, …) 投递 initiation；
// 只有 **completion** 绑 io_context executor。initiation 先于阻塞任务 post（strand FIFO），
// 保证收包在途后才占住 strand。

#include <asio.hpp>

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <iostream>
#include <stop_token>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using Strand = asio::strand<asio::io_context::executor_type>;

std::int64_t now_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// N 线程 io 池：每个 jthread 跑 io.run()，work_guard 保活，stop_callback 显式 io.stop()，
// 析构自动 request_stop + join（范式同 tests/net/io_thread.h 的 IoThread，但多线程；
// 不改 IoThread 本身——其它测试在用）。
struct IoPool {
    IoPool(asio::io_context& io, unsigned n)
    {
        threads.reserve(n);
        for (unsigned i = 0; i < n; ++i) {
            threads.emplace_back([&io](std::stop_token st) {
                std::stop_callback cb(st, [&io] { io.stop(); });
                const auto guard = asio::make_work_guard(io);
                io.run();
            });
        }
    }
    IoPool(const IoPool&) = delete;
    IoPool& operator=(const IoPool&) = delete;
    std::vector<std::jthread> threads;
};

struct Observation {
    bool ok = false; // 2s 超时内完成且收包成功（4 字节 payload）
    bool in_strand = true; // 断言 A 实测值（completion 内 running_in_this_thread）
    std::int64_t early_ns = 0; // completion handler 入口戳（IOCP dequeue 后最早用户态戳）
    std::int64_t strand_start_ns = 0; // post 进 strand 的 lambda 入口戳
    std::size_t bytes = 0;
    std::thread::id completion_tid {};
    std::thread::id strand_tid {};
    std::int64_t queue_only_us() const { return (strand_start_ns - early_ns) / 1000; }
};

// 单轮 rehearsal。congest=true 时先占住 strand，early 戳取到后再 hold 已知时长才放行。
// 所有同步均带 2s 超时；失败路径也放行阻塞任务，防析构 join 挂死。
Observation run_rehearsal(bool congest, std::chrono::milliseconds hold)
{
    Observation obs;

    asio::io_context io;
    Strand strand = asio::make_strand(io);

    // buf/recv_ep 声明在 socket 之前：析构时 socket 先关（取消在途 op），buf 后亡。
    std::array<std::byte, 2048> buf {};
    asio::ip::udp::endpoint recv_ep {};

    asio::ip::udp::socket recv_socket(strand); // 镜像生产：socket 以 strand 构造
    asio::ip::udp::socket send_socket(io); // 普通发送 socket，环回 send_to
    recv_socket.open(asio::ip::udp::v4());
    recv_socket.bind(asio::ip::udp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
    const auto target = recv_socket.local_endpoint();
    send_socket.open(asio::ip::udp::v4());
    send_socket.bind(asio::ip::udp::endpoint(asio::ip::make_address("127.0.0.1"), 0));

    auto result = std::make_shared<std::promise<Observation>>();
    auto result_future = result->get_future();
    auto early_taken = std::make_shared<std::promise<void>>();
    auto early_future = early_taken->get_future();
    auto initiated = std::make_shared<std::promise<void>>();
    auto initiated_future = initiated->get_future();

    // Option S 的 completion handler：绑 io_context executor（被测语义核心）。
    // 只做 O(1) 三件事：取 early_ns、记录 off-strand 证据、post 进 strand。
    auto completion = [&strand, &recv_ep, result, early_taken](
                          const asio::error_code& ec, std::size_t bytes) {
        const auto early = now_ns(); // ① 早戳（strand 派发之前）
        const bool in_strand = strand.running_in_this_thread(); // ② 断言 A
        const auto tid = std::this_thread::get_id();
        const auto endpoint = recv_ep; // 单 outstanding 下 off-strand 读稳定（契约修订点）
        early_taken->set_value();
        asio::post(strand, [result, early, in_strand, tid, bytes, ec, endpoint] {
            Observation o;
            o.strand_start_ns = now_ns(); // strand lambda 入口戳
            o.strand_tid = std::this_thread::get_id();
            o.early_ns = early;
            o.in_strand = in_strand;
            o.completion_tid = tid;
            o.bytes = bytes;
            o.ok = !ec && bytes == 4 && endpoint.port() != 0;
            result->set_value(o);
        });
    };

    // initiation 尊重 socket(strand)：post 到 strand 上发起 async_receive_from。
    // 先于阻塞任务 post（strand FIFO）⇒ 收包必定先在途，阻塞任务才占住 strand。
    asio::post(strand, [&recv_socket, &buf, &recv_ep, &strand, completion, initiated] {
        recv_socket.async_receive_from(asio::buffer(buf), recv_ep,
            asio::bind_executor(strand.get_inner_executor(), completion));
        initiated->set_value();
    });

    std::promise<void> entered; // 阻塞任务已进入 strand（保证占住后才发包）
    std::promise<void> release; // 主测试线程放行
    auto entered_future = entered.get_future();
    auto release_future = release.get_future();
    if (congest) {
        asio::post(strand, [&entered, &release_future] {
            entered.set_value();
            // 3s 兜底超时：测试失败路径（主线程早退未 set_value）也不挂死 join。
            (void)release_future.wait_for(3s);
        });
    }

    // 池最后声明 ⇒ 最先析构（join 全部 io 线程后才销毁 socket/buf/promise）。
    IoPool pool(io, 4);

    if (initiated_future.wait_for(2s) != std::future_status::ready) {
        release.set_value();
        return obs; // ok=false
    }
    if (congest && entered_future.wait_for(2s) != std::future_status::ready) {
        release.set_value();
        return obs;
    }

    const std::array<std::byte, 4> payload {
        std::byte { 0x01 }, std::byte { 0x02 }, std::byte { 0x7f }, std::byte { 0xff }
    };
    send_socket.send_to(asio::buffer(payload), target);

    // 等 completion 在空闲 io 线程取到 early 戳（此时 strand 仍被占）。
    if (early_future.wait_for(2s) != std::future_status::ready) {
        release.set_value();
        return obs;
    }
    if (congest) {
        std::this_thread::sleep_for(hold); // 已知拥塞时长：queue_only 应 ≥ hold−裕量
    }
    release.set_value(); // 放行阻塞任务 → strand 排队 lambda 得以执行

    if (result_future.wait_for(2s) != std::future_status::ready) {
        return obs;
    }
    obs = result_future.get();
    return obs;
}

} // namespace

// 断言 A：completion handler 不被 strand 串行化（拥塞场景下验证最有意义：
// strand 正被另一线程占住，completion 仍在别的 io 线程直接跑）。
TEST(UdpArrivalExecutorRehearsalTest, OffStrandCompletion)
{
    const auto obs = run_rehearsal(true, 80ms);
    ASSERT_TRUE(obs.ok) << "rehearsal did not complete within timeout";
    EXPECT_FALSE(obs.in_strand)
        << "completion handler ran inside strand: asio forced strand dispatch "
           "despite bind_executor(get_inner_executor())";
    // 注：不额外断言 completion_tid != strand_tid——线程池里同一 OS 线程完全可能
    // 先 dequeue completion（off-strand），放行后又轮到它执行 strand lambda；
    // 线程相同不代表被 strand 串行化。off-strand 的权威证据是 running_in_this_thread
    // == false（strand 正被另一线程占住时 completion 仍立即执行）+ 断言 B 的 queue_only。
    std::cout << "[rehearsal] OffStrandCompletion: in_strand=" << std::boolalpha
              << obs.in_strand << ", queue_only=" << obs.queue_only_us() << "us\n";
}

// 断言 B：拥塞下 early_ns 落在 strand 派发之前，queue_only 反映已知 hold 时长。
// hold 80ms，断言 >20ms（留足裕量防 flake）。3 轮独立 rig。
TEST(UdpArrivalExecutorRehearsalTest, EarlyStampPrecedesStrandDispatchUnderCongestion)
{
    for (int i = 0; i < 3; ++i) {
        const auto obs = run_rehearsal(true, 80ms);
        ASSERT_TRUE(obs.ok) << "iteration " << i << " did not complete within timeout";
        EXPECT_FALSE(obs.in_strand) << "iteration " << i;
        const auto queue_us = obs.queue_only_us();
        std::cout << "[rehearsal] congestion iter " << i
                  << ": queue_only=" << queue_us << "us (hold=80ms)\n";
        EXPECT_GT(queue_us, 20'000)
            << "iteration " << i
            << ": early stamp did NOT precede strand dispatch under congestion "
               "(queue_only ~= 0 would mean completion was forced through strand)";
    }
}

// 基线对照：无拥塞，queue_only 应很小（纯 post 排队 + 调度，亚毫秒级）。
TEST(UdpArrivalExecutorRehearsalTest, BaselineQueueOnlySmall)
{
    for (int i = 0; i < 5; ++i) {
        const auto obs = run_rehearsal(false, 0ms);
        ASSERT_TRUE(obs.ok) << "iteration " << i << " did not complete within timeout";
        EXPECT_FALSE(obs.in_strand) << "iteration " << i;
        const auto queue_us = obs.queue_only_us();
        std::cout << "[rehearsal] baseline iter " << i
                  << ": queue_only=" << queue_us << "us\n";
        EXPECT_GE(queue_us, 0);
        EXPECT_LT(queue_us, 20'000) << "iteration " << i << ": baseline queue_only too large";
    }
}