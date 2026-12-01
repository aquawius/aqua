#include "aqua/runtime/audio_network_dispatcher.h"

#include "aqua/config/diagnostics_config.h"
#include "aqua/logger/logger.h"
#include "aqua/net/udp/network_frame.h"
#include "aqua/config/runtime_config.h"
#include "aqua/util/steady_time.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>

#include <memory>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
// clang-format off: windows.h 必须先于 mmsystem.h（mmsystem.h 依赖 windows.h
// 基础类型），且 NOMINMAX 必须在 windows.h 之前定义；顺序 load-bearing，禁止排序。
#include <windows.h>
#include <mmsystem.h>
// clang-format on
#ifdef _MSC_VER
#pragma comment(lib, "winmm.lib")
#endif
#include "audio/public/wasapi/wasapi_lifecycle.h"
#endif

namespace aqua::runtime {

namespace {

// 单调取最大值：只用来观测"最长等了多久"，不参与任何判断。
    void note_max_ns(std::atomic<std::uint64_t>& slot, std::chrono::steady_clock::duration d) noexcept
    {
        if (d <= std::chrono::steady_clock::duration::zero()) {
            return;
        }
        const auto ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(d).count());
        auto prev = slot.load(std::memory_order_relaxed);
        while (ns > prev
            && !slot.compare_exchange_weak(prev, ns, std::memory_order_relaxed)) {
        }
    }

#ifdef _WIN32
// Windows 默认定时器粒度 15.6ms：sleep_until(几 ms) 会被向上量化，pacing 间隔
// （典型 1~10ms）完全失效——发送线程一觉睡 15.6ms，接收端看到周期性空隙。
// 优先用 CREATE_WAITABLE_TIMER_HIGH_RESOLUTION（Win10 1809+，亚毫秒精度、无
// 系统级副作用）；创建失败的老系统退化为 timeBeginPeriod(1) + sleep_until。
    class PaceWaiter final {
    public:
        PaceWaiter() noexcept
        {
            timer_ = ::CreateWaitableTimerExW(nullptr, nullptr,
                CREATE_WAITABLE_TIMER_MANUAL_RESET | CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                TIMER_ALL_ACCESS);
            if (!timer_) {
                period_raised_ = (::timeBeginPeriod(1) == TIMERR_NOERROR);
            }
        // 手动复位的取消事件：stop_callback 置位后 wait_until 立即返回。
        // 没有它，dispatcher.stop() 要等满当前 pacing 间隔（合法 ptime 上限
        // 100ms）才能 join 发送线程，关窗/Ctrl+C 的收尾时间不可控。
            cancel_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        }
        PaceWaiter(const PaceWaiter&) = delete;
        PaceWaiter& operator=(const PaceWaiter&) = delete;
        ~PaceWaiter()
        {
            if (timer_) {
                ::CloseHandle(timer_);
            }
            if (cancel_) {
                ::CloseHandle(cancel_);
            }
            if (period_raised_) {
                ::timeEndPeriod(1);
            }
        }

        [[nodiscard]] const char* mode() const noexcept
        {
            return timer_ ? "high_res_timer"
                          : (period_raised_ ? "time_begin_period" : "sleep_until_default");
        }

    // 唤醒正在 wait_until 的线程（另一线程调用）。幂等、noexcept。
        void interrupt() noexcept
        {
            if (cancel_) {
                ::SetEvent(cancel_);
            }
        }

        void wait_until(std::chrono::steady_clock::time_point deadline) noexcept
        {
            if (!timer_) {
                if (!cancel_) {
                    std::this_thread::sleep_until(deadline);
                    return;
                }
                const auto remaining_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now())
                                              .count();
                if (remaining_ms <= 0) {
                    return;
                }
            // 退化路径也走可中断等待：WAIT_OBJECT_0 + 1 = 取消。
                (void)::WaitForSingleObject(cancel_, static_cast<DWORD>(remaining_ms));
                return;
            }
        // 可等待定时器的时间基准与 steady_clock 不同 → 用相对超时（负的 100ns
        // 计数）。允许晚醒（下一拍重算），不允许早于 deadline 空转，故循环兜底。
            for (;;) {
                const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    deadline - std::chrono::steady_clock::now())
                                           .count();
                if (remaining <= 0) {
                    return;
                }
                LARGE_INTEGER due;
                due.QuadPart = -(remaining / 100);
                if (!::SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
                    std::this_thread::sleep_until(deadline);
                    return;
                }
                if (cancel_) {
                    const HANDLE handles[2] = { timer_, cancel_ };
                    const DWORD signalled = ::WaitForMultipleObjects(2, handles, FALSE, INFINITE);
                    if (signalled == WAIT_OBJECT_0 + 1) {
                        return; // 被 interrupt() 唤醒
                    }
                    if (signalled == WAIT_FAILED) {
                        std::this_thread::sleep_until(deadline);
                        return;
                    }
                } else {
                    ::WaitForSingleObject(timer_, INFINITE);
                }
            }
        }

    private:
        HANDLE timer_ = nullptr;
        HANDLE cancel_ = nullptr;
        bool period_raised_ = false;
    };
#else
// Linux/Android 的睡眠精度（hrtimer）足够覆盖 ms 级 pacing，无需特殊处理。
// 但同样要可被 stop 打断：用 condition_variable 的 timed wait 代替裸 sleep。
    class PaceWaiter final {
    public:
        [[nodiscard]] const char* mode() const noexcept
        {
            return "sleep_until";
        }

        void interrupt() noexcept
        {
            try {
                const std::lock_guard lock(mutex_);
                cancelled_ = true;
                cv_.notify_all();
            } catch (...) {
                cancelled_ = true; // 锁失败也要置取消位（plain bool 写，退化路径）
            }
        }

        void wait_until(std::chrono::steady_clock::time_point deadline) noexcept
        {
            try {
                std::unique_lock lock(mutex_);
                (void)cv_.wait_until(lock, deadline, [this] { return cancelled_; });
            } catch (...) {
            // cv/锁不可用（system_error）：退化为普通 sleep；noexcept 边界内吞掉，
            // 不让 pacing 线程因等待原语异常而 terminate。
                try {
                    std::this_thread::sleep_until(deadline);
                } catch (...) {
                }
            }
        }

    private:
        std::mutex mutex_;
        std::condition_variable cv_;
        bool cancelled_ = false;
    };
#endif

} // namespace

AudioNetworkDispatcher::AudioNetworkDispatcher(net::UdpServer& udp) noexcept
    : udp_(udp)
{
    log_debug("event=server.dispatch_config mode=decoupled_encode_send source=block_ring");
}

AudioNetworkDispatcher::~AudioNetworkDispatcher()
{
    stop();
}

bool AudioNetworkDispatcher::start()
{
    if (encode_worker_.joinable() || send_worker_.joinable()) {
        log_warn("event=server.dispatch_start_rejected reason=already_running");
        return false;
    }
    try {
        std::jthread encode_worker([this](std::stop_token st) {
            std::stop_callback cb(st, [this] {
                wake_generation_.fetch_add(1, std::memory_order_release);
                wake_generation_.notify_all();
            });
            encode_run(st);
        });
        std::jthread send_worker([this](std::stop_token st) {
            send_run(st);
        });
        encode_worker_.swap(encode_worker);
        send_worker_.swap(send_worker);
        log_debug("event=server.dispatch_started");
        return true;
    } catch (const std::system_error& e) {
        log_error_fmt("event=server.dispatch_start_failed err=\"{}\"", aqua::log_quote(format_exception_message(e)));
        return false;
    } catch (...) {
        log_error("event=server.dispatch_start_failed");
        return false;
    }
}

void AudioNetworkDispatcher::stop() noexcept
{
    encode_worker_.request_stop();
    send_worker_.request_stop();
    if (encode_worker_.joinable()) {
        encode_worker_.join();
    }
    if (send_worker_.joinable()) {
        send_worker_.join();
    }
    log_debug_fmt("event=server.dispatch_stopped frames_encoded={} paced_sends={} worker_wakeups={}",
        frames_encoded_.load(std::memory_order_relaxed),
        paced_sends_.load(std::memory_order_relaxed),
        worker_wakeups_.load(std::memory_order_relaxed));
}

void AudioNetworkDispatcher::publish_from_realtime(bool should_notify) noexcept
{
    published_frames_.fetch_add(1, std::memory_order_relaxed);
    wake_generation_.fetch_add(1, std::memory_order_release);
    if (should_notify) {
        wake_generation_.notify_one();
    }
}

std::shared_ptr<AudioNetworkDispatcher::ContextList>
AudioNetworkDispatcher::acquire_contexts() noexcept
{
    const std::lock_guard lock(contexts_mutex_);
    if (!stream_context_valid_ || stream_table_ == nullptr || block_ring_ == nullptr) {
        return nullptr;
    }
    const auto gen = stream_table_->generation();
    if (gen != contexts_generation_ || !contexts_) {
        try {
            rebuild_contexts();
        } catch (const std::exception& e) {
            log_error_fmt("event=server.dispatch_context_rebuild_failed err=\"{}\"",
                aqua::log_quote(format_exception_message(e)));
            return nullptr;
        } catch (...) {
            log_error("event=server.dispatch_context_rebuild_failed");
            return nullptr;
        }
    }
    return contexts_;
}

void AudioNetworkDispatcher::rebuild_contexts()
{
    // 调用方已持 contexts_mutex_。delta 重建：幸存流原样复用旧 ctx（shared_ptr
    // 共享所有权，另一线程的旧列表快照可安全继续迭代）。全量重建会随旧 context
    // 丢弃"已编码未发出"的队列积压、重置编码器/pacing/marker 状态 → 幸存流可闻
    // gap;复用则队列/游标/wire seq/相位天然保留，也不再跨线程快照拷贝游标。
    //
    // 版本号必须在 snapshot **之前**读：若在 snapshot 之后再读 generation()，
    // 落在"snapshot → 第二次读"窗口内的 join/leave 会被永久记为已处理
    //（contexts_generation_ 已是最新）→ 新流永远没有 ctx / 旧流留下僵尸 ctx。
    // 先读版本再取快照，最坏只是一次多余重建（幸存 ctx 复用，代价可忽略）。
    const auto generation = stream_table_->generation();
    const auto entries = stream_table_->snapshot();
    auto next = std::make_shared<ContextList>();
    next->reserve(entries.size());
    const auto bytes_per_frame = block_ring_->bytes_per_frame();
    for (const auto& entry : entries) {
        // 幸存流（id + 几何匹配，防御性校验）：绝不重置任何字段。
        if (contexts_) {
            const auto it = std::find_if(contexts_->begin(), contexts_->end(),
                [&entry](const std::shared_ptr<StreamContext>& old) {
                    return old->stream_id == entry.stream_id
                        && old->packet_frames == entry.packet_frames
                        && old->codec == entry.key.codec;
                });
            if (it != contexts_->end()) {
                next->push_back(*it);
                continue;
            }
        }
        // 新流才构造（每流独立编码器，Opus 有状态，绝不跨流共享）。
        auto ctx = std::make_shared<StreamContext>(entry.stream_id, entry.ssrc, entry.packet_frames,
            entry.key.codec, config::ENCODED_FRAME_QUEUE_CAPACITY_SLOTS,
            static_cast<std::uint32_t>(config::UDP_AUDIO_MAX_FRAME_BYTES));
        ctx->packetizer = std::make_unique<audio::StreamPacketizer>(entry.packet_frames, bytes_per_frame);
        ctx->frame_buffer.assign(static_cast<std::size_t>(entry.packet_frames) * bytes_per_frame,
            std::byte { });
        // 新流从写入位置起，不回头播历史。
        ctx->packetizer->reset(block_ring_->written_frames());
        // 建流前的跳变是历史，不补发 marker;只注解建流之后源发生的跳变。
        ctx->last_skip_total = block_ring_->total_skipped_frames();
        ctx->owned_encoder = audio::make_media_encoder(entry.key.codec, stream_format_,
            entry.packet_frames, entry.key.opus_bitrate_kbps);
        ctx->encoder = ctx->owned_encoder.get();
        ctx->next_send = std::chrono::steady_clock::now();
        log_info_fmt("event=server.stream_ready id={} codec={} frames={} ssrc=0x{:08X}",
            entry.stream_id, audio::media_codec_kind_name(entry.key.codec),
            entry.packet_frames, entry.ssrc);
        next->push_back(std::move(ctx));
    }
    // 被移除的流不入新列表：旧 shared_ptr 随旧列表释放自然析构。
    contexts_ = std::move(next);
    contexts_generation_ = generation;
}

std::uint64_t AudioNetworkDispatcher::pending_marker_media(const StreamContext& ctx) const noexcept
{
    if (!block_ring_ || !ctx.packetizer) {
        return ctx.pending_media;
    }
    // 与 StreamPacketizer::next 的掉队重对齐同口径；此处只 peek，不推进游标。
    auto cursor = std::max(ctx.packetizer->cursor(), block_ring_->readable_from_frame());
    if (block_ring_->available(cursor) < ctx.packet_frames) {
        return ctx.pending_media; // 静默期没有完整恢复帧：注解当前时钟前沿
    }
    if (const auto media = block_ring_->media_frame_at(cursor)) {
        return *media;
    }
    return ctx.pending_media;
}

bool AudioNetworkDispatcher::push_marker(StreamContext& ctx, std::uint64_t media) noexcept
{
    // marker 不占内容 seq 空间（wire seq 游标）：内容 seq 是纯游标（每 datagram +1），marker
    // 的 seq 按媒体帧量化（媒体帧 / 帧长），只作 RTP 头合法填充/时钟注解，与内容
    // 游标是两套口径。客户端按 PT 在 ext 展开前分流 marker，不污染内容序号基准。
    // ts = 媒体帧（截断 u32）。
    const auto sequence = media / ctx.packet_frames;
    const auto timestamp = static_cast<std::uint32_t>(media);
    if (!ctx.queue.push(sequence, timestamp, std::span<const std::byte> { }, true)) {
        return false; // 队列满：保留 pending/节流时间，后续继续重试
    }
    markers_sent_.fetch_add(1, std::memory_order_relaxed);
    ctx.last_marker_time = std::chrono::steady_clock::now();
    ctx.marker_pending = false;
    return true;
}

void AudioNetworkDispatcher::poll_skip_markers(StreamContext& ctx) noexcept
{
    if (!block_ring_) {
        return;
    }
    // 累计跳变帧增长 = 源发生过跳变（切歌缺口或停采 tick）。停采期 tick 只 skip 不
    // write，样本下标不动，按样本下标增量消费会漏掉同下标的连续 tick;累计计数每 tick
    // 都涨，两种跳变都探得到。位置取当前媒体时钟前沿（media_frame_at(written)）。
    const auto total = block_ring_->total_skipped_frames();
    if (total > ctx.last_skip_total) {
        ctx.last_skip_total = total;
        ctx.marker_pending = true;
        if (const auto media = block_ring_->media_frame_at(block_ring_->written_frames())) {
            ctx.pending_media = *media;
        } else {
            ctx.marker_pending = false;
        }
    }
    if (!ctx.marker_pending) {
        return;
    }
    // 静默期按墙钟节流;待决 marker 在内容恢复时由 encode_one 立即 flush，不受此限。
    const auto now = std::chrono::steady_clock::now();
    if (now - ctx.last_marker_time >= config::CLOCK_MARKER_THROTTLE) {
        push_marker(ctx, pending_marker_media(ctx));
    }
}

bool AudioNetworkDispatcher::encode_one(StreamContext& ctx) noexcept
{
    if (!ctx.packetizer || !ctx.encoder) {
        return false;
    }
    // pending marker 必须先于恢复点音频入队。队列满时整次返回 false，绝不先
    // 消费/编码内容；否则发送侧腾出空位后，音频可能抢在 marker 前入队。
    // 没有完整恢复帧时不动它：静默期仍由 poll_skip_markers 的墙钟节流控制。
    if (ctx.marker_pending) {
        if (!block_ring_) {
            return false;
        }
        const auto cursor = std::max(
            ctx.packetizer->cursor(), block_ring_->readable_from_frame());
        if (block_ring_->available(cursor) < ctx.packet_frames) {
            return false;
        }
        return push_marker(ctx, pending_marker_media(ctx));
    }
    const auto slice = ctx.packetizer->next(*block_ring_, ctx.frame_buffer);
    const auto skipped = ctx.packetizer->skipped_frames();
    if (skipped > ctx.last_skipped) {
        ring_skipped_total_.fetch_add(skipped - ctx.last_skipped, std::memory_order_relaxed);
        ctx.last_skipped = skipped;
    }
    if (!slice.has_value()) {
        return false;
    }
    const auto media_opt = block_ring_->media_frame_at(slice->first_frame);
    if (!media_opt) {
        return false;
    }
    const auto media = *media_opt;
    audio::AudioFrame frame;
    frame.sequence = media / ctx.packet_frames;
    frame.frame_count = slice->frame_count;
    frame.data = std::span<const std::byte>(ctx.frame_buffer.data(),
        static_cast<std::size_t>(slice->frame_count) * block_ring_->bytes_per_frame());
    frame.timestamp = static_cast<std::uint32_t>(media);

    const auto payload = ctx.encoder->encode(frame);
    if (payload.empty()) {
        encode_failures_.fetch_add(1, std::memory_order_relaxed);
        return true; // 帧已取走，编码失败也前进，避免死循环重试同一帧
    }
    // 计数不对称是既有诊断语义：失败也照常消费前进（只记 encode_failures_），frames_encoded_ 只计成功。
    frames_encoded_.fetch_add(1, std::memory_order_relaxed);
    ctx.queue.push(frame.sequence, static_cast<std::uint32_t>(frame.timestamp), payload);
    return true;
}

bool AudioNetworkDispatcher::send_one(StreamContext& ctx) noexcept
{
    bool sent = false;
    ctx.queue.consume_one([this, &ctx, &sent](const audio::EncodedFrame& frame) noexcept {
        emit_encoded(ctx, frame);
        sent = true;
    });
    return sent;
}

void AudioNetworkDispatcher::emit_encoded(StreamContext& ctx,
    const audio::EncodedFrame& frame) noexcept
{
    const auto should_log_send_error = [this]() noexcept {
        const auto now_ns = static_cast<std::int64_t>(util::steady_now_ns());
        ++dispatch_error_log_total_;
        if (dispatch_error_log_ns_ != 0
            && now_ns - dispatch_error_log_ns_ < config::LOG_THROTTLE_INTERVAL_NS) {
            return false;
        }
        dispatch_error_log_ns_ = now_ns;
        return true;
    };
    const auto broadcast_packet = [this, &ctx](std::shared_ptr<const std::vector<std::byte>> packet) noexcept {
        if (ctx.stream_id == 0) {
            return udp_.broadcast(std::move(packet));
        }
        return udp_.broadcast_to(ctx.stream_id, std::move(packet));
    };

    const auto payload = frame.payload;
    if (frame.clock_marker) {
        // 时钟 marker：零负载单分片 PT=98 注解包。不触碰 next_sequence（不占内容
        // seq 空间），也不计 frames_broadcast_（那是音频帧计数）。
        const auto seq = static_cast<std::uint16_t>(frame.sequence & 0xFFFF);
        const auto timestamp = static_cast<std::uint32_t>(frame.timestamp + rtp_timestamp_offset_);
        auto wire = net::NetworkFrame::clock_marker(seq, timestamp, ctx.ssrc).encode();
        if (!wire.empty()) {
            auto packet = std::make_shared<const std::vector<std::byte>>(std::move(wire));
            if (broadcast_packet(std::move(packet)).has_value()) {
                return;
            }
        }
        dispatch_failures_.fetch_add(1, std::memory_order_relaxed);
        if (should_log_send_error()) {
            log_warn_fmt("event=server.clock_marker_send_failed stream={} occurrences={}",
                ctx.stream_id, dispatch_error_log_total_);
        }
        return;
    }
    if (!ctx.sequence_initialized.load(std::memory_order_relaxed)) {
        // 首帧锚定只定起点（RTP 允许任意初始 seq），此后纯游标、永不重锚（wire seq 游标）。
        ctx.next_sequence.store(static_cast<std::uint16_t>(frame.sequence & 0xFFFF),
            std::memory_order_relaxed);
        ctx.sequence_initialized.store(true, std::memory_order_relaxed);
    }
    const auto payload_type = ctx.codec == audio::MediaCodecKind::Opus
        ? net::kRtpPayloadTypeOpus
        : net::kRtpPayloadTypePcm;
    const auto budget = config::UDP_AUDIO_PAYLOAD_BYTES;
    const auto fragment_count = static_cast<std::uint8_t>((payload.size() + budget - 1) / budget);
    // wire seq 纯游标单调——每 datagram 严格 +1，跨分片、跨帧都不回锚。
    // 媒体跳变只在 timestamp 表达（§5）;帧身份由接收端按 (ssrc, timestamp) 派生，
    // 与 wire seq 无关。旧"单分片重锚到帧序号"在多分片帧之后会让 seq 倒退，已取消。
    const auto timestamp = static_cast<std::uint32_t>(frame.timestamp + rtp_timestamp_offset_);
    std::size_t total_recipients = 0;
    for (std::uint8_t index = 0; index < fragment_count; ++index) {
        const std::size_t begin = static_cast<std::size_t>(index) * budget;
        const std::size_t take = std::min<std::size_t>(budget, payload.size() - begin);
        const auto piece = payload.subspan(begin, take);
        const auto seq = ctx.next_sequence.fetch_add(1, std::memory_order_relaxed);
        auto wire = net::NetworkFrame::audio(seq, timestamp, ctx.ssrc, piece, payload_type,
            fragment_count == 1 ? std::uint8_t { 0 } : index, fragment_count)
                        .encode();
        if (wire.empty()) {
            dispatch_failures_.fetch_add(1, std::memory_order_relaxed);
            if (should_log_send_error()) {
                log_warn_fmt("event=server.wire_encode_failed stream={} occurrences={}",
                    ctx.stream_id, dispatch_error_log_total_);
            }
            return;
        }
        auto packet = std::make_shared<const std::vector<std::byte>>(std::move(wire));
        const auto recipients = broadcast_packet(std::move(packet));
        if (!recipients.has_value()) {
            dispatch_failures_.fetch_add(1, std::memory_order_relaxed);
            if (should_log_send_error()) {
                log_warn_fmt("event=server.broadcast_failed stream={} occurrences={}",
                    ctx.stream_id, dispatch_error_log_total_);
            }
            return;
        }
        total_recipients = std::max(total_recipients, *recipients);
    }
    frames_broadcast_.fetch_add(1, std::memory_order_relaxed);
    if (total_recipients == 0) {
        frames_without_clients_.fetch_add(1, std::memory_order_relaxed);
    }
}

void AudioNetworkDispatcher::encode_run(std::stop_token st) noexcept
{
    log_debug("event=server.dispatch_worker thread=encode state=entered");
    while (!st.stop_requested()) {
        auto contexts = acquire_contexts();
        bool marker_blocked = false;
        if (contexts) {
            for (auto& ctx_ptr : *contexts) {
                auto& ctx = *ctx_ptr;
                poll_skip_markers(ctx);
                const bool marker_had_content = ctx.marker_pending && ctx.packetizer && block_ring_
                    && block_ring_->available(std::max(ctx.packetizer->cursor(),
                           block_ring_->readable_from_frame()))
                        >= ctx.packet_frames;
                while (!st.stop_requested() && encode_one(ctx)) {
                }
                // 只有“有恢复帧但 marker 仍 pending”才说明入队被满队列挡住；
                // 无内容且未到节流时间的 pending 应继续走条件变量等待。
                marker_blocked = marker_blocked || (marker_had_content && ctx.marker_pending);
            }
        }
        if (st.stop_requested()) {
            break;
        }
        if (marker_blocked) {
            // 满队列时不能越过 marker 消费内容，也不能空转等发送线程腾槽。
            // 编码 worker 非 RT；用既有 1ms idle 粒度有界轮询即可。
            std::this_thread::sleep_for(config::DISPATCH_IDLE_SLEEP);
            continue;
        }
        // 先取世代再判"无数据"，避免丢唤醒;有数据则不睡（继续编码）。
        const auto observed = wake_generation_.load(std::memory_order_acquire);
        bool has_data = false;
        if (contexts && block_ring_) {
            for (const auto& ctx_ptr : *contexts) {
                const auto& ctx = *ctx_ptr;
                if (ctx.packetizer
                    && block_ring_->available(ctx.packetizer->cursor()) >= ctx.packet_frames) {
                    has_data = true;
                    break;
                }
            }
        }
        if (!has_data && !st.stop_requested()) {
            wake_generation_.wait(observed, std::memory_order_acquire);
            worker_wakeups_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    log_debug("event=server.dispatch_worker thread=encode state=exited");
}

void AudioNetworkDispatcher::send_run(std::stop_token st) noexcept
{
    log_debug("event=server.dispatch_worker thread=send state=entered");
#ifdef _WIN32
    // 发送线程承担 1ms 级 pacing，提到 Pro Audio 档减少调度抖动（与采集线程同档）。
    const audio::wasapi::ScopedMmcssTask mmcss(
        audio::wasapi::kMmcssTaskProAudio, audio::wasapi::kMmcssTaskPlayback);
#endif
    PaceWaiter pace_waiter;
    // stop 打断：阻塞型线程必须能主动唤醒自己（AGENT.md §5 / architecture §8.5）。
    // 没有这个 callback，dispatcher.stop() 要等满当前 pacing 间隔（合法 ptime
    // 上限 100ms）才能 join；有了它，request_stop() 立刻让 wait_until 返回，
    // 循环顶部的 stop_requested() 随即退出。声明在 pace_waiter 之后 ⇒ 先于它
    // 析构，回调不会碰已销毁的等待器。
    std::stop_callback pace_interrupt(st, [&pace_waiter] { pace_waiter.interrupt(); });
    log_debug_fmt("event=server.dispatch_pacing mode={}", pace_waiter.mode());
    // 每流周期由自己的帧长派生（多流打包时长不同）。格式在 set_stream_context
    // 里校验过（is_valid ⇒ sample_rate != 0），这里无需兜底。
    const auto period_of = [this](const StreamContext& ctx) noexcept {
        return std::chrono::nanoseconds(
            static_cast<std::int64_t>(ctx.packet_frames) * 1'000'000'000 / stream_format_.sample_rate);
    };
    while (!st.stop_requested()) {
        auto contexts = acquire_contexts();
        if (contexts) {
            for (auto& ctx_ptr : *contexts) {
                auto& ctx = *ctx_ptr;
                const auto period = period_of(ctx);
                const auto now = std::chrono::steady_clock::now();
                // 有界追赶：晚醒时补发至多 DISPATCH_MAX_CATCHUP_BURST 帧恢复相位，
                // 而非整段丢拍。小突发由接收端抖动缓冲吸收，远比丢帧可取。
                // 相位推进与实发分开计：队列空时推进相位不算追赶（没有帧被补发）。
                int slots = 0;
                int sent = 0;
                while (!st.stop_requested() && now >= ctx.next_send
                    && slots < static_cast<int>(config::DISPATCH_MAX_CATCHUP_BURST)) {
                    if (send_one(ctx)) {
                        paced_sends_.fetch_add(1, std::memory_order_relaxed);
                        ++sent;
                    }
                    ctx.next_send += period;
                    ++slots;
                }
                if (sent >= 2) {
                    // 追赶证据：本次唤醒实发了多帧（说明上一拍晚醒了）。
                    catchup_bursts_.fetch_add(1, std::memory_order_relaxed);
                    catchup_frames_.fetch_add(static_cast<std::uint64_t>(sent - 1),
                        std::memory_order_relaxed);
                    auto prev_max = max_burst_.load(std::memory_order_relaxed);
                    while (static_cast<std::uint32_t>(sent) > prev_max
                        && !max_burst_.compare_exchange_weak(prev_max, static_cast<std::uint32_t>(sent),
                            std::memory_order_relaxed)) {
                    }
                }
                if (ctx.next_send <= now) {
                    // 晚醒超过追赶上限：钉回相位。只有队列里**还有帧没发出去**
                    // 才算丢拍证据；队列空只是编码侧还没产出，重锚不丢数据
                    // （新流起步/编码短暂落后都会走到这里，不能误计）。
                    if (!ctx.queue.empty()) {
                        phase_resets_.fetch_add(1, std::memory_order_relaxed);
                    }
                    ctx.next_send = now + period;
                }
            }
        }
        if (st.stop_requested()) {
            break;
        }
        const auto due = contexts ? next_stream_due(*contexts)
                                  : std::chrono::steady_clock::time_point::max();
        const auto now = std::chrono::steady_clock::now();
        if (due != std::chrono::steady_clock::time_point::max() && due > now) {
            pace_waiter.wait_until(due);
        } else {
            // 无流或全部到期：短睡避免空转（stop 至多晚一个 idle tick 被观察）。
            pace_waiter.wait_until(now + config::DISPATCH_IDLE_SLEEP);
        }
    }
    log_debug("event=server.dispatch_worker thread=send state=exited");
}

std::chrono::steady_clock::time_point AudioNetworkDispatcher::next_stream_due(
    const ContextList& contexts) const noexcept
{
    auto earliest = std::chrono::steady_clock::time_point::max();
    for (const auto& ctx_ptr : contexts) {
        if (ctx_ptr->next_send < earliest) {
            earliest = ctx_ptr->next_send;
        }
    }
    return earliest;
}

std::uint64_t AudioNetworkDispatcher::dropped_frames() const noexcept
{
    const std::lock_guard lock(contexts_mutex_);
    std::uint64_t total = 0;
    if (contexts_) {
        for (const auto& ctx_ptr : *contexts_) {
            total += ctx_ptr->queue.dropped_frames();
        }
    }
    return total;
}

double AudioNetworkDispatcher::ring_backlog_ms() const noexcept
{
    const std::lock_guard lock(contexts_mutex_);
    if (!contexts_ || !block_ring_ || stream_format_.sample_rate == 0) {
        return 0.0;
    }
    const auto written = block_ring_->written_frames();
    std::uint64_t min_cursor = written;
    for (const auto& ctx_ptr : *contexts_) {
        const auto& ctx = *ctx_ptr;
        if (ctx.packetizer && ctx.packetizer->cursor() < min_cursor) {
            min_cursor = ctx.packetizer->cursor();
        }
    }
    const auto backlog = written > min_cursor ? written - min_cursor : 0;
    return static_cast<double>(backlog) * 1000.0 / stream_format_.sample_rate;
}

AudioNetworkDispatcher::BlockAgeStats
AudioNetworkDispatcher::take_block_age_stats() const noexcept
{
    BlockAgeStats stats;
    const auto count = block_age_count_.load(std::memory_order_relaxed);
    stats.samples = count;
    if (count != 0) {
        stats.mean_ms = static_cast<double>(
                            block_age_sum_ns_.load(std::memory_order_relaxed))
            / count / 1e6;
        stats.p99_ms = static_cast<double>(
                           block_age_max_ns_.load(std::memory_order_relaxed))
            / 1e6;
    }
    return stats;
}

audio::CodecTimingStats AudioNetworkDispatcher::take_encode_timing() const noexcept
{
    const std::lock_guard lock(contexts_mutex_);
    audio::CodecTimingStats aggregate;
    if (contexts_) {
        double weighted_sum_us = 0.0;
        std::uint64_t total_count = 0;
        for (const auto& ctx_ptr : *contexts_) {
            const auto& ctx = *ctx_ptr;
            if (ctx.encoder) {
                const auto t = ctx.encoder->take_encode_timing();
                // 各流编码帧数不同时，流均值不能等权；用 count 加权还原真实总体均值。
                weighted_sum_us += t.mean_us * static_cast<double>(t.count);
                total_count += t.count;
                // 最小风险：p99/max 保留明确的跨流最大值语义。这里没有各流原始
                // 样本/直方图，无法在不改埋点的前提下计算真实合并分位数。
                aggregate.p99_us = std::max(aggregate.p99_us, t.p99_us);
                aggregate.max_us = std::max(aggregate.max_us, t.max_us);
            }
        }
        if (total_count != 0) {
            aggregate.mean_us = weighted_sum_us / static_cast<double>(total_count);
        }
    }
    return aggregate;
}

void AudioNetworkDispatcher::note_block_age(std::uint64_t age_ns) noexcept
{
    if (age_ns == 0) {
        return;
    }
    block_age_sum_ns_.fetch_add(age_ns, std::memory_order_relaxed);
    block_age_count_.fetch_add(1, std::memory_order_relaxed);
    note_max_ns(block_age_max_ns_, std::chrono::nanoseconds(age_ns));
}

} // namespace aqua::runtime