#ifndef AQUA_RUNTIME_AUDIO_NETWORK_DISPATCHER_H
#define AQUA_RUNTIME_AUDIO_NETWORK_DISPATCHER_H

// Capture RT -> 有界交接 -> network worker。
//
// dispatcher 是唯一跨越「audio 域 → 网络协议」的组件：它负责 wire 编码，
// UdpServer 只做按 session 感知的 datagram 扇出。
// 采集侧不发生任何互斥、堆分配或 Asio 提交。

#include "aqua/audio/audio_frame.h"
#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/queue/audio_block_ring.h"
#include "aqua/audio/queue/audio_frame_queue.h"
#include "aqua/audio/queue/stream_packetizer.h"
#include "aqua/net/control/stream_table.h"
#include "aqua/net/udp/udp_server.h"
#include "aqua/runtime/runtime_config.h"

#include <atomic>
#include <array>
#include <functional>
#include <memory>
#include <vector>
#include <chrono>
#include <cstdint>
#include <memory>
#include <stop_token>
#include <thread>

namespace aqua::runtime {

class AudioNetworkDispatcher final {
public:
    // encoder 在 start() 前一次性设定（独占所有权）；worker 线程只读。
    // 编码发生在 wire 打包之前：队列里始终是定长 PCM，编码器决定 payload 的
    // 字节数与编码格式（PCM 定长 / Opus 变长），RTP 头只关心 seq/timestamp。
    AudioNetworkDispatcher(audio::AudioFrameQueue& queue, net::UdpServer& udp,
        std::unique_ptr<audio::MediaEncoder> encoder) noexcept;
    ~AudioNetworkDispatcher();

    AudioNetworkDispatcher(const AudioNetworkDispatcher&) = delete;
    AudioNetworkDispatcher& operator=(const AudioNetworkDispatcher&) = delete;

    bool start();
    void stop() noexcept;

    // RTP 流参数（server 每 run 一组，由 ServerRuntime 在 start() 前一次性设定；
    // worker 启动后的 happens-before 由线程创建保证，运行期不再修改）：
    // ssrc = 发送流随机 ID；timestamp_offset = 首帧时间戳随机偏移（RFC 3550）。
    // 每帧的 media timestamp 由 CaptureTimeline 随 AudioFrame 交付（源停顿
    // 允许跳变），dispatcher 只追加 offset 并截断到 32 位。
    void set_rtp_params(std::uint32_t ssrc, std::uint32_t timestamp_offset) noexcept
    {
        rtp_ssrc_ = ssrc;
        rtp_timestamp_offset_ = timestamp_offset;
    }

    // 发包 pacing（server 在 start 前一次性设定，与 set_rtp_params 同一线程屏障）：
    // packet_interval > 0 时 worker 按该间隔逐包发送，把 capture 周期的成串发包
    // （burst）摊平到网络时间轴——接收端 J 不再被确定性 burst 撑大，自适应 target
    // 得以贴近地板。0 = 关闭（收到即发，旧行为）。积压 ≥
    // catchup_depth_slots_ 时进入追赶模式。
    // 追赶水位（槽）：由 ServerRuntime 按会话包周期把毫秒口径换算过来。
    // 默认值保持旧的槽口径，供未调用的路径/测试使用。
    void set_catchup_watermarks(std::uint32_t depth_slots, std::uint32_t low_water_slots) noexcept
    {
        catchup_depth_slots_ = depth_slots != 0 ? depth_slots : 1u;
        catchup_low_water_slots_ = low_water_slots < catchup_depth_slots_
            ? low_water_slots
            : catchup_depth_slots_ - 1u;
    }

    // Runtime 在 start() 前配置这些值，启动后保持不变。诊断快照读取实际生效值，
    // 尤其是 ServerRuntime 会按 packet interval 将毫秒水位换算成不同槽数。
    [[nodiscard]] std::uint32_t catchup_depth_slots() const noexcept
    {
        return catchup_depth_slots_;
    }

    [[nodiscard]] std::uint32_t catchup_low_water_slots() const noexcept
    {
        return catchup_low_water_slots_;
    }

    void set_pacing(std::chrono::nanoseconds packet_interval) noexcept
    {
        pacing_interval_ = packet_interval;
        if (queue_.frame_count() != 0 && packet_interval.count() > 0) {
            ns_per_frame_ = static_cast<std::int64_t>(packet_interval.count())
                / static_cast<std::int64_t>(queue_.frame_count());
        }
        pacing_anchored_ = false;
        have_last_sent_ = false;
        schedule_reanchor_ = true;
    }

    // capture producer 在每次 queue.push() 成功后调用。每次推进 generation；
    // 仅当 push 发布后仍判断本次 frame 可能需要唤醒 consumer 时 notify worker。
    // should_notify 是 producer 的唤醒提示，不是并发后的队列状态事实。
    // generation 解决 load→wait 竞态，notify_one() 唤醒已经阻塞的 worker。
    void publish_from_realtime(bool should_notify) noexcept;

    // TCP 媒体通道的投递口（S8）：与 UDP 广播公用同一份编码后的帧。
    // 空 = 没有 TCP 订阅者，热路径上只多一次指针判空。
    using MediaFanout = std::function<std::size_t(std::shared_ptr<const std::vector<std::byte>>)>;
    void set_media_fanout(MediaFanout fanout) noexcept { media_fanout_ = std::move(fanout); }

    // 诊断：frame 已从 handoff queue 取出并交给 network layer 的次数。
    // 源静默时发出的零负载时间线 marker 数（PT=98）。与 frames_encoded 分开计：
    // marker 不走编码器，混在一起会让"编码产出率"失真。
    [[nodiscard]] std::uint64_t silence_markers() const noexcept
    {
        return silence_markers_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint64_t frames_encoded() const noexcept
    {
        return frames_encoded_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t dropped_frames() const noexcept
    {
        // 口径说明：此处计的是 handoff queue 满丢（与 queue_dropped_frames 同源），
        // 不是 dispatcher 自身编码/发送失败。别名保留供 server 诊断快照直读。
        return queue_.dropped_frames();
    }
    [[nodiscard]] std::uint64_t frames_broadcast() const noexcept
    {
        return frames_broadcast_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t frames_without_clients() const noexcept
    {
        return frames_without_clients_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t encode_failures() const noexcept
    {
        return encode_failures_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t dispatch_failures() const noexcept
    {
        return dispatch_failures_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t published_frames() const noexcept
    {
        return published_frames_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t worker_wakeups() const noexcept
    {
        return worker_wakeups_.load(std::memory_order_relaxed);
    }
    // pacing 诊断：
    // - paced_sends：pacing 模式下发出的包数（含追赶拍发出的包）；
    // - catchup_drains：追赶模式处于 active 时发送的**包数**，不是追赶 episode 数。
    //   增长说明队列曾触发追赶；单凭它不能判定 worker 饿死，需结合队列突发和调度
    //   延迟排查。paced_sends 包含这些包。
    // 2026-10-19：三者都进了 server 诊断快照（原来只出现在 stop 日志行里）。
    [[nodiscard]] std::uint64_t paced_sends() const noexcept
    {
        return paced_sends_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t catchup_drains() const noexcept
    {
        return catchup_drains_.load(std::memory_order_relaxed);
    }
    // 追赶是否正在进行（逐拍状态量，1Hz 快照要抓瞬态靠它）。
    [[nodiscard]] bool catchup_active() const noexcept
    {
        return catchup_active_.load(std::memory_order_relaxed);
    }
    // 有效包周期（ns）：depth(槽) → 延迟(ms) 的换算因子。0 = pacing 关闭。
    [[nodiscard]] std::uint64_t pacing_interval_ns() const noexcept
    {
        return static_cast<std::uint64_t>(pacing_interval_.count());
    }

private:
    void run(std::stop_token st) noexcept;
    // 发送单包（队列为空返回 false）。drain / drain_paced 共用。
    bool send_one() noexcept;

    // 媒体时间排程：下一包的发送时刻 = 锚点墙钟 + (下一包媒体时间 - 锚点媒体时间)。
    // 锚点只在会话起点 / 源断流时更新；**队列排空不重置**——否则相位随每个
    // capture block 漂移，接收端看到的到达间隔会在 3~4.5 个包周期之间游走。
    [[nodiscard]] std::chrono::steady_clock::time_point next_send_from_media(
        std::chrono::steady_clock::time_point now) noexcept;
    void drain() noexcept;
    // pacing 出队：未到发送时刻不动队列；积压 ≥ 追赶深度则按 SPEEDUP 倍速逐包
    // 排空（不再一次性清空，避免把突发整批搬到接收端）。
    void drain_paced(std::chrono::steady_clock::time_point& next_send) noexcept;

    audio::AudioFrameQueue& queue_;

    // ---- 块环数据源（set_block_ring 启用；为空时走帧队列）----
    const audio::AudioBlockRing* block_ring_ = nullptr;
    std::uint32_t ring_frame_count_ = 0;
    std::unique_ptr<audio::StreamPacketizer> ring_packetizer_;
    std::vector<std::byte> ring_frame_buffer_;
    std::uint32_t catchup_depth_slots_ = config::DISPATCH_PACING_CATCHUP_DEPTH_SLOTS;
    std::uint32_t catchup_low_water_slots_ = config::DISPATCH_PACING_CATCHUP_LOW_WATER_SLOTS;
    // 入队到 dispatcher dequeue/start 的等待；不含后续 codec encode 和 socket send。
    static constexpr std::size_t kWaitBuckets = 128; // 1ms 桶，127 = ≥127ms
public:
    // 取走窗口统计（诊断线程调用；读后清零）。返回 {均值ms, p99ms, 最大ms}。
    struct DispatchWaitStats {
        double mean_ms = 0.0;
        double p99_ms = 0.0;
        double max_ms = 0.0;
        // 块龄：引擎块大小对延迟的直接贡献（采集→入队）。
        double block_age_mean_ms = 0.0;
        double block_age_p99_ms = 0.0;
        // 本窗口采到的块龄样本数。0 = **没有埋点**（例如后端不提供 qpc），
        // 这时 mean 也是 0，但含义是"不知道"而不是"零延迟"——账本据此渲染 "—"。
        std::uint64_t block_age_samples = 0;
    };
    [[nodiscard]] DispatchWaitStats take_dispatch_wait_stats() const noexcept;
    // ---- 窗口观测（P0：解释小包 swait 上升用） ----
    // 采样点写进字段名，避免"深度"这种含糊说法被误读：
    //   enq_pre_*   producer 游标在 push **之前**的深度；
    //   enq_post_*  push 发布**之后**的深度（可能为 0：consumer 立刻取走）；
    //   deq_start_* consume callback 的 tail/head 快照，**包含**本次交出的那一帧；
    //   debt_*      该包相对绝对时刻表的落后量（now - scheduled），只记正值；
    //   batch_*     一次 drain 循环里连续发出的包数。
    // 全部是 1 槽 / 100µs / 1 包的直方图，RT 侧只做加法与分桶，读取时按桶换出清零。
    struct WindowStats {
        std::uint64_t enq_samples = 0;
        double enq_pre_mean = 0.0;
        double enq_pre_p50 = 0.0;
        double enq_pre_p99 = 0.0;
        std::uint32_t enq_pre_peak = 0;
        double enq_post_mean = 0.0;
        double enq_post_p50 = 0.0;
        double enq_post_p99 = 0.0;
        std::uint32_t enq_post_peak = 0;
        std::uint64_t deq_start_samples = 0;
        double deq_start_mean = 0.0;
        double deq_start_p50 = 0.0;
        double deq_start_p99 = 0.0;
        std::uint32_t deq_start_peak = 0;
        std::uint64_t debt_samples = 0;
        double debt_mean_us = 0.0;
        double debt_p50_us = 0.0;
        double debt_p99_us = 0.0;
        double debt_max_us = 0.0;
        std::uint32_t batch_max = 0;
        std::uint64_t reanchor_count = 0;
        std::uint64_t debt_clamp_count = 0;
        std::uint64_t catchup_entries = 0;
        // 155 ms 定位（只读时钟，不改逻辑）。dur 与 late 必须都要：
        // dur≈155/late≈0 ⇒ 排程自己要求的睡眠；dur≈late≈155 ⇒ 到点没被调度；
        // cv_dur≈155 ⇒ CV 唤醒迟到；send_max≈155 ⇒ 卡在 encode/入队。
        double pace_ahead_max_ms = 0.0;
        double pace_dur_max_ms = 0.0;
        double pace_late_max_ms = 0.0;
        double cv_dur_max_ms = 0.0;
        double send_max_ms = 0.0;
    };
    void note_enqueue_depth(std::uint32_t before_slots, std::uint32_t after_slots) noexcept;
    [[nodiscard]] WindowStats take_window_stats() const noexcept;

    // 编码耗时分布（P0：编码能否留在 RT 路径的判据）。
    [[nodiscard]] audio::CodecTimingStats take_encode_timing() const noexcept
    {
        return encoder_ != nullptr ? encoder_->take_encode_timing() : audio::CodecTimingStats { };
    }

    // 块龄（ns）：从块首样本被采集到入队。RT 线程调用。
    void note_block_age(std::uint64_t age_ns) noexcept
    {
        if (age_ns == 0) {
            return;
        }
        block_age_sum_ns_.fetch_add(age_ns, std::memory_order_relaxed);
        block_age_count_.fetch_add(1, std::memory_order_relaxed);
        const auto bucket = static_cast<std::size_t>(
            std::min<std::uint64_t>(age_ns / 1000000u, kWaitBuckets - 1));
        block_age_hist_[bucket].fetch_add(1, std::memory_order_relaxed);
    }
private:
    mutable std::atomic<std::uint64_t> dispatch_wait_sum_ns_ { 0 };
    mutable std::atomic<std::uint64_t> dispatch_wait_count_ { 0 };
    mutable std::atomic<std::uint64_t> dispatch_wait_max_ns_ { 0 };
    mutable std::array<std::atomic<std::uint32_t>, kWaitBuckets> dispatch_wait_hist_ { };
    mutable std::atomic<std::uint64_t> block_age_sum_ns_ { 0 };
    mutable std::atomic<std::uint64_t> block_age_count_ { 0 };
    mutable std::array<std::atomic<std::uint32_t>, kWaitBuckets> block_age_hist_ { };
    void note_dequeue_depth(std::uint32_t slots) noexcept;
    void note_debt(std::uint64_t debt_ns) noexcept;
    void note_batch(std::uint32_t packets) noexcept;
    void note_debt_clamp() noexcept
    {
        debt_clamp_count_.fetch_add(1, std::memory_order_relaxed);
    }
    void note_catchup_entry() noexcept
    {
        catchup_entry_count_.fetch_add(1, std::memory_order_relaxed);
    }
    void note_reanchor() noexcept
    {
        reanchor_count_.fetch_add(1, std::memory_order_relaxed);
    }
    static constexpr std::size_t kDepthBuckets = 64;   // 1 槽/格，63 = ≥63
    static constexpr std::size_t kDebtBuckets = 64;    // 100µs/格，63 = ≥6.3ms
    static constexpr std::size_t kBatchBuckets = 16;   // 1 包/格，15 = ≥15
    mutable std::array<std::atomic<std::uint32_t>, kDepthBuckets> enq_post_hist_ { };
    mutable std::array<std::atomic<std::uint32_t>, kDepthBuckets> enq_pre_depth_hist_ { };
    mutable std::array<std::atomic<std::uint32_t>, kDepthBuckets> deq_start_hist_ { };
    mutable std::array<std::atomic<std::uint32_t>, kDebtBuckets> debt_hist_ { };
    mutable std::array<std::atomic<std::uint32_t>, kBatchBuckets> batch_hist_ { };
    mutable std::atomic<std::uint64_t> debt_sum_ns_ { 0 };
    mutable std::atomic<std::uint64_t> pace_ahead_max_ns_ { 0 };
    mutable std::atomic<std::uint64_t> pace_dur_max_ns_ { 0 };
    mutable std::atomic<std::uint64_t> pace_late_max_ns_ { 0 };
    mutable std::atomic<std::uint64_t> cv_dur_max_ns_ { 0 };
    mutable std::atomic<std::uint64_t> send_max_ns_ { 0 };
    mutable std::atomic<std::uint64_t> debt_max_ns_ { 0 };
    mutable std::atomic<std::uint64_t> reanchor_count_ { 0 };
    mutable std::atomic<std::uint64_t> debt_clamp_count_ { 0 };
    mutable std::atomic<std::uint64_t> catchup_entry_count_ { 0 };
    net::UdpServer& udp_;
    // ---- 多流（V4 P3）----
    // 由流表驱动发送：每条流一个编码器、一个 SSRC、一套发送序号，扇出按 stream_id 筛选。
    // 表为空时退回"单编码器 + 广播全体"的旧路径（测试与单流部署）。
public:
    // 数据源切换（V4 P3：多打包时长的前置改造）。
    // ring 非空 = 从共享块环按 F 切帧；为空 = 从帧队列取（旧路径）。
    // 环的寿命必须长于 dispatcher（ServerRuntime 持有）。
    void set_block_ring(const audio::AudioBlockRing* ring, std::uint32_t frame_count) noexcept
    {
        block_ring_ = ring;
        ring_frame_count_ = frame_count == 0 ? 1 : frame_count;
        ring_packetizer_.reset();
        if (ring != nullptr) {
            ring_packetizer_ = std::make_unique<audio::StreamPacketizer>(
                ring_frame_count_, ring->bytes_per_frame());
            ring_frame_buffer_.assign(
                static_cast<std::size_t>(ring_frame_count_) * ring->bytes_per_frame(), std::byte { });
        }
    }

    // 环数据源下"因读者掉队而跳过的帧数"（所有流求和）。0 = 没有丢失。
    // 由发送线程累加到原子量上：诊断线程读 vectors（send_streams_）是数据竞争，
    // 而且早先这里读的是**兜底**切分器，恒为 0——那让"ring_skip=0"变成了
    // "这个计数器不可能非零"，用它证明"环没丢数据"是无效的。
    // 环里"已写入但还没被任何流取走"的音频时长（ms）：这是 ring 路径上
    // "帧在缓冲区里等了多久"的等价量，账本用它代替队列的 dispatch_wait。
    [[nodiscard]] double ring_backlog_ms() const noexcept;
    [[nodiscard]] std::uint64_t ring_skipped_frames() const noexcept
    {
        return ring_skipped_total_.load(std::memory_order_relaxed);
    }

    void set_stream_context(net::StreamTable* table, audio::AudioFormat format,
        std::uint32_t frame_count) noexcept
    {
        stream_table_ = table;
        stream_format_ = format;
        stream_frame_count_ = frame_count;
        stream_context_valid_ = table != nullptr && format.is_valid() && frame_count != 0;
    }

private:
    struct StreamSendState {
        std::uint32_t stream_id = 0;
        // ---- 块环模式（每流自己的帧长与发送时刻）----
        std::uint32_t frame_count = 0; // 这条流的帧长（来自流表）
        std::unique_ptr<audio::StreamPacketizer> packetizer;
        std::vector<std::byte> frame_buffer;
        std::chrono::steady_clock::time_point next_send { };
        std::uint64_t last_skipped = 0; // 上次读到的切分器跳过计数（增量入原子总和）
        std::uint32_t ssrc = 0;
        audio::MediaCodecKind codec { audio::MediaCodecKind::Pcm };
        audio::MediaEncoder* encoder = nullptr; // 指向 encoder_ 或 owned
        std::unique_ptr<audio::MediaEncoder> owned;
        std::uint16_t next_sequence = 0;
        bool sequence_initialized = false;
    };

    // 取下一帧（队列或块环）。返回 false = 暂时没有可发的帧。
    // depth 是"出队时的积压槽数"，供既有的深度/追赶统计使用。
    bool take_frame(audio::AudioFrame& out, std::uint64_t& enqueue_ns,
        std::uint32_t& depth) noexcept;
    [[nodiscard]] std::size_t pending_slots() const noexcept;
    // 追赶模式看的"积压压力"：**只有帧队列有意义**。块环里天然积压着一个采集
    // 块的量（读者本来就该落后写者），把环里的帧数当积压会让追赶模式永久开启
    // ——实测每帧都以 3 倍速发出，对端表现为持续欠载。
    [[nodiscard]] std::size_t backlog_slots() const noexcept
    {
        return block_ring_ != nullptr ? 0u : queue_.size_slots();
    }
    // 环模式下"下一条流该发的时刻"：排程直接跟各流自己的时刻，而不是固定间隔。
    [[nodiscard]] std::chrono::steady_clock::time_point next_stream_due() const noexcept;
    [[nodiscard]] bool has_pending() const noexcept { return pending_slots() > 0; }

    // 把流表同步成发送状态（只在表内容变化时重建；worker 线程调用）。
    void refresh_send_streams() noexcept;
    // 编码 + 分片 + 发送一帧到一条流。返回 false 表示这一帧没能发出去。
    // 返回送达的会话数；-1 = 这一帧没能发出去（编码失败 / 分片失败 / socket 失败）。
    int emit_stream_frame(StreamSendState& stream, const audio::AudioFrame& frame,
        std::uint32_t timestamp, std::size_t& payload_bytes) noexcept;
    // 没有流表时的隐式流：会话编码器 + rtp_ssrc_ + 广播全体。
    StreamSendState& legacy_send_stream() noexcept;

    net::StreamTable* stream_table_ = nullptr;
    audio::AudioFormat stream_format_ { };
    std::uint32_t stream_frame_count_ = 0;
    bool stream_context_valid_ = false;
    std::vector<StreamSendState> send_streams_;
    // 快照代次：初值取 max，保证第一帧一定取一次快照（generation 从 0 开始）。
    std::uint64_t send_streams_generation_ = std::numeric_limits<std::uint64_t>::max();
    std::atomic<std::uint64_t> ring_skipped_total_ { 0 };
    StreamSendState legacy_stream_;

    std::unique_ptr<audio::MediaEncoder> encoder_;
    std::uint32_t rtp_ssrc_ = 0;
    // wire 层的发送序号：**逐 datagram** 递增（与 frame.sequence 的"逐帧"语义不同）。
    // 分片之后一帧可能对应 N 个 datagram，接收端的帧身份来自 timestamp，不来自这个序号。
    std::uint16_t next_send_sequence_ = 0;
    // 首个包沿用 packetizer 的帧序号：未分片的流因此与旧行为逐包一致
    // （诊断里的 wire seq 仍可与帧序号对照）。分片之后 seq 会跑到帧序号前面，
    // 这是必然的——帧身份由 timestamp 决定，不由 seq 决定。
    bool send_sequence_initialized_ = false;
    std::atomic<std::uint64_t> fragments_sent_ { 0 };
    std::uint32_t rtp_timestamp_offset_ = 0;
    // ---- 缓存行隔离 ----
    // 采集 RT 线程**只写**下面这一组（publish_from_realtime）；worker 线程写紧随其后的
    // 诊断组。两组都是每包各写一次的热计数器，挤在同一条 cache line 上会让两个线程
    // 互相把对方的 line 抢成M 状态——在音频热路径上这是纯浪费的调度抖动。
    // 项目里已有先例：AudioFrameQueue 的 head_/tail_ 同样用 alignas(64) 分开。
    alignas(64) std::atomic<std::uint64_t> wake_generation_ { 0 };
    alignas(64) std::atomic<std::uint64_t> published_frames_ { 0 };
    // ---- worker /诊断组 ----
    std::atomic<std::uint64_t> worker_wakeups_ { 0 };
    std::atomic<std::uint64_t> frames_encoded_ { 0 };
    // 源静默时间线标记（零负载包）的发送数；与 frames_encoded_ 分开计数，
    // 但两者都计入"上线包数"。
    std::atomic<std::uint64_t> silence_markers_ { 0 };
    std::atomic<std::uint64_t> frames_broadcast_ { 0 };
    std::atomic<std::uint64_t> frames_without_clients_ { 0 };
    std::atomic<std::uint64_t> encode_failures_ { 0 };
    std::atomic<std::uint64_t> dispatch_failures_ { 0 };
    std::jthread worker_;
    // pacing 间隔（0 = 关闭）。start 前设定，运行期只读。
    MediaFanout media_fanout_;
    std::chrono::nanoseconds pacing_interval_ { 0 };
    std::chrono::steady_clock::time_point pacing_anchor_wall_ { };
    std::uint64_t pacing_anchor_ts_ = 0;
    std::uint64_t last_sent_timestamp_ = 0;
    bool pacing_anchored_ = false;
    bool have_last_sent_ = false;
    bool schedule_reanchor_ = true;
    std::int64_t ns_per_frame_ = 0;
    std::atomic<std::uint64_t> paced_sends_ { 0 };
    std::atomic<std::uint64_t> catchup_drains_ { 0 };
    // 追赶迟滞状态。语义见 runtime_config.h 的 DISPATCH_PACING_CATCHUP_LOW_WATER_SLOTS。
    // 2026-10-19 改原子：诊断快照线程要读它（"server 现在正在追赶吗"），而它由
    // worker 线程写——非原子读是数据竞争。原注释说"仅 worker 线程访问"，暴露给
    // 诊断后该前提不再成立。
    std::atomic<bool> catchup_active_ { false };
};

} // namespace aqua::runtime

#endif // AQUA_RUNTIME_AUDIO_NETWORK_DISPATCHER_H
