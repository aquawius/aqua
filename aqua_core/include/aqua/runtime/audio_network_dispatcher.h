#ifndef AQUA_RUNTIME_AUDIO_NETWORK_DISPATCHER_H
#define AQUA_RUNTIME_AUDIO_NETWORK_DISPATCHER_H

// 采集 RT -> 共享 PCM 环 -> [编码线程] -> 每流编码帧队列 -> [发送线程] -> UDP。
//
// 解耦架构：编码与发送分属两个线程。
//   - 编码线程：数据驱动，capture 一推就醒，按各流帧长从环切帧 + 编码 + 入队。
//     Opus 编码慢只阻塞它自己。
//   - 发送线程：节拍驱动，高精度定时器按各流周期醒，从队列取**预编码**帧分片发送。
//     永不编码，永不被编码阻塞——1ms PCM 流不再被 Opus 编码拖垮。
// 队列深度不引入额外延迟：发送时刻由发送线程 pacing 决定，队列只是预编码帧等候发车。
//
// 采集侧不发生任何互斥、堆分配或 Asio 提交。

#include "aqua/audio/audio_frame.h"
#include "aqua/audio/codec/media_codec.h"
#include "aqua/audio/buffer/audio_block_ring.h"
#include "aqua/audio/buffer/encoded_frame_queue.h"
#include "aqua/audio/buffer/stream_packetizer.h"
#include "aqua/net/control/stream_table.h"
#include "aqua/net/udp/udp_server.h"
#include "aqua/config/runtime_config.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>
#include <vector>

namespace aqua::runtime {

// TEST ONLY：满队列 marker 保序回归需要直接驱动编码线程的私有状态。
class AudioNetworkDispatcherMarkerTest;
// TEST ONLY：编码耗时聚合回归需要注入确定性的每流编码器统计。
class AudioNetworkDispatcherTimingTest;

class AudioNetworkDispatcher final {
public:
    explicit AudioNetworkDispatcher(net::UdpServer& udp) noexcept;
    ~AudioNetworkDispatcher();

    AudioNetworkDispatcher(const AudioNetworkDispatcher&) = delete;
    AudioNetworkDispatcher& operator=(const AudioNetworkDispatcher&) = delete;

    bool start();
    void stop() noexcept;

    // RTP 首帧时间戳随机偏移（RFC 3550）。每流 SSRC 来自流表，不在这里设。
    void set_rtp_timestamp_offset(std::uint32_t offset) noexcept
    {
        rtp_timestamp_offset_ = offset;
    }

    // capture producer 每次写环后调用：唤醒编码线程。
    void publish_from_realtime(bool should_notify) noexcept;

    void set_block_ring(const audio::AudioBlockRing* ring) noexcept { block_ring_ = ring; }
    void set_stream_context(net::StreamTable* table, audio::AudioFormat format,
        std::uint32_t packet_frames) noexcept
    {
        stream_table_ = table;
        stream_format_ = format;
        stream_context_valid_ = table != nullptr && format.is_valid() && packet_frames != 0;
    }

    // ---- 诊断（ServerRuntime 快照直读）----
    [[nodiscard]] std::uint64_t frames_encoded() const noexcept { return frames_encoded_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t stream_context_generation() const noexcept
    {
        const std::lock_guard lock(contexts_mutex_);
        return contexts_generation_;
    }
    [[nodiscard]] std::uint64_t frames_broadcast() const noexcept { return frames_broadcast_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t frames_without_clients() const noexcept { return frames_without_clients_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t encode_failures() const noexcept { return encode_failures_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t dispatch_failures() const noexcept { return dispatch_failures_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t published_frames() const noexcept { return published_frames_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t worker_wakeups() const noexcept { return worker_wakeups_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t paced_sends() const noexcept { return paced_sends_.load(std::memory_order_relaxed); }
    // 追赶证据（发送线程晚醒补发的统计）：
    //   catchup_drains = 追赶补发的总帧数（每次唤醒实发帧数-1 累加）;
    //   catchup_bursts = 发生追赶的唤醒次数;max_burst = 单次最大补发帧数;
    //   phase_resets   = 晚醒超追赶上限且仍有帧未发（真丢拍）的次数——正常应为 0。
    [[nodiscard]] std::uint64_t catchup_drains() const noexcept { return catchup_frames_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t catchup_bursts() const noexcept { return catchup_bursts_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint32_t max_burst() const noexcept { return max_burst_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t phase_resets() const noexcept { return phase_resets_.load(std::memory_order_relaxed); }
    // 编码->发送交接队列满丢的帧数（各流合计）。发送侧丢拍的证据另见 phase_resets。
    [[nodiscard]] std::uint64_t dropped_frames() const noexcept;
    [[nodiscard]] std::uint64_t ring_skipped_frames() const noexcept { return ring_skipped_total_.load(std::memory_order_relaxed); }
    // 已入队的时钟 marker 数（各流合计）。源跳变注解，零负载，不占内容 seq 空间。
    [[nodiscard]] std::uint64_t markers_sent() const noexcept { return markers_sent_.load(std::memory_order_relaxed); }
    [[nodiscard]] double ring_backlog_ms() const noexcept;

    // 块龄：连续真实音频块的块首样本被采集 -> 写入环（引擎块大小对延迟的直接贡献）。
    // 静默块 / 时间线 tick / 停采后首个块 / 秒级离群值不计入，避免无播放或
    // “静默 → 播放”切换时把引擎旧 QPC 当成采集延迟。
    struct BlockAgeStats {
        double mean_ms = 0.0;
        double p99_ms = 0.0; // 以最大值近似（无分位数埋点）
        std::uint64_t samples = 0;
    };
    [[nodiscard]] BlockAgeStats take_block_age_stats() const noexcept;
    [[nodiscard]] audio::CodecTimingStats take_encode_timing() const noexcept;
    void note_block_age(std::uint64_t age_ns) noexcept;

private:
    friend class AudioNetworkDispatcherMarkerTest;
    friend class AudioNetworkDispatcherTimingTest;

    // 每流上下文：编码侧与发送侧各用一部分字段，队列是 SPSC 交接。
    // 编码线程只碰 packetizer/frame_buffer/encoder/queue.push;
    // 发送线程只碰 queue.consume/next_send/next_sequence。两侧字段不重叠，无竞争。
    // delta 重建经 shared_ptr 共享幸存 ctx 所有权：单 encode + 单 send 保证同角色
    // 线程不并发碰同一 ctx，且 rebuild 不改幸存流任何字段，故复用安全;另一线程
    // 可能仍持旧列表迭代，共享所有权保证旧列表释放前 ctx 不死。
    struct StreamContext {
        std::uint32_t stream_id = 0;
        std::uint32_t ssrc = 0;
        std::uint32_t packet_frames = 0;
        audio::MediaCodecKind codec = audio::MediaCodecKind::Pcm;
        // 编码侧
        std::unique_ptr<audio::StreamPacketizer> packetizer;
        std::vector<std::byte> frame_buffer;
        std::unique_ptr<audio::MediaEncoder> owned_encoder;
        audio::MediaEncoder* encoder = nullptr;
        std::uint64_t last_skipped = 0;
        // 时钟 marker（编码侧）：源每跳变一次（切歌缺口/停采 tick）累计跳变帧就增长。
        // 用累计增量探测跳变——停采期 tick 只 skip 不 write，样本下标不动，按样本下标
        // 增量消费会漏掉同下标的连续 tick;累计计数每 tick 都涨，两种跳变都探得到。
        std::uint64_t last_skip_total = 0;
        bool marker_pending = false;
        std::uint64_t pending_media = 0; // 待决 marker 携带的媒体时钟位置
        std::chrono::steady_clock::time_point last_marker_time { };
        // 交接
        audio::EncodedFrameQueue queue;
        // 发送侧
        std::chrono::steady_clock::time_point next_send { };
        // wire seq 纯游标：每内容 datagram 严格 +1，首帧锚定只定起点，
        // 此后永不重锚;媒体跳变只在 timestamp 表达。delta 重建整体复用 ctx，
        // 游标不再跨线程拷贝，仅发送线程读写;atomic(relaxed) 在发送热路径上
        // 与普通 u16 读写同码（x64 mov），无锁无额外开销。
        std::atomic<std::uint16_t> next_sequence { 0 };
        std::atomic<bool> sequence_initialized { false };

        StreamContext(std::uint32_t id, std::uint32_t ssrc_value, std::uint32_t frames_per_packet,
            audio::MediaCodecKind c, std::uint32_t queue_capacity, std::uint32_t max_payload)
            : stream_id(id)
            , ssrc(ssrc_value)
            , packet_frames(frames_per_packet)
            , codec(c)
            , queue(queue_capacity, max_payload)
        {
        }
    };
    // shared_ptr 而非 unique_ptr：rebuild 时另一线程可能仍持旧列表迭代，
    // 幸存 ctx 由新旧列表共享所有权，旧列表释放前不会被销毁。
    using ContextList = std::vector<std::shared_ptr<StreamContext>>;

    void encode_run(std::stop_token st) noexcept;
    void send_run(std::stop_token st) noexcept;
    // 按流表 generation delta 重建上下文（mutex 保护;两线程谁先发现变化谁重建）：
    // 幸存流原样复用，只有新流才构造。
    std::shared_ptr<ContextList> acquire_contexts() noexcept;
    void rebuild_contexts();
    // 编码线程：切一帧 + 编码 + 入队。返回 false = 暂无整帧。
    bool encode_one(StreamContext& ctx) noexcept;
    // 编码线程：探测源跳变，按节流把时钟 marker 入队（与音频共用队列保序）。
    void poll_skip_markers(StreamContext& ctx) noexcept;
    // pending marker 的媒体位置：有完整恢复帧时取切分游标，而不是较晚的写入前沿。
    [[nodiscard]] std::uint64_t pending_marker_media(const StreamContext& ctx) const noexcept;
    // 编码线程：入队一个零负载时钟 marker（携带媒体时钟位置）。
    // 返回 false = 队列满；此时 pending/time/markers_sent 必须保持原状。
    bool push_marker(StreamContext& ctx, std::uint64_t media) noexcept;
    // 发送线程：取一预编码帧 + 分片 + 发送。返回 false = 队列空。
    bool send_one(StreamContext& ctx) noexcept;
    void emit_encoded(StreamContext& ctx, const audio::EncodedFrame& frame) noexcept;
    [[nodiscard]] std::chrono::steady_clock::time_point next_stream_due(
        const ContextList& contexts) const noexcept;

    net::UdpServer& udp_;
    const audio::AudioBlockRing* block_ring_ = nullptr;

    net::StreamTable* stream_table_ = nullptr;
    audio::AudioFormat stream_format_ { };
    bool stream_context_valid_ = false;

    mutable std::mutex contexts_mutex_;
    std::shared_ptr<ContextList> contexts_;
    std::uint64_t contexts_generation_ = std::numeric_limits<std::uint64_t>::max();

    std::uint32_t rtp_timestamp_offset_ = 0;

    std::jthread encode_worker_;
    std::jthread send_worker_;

    alignas(64) std::atomic<std::uint64_t> wake_generation_ { 0 };
    alignas(64) std::atomic<std::uint64_t> published_frames_ { 0 };
    std::atomic<std::uint64_t> worker_wakeups_ { 0 };
    std::atomic<std::uint64_t> frames_encoded_ { 0 };
    std::atomic<std::uint64_t> frames_broadcast_ { 0 };
    std::atomic<std::uint64_t> frames_without_clients_ { 0 };
    std::atomic<std::uint64_t> encode_failures_ { 0 };
    std::atomic<std::uint64_t> dispatch_failures_ { 0 };
    std::atomic<std::uint64_t> paced_sends_ { 0 };
    std::atomic<std::uint64_t> catchup_bursts_ { 0 };
    std::atomic<std::uint64_t> catchup_frames_ { 0 };
    std::atomic<std::uint64_t> phase_resets_ { 0 };
    std::atomic<std::uint32_t> max_burst_ { 0 };
    std::atomic<std::uint64_t> ring_skipped_total_ { 0 };
    std::atomic<std::uint64_t> markers_sent_ { 0 };

    // 块龄诊断（RT 写，诊断读）。
    std::atomic<std::uint64_t> block_age_sum_ns_ { 0 };
    std::atomic<std::uint64_t> block_age_count_ { 0 };
    std::atomic<std::uint64_t> block_age_max_ns_ { 0 };

    // 发送失败日志节流（发送线程）。
    std::int64_t dispatch_error_log_ns_ = 0;
    std::uint64_t dispatch_error_log_total_ = 0;
};

} // namespace aqua::runtime

#endif // AQUA_RUNTIME_AUDIO_NETWORK_DISPATCHER_H