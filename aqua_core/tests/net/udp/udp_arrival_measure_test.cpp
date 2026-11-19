// WP-1.5a（#27）早戳测量表征测（design/p2_wp15_arrival_timestamp_design.md §3）。
//
// 宏 AQUA_ARRIVAL_EARLY_MEASURE 两态：
//   OFF（默认生产）：ReceiveHandler 原 2 参签名（static_assert 钉死）；生产路径
//     逐位等价由 OFF 构建全套 ctest 绿证明（本文件 OFF 分支只钉签名契约）。
//   ON（instrumented）：
//     1. arrival_ns ≡ current_arrival_ns（udp_client 原 now()，测量期不漂移）——
//        拥塞下 arrival 仍落在 strand 放行之后（若漂到 early 戳会落在放行之前）；
//     2. early_ns 落在 strand 派发之前（transport 层，拥塞 queue_only ≈ hold）；
//     3. queue_only / arrival_noise 诊断发布正确（count/p99/max + 原始样本恒等式
//        arrival_noise == arrival_ns − 末片 early_ns）；
//     4. 分片帧 arrival_noise 用**末片** early_ns（首片戳会偏大 ≥ 片间隔）；
//     5. 内核 UDP 丢弃计数 delta 支持（Windows GetUdpStatistics/GetIpStatistics，
//        wrap-safe；非 Windows 返回不可用）。
//
// 拥塞测必须用多线程 io 池（范式同 udp_arrival_executor_rehearsal_test.cpp）：
// 单 io 线程会被 strand 阻塞任务卡住无法 dequeue completion → queue_only≈0 假阴性。

#include "aqua/net/udp/frame_assembler.h"
#include "aqua/net/udp/network_frame.h"
#include "aqua/net/udp/udp_client.h"
#include "aqua/net/udp/udp_config.h"
#include "aqua/net/udp/udp_transport.h"

#include "aqua/diagnostics/kernel_udp_counters.h"

#include "io_thread.h"

#include <gtest/gtest.h>

#include <asio.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

using namespace std::chrono_literals;
using aqua::net::FrameAssembler;
using aqua::net::FrameAssemblerConfig;
using aqua::net::NetworkFrame;
using aqua::net::UdpClient;
using aqua::net::UdpTransport;

constexpr std::uint32_t kFrameCount = 96; // 2 ms @48k
constexpr std::uint32_t kSsrc = 0x12345678u;
constexpr std::uint32_t kSession = 0xA1B2C3D4u;

std::int64_t now_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::vector<std::byte> make_payload(std::size_t n, std::byte seed)
{
    std::vector<std::byte> out(n);
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = static_cast<std::byte>(std::to_integer<std::uint8_t>(seed) + (i & 0xFF));
    }
    return out;
}

// N 线程 io 池（范式同 rehearsal spike；不改 IoThread——其它测试在用）。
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

template <typename Predicate>
bool wait_until(Predicate predicate, std::chrono::milliseconds timeout = 3000ms)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) {
            return true;
        }
        std::this_thread::sleep_for(2ms);
    }
    return predicate();
}

} // namespace

// ---- 两态签名契约（OFF 逐位不变的可编译证据之一）----
TEST(UdpArrivalMeasureTest, ReceiveHandlerSignatureMatchesMacroState)
{
#if AQUA_ARRIVAL_EARLY_MEASURE
    static_assert(std::is_invocable_v<UdpTransport::ReceiveHandler,
                      const asio::ip::udp::endpoint&, std::span<const std::byte>, std::uint64_t>,
        "macro ON: ReceiveHandler must carry the early_ns diagnostic parameter");
    static_assert(!std::is_invocable_v<UdpTransport::ReceiveHandler,
                      const asio::ip::udp::endpoint&, std::span<const std::byte>>,
        "macro ON: 2-arg invocation must not compile");
#else
    static_assert(std::is_invocable_v<UdpTransport::ReceiveHandler,
                      const asio::ip::udp::endpoint&, std::span<const std::byte>>,
        "macro OFF (production): ReceiveHandler must keep the original 2-arg signature");
    static_assert(!std::is_invocable_v<UdpTransport::ReceiveHandler,
                      const asio::ip::udp::endpoint&, std::span<const std::byte>, std::uint64_t>,
        "macro OFF (production): no early_ns parameter may leak into the signature");
#endif
    SUCCEED();
}

#if AQUA_ARRIVAL_EARLY_MEASURE

namespace {

// transport 层拥塞 rig 的观测结果。
struct TransportObservation {
    bool ok = false;
    std::uint64_t early_ns = 0; // ReceiveHandler 透传的早戳
    std::int64_t handler_entry_ns = 0; // strand handler 入口 now()
    asio::ip::udp::endpoint sender { };
    std::size_t bytes = 0;
};

// 单轮 transport 拥塞测量：strand 被阻塞任务占住 hold 时长，datagram 的
// completion 在空闲 io 线程取 early 戳后 post 进 strand 排队。
TransportObservation run_transport_congestion(std::chrono::milliseconds hold,
    UdpTransport::QueueOnlyMeasure& measure_out)
{
    TransportObservation obs;
    asio::io_context io;
    UdpTransport receiver(io);
    if (!receiver.bind("127.0.0.1", 0).has_value()) {
        return obs;
    }
    UdpTransport sender(io);
    if (!sender.bind("127.0.0.1", 0).has_value()) {
        return obs;
    }
    const auto target = receiver.local_endpoint();

    auto result = std::make_shared<std::promise<TransportObservation>>();
    auto result_future = result->get_future();
    if (!receiver.start_receive(
            [result](const asio::ip::udp::endpoint& ep, std::span<const std::byte> data,
                std::uint64_t early_ns) {
                TransportObservation o;
                o.handler_entry_ns = now_ns();
                o.early_ns = early_ns;
                o.sender = ep;
                o.bytes = data.size();
                o.ok = true;
                result->set_value(o);
            })
             .has_value()) {
        return obs;
    }

    std::promise<void> entered;
    std::promise<void> release;
    auto entered_future = entered.get_future();
    auto release_future = release.get_future().share();
    // initiation（start_receive 内部 post）先于阻塞任务 post（strand FIFO）
    // ⇒ 收包必定先在途，阻塞任务才占住 strand。
    receiver.post_on_strand([&entered, release_future] {
        entered.set_value();
        (void)release_future.wait_for(3s); // 兜底超时防失败路径挂死 join
    });

    IoPool pool(io, 4); // 最后声明 ⇒ 最先析构（join 后才销毁 transport）

    if (entered_future.wait_for(2s) != std::future_status::ready) {
        release.set_value();
        return obs;
    }
    const auto payload = make_payload(64, std::byte { 0x5A });
    sender.send_to(target, payload);
    std::this_thread::sleep_for(hold); // 已知拥塞时长
    const auto release_ns = now_ns();
    release.set_value();

    if (result_future.wait_for(2s) != std::future_status::ready) {
        return obs;
    }
    obs = result_future.get();
    obs.ok = obs.ok && obs.handler_entry_ns >= release_ns && obs.early_ns < release_ns;
    measure_out = receiver.take_queue_only_measure();
    return obs;
}

// client 层 rig：sender transport + UdpClient，先学 endpoint（HeartbeatAck）。
struct ClientRig {
    asio::io_context io;
    UdpTransport sender { io };
    UdpClient client { io };
    asio::ip::udp::endpoint client_ep { };

    bool setup()
    {
        if (!sender.bind("127.0.0.1", 0).has_value()) {
            return false;
        }
        if (!client.set_remote("127.0.0.1", sender.local_endpoint().port()).has_value()) {
            return false;
        }
        client_ep = asio::ip::udp::endpoint(asio::ip::address_v4::loopback(),
            client.local_endpoint().port());
        return true;
    }

    void send_whole_frame(std::uint16_t seq, std::uint32_t timestamp)
    {
        const auto payload = make_payload(128, std::byte { 0x30 });
        const auto wire = NetworkFrame::audio(seq, timestamp, kSsrc, payload).encode();
        sender.send_to(client_ep, wire);
    }
};

bool learn_endpoint(ClientRig& rig)
{
    if (!rig.client.start_heartbeat(kSession, 5s)) {
        return false;
    }
    const auto ack = NetworkFrame::heartbeat_ack(kSession).encode();
    rig.sender.send_to(rig.client_ep, ack);
    return wait_until([&] { return rig.client.learned_peer_endpoint().has_value(); });
}

} // namespace

// ---- 表征 1：early_ns 落在 strand 派发之前 + queue_only 诊断发布 ----
TEST(UdpArrivalMeasureTest, TransportEarlyStampPrecedesStrandDispatchAndQueueOnlyPublished)
{
    UdpTransport::QueueOnlyMeasure measure;
    const auto obs = run_transport_congestion(60ms, measure);
    ASSERT_TRUE(obs.ok) << "early stamp did not precede strand dispatch (or rig timeout)";
    EXPECT_EQ(obs.bytes, 64u);
    EXPECT_NE(obs.sender.port(), 0u);
    // 拥塞 60ms：queue_only 应反映已知 hold（阈值 20ms，3× 裕量防 flake）。
    const auto queue_us = static_cast<std::int64_t>(
        (obs.handler_entry_ns - static_cast<std::int64_t>(obs.early_ns)) / 1000);
    RecordProperty("queue_only_us", static_cast<int>(queue_us));
    RecordProperty("qonly_max_us", std::to_string(measure.queue_only.max_us));
    EXPECT_GT(queue_us, 20'000) << "queue_only ~= 0 would mean completion forced through strand";
    // 诊断发布：count=1（单 datagram），max 精确 ≥ 阈值；p99 落溢出格时报
    // 最后一格中值 2046µs（直方图口径，见 arrival_measure.h），≥ 门控阈值即可。
    EXPECT_EQ(measure.queue_only.count, 1u);
    EXPECT_GE(measure.queue_only.max_us, 20'000.0);
    EXPECT_GE(measure.queue_only.p99_us, 2044.0);
    EXPECT_EQ(measure.last_early_ns, obs.early_ns);
    EXPECT_GE(measure.last_strand_start_ns, measure.last_early_ns);
}

// ---- 表征 1b：无拥塞基线 queue_only 亚毫秒 + 逐 datagram 计数 ----
TEST(UdpArrivalMeasureTest, TransportQueueOnlyBaselineSmall)
{
    asio::io_context io;
    UdpTransport receiver(io);
    ASSERT_TRUE(receiver.bind("127.0.0.1", 0).has_value());
    UdpTransport sender(io);
    ASSERT_TRUE(sender.bind("127.0.0.1", 0).has_value());
    const auto target = receiver.local_endpoint();

    std::atomic<int> received { 0 };
    std::atomic<std::uint64_t> last_early { 0 };
    ASSERT_TRUE(receiver.start_receive(
        [&](const asio::ip::udp::endpoint&, std::span<const std::byte>, std::uint64_t early_ns) {
            last_early.store(early_ns, std::memory_order_relaxed);
            received.fetch_add(1, std::memory_order_release);
        })
        .has_value());
    aqua::test::IoThread io_thread(io);

    constexpr int kPackets = 20;
    const auto payload = make_payload(32, std::byte { 0x11 });
    for (int i = 0; i < kPackets; ++i) {
        sender.send_to(target, payload);
    }
    ASSERT_TRUE(wait_until([&] { return received.load(std::memory_order_acquire) >= kPackets; }));

    const auto measure = receiver.take_queue_only_measure();
    RecordProperty("baseline_max_us", std::to_string(measure.queue_only.max_us));
    RecordProperty("baseline_p99_us", std::to_string(measure.queue_only.p99_us));
    EXPECT_EQ(measure.queue_only.count, static_cast<std::uint64_t>(kPackets));
    EXPECT_LT(measure.queue_only.max_us, 20'000.0) << "baseline queue_only too large";
    EXPECT_GT(measure.last_early_ns, 0u);
    EXPECT_EQ(measure.last_early_ns, last_early.load(std::memory_order_relaxed));
    EXPECT_GE(measure.last_strand_start_ns, measure.last_early_ns);
    // take 语义：读清后第二窗为空。
    const auto second = receiver.take_queue_only_measure();
    EXPECT_EQ(second.queue_only.count, 0u);
}

// ---- 表征 2：arrival_ns ≡ current_arrival_ns（测量期不漂移）+ arrival_noise 发布 ----
// 拥塞下 :200 原 now() 仍在 strand 放行之后取（若测量把 arrival 漂到 early 戳，
// arrival 会落在放行之前）；arrival_noise 捕获全量自伤（≥ hold）。
TEST(UdpArrivalMeasureTest, ClientArrivalStaysCurrentStampUnderCongestion)
{
    ClientRig rig;
    ASSERT_TRUE(rig.setup());
    std::atomic<std::int64_t> observed_arrival { 0 };
    rig.client.set_arrival_observer(
        [&](std::uint64_t, std::uint32_t, std::uint32_t, std::int64_t arrival_ns) {
            observed_arrival.store(arrival_ns, std::memory_order_release);
        });
    std::atomic<int> frames { 0 };
    ASSERT_TRUE(rig.client.start_receive(aqua::config::UDP_AUDIO_PAYLOAD_BYTES,
        [&](std::uint64_t, std::uint64_t, std::uint32_t, std::uint32_t, std::span<const std::byte>) {
            frames.fetch_add(1, std::memory_order_release);
        },
        /*exact_payload=*/false)
                    .has_value());

    // 先在无拥塞下学 endpoint（ACK 不能被阻塞任务卡住），再占住 strand 做测量。
    IoPool pool(rig.io, 4);
    ASSERT_TRUE(learn_endpoint(rig));

    std::promise<void> entered;
    std::promise<void> release;
    auto entered_future = entered.get_future();
    auto release_future = release.get_future().share();
    ASSERT_TRUE(rig.client.post_on_receive_strand([&entered, release_future] {
        entered.set_value();
        (void)release_future.wait_for(3s); // 兜底超时防失败路径挂死 join
    }));
    ASSERT_EQ(entered_future.wait_for(2s), std::future_status::ready);

    rig.send_whole_frame(100, 1000);
    std::this_thread::sleep_for(60ms); // 已知拥塞时长
    const auto release_ns = now_ns();
    release.set_value();

    ASSERT_TRUE(wait_until([&] { return frames.load(std::memory_order_acquire) >= 1; }));
    const auto arrival = observed_arrival.load(std::memory_order_acquire);
    ASSERT_GT(arrival, 0);
    // 核心断言：arrival 仍是 :200 原 now()（strand 放行之后），没有漂到 early。
    EXPECT_GE(arrival, release_ns)
        << "arrival_ns drifted to the early stamp: measurement must keep :200 now()";
    EXPECT_LE(arrival, now_ns());
    // arrival_noise 恒等式 + 拥塞量级。
    const auto early = rig.client.last_frame_early_ns();
    const auto noise = rig.client.last_arrival_noise_ns();
    EXPECT_GT(early, 0u);
    EXPECT_LT(static_cast<std::int64_t>(early), release_ns) << "early stamp must precede release";
    EXPECT_EQ(noise, static_cast<std::uint64_t>(arrival) - early);
    RecordProperty("arrival_noise_us", static_cast<int>(noise / 1000));
    EXPECT_GE(noise, 20'000'000ull) << "arrival_noise must capture the 60ms strand hold";
    const auto am = rig.client.take_arrival_noise_measure();
    EXPECT_EQ(am.count, 1u);
    EXPECT_GE(am.max_us, 20'000.0);
    EXPECT_GE(am.p99_us, 2044.0); // 溢出格中值口径（同 transport 表征）
    const auto qm = rig.client.take_queue_only_measure();
    EXPECT_GE(qm.queue_only.count, 1u);
    EXPECT_GE(qm.queue_only.max_us, 20'000.0);
    EXPECT_EQ(qm.last_early_ns, early); // 音频 datagram 是最后一个成功收包
}

// ---- 表征 2b：无拥塞单分片帧 arrival_noise 恒等式 ----
TEST(UdpArrivalMeasureTest, ClientArrivalNoiseIdentitySingleFragment)
{
    ClientRig rig;
    ASSERT_TRUE(rig.setup());
    std::atomic<std::int64_t> observed_arrival { 0 };
    rig.client.set_arrival_observer(
        [&](std::uint64_t, std::uint32_t, std::uint32_t, std::int64_t arrival_ns) {
            observed_arrival.store(arrival_ns, std::memory_order_release);
        });
    std::atomic<int> frames { 0 };
    ASSERT_TRUE(rig.client.start_receive(aqua::config::UDP_AUDIO_PAYLOAD_BYTES,
        [&](std::uint64_t, std::uint64_t, std::uint32_t, std::uint32_t, std::span<const std::byte>) {
            frames.fetch_add(1, std::memory_order_release);
        },
        /*exact_payload=*/false)
                    .has_value());
    aqua::test::IoThread io_thread(rig.io);
    ASSERT_TRUE(learn_endpoint(rig));

    const auto send_before_ns = now_ns();
    rig.send_whole_frame(100, 1000);
    ASSERT_TRUE(wait_until([&] { return frames.load(std::memory_order_acquire) >= 1; }));
    const auto arrival = observed_arrival.load(std::memory_order_acquire);
    EXPECT_GE(arrival, send_before_ns);
    EXPECT_LE(arrival, now_ns());
    const auto early = rig.client.last_frame_early_ns();
    EXPECT_GE(static_cast<std::int64_t>(early), send_before_ns);
    EXPECT_EQ(rig.client.last_arrival_noise_ns(), static_cast<std::uint64_t>(arrival) - early);
    const auto am = rig.client.take_arrival_noise_measure();
    EXPECT_EQ(am.count, 1u);
    EXPECT_LT(am.max_us, 20'000.0) << "uncongested arrival_noise should be sub-20ms";
}

// ---- 表征 3：分片帧 arrival_noise 用末片 early_ns ----
// 组装器层：乱序到达时"末片"= 补齐帧的那一片（按到达序），不是 frag_index 最大片。
TEST(UdpArrivalMeasureTest, AssemblerRecordsLastArrivedFragmentEarly)
{
    FrameAssemblerConfig config;
    config.frame_count = kFrameCount;
    config.max_frame_bytes = aqua::config::UDP_AUDIO_MAX_FRAME_BYTES;
    config.timeout_ns = 20'000'000;
    FrameAssembler assembler(config);

    const auto full = make_payload(aqua::config::UDP_AUDIO_PAYLOAD_BYTES, std::byte { 0x10 });
    const auto tail = make_payload(64, std::byte { 0x20 });

    // 顺序到达：frag0 early=100，frag1 early=900 → 末片戳 = 900（非首片 100）。
    const auto f0 = NetworkFrame::audio(100, 1000, kSsrc, full, aqua::net::kRtpPayloadTypePcm, 0, 2);
    const auto f1 = NetworkFrame::audio(101, 1000, kSsrc, tail, aqua::net::kRtpPayloadTypePcm, 1, 2);
    EXPECT_FALSE(assembler.push(f0, 1000, 100).has_value());
    const auto assembled = assembler.push(f1, 2000, 900);
    ASSERT_TRUE(assembled.has_value());
    EXPECT_EQ(assembled->last_early_ns, 900u);
    EXPECT_EQ(assembled->arrival_ns, 1000u); // 首片 arrival 口径不变（原语义保留）

    // 乱序到达：frag1 先到 early=500，frag0 后到补齐 early=800 → 末片戳 = 800。
    const auto g1 = NetworkFrame::audio(201, 1000 + kFrameCount, kSsrc, tail,
        aqua::net::kRtpPayloadTypePcm, 1, 2);
    const auto g0 = NetworkFrame::audio(200, 1000 + kFrameCount, kSsrc, full,
        aqua::net::kRtpPayloadTypePcm, 0, 2);
    EXPECT_FALSE(assembler.push(g1, 3000, 500).has_value());
    const auto assembled2 = assembler.push(g0, 4000, 800);
    ASSERT_TRUE(assembled2.has_value());
    EXPECT_EQ(assembled2->last_early_ns, 800u);

    // 单分片：本片即末片。
    const auto whole = NetworkFrame::audio(300, 1000 + 2 * kFrameCount, kSsrc, tail);
    const auto assembled3 = assembler.push(whole, 5000, 42);
    ASSERT_TRUE(assembled3.has_value());
    EXPECT_EQ(assembled3->last_early_ns, 42u);
}

// 端到端：两片间隔 30ms 发送，arrival_noise 必须 ≪ 30ms（用首片戳会 ≥30ms）。
TEST(UdpArrivalMeasureTest, FragmentedFrameArrivalNoiseUsesLastFragmentEarly)
{
    ClientRig rig;
    ASSERT_TRUE(rig.setup());
    rig.client.configure_assembly(kFrameCount, aqua::config::UDP_AUDIO_MAX_FRAME_BYTES, 20'000'000);
    std::atomic<std::int64_t> observed_arrival { 0 };
    rig.client.set_arrival_observer(
        [&](std::uint64_t, std::uint32_t, std::uint32_t, std::int64_t arrival_ns) {
            observed_arrival.store(arrival_ns, std::memory_order_release);
        });
    std::atomic<int> frames { 0 };
    ASSERT_TRUE(rig.client.start_receive(aqua::config::UDP_AUDIO_PAYLOAD_BYTES,
        [&](std::uint64_t, std::uint64_t, std::uint32_t, std::uint32_t, std::span<const std::byte>) {
            frames.fetch_add(1, std::memory_order_release);
        },
        /*exact_payload=*/false)
                    .has_value());
    aqua::test::IoThread io_thread(rig.io);
    ASSERT_TRUE(learn_endpoint(rig));

    const auto full = make_payload(aqua::config::UDP_AUDIO_PAYLOAD_BYTES, std::byte { 0x10 });
    const auto tail = make_payload(64, std::byte { 0x20 });
    const auto w0 = NetworkFrame::audio(100, 1000, kSsrc, full, aqua::net::kRtpPayloadTypePcm, 0, 2)
                      .encode();
    const auto w1 = NetworkFrame::audio(101, 1000, kSsrc, tail, aqua::net::kRtpPayloadTypePcm, 1, 2)
                      .encode();
    rig.sender.send_to(rig.client_ep, w0);
    std::this_thread::sleep_for(30ms); // 片间隔：首片戳口径会把这 30ms 算进 noise
    const auto frag1_send_ns = now_ns();
    rig.sender.send_to(rig.client_ep, w1);
    ASSERT_TRUE(wait_until([&] { return frames.load(std::memory_order_acquire) >= 1; }));

    const auto arrival = observed_arrival.load(std::memory_order_acquire);
    const auto early = rig.client.last_frame_early_ns();
    const auto noise = rig.client.last_arrival_noise_ns();
    EXPECT_EQ(noise, static_cast<std::uint64_t>(arrival) - early);
    RecordProperty("frag_noise_us", static_cast<int>(noise / 1000));
    // 末片戳必须在第二片发送之后取到（首片戳会早 30ms）。
    EXPECT_GE(static_cast<std::int64_t>(early), frag1_send_ns);
    EXPECT_LT(noise, 20'000'000ull)
        << "arrival_noise used the FIRST fragment early stamp (>= 30ms gap leaked in)";
    const auto am = rig.client.take_arrival_noise_measure();
    EXPECT_EQ(am.count, 1u) << "观测单位是帧：两片只记一个 arrival_noise 样本";
    EXPECT_LT(am.max_us, 20'000.0);
    // queue_only 逐 datagram：两片各一个样本。
    const auto qm = rig.client.take_queue_only_measure();
    EXPECT_GE(qm.queue_only.count, 2u);
}

// ---- 表征 4：内核 UDP 丢弃计数 delta 支持（零丢包证明的代码支持）----
TEST(UdpArrivalMeasureTest, KernelUdpCountersDeltaSupport)
{
    // wrap-safe delta 纯函数验证（DWORD 回绕一次内正确）。
    aqua::diagnostics::KernelUdpCounters before;
    before.available = true;
    before.udp_in_errors = 0xFFFF'FFF0ull;
    before.udp_in_datagrams = 0xFFFF'FFFFull;
    before.ip_in_discards = 5;
    aqua::diagnostics::KernelUdpCounters after;
    after.available = true;
    after.udp_in_errors = 0x10;
    after.udp_in_datagrams = 0x7;
    after.ip_in_discards = 5;
    const auto delta = aqua::diagnostics::kernel_udp_counters_delta(before, after);
    ASSERT_TRUE(delta.available);
    EXPECT_EQ(delta.udp_in_errors, 0x20u);
    EXPECT_EQ(delta.udp_in_datagrams, 8u);
    EXPECT_EQ(delta.ip_in_discards, 0u);
    // 任一侧不可用 → delta 不可用。
    aqua::diagnostics::KernelUdpCounters unavailable;
    EXPECT_FALSE(aqua::diagnostics::kernel_udp_counters_delta(unavailable, after).available);
    EXPECT_FALSE(aqua::diagnostics::kernel_udp_counters_delta(before, unavailable).available);

#ifdef _WIN32
    // 实机 API：全局计数（非 per-socket），只断言"可用 + 窗内交付计数 ≥ 注入数"
    //（背景 UDP 流量可能叠加，基线扣除由测量脚本做）。
    const auto baseline = aqua::diagnostics::read_kernel_udp_counters();
    ASSERT_TRUE(baseline.available) << "GetUdpStatistics/GetIpStatistics failed";

    asio::io_context io;
    asio::ip::udp::socket recv_socket(io);
    recv_socket.open(asio::ip::udp::v4());
    recv_socket.bind(asio::ip::udp::endpoint(asio::ip::address_v4::loopback(), 0));
    asio::ip::udp::socket send_socket(io);
    send_socket.open(asio::ip::udp::v4());
    constexpr int kPackets = 8;
    const auto payload = make_payload(16, std::byte { 0x77 });
    for (int i = 0; i < kPackets; ++i) {
        send_socket.send_to(asio::buffer(payload), recv_socket.local_endpoint());
        std::array<std::byte, 2048> buf { };
        asio::ip::udp::endpoint from;
        const auto n = recv_socket.receive_from(asio::buffer(buf), from);
        EXPECT_EQ(n, payload.size());
    }
    const auto current = aqua::diagnostics::read_kernel_udp_counters();
    ASSERT_TRUE(current.available);
    const auto window = aqua::diagnostics::kernel_udp_counters_delta(baseline, current);
    ASSERT_TRUE(window.available);
    EXPECT_GE(window.udp_in_datagrams, static_cast<std::uint64_t>(kPackets));
#else
    // Android/Linux：不编译内核 API 段，返回不可用。
    EXPECT_FALSE(aqua::diagnostics::read_kernel_udp_counters().available);
#endif
}

#endif // AQUA_ARRIVAL_EARLY_MEASURE